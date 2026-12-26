//=============================================================================//
//
// Purpose: mat_staticprop prints the static prop (model name + index) under the
// crosshair; mat_crosshair prints the world material under it.
//
//=============================================================================//
#include <windows.h>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include "staticprop_probe.h"
#include "classvar.h"
#include "concommand.h"
#include "sceneview.h"
#include "sdk_commands.h"
#include "s30_log.h"
#include "s30_pattern.h"

namespace {

// A player-solid trace; its leading rip-relative load is the engine trace slot.
const char* const kPatternTraceSlot =
	"48 8B 0D ?? ?? ?? ?? 48 8D 55 ?? C7 45 ?? 02 00 00 00 4C 8B CE C7 45 ?? 00 00 00 00 41 B8 3B 40 40 46";
// Static prop index -> model name (studio header via the model cache). The prop
// array load is the 7-byte rip-relative mov at +0x14.
const char* const kPatternPropModelName =
	"48 83 EC 28 48 8B 0D ?? ?? ?? ?? 48 8B 01 4C 8B 40 58 8B C2 48 8B 15 ?? ?? ?? ?? 48 C1 E0 05 0F B7 14 10 "
	"41 FF D0 4C 8B C0 0F B7 50 08";
// World material under the crosshair; the engine's own command drops the result.
const char* const kPatternCrosshairMaterial = "48 8B C4 48 83 EC 58 48 83 3D ?? ?? ?? ?? ??";
constexpr ptrdiff_t kGetterPropArrayMov = 0x14;
// The prop count sits 0x70 past the prop array pointer in the static prop manager.
constexpr ptrdiff_t kPropCountFromArray = 0x70;
// World-space box per prop: float mins[3], maxs[3].
constexpr ptrdiff_t kPropBoxesFromArray = 0x20;
constexpr size_t kPropStride = 0x20;
constexpr size_t kPropTransform = 8; // box index << 1, low bit set when the box is in the prop's own space
constexpr unsigned int kMaxProps = 0x100000;
constexpr int kMaxListed = 8;

// Bullet mask: the player-solid one stops at invisible clip brushes in front of the prop.
constexpr unsigned int kTraceMaskShot = 0x4640400Bu;
// Ray detail every engine trace uses; 0 picks a prop's first collision shape, which a model may not have.
constexpr int kTraceDetail = 2;
constexpr int kTraceRayFilteredSlot = 3;
// Matches the engine's crosshair material probe reach.
constexpr float kTraceDist = 227023.36f;

// CGameTrace fields.
constexpr size_t kTraceEndPos = 0x10;
constexpr size_t kTraceFraction = 0x30;
constexpr size_t kTraceSurfaceName = 0x40;
constexpr size_t kTraceHitType = 0x5B;
constexpr size_t kTraceStaticPropId = 0x5C;
constexpr size_t kTraceEntity = 0x70;
constexpr uint8_t kHitTypeStaticProp = 4;
constexpr size_t kTraceBufferBytes = 0x200;
// Invisible volumes and other entities the ray passes before it gives up.
constexpr int kMaxSkippedEntities = 16;

// Material fields.
constexpr size_t kMaterialGuid = 0x10;
constexpr size_t kMaterialName = 0x18;
constexpr size_t kMaterialSurface = 0x20;
constexpr size_t kMaterialSurface2 = 0x28;

struct alignas(16) RayVec_t
{
	float x, y, z, w;
};
struct RayS30_t
{
	RayVec_t m_Start;
	RayVec_t m_Delta;
	RayVec_t m_StartOffset;
	RayVec_t m_Extents;
	RayVec_t m_upDir;
	const void* m_pWorldAxisTransform;
	float m_flHitboxRadius;
	bool m_IsRay;
	bool m_IsSwept;
	int m_nUnknown60;
	int m_nDetailLevel;
};
static_assert(sizeof(RayS30_t) == 0x70, "Ray_t layout");

using TraceRayFiltered_t = void(__fastcall*)(void* pTrace, const RayS30_t* pRay, unsigned int nMask, void* pFilter,
	void* pOut);
using CrosshairMaterial_t = const uint8_t*(__fastcall*)(void);
using PropModelName_t = const char*(__fastcall*)(void* pUnused, unsigned int nPropIndex);

// The engine's ITraceFilter by layout; the trace calls slots 1, 2, 3 and 5.
class SkipEntityFilter
{
public:
	virtual ~SkipEntityFilter() {}
	virtual bool ShouldHitEntity(const void* const pEntity, int)
	{
		for (int i = 0; i < m_nSkipped; ++i)
		{
			if (m_pSkipped[i] == pEntity)
				return false;
		}
		return true;
	}
	virtual int GetTraceType() const { return 0; }
	virtual void OnCandidates(void*) {}
	virtual bool Slot4() { return false; }
	virtual bool Slot5() { return false; }

	bool Skip(const void* const pEntity)
	{
		if (!pEntity || m_nSkipped >= kMaxSkippedEntities || !ShouldHitEntity(pEntity, 0))
			return false;
		m_pSkipped[m_nSkipped++] = pEntity;
		return true;
	}

private:
	// The engine reads a collision group here; 0 is its default filter's value.
	int m_nCollisionGroup = 0;
	const void* m_pSkipped[kMaxSkippedEntities] = {};
	int m_nSkipped = 0;
};

struct CrosshairHit_t
{
	float flFraction;
	float endPos[3];
	const char* pszSurface;
	const void* pEntity;
	int nPropId; // prop index + 1, 0 when the hit is not a static prop
	int nHitType;
	int nPassed; // entities the ray went through
};

uint8_t* s_pTraceSlot = nullptr;
CrosshairMaterial_t s_pfnCrosshairMaterial = nullptr;
PropModelName_t s_pfnPropModelName = nullptr;
const uint8_t* s_pPropArraySlot = nullptr;

uint8_t* ResolveRip(uint8_t* const pInsn)
{
	int32_t nDisp = 0;
	memcpy(&nDisp, pInsn + 3, sizeof(nDisp));
	return pInsn + 7 + nDisp;
}

bool LookupModelName(const unsigned int nProp, char* const pszOut, const size_t nOut)
{
	pszOut[0] = '\0';
	__try
	{
		const uint8_t* const pArray = *reinterpret_cast<const uint8_t* const*>(s_pPropArraySlot);
		const unsigned int nCount = *reinterpret_cast<const unsigned int*>(s_pPropArraySlot + kPropCountFromArray);
		if (!pArray || nProp >= nCount)
			return false;
		const char* const pszName = s_pfnPropModelName(nullptr, nProp);
		if (!pszName)
			return false;
		size_t i = 0;
		for (; i + 1 < nOut && pszName[i]; ++i)
			pszOut[i] = pszName[i];
		pszOut[i] = '\0';
		return i > 0;
	}
	__except (EXCEPTION_EXECUTE_HANDLER)
	{
		pszOut[0] = '\0';
		return false;
	}
}

// Traces the main view ray through entities to the first static prop or world surface. False when there is no view yet.
bool TraceCrosshair(CrosshairHit_t& hit)
{
	void* const pTrace = *reinterpret_cast<void**>(s_pTraceSlot);
	float origin[3], fwd[3], up[3], flTan = 0.0f;
	int nWidth = 0, nHeight = 0;
	if (!pTrace || !S30SceneView_MainCamera(origin, fwd, up, &flTan, &nWidth, &nHeight))
		return false;

	RayS30_t ray = {};
	ray.m_Start = { origin[0], origin[1], origin[2], 0.0f };
	ray.m_Delta = { fwd[0] * kTraceDist, fwd[1] * kTraceDist, fwd[2] * kTraceDist, 0.0f };
	ray.m_upDir = { 0.0f, 0.0f, 1.0f, 0.0f };
	ray.m_IsRay = true;
	ray.m_IsSwept = true;
	ray.m_nDetailLevel = kTraceDetail;

	SkipEntityFilter filter;
	filter.Skip(reinterpret_cast<const void*>(S30ClassVar_LocalPlayer()));
	void** const pVtable = *reinterpret_cast<void***>(pTrace);
	for (hit.nPassed = 0;; ++hit.nPassed)
	{
		alignas(16) uint8_t result[kTraceBufferBytes] = {};
		reinterpret_cast<TraceRayFiltered_t>(pVtable[kTraceRayFilteredSlot])(pTrace, &ray, kTraceMaskShot, &filter, result);

		memcpy(&hit.flFraction, result + kTraceFraction, sizeof(hit.flFraction));
		memcpy(hit.endPos, result + kTraceEndPos, sizeof(hit.endPos));
		memcpy(&hit.pszSurface, result + kTraceSurfaceName, sizeof(hit.pszSurface));
		memcpy(&hit.pEntity, result + kTraceEntity, sizeof(hit.pEntity));
		hit.nHitType = result[kTraceHitType];
		hit.nPropId = 0;
		if (hit.nHitType == kHitTypeStaticProp)
			memcpy(&hit.nPropId, result + kTraceStaticPropId, sizeof(hit.nPropId));
		if (hit.nPropId > 0 || !(hit.flFraction < 1.0f) || !filter.Skip(hit.pEntity))
			break;
	}
	return true;
}

void PrintProp(const int nPropId)
{
	const unsigned int nProp = static_cast<unsigned int>(nPropId) - 1;
	char szName[260];
	S30Log(" |-- Static prop %u: %s\n", nProp,
		LookupModelName(nProp, szName, sizeof(szName)) ? szName : "<model name unreadable>");
}

struct BoxHit_t
{
	unsigned int nProp;
	float flEnter;
	float size[3];
};

// Props whose box the view ray enters within flMaxDist, nearest first. Finds what is drawn there even without
// collision. A box that holds the camera is left out: the ray enters none of its faces.
int ListPropsOnRay(const float* const pOrigin, const float* const pFwd, const float flMaxDist, BoxHit_t (&out)[kMaxListed])
{
	int nOut = 0;
	__try
	{
		const uint8_t* const pProps = *reinterpret_cast<const uint8_t* const*>(s_pPropArraySlot);
		const float* const pBoxes = *reinterpret_cast<const float* const*>(s_pPropArraySlot + kPropBoxesFromArray);
		const unsigned int nCount = *reinterpret_cast<const unsigned int*>(s_pPropArraySlot + kPropCountFromArray);
		if (!pProps || !pBoxes || nCount > kMaxProps)
			return 0;
		for (unsigned int i = 0; i < nCount; ++i)
		{
			const uint32_t nTransform = *reinterpret_cast<const uint32_t*>(pProps + i * kPropStride + kPropTransform);
			if (nTransform & 1)
				continue;
			const float* const pMins = pBoxes + (nTransform >> 1) * 6;
			const float* const pMaxs = pMins + 3;
			float flEnter = 0.0f, flLeave = flMaxDist;
			for (int a = 0; a < 3 && flEnter <= flLeave; ++a)
			{
				if (fabsf(pFwd[a]) < 1e-6f)
				{
					if (pOrigin[a] < pMins[a] || pOrigin[a] > pMaxs[a])
						flLeave = -1.0f;
					continue;
				}
				const float t0 = (pMins[a] - pOrigin[a]) / pFwd[a];
				const float t1 = (pMaxs[a] - pOrigin[a]) / pFwd[a];
				flEnter = fmaxf(flEnter, fminf(t0, t1));
				flLeave = fminf(flLeave, fmaxf(t0, t1));
			}
			if (!(flEnter > 0.0f && flEnter <= flLeave) || (nOut == kMaxListed && flEnter >= out[nOut - 1].flEnter))
				continue;
			int n = nOut < kMaxListed ? nOut++ : kMaxListed - 1;
			for (; n > 0 && out[n - 1].flEnter > flEnter; --n)
				out[n] = out[n - 1];
			out[n] = { i, flEnter, { pMaxs[0] - pMins[0], pMaxs[1] - pMins[1], pMaxs[2] - pMins[2] } };
		}
	}
	__except (EXCEPTION_EXECUTE_HANDLER)
	{
		return 0;
	}
	return nOut;
}

void PrintPropsOnRay(const float flMaxDist)
{
	float origin[3], fwd[3], up[3], flTan = 0.0f;
	int nWidth = 0, nHeight = 0;
	BoxHit_t hits[kMaxListed];
	if (!S30SceneView_MainCamera(origin, fwd, up, &flTan, &nWidth, &nHeight))
		return;
	const int nHits = ListPropsOnRay(origin, fwd, flMaxDist, hits);
	S30Log(" |-- Props whose box is in line, nearest first (includes props without collision):%s\n", nHits ? "" : " none");
	for (int i = 0; i < nHits; ++i)
	{
		char szName[260];
		S30Log(" |   %u: %s (%.0f units away, box %.0f x %.0f x %.0f)\n", hits[i].nProp,
			LookupModelName(hits[i].nProp, szName, sizeof(szName)) ? szName : "<model name unreadable>",
			hits[i].flEnter, hits[i].size[0], hits[i].size[1], hits[i].size[2]);
	}
}

void Cmd_MatStaticProp(int, const char* const*)
{
	if (!s_pTraceSlot || !s_pfnPropModelName)
	{
		S30Log("mat_staticprop: engine patterns unresolved; command disabled\n");
		return;
	}
	CrosshairHit_t hit;
	if (!TraceCrosshair(hit))
	{
		S30Log("mat_staticprop: not in a map yet\n");
		return;
	}

	S30Log("-+ Static prop under crosshair ---------------------------------\n");
	if (!std::isfinite(hit.flFraction) || hit.flFraction >= 1.0f)
	{
		S30Log(" |-- Nothing solid in the way.\n");
		PrintPropsOnRay(kTraceDist);
		return;
	}
	S30Log(" |-- Hit pos: %.2f %.2f %.2f (%.1f units away)\n", hit.endPos[0], hit.endPos[1], hit.endPos[2],
		hit.flFraction * kTraceDist);
	S30Log(" |-- Surface: %s\n",
		hit.pszSurface && !IsBadStringPtrA(hit.pszSurface, 128) ? hit.pszSurface : "<none>");
	if (hit.nPropId > 0)
		PrintProp(hit.nPropId);
	else
		S30Log(" |-- Not a static prop (world or entity, hit type %d). \n", hit.nHitType);
	if (hit.nPassed)
		S30Log(" |-- Went through %d entities (triggers, players) to get here.\n", hit.nPassed);
	PrintPropsOnRay(hit.flFraction * kTraceDist + 1.0f);
}

void PrintMaterialString(const char* const pszLabel, const uint8_t* const pMaterial, const size_t nOffset)
{
	const char* psz = nullptr;
	memcpy(&psz, pMaterial + nOffset, sizeof(psz));
	S30Log(" |-- %s: %s\n", pszLabel, psz && !IsBadStringPtrA(psz, 260) ? psz : "<none>");
}

void Cmd_MatCrosshair(int, const char* const*)
{
	if (!s_pfnCrosshairMaterial)
	{
		S30Log("mat_crosshair: engine pattern unresolved; command disabled\n");
		return;
	}
	S30Log("-+ Material under crosshair ------------------------------------\n");
	CrosshairHit_t hit;
	if (s_pTraceSlot && s_pfnPropModelName && TraceCrosshair(hit) && hit.flFraction < 1.0f && hit.nPropId > 0)
	{
		PrintProp(hit.nPropId);
		S30Log(" |-- The engine only reads world materials; the one below is behind this prop.\n");
	}
	const uint8_t* const pMaterial = s_pfnCrosshairMaterial();
	if (!pMaterial || IsBadReadPtr(pMaterial, kMaterialSurface2 + sizeof(void*)))
	{
		S30Log(" |-- No world material found.\n");
		return;
	}
	uint64_t nGuid = 0;
	memcpy(&nGuid, pMaterial + kMaterialGuid, sizeof(nGuid));
	PrintMaterialString("Material", pMaterial, kMaterialName);
	S30Log(" |-- GUID: 0x%llX\n", static_cast<unsigned long long>(nGuid));
	PrintMaterialString("Surface 1", pMaterial, kMaterialSurface);
	PrintMaterialString("Surface 2", pMaterial, kMaterialSurface2);
}

void Engine_MatCrosshair(const unsigned char*)
{
	Cmd_MatCrosshair(0, nullptr);
}

} // namespace

void S30StaticPropProbe_Install(void)
{
	int nMatches = 0;
	uint8_t* const pTrace = S30Pattern_FindUnique(kPatternTraceSlot, &nMatches);
	if (pTrace)
		s_pTraceSlot = ResolveRip(pTrace);
	uint8_t* const pGetter = S30Pattern_FindUnique(kPatternPropModelName, &nMatches);
	if (pGetter)
	{
		s_pfnPropModelName = reinterpret_cast<PropModelName_t>(pGetter);
		s_pPropArraySlot = ResolveRip(pGetter + kGetterPropArrayMov);
	}
	s_pfnCrosshairMaterial = reinterpret_cast<CrosshairMaterial_t>(
		S30Pattern_FindUnique(kPatternCrosshairMaterial, &nMatches));
	if (!s_pfnCrosshairMaterial)
		S30Log("[mat_crosshair] pattern unresolved (%d matches); command disabled\n", nMatches);
	if (!s_pTraceSlot || !s_pfnPropModelName)
		S30Log("[mat_staticprop] pattern unresolved (trace=%p name=%p); command disabled\n", s_pTraceSlot,
			reinterpret_cast<void*>(s_pfnPropModelName));
	S30Commands_Register("mat_staticprop", "print the static prop (model name + index) under the crosshair",
		Cmd_MatStaticProp);
	S30Commands_Register("mat_crosshair", "print the world material under the crosshair", Cmd_MatCrosshair);
}

void S30StaticPropProbe_OnEngineCommandsReady(void)
{
	if (S30ConCommand_ReplaceCallback("mat_crosshair", Engine_MatCrosshair))
		S30ConCommand_ClearFlags("mat_crosshair", S30_FCVAR_DEVELOPMENTONLY | S30_FCVAR_HIDDEN);
}
