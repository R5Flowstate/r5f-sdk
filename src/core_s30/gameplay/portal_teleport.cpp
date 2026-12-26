//=============================================================================//
//
// Purpose: predicted teleport for the S30 client (see portal_teleport_s30.h). The
// teleport rule and the exit transform match the server's (the S21 shared portal
// math), applied to the local player's predicted move. The free-space search uses
// the engine's player-solid trace; the view turns through the engine's view angles.
//
//=============================================================================//
#include <windows.h>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include "portal_teleport.h"
#include "classvar.h"
#include "move_twins.h"
#include "portal_class.h"
#include "s30_log.h"
#include "s30_pattern.h"

namespace {

// Movement context, move data and player offsets (the layout move_twins_s30 measured).
constexpr ptrdiff_t kCtxPlayer = 0x08;
constexpr ptrdiff_t kCtxMoveData = 0x10;
constexpr ptrdiff_t kMoveOrigin = 0x10C;
constexpr ptrdiff_t kMoveVelocity = 0x118;
constexpr ptrdiff_t kPlayerCurrentCommand = 0x3610;

// The S21 shared portal constants.
constexpr float kRuleHalfXY = 16.0f;
constexpr float kRuleHeight = 80.0f;
constexpr float kContactSlop = 2.0f;
constexpr float kHullMargin = 4.0f;
constexpr float kFloorZ = 0.7071f;
constexpr float kExitClear = 4.0f;
constexpr float kExitUp = 2.0f;
// Mirrors the server's portal_teleport_min_speed and portal_teleport_max_speed defaults. Those
// cvars are not replicated, so the client has no server value to read.
constexpr float kMinExitSpeed = 300.0f;
constexpr float kMaxExitSpeed = 1000.0f;
// The pilot hull of the free-space search, stand and duck.
constexpr float kHullHalfXY = 16.0f;
constexpr float kHullStand = 72.0f;
constexpr float kHullDuck = 47.0f;
constexpr float kExitLiftStep = 8.0f;
constexpr float kExitLiftMax = 48.0f;
// The engine's player-solid trace mask.
constexpr unsigned int kTraceMaskPlayerSolid = 0x4640403Bu;
// ITraceFilter's trace type: everything.
constexpr int kTraceTypeEverything = 0;
// IEngineTrace::TraceRayFiltered's vtable slot.
constexpr int kTraceRayFilteredSlot = 3;
// Split-screen manager's vtable slot that returns the active slot index.
constexpr int kSplitScreenSlotIndex = 5;
constexpr int kSplitScreenSlots = 4;
// The view turns once per command; a replayed command keeps its turn.
constexpr int kTurnCmdResetGap = 512;
constexpr int kMaxPairs = 8;
constexpr int kLogLimit = 8;

// Pattern for a player-solid trace: its leading rip-relative load is the engine trace slot.
const char* const kPatternTraceSlot =
	"48 8B 0D ?? ?? ?? ?? 48 8D 55 ?? C7 45 ?? 02 00 00 00 4C 8B CE C7 45 ?? 00 00 00 00 41 B8 3B 40 40 46";
// Engine view angles getter: the split-screen manager is loaded at +0x0D, the angle array at +0x1D,
// the per-slot stride is the imul immediate at +0x27.
const char* const kPatternViewAngles =
	"40 53 48 83 EC 20 48 8B 05 ?? ?? ?? ?? 48 8D 0D ?? ?? ?? ?? 48 8B DA FF 50 28 48 63 C8 "
	"48 8D 05 ?? ?? ?? ?? 4C 69 C1 ?? ?? ?? ?? 4C 03 C0 41 8B 00 89 03 41 8B 40 04 89 43 04";
constexpr ptrdiff_t kGetterManagerLea = 0x0D;
constexpr ptrdiff_t kGetterAnglesLea = 0x1D;
constexpr ptrdiff_t kGetterStrideImm = 0x27;

using Vec_t = float[3];

constexpr float kDegToRad = 3.14159265358979f / 180.0f;
constexpr float kRadToDeg = 180.0f / 3.14159265358979f;

struct Frame_t
{
	Vec_t origin;
	Vec_t fwd;
	Vec_t left;
	Vec_t up;
};

// The engine's Ray_t, 0x70 bytes: a box of m_Extents centred at m_Start + m_StartOffset.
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
	int m_nSolidType;
	int m_nDetailLevel;
};
static_assert(sizeof(RayS30_t) == 0x70, "Ray_t layout");
static_assert(offsetof(RayS30_t, m_Extents) == 0x30, "Ray_t layout");
static_assert(offsetof(RayS30_t, m_upDir) == 0x40, "Ray_t layout");
static_assert(offsetof(RayS30_t, m_IsRay) == 0x5C, "Ray_t layout");
static_assert(offsetof(RayS30_t, m_nDetailLevel) == 0x64, "Ray_t layout");

// CBaseTrace fields the exit test reads. The result buffer is larger than the engine's CGameTrace.
constexpr size_t kTraceFraction = 0x30;
constexpr size_t kTraceAllSolid = 0x38;
constexpr size_t kTraceStartSolid = 0x39;
constexpr size_t kTraceBufferBytes = 0x200;

using TraceRayFiltered_t = void(__fastcall*)(void* pTrace, const RayS30_t* pRay, unsigned int nMask, void* pFilter,
	void* pOut);
using GetViewAngles_t = void(__fastcall*)(void* pUnused, float* pAngles);
using SplitScreenSlot_t = int(__fastcall*)(void* pManager);

// The engine's ITraceFilter by layout: the trace calls ShouldHitEntity through slot 1.
class PortalExitFilter
{
public:
	explicit PortalExitFilter(const void* const pSkip) : m_pSkip(pSkip) {}
	virtual ~PortalExitFilter() {}
	virtual bool ShouldHitEntity(const void* const pEntity, const int nContentsMask)
	{
		(void)nContentsMask;
		return pEntity != m_pSkip;
	}
	virtual int GetTraceType() const { return kTraceTypeEverything; }
	virtual bool ShouldBlockTrace(void* const pTrace)
	{
		(void)pTrace;
		return false;
	}

private:
	const void* m_pSkip;
};

uint8_t* s_pTraceSlot = nullptr;
GetViewAngles_t s_pfnGetViewAngles = nullptr;
uint8_t* s_pViewManager = nullptr;
uint8_t* s_pViewAngles = nullptr;
int32_t s_nViewStride = 0;

bool s_bPrevValid = false;
Vec_t s_prevOrigin = {};
int s_nLogged = 0;
int s_nLastTurnCmd = -1;
bool s_bLoggedNoExit = false;

void AngleAxes(const float* const pAngles, Vec_t fwd, Vec_t left, Vec_t up)
{
	const float sp = sinf(pAngles[0] * kDegToRad), cp = cosf(pAngles[0] * kDegToRad);
	const float sy = sinf(pAngles[1] * kDegToRad), cy = cosf(pAngles[1] * kDegToRad);
	const float sr = sinf(pAngles[2] * kDegToRad), cr = cosf(pAngles[2] * kDegToRad);
	fwd[0] = cp * cy;
	fwd[1] = cp * sy;
	fwd[2] = -sp;
	left[0] = sr * sp * cy + cr * -sy;
	left[1] = sr * sp * sy + cr * cy;
	left[2] = sr * cp;
	up[0] = cr * sp * cy + -sr * -sy;
	up[1] = cr * sp * sy + -sr * cy;
	up[2] = cr * cp;
}

Frame_t MakeFrame(const float* const pOrigin, const float* const pAngles)
{
	Frame_t f;
	memcpy(f.origin, pOrigin, sizeof(f.origin));
	AngleAxes(pAngles, f.fwd, f.left, f.up);
	return f;
}

float Dot(const Vec_t a, const Vec_t b)
{
	return a[0] * b[0] + a[1] * b[1] + a[2] * b[2];
}

// Local coordinates of a point in a frame: F^T (p - origin).
void ToLocal(const Frame_t& f, const Vec_t p, Vec_t out)
{
	const Vec_t d = { p[0] - f.origin[0], p[1] - f.origin[1], p[2] - f.origin[2] };
	out[0] = Dot(d, f.fwd);
	out[1] = Dot(d, f.left);
	out[2] = Dot(d, f.up);
}

// Direction in a frame's local axes, mapped back to world axes.
void FromLocal(const Frame_t& f, const Vec_t l, Vec_t out)
{
	for (int k = 0; k < 3; ++k)
		out[k] = l[0] * f.fwd[k] + l[1] * f.left[k] + l[2] * f.up[k];
}

// The see-through pair map (S21 Portal_BuildPairMatrix): enter at A, leave at B,
// with the 180 degree flip about B's up axis.
void MapPoint(const Frame_t& a, const Frame_t& b, const Vec_t p, Vec_t out)
{
	Vec_t l;
	ToLocal(a, p, l);
	l[0] = -l[0];
	l[1] = -l[1];
	FromLocal(b, l, out);
	for (int k = 0; k < 3; ++k)
		out[k] += b.origin[k];
}

void MapDirection(const Frame_t& a, const Frame_t& b, const Vec_t v, Vec_t out)
{
	Vec_t l;
	l[0] = Dot(v, a.fwd);
	l[1] = Dot(v, a.left);
	l[2] = Dot(v, a.up);
	l[0] = -l[0];
	l[1] = -l[1];
	FromLocal(b, l, out);
}

// The rule point is the middle of the portal's box.
void RuleCenter(const Vec_t origin, Vec_t out)
{
	out[0] = origin[0];
	out[1] = origin[1];
	out[2] = origin[2] + kRuleHeight * 0.5f;
}

float RuleSupport(const Vec_t n)
{
	return (fabsf(n[0]) + fabsf(n[1])) * kRuleHalfXY + fabsf(n[2]) * kRuleHeight * 0.5f;
}

bool Finite(const Vec_t v)
{
	return std::isfinite(v[0]) && std::isfinite(v[1]) && std::isfinite(v[2]);
}

// S21 Portal_EntersOnContact: the player's rule box touches the entry portal this command.
bool EntersOnContact(const S30PortalPair_t& pair, const Vec_t prevOrigin, const Vec_t origin, const Vec_t wishDir)
{
	if (!Finite(pair.entryOrigin) || !Finite(pair.exitOrigin) || !Finite(prevOrigin) || !Finite(origin)
		|| !Finite(wishDir))
		return false;
	const Frame_t entry = MakeFrame(pair.entryOrigin, pair.entryAngles);
	Vec_t curCenter;
	Vec_t prevCenter;
	RuleCenter(origin, curCenter);
	RuleCenter(prevOrigin, prevCenter);
	Vec_t cur;
	Vec_t prev;
	ToLocal(entry, curCenter, cur);
	ToLocal(entry, prevCenter, prev);

	const float flSupport = RuleSupport(entry.fwd);
	if (cur[0] < -kContactSlop || cur[0] > flSupport + kContactSlop)
		return false;
	if (fabsf(cur[1]) > pair.halfW - kHullMargin || fabsf(cur[2]) > pair.halfH - kHullMargin)
		return false;
	if (entry.fwd[2] > kFloorZ)
		return true;
	if (prev[0] > cur[0] + 0.01f)
		return true;
	return Dot(wishDir, entry.fwd) < 0.0f;
}

// S21 Portal_ComputeTeleport: the exit origin and the mapped velocity.
void ComputeTeleport(const S30PortalPair_t& pair, const Vec_t origin, const Vec_t velocity, Vec_t outOrigin,
	Vec_t outVelocity)
{
	const Frame_t entry = MakeFrame(pair.entryOrigin, pair.entryAngles);
	const Frame_t exit = MakeFrame(pair.exitOrigin, pair.exitAngles);
	Vec_t center;
	RuleCenter(origin, center);
	Vec_t outCenter;
	MapPoint(entry, exit, center, outCenter);

	// The mirrored centre lands behind the exit surface; move it past the contact band.
	const Vec_t fromExit = { outCenter[0] - exit.origin[0], outCenter[1] - exit.origin[1],
		outCenter[2] - exit.origin[2] };
	const float flExitDist = Dot(fromExit, exit.fwd);
	const float flPush = RuleSupport(exit.fwd) + kExitClear - flExitDist;
	for (int k = 0; k < 3; ++k)
		outCenter[k] += exit.fwd[k] * flPush;

	for (int k = 0; k < 3; ++k)
		outOrigin[k] = outCenter[k] - (center[k] - origin[k]);
	if (exit.fwd[2] < kFloorZ)
		outOrigin[2] += kExitUp;

	MapDirection(entry, exit, velocity, outVelocity);
	if (exit.fwd[2] > kFloorZ && outVelocity[2] < kMinExitSpeed)
		outVelocity[2] = kMinExitSpeed;
	const float flSpeed = sqrtf(Dot(outVelocity, outVelocity));
	if (flSpeed > kMaxExitSpeed)
	{
		const float flScale = kMaxExitSpeed / flSpeed;
		for (int k = 0; k < 3; ++k)
			outVelocity[k] *= flScale;
	}
}

// One hull test at the exit: true when the player box fits there without touching solid.
bool ExitClear(void* const pTrace, const void* const pSkip, const Vec_t origin, const Vec_t mins, const Vec_t maxs)
{
	const Vec_t center = { (mins[0] + maxs[0]) * 0.5f, (mins[1] + maxs[1]) * 0.5f, (mins[2] + maxs[2]) * 0.5f };
	RayS30_t ray = {};
	ray.m_Start = { origin[0] + center[0], origin[1] + center[1], origin[2] + center[2], 0.0f };
	ray.m_StartOffset = { -center[0], -center[1], -center[2], 0.0f };
	ray.m_Extents = { (maxs[0] - mins[0]) * 0.5f, (maxs[1] - mins[1]) * 0.5f, (maxs[2] - mins[2]) * 0.5f, 0.0f };
	ray.m_Extents.w = ray.m_Extents.z - ray.m_Extents.x;
	ray.m_upDir = { 0.0f, 0.0f, 1.0f, 0.0f };
	ray.m_IsRay = false;

	alignas(16) uint8_t result[kTraceBufferBytes] = {};
	const float flStartFraction = 1.0f;
	memcpy(result + kTraceFraction, &flStartFraction, sizeof(flStartFraction));
	PortalExitFilter filter(pSkip);
	void** const pVtable = *reinterpret_cast<void***>(pTrace);
	reinterpret_cast<TraceRayFiltered_t>(pVtable[kTraceRayFilteredSlot])(pTrace, &ray, kTraceMaskPlayerSolid, &filter,
		result);
	float flFraction = 0.0f;
	memcpy(&flFraction, result + kTraceFraction, sizeof(flFraction));
	if (!std::isfinite(flFraction))
		return false;
	return result[kTraceAllSolid] == 0 && result[kTraceStartSolid] == 0;
}

// S21 Portal_FindExitSpace: the first clear box above the exit origin, standing first, then ducked.
bool FindFreeExit(const Frame_t& entry, const Frame_t& exit, const Vec_t outOrigin, const void* const pPlayer,
	Vec_t freeOrigin)
{
	void* const pTrace = s_pTraceSlot ? *reinterpret_cast<void**>(s_pTraceSlot) : nullptr;
	if (!pTrace)
		return false;
	const bool bAllowDuck = fabsf(entry.fwd[2]) > 0.01f || fabsf(exit.fwd[2]) > 0.01f;
	const Vec_t mins = { -kHullHalfXY, -kHullHalfXY, 0.0f };
	const Vec_t standMaxs = { kHullHalfXY, kHullHalfXY, kHullStand };
	const Vec_t duckMaxs = { kHullHalfXY, kHullHalfXY, kHullDuck };
	for (float flLift = 0.0f; flLift <= kExitLiftMax; flLift += kExitLiftStep)
	{
		const Vec_t origin = { outOrigin[0], outOrigin[1], outOrigin[2] + flLift };
		if (ExitClear(pTrace, pPlayer, origin, mins, standMaxs) || (bAllowDuck && ExitClear(pTrace, pPlayer, origin,
			mins, duckMaxs)))
		{
			memcpy(freeOrigin, origin, sizeof(Vec_t));
			return true;
		}
	}
	return false;
}

// Engine view angles of the active split-screen slot.
bool ReadEngineViewAngles(float* const pAngles)
{
	if (!s_pfnGetViewAngles)
		return false;
	s_pfnGetViewAngles(nullptr, pAngles);
	return std::isfinite(pAngles[0]) && std::isfinite(pAngles[1]);
}

bool WriteEngineViewAngles(const float* const pAngles)
{
	if (!s_pViewManager || !s_pViewAngles)
		return false;
	void** const pVtable = *reinterpret_cast<void***>(s_pViewManager);
	const int nSlot = reinterpret_cast<SplitScreenSlot_t>(pVtable[kSplitScreenSlotIndex])(s_pViewManager);
	if (nSlot < 0 || nSlot >= kSplitScreenSlots)
		return false;
	memcpy(s_pViewAngles + static_cast<ptrdiff_t>(nSlot) * s_nViewStride, pAngles, 3 * sizeof(float));
	return true;
}

// Pitch and yaw of a unit direction, clamped like the S21 exit view.
void DirectionAngles(const Vec_t d, float* const pAngles)
{
	const float flSin = fminf(fmaxf(-d[2], -1.0f), 1.0f);
	pAngles[0] = fminf(fmaxf(asinf(flSin) * kRadToDeg, -89.0f), 89.0f);
	pAngles[1] = atan2f(d[1], d[0]) * kRadToDeg;
	pAngles[2] = 0.0f;
}

// The view keeps its direction through the pair: the forward axis maps like a point direction.
void TurnView(const Frame_t& entry, const Frame_t& exit)
{
	float view[3] = {};
	if (!ReadEngineViewAngles(view))
		return;
	Vec_t fwd;
	Vec_t left;
	Vec_t up;
	AngleAxes(view, fwd, left, up);
	Vec_t dir;
	MapDirection(entry, exit, fwd, dir);
	float out[3] = {};
	DirectionAngles(dir, out);
	if (!WriteEngineViewAngles(out) && s_nLogged < kLogLimit)
		S30Log("[PORTAL-TELE] view turn refused (split-screen slot out of range)\n");
}

uint8_t* MoveDataOf(void* const ctx, uintptr_t* const pPlayer)
{
	*pPlayer = *reinterpret_cast<const uintptr_t*>(static_cast<uint8_t*>(ctx) + kCtxPlayer);
	return *reinterpret_cast<uint8_t* const*>(static_cast<uint8_t*>(ctx) + kCtxMoveData);
}

void PreMove(void* const ctx)
{
	uintptr_t nPlayer = 0;
	uint8_t* const pMove = MoveDataOf(ctx, &nPlayer);
	if (!pMove || nPlayer != S30ClassVar_LocalPlayer())
		return;
	memcpy(s_prevOrigin, pMove + kMoveOrigin, sizeof(s_prevOrigin));
	s_bPrevValid = true;
}

void PostMove(void* const ctx)
{
	uintptr_t nPlayer = 0;
	uint8_t* const pMove = MoveDataOf(ctx, &nPlayer);
	if (!pMove || nPlayer != S30ClassVar_LocalPlayer() || !s_bPrevValid)
		return;
	s_bPrevValid = false;

	S30PortalPair_t pairs[kMaxPairs];
	const int nPairs = S30PortalClass_GetPairs(pairs, kMaxPairs);
	if (nPairs <= 0)
		return;

	Vec_t origin;
	Vec_t velocity;
	memcpy(origin, pMove + kMoveOrigin, sizeof(origin));
	memcpy(velocity, pMove + kMoveVelocity, sizeof(velocity));
	// The wish direction is the horizontal move direction; the server's own input
	// decides it, so this matches only while the player moves along the velocity.
	Vec_t wishDir = { velocity[0], velocity[1], 0.0f };
	const float flWish = sqrtf(Dot(wishDir, wishDir));
	if (flWish > 0.0f)
	{
		for (int k = 0; k < 3; ++k)
			wishDir[k] /= flWish;
	}

	const uint8_t* const pPlayer = reinterpret_cast<const uint8_t*>(nPlayer);
	for (int i = 0; i < nPairs; ++i)
	{
		if (!EntersOnContact(pairs[i], s_prevOrigin, origin, wishDir))
			continue;
		Vec_t outOrigin;
		Vec_t outVelocity;
		ComputeTeleport(pairs[i], origin, velocity, outOrigin, outVelocity);
		Vec_t freeOrigin;
		const Frame_t entry = MakeFrame(pairs[i].entryOrigin, pairs[i].entryAngles);
		const Frame_t exit = MakeFrame(pairs[i].exitOrigin, pairs[i].exitAngles);
		if (!FindFreeExit(entry, exit, outOrigin, pPlayer, freeOrigin))
		{
			if (!s_bLoggedNoExit)
			{
				s_bLoggedNoExit = true;
				S30Log("[PORTAL-TELE] no free space at the exit -- teleport refused (trace %s)\n",
					s_pTraceSlot ? "ready" : "unresolved");
			}
			continue;
		}
		if (s_nLogged < kLogLimit)
		{
			++s_nLogged;
			S30Log("[PORTAL-TELE] predicted teleport: origin %.1f %.1f %.1f -> %.1f %.1f %.1f, velocity %.1f %.1f %.1f -> %.1f %.1f %.1f\n",
				origin[0], origin[1], origin[2], freeOrigin[0], freeOrigin[1], freeOrigin[2], velocity[0], velocity[1],
				velocity[2], outVelocity[0], outVelocity[1], outVelocity[2]);
		}
		memcpy(pMove + kMoveOrigin, freeOrigin, sizeof(freeOrigin));
		memcpy(pMove + kMoveVelocity, outVelocity, sizeof(outVelocity));
		memcpy(s_prevOrigin, freeOrigin, sizeof(s_prevOrigin));

		const uint8_t* const pCmd = *reinterpret_cast<const uint8_t* const*>(pPlayer + kPlayerCurrentCommand);
		const int nCmd = pCmd ? *reinterpret_cast<const int*>(pCmd) : -1;
		if (nCmd >= 0 && (nCmd > s_nLastTurnCmd || s_nLastTurnCmd - nCmd > kTurnCmdResetGap))
		{
			s_nLastTurnCmd = nCmd;
			TurnView(entry, exit);
		}
		return;
	}
}

// The rip-relative operand at +3 of a 7-byte instruction: the address it loads.
uint8_t* ResolveRip(uint8_t* const pInsn)
{
	int32_t nDisp = 0;
	memcpy(&nDisp, pInsn + 3, sizeof(nDisp));
	return pInsn + 7 + nDisp;
}

void ResolveEngine(void)
{
	int nMatches = 0;
	uint8_t* const pTrace = S30Pattern_FindUnique(kPatternTraceSlot, &nMatches);
	if (pTrace)
		s_pTraceSlot = ResolveRip(pTrace);

	uint8_t* const pGetter = S30Pattern_FindUnique(kPatternViewAngles, &nMatches);
	if (pGetter)
	{
		s_pfnGetViewAngles = reinterpret_cast<GetViewAngles_t>(pGetter);
		s_pViewManager = ResolveRip(pGetter + kGetterManagerLea);
		s_pViewAngles = ResolveRip(pGetter + kGetterAnglesLea);
		memcpy(&s_nViewStride, pGetter + kGetterStrideImm, sizeof(s_nViewStride));
	}
	if (!s_pTraceSlot || !s_pfnGetViewAngles)
		S30Log("[PORTAL-TELE] trace or view angle pattern unresolved -- teleport exits off\n");
}

} // namespace

void S30PortalTeleport_Install(void)
{
	ResolveEngine();
	if (!S30MoveTwins_AddPreMove(PreMove) || !S30MoveTwins_AddPostMove(PostMove))
		S30Log("[PORTAL-TELE] move callbacks not registered -- predicted teleport off\n");
}
