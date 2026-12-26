//=============================================================================//
//
// Purpose: world collision BVH node bounds as wireframe around the local player.
//
//=============================================================================//
#include <windows.h>
#include <cstdint>
#include <cstring>
#include "thirdparty/detours/include/detours.h"
#include "bspcoll_debug.h"
#include "classvar.h"
#include "concommand.h"
#include "s30_image.h"
#include "s30_log.h"
#include "s30_pattern.h"

namespace {

// Static world collision object. Zero first byte of its map name means no map is loaded.
constexpr uintptr_t kRvaCollisionBsp = 0x4C9AC90;
constexpr int kOffBspNodeCount = 120;        // int, BVH nodes in the BVH node lump
constexpr int kOffBspSubmodelCount = 192;    // int
constexpr int kOffBspNodeBase = 176;         // 64-byte BVH4 node array
constexpr int kOffBspSubmodels = 512;        // CollBvh4_t[kOffBspSubmodelCount]
constexpr int kOffBspVertCount = 100;        // int, float3 vertices
constexpr int kOffBspLeafCount = 124;        // int, leaf stream length in uint32 units
constexpr int kOffBspVerts = 136;            // float3[]
constexpr int kOffBspLeafStream = 184;       // uint32[]

// CollBvh4_t: 88 bytes per submodel. Submodel 0 is the world.
constexpr int kOffSubNodes = 0x00;
constexpr int kOffSubLeafStream = 0x18;      // uint32*, offset of this submodel's leaves
constexpr int kOffSubVerts = 0x20;           // float3* or packed verts
constexpr int kOffSubOrigin = 0x48;          // float[3]
constexpr int kOffSubDecodeScale = 0x54;     // float

constexpr int kNodeBytes = 64;               // int16 minMax[3][2][4] then uint32 packedMetaData[4]
constexpr int kMetaOffset = 48;

// Local player absolute origin (float[3]).
constexpr int kOffPlayerAbsOrigin = 0x16C;

// Debug overlay interface object. Slot 6 adds a line; duration 0 draws for one frame.
constexpr uintptr_t kRvaOverlayObject = 0x1B57600;
constexpr int kSlotAddLine = 6;

constexpr int kDepthCap = 48;
constexpr int kVisitBudget = 4096;
constexpr int kLinesPerBox = 12;

const char* const kPatternOverlayPass =
	"48 89 5C 24 18 48 89 74 24 20 57 41 56 41 57 48 83 EC 20 48 8B DA 4C 8B F9 E8 ?? ?? ?? ?? "
	"48 8B 03 48 8D 15 ?? ?? ?? ?? 45 33 C0 48 8B CB FF 50";

typedef int64_t (*OverlayPass_t)(uintptr_t pThis, uintptr_t pPass);
typedef void (__fastcall* AddLine_t)(void* pThis, const float* pOrigin, const float* pTarget, int nR, int nG, int nB,
	int nThroughGeo, float flDuration);

OverlayPass_t v_OverlayPass = nullptr;
float* s_pflEnable = nullptr;
float* s_pflRadius = nullptr;
float* s_pflMaxLines = nullptr;
float* s_pflTris = nullptr;
bool s_bLoggedFirstDraw = false;

struct Walk_t
{
	const uint8_t* pNodes;
	int nNodeCount;
	float origin[3];
	float scale;
	float mins[3];
	float maxs[3];
	int nLines;
	int nLinesMax;
	int nVisits;
	int nBoxes;
	int nTris;
	AddLine_t pAddLine;
	void* pOverlay;
	bool bTris;
	const float* verts;
	uint32_t nVerts;
	const uint32_t* leafStream;
	uint32_t nLeafUnits;
};

inline int16_t NodeBound(const uint8_t* pNode, int nAxis, int nMinMax, int nChild)
{
	int16_t v = 0;
	memcpy(&v, pNode + ((nAxis * 2 + nMinMax) * 4 + nChild) * 2, sizeof(v));
	return v;
}

inline uint32_t NodeMeta(const uint8_t* pNode, int nIndex)
{
	uint32_t v = 0;
	memcpy(&v, pNode + kMetaOffset + nIndex * 4, sizeof(v));
	return v;
}

void DrawBox(Walk_t& w, const float* pMins, const float* pMaxs, const int nR, const int nG, const int nB)
{
	if (w.nLines + kLinesPerBox > w.nLinesMax)
		return;

	float c[8][3];
	for (int i = 0; i < 8; ++i)
	{
		c[i][0] = (i & 1) ? pMaxs[0] : pMins[0];
		c[i][1] = (i & 2) ? pMaxs[1] : pMins[1];
		c[i][2] = (i & 4) ? pMaxs[2] : pMins[2];
	}
	static const int kEdges[kLinesPerBox][2] = {
		{0, 1}, {2, 3}, {4, 5}, {6, 7}, {0, 2}, {1, 3},
		{4, 6}, {5, 7}, {0, 4}, {1, 5}, {2, 6}, {3, 7},
	};
	for (int e = 0; e < kLinesPerBox; ++e)
		w.pAddLine(w.pOverlay, c[kEdges[e][0]], c[kEdges[e][1]], nR, nG, nB, 1, 0.0f);

	w.nLines += kLinesPerBox;
	++w.nBoxes;
}

void DrawLeafTriangles(Walk_t& w, const uint32_t nLeaf)
{
	if (static_cast<uint64_t>(nLeaf) + 1 + 16 > w.nLeafUnits)
		return;

	const uint32_t* const pLeaf = w.leafStream + nLeaf;
	const uint32_t nHeader = pLeaf[0];
	const int nPolys = static_cast<int>((nHeader >> 12) & 0xF) + 1;
	uint32_t nRunning = ((nHeader >> 16) & 0xFFFF) << 10;
	static const int kTriColor[3] = { 255, 200, 0 };

	for (int i = 0; i < nPolys && i < 16; ++i)
	{
		const uint32_t nTri = pLeaf[1 + i];
		const uint32_t i0 = nRunning + (nTri & 0x7FF);
		const uint32_t i1 = i0 + 1 + ((nTri >> 11) & 0x1FF);
		const uint32_t i2 = i0 + 1 + ((nTri >> 20) & 0x1FF);
		nRunning = i0;
		if (i0 >= w.nVerts || i1 >= w.nVerts || i2 >= w.nVerts)
			continue;
		if (w.nLines + 3 > w.nLinesMax)
			return;

		const float* const v[3] = { w.verts + i0 * 3, w.verts + i1 * 3, w.verts + i2 * 3 };
		for (int e = 0; e < 3; ++e)
			w.pAddLine(w.pOverlay, v[e], v[(e + 1) % 3], kTriColor[0], kTriColor[1], kTriColor[2], 1, 0.0f);
		w.nLines += 3;
		++w.nTris;
	}
}

void VisitNode(Walk_t& w, const int nNode, const int nDepth)
{
	if (nNode < 0 || nNode >= w.nNodeCount || nDepth > kDepthCap || w.nVisits >= kVisitBudget)
		return;
	++w.nVisits;

	const uint8_t* const pNode = w.pNodes + static_cast<size_t>(nNode) * kNodeBytes;
	for (int c = 0; c < 4; ++c)
	{
		const uint32_t nMeta = NodeMeta(pNode, c);
		const uint32_t nTypeWord = c < 2 ? NodeMeta(pNode, 2) : NodeMeta(pNode, 3);
		const int nType = static_cast<int>((nTypeWord >> ((c & 1) * 4)) & 0xF);
		if (nType == 1)
			continue;

		float mins[3];
		float maxs[3];
		bool bOverlaps = true;
		for (int a = 0; a < 3; ++a)
		{
			mins[a] = static_cast<float>(NodeBound(pNode, a, 0, c)) * w.scale + w.origin[a];
			maxs[a] = static_cast<float>(NodeBound(pNode, a, 1, c)) * w.scale + w.origin[a];
			if (mins[a] > w.maxs[a] || maxs[a] < w.mins[a])
				bOverlaps = false;
		}
		if (!bOverlaps)
			continue;

		if (nType == 0)
		{
			DrawBox(w, mins, maxs, 0, 160, 255);
			VisitNode(w, static_cast<int>(nMeta >> 8), nDepth + 1);
		}
		else
		{
			DrawBox(w, mins, maxs, 255, 96, 0);
			if (nType == 4 && w.bTris && (nMeta >> 8) > 0)
				DrawLeafTriangles(w, nMeta >> 8);
		}
	}
}

void DrawCollision(const uintptr_t nImage)
{
	const uintptr_t nPlayer = S30ClassVar_LocalPlayer();
	if (!nPlayer)
		return;

	const uint8_t* const pBsp = reinterpret_cast<const uint8_t*>(nImage + kRvaCollisionBsp);
	if (pBsp[0] == 0)
		return;

	const uint8_t* const pNodeBase = *reinterpret_cast<const uint8_t* const*>(pBsp + kOffBspNodeBase);
	const int nNodeCount = *reinterpret_cast<const int*>(pBsp + kOffBspNodeCount);
	const int nSubmodels = *reinterpret_cast<const int*>(pBsp + kOffBspSubmodelCount);
	const uint8_t* const pSub = *reinterpret_cast<const uint8_t* const*>(pBsp + kOffBspSubmodels);
	if (!pNodeBase || !pSub || nSubmodels < 1 || nNodeCount < 1)
		return;

	const uint8_t* const pRoot = *reinterpret_cast<const uint8_t* const*>(pSub + kOffSubNodes);
	if (!pRoot || pRoot < pNodeBase)
		return;
	const ptrdiff_t nRootOffset = pRoot - pNodeBase;
	if (nRootOffset % kNodeBytes != 0)
		return;

	const float* const pOrigin = reinterpret_cast<const float*>(nPlayer + kOffPlayerAbsOrigin);
	const float flRadius = *s_pflRadius;

	Walk_t w = {};
	w.pNodes = pNodeBase;
	w.nNodeCount = nNodeCount;
	memcpy(w.origin, pSub + kOffSubOrigin, sizeof(w.origin));
	const float flDecode = *reinterpret_cast<const float*>(pSub + kOffSubDecodeScale);
	w.scale = (flDecode > 0.0f ? flDecode : 1.0f) * 65536.0f;
	for (int a = 0; a < 3; ++a)
	{
		w.mins[a] = pOrigin[a] - flRadius;
		w.maxs[a] = pOrigin[a] + flRadius;
	}
	w.nLinesMax = static_cast<int>(*s_pflMaxLines);
	w.pOverlay = reinterpret_cast<void*>(nImage + kRvaOverlayObject);
	w.pAddLine = reinterpret_cast<AddLine_t>((*reinterpret_cast<void* const* const*>(w.pOverlay))[kSlotAddLine]);

	// Leaf triangles are decoded only for the float vertex array this submodel points at.
	const float* const pVerts = *reinterpret_cast<const float* const*>(pBsp + kOffBspVerts);
	const uint32_t* const pLeafBase = *reinterpret_cast<const uint32_t* const*>(pBsp + kOffBspLeafStream);
	const uint32_t* const pSubLeaf = *reinterpret_cast<const uint32_t* const*>(pSub + kOffSubLeafStream);
	const uint32_t nLeafCount = *reinterpret_cast<const uint32_t*>(pBsp + kOffBspLeafCount);
	const bool bLeafOrder = pVerts && pLeafBase && pSubLeaf && pSubLeaf >= pLeafBase;
	const uint64_t nLeafOffset = bLeafOrder ? static_cast<uint64_t>(pSubLeaf - pLeafBase) : ~0ull;
	w.bTris = *s_pflTris >= 0.5f && bLeafOrder && nLeafOffset <= nLeafCount
		&& *reinterpret_cast<const float* const*>(pSub + kOffSubVerts) == pVerts;
	w.verts = pVerts;
	w.nVerts = *reinterpret_cast<const uint32_t*>(pBsp + kOffBspVertCount);
	w.leafStream = pSubLeaf;
	w.nLeafUnits = w.bTris ? static_cast<uint32_t>(nLeafCount - nLeafOffset) : 0;

	VisitNode(w, static_cast<int>(nRootOffset / kNodeBytes), 0);

	if (!s_bLoggedFirstDraw)
	{
		s_bLoggedFirstDraw = true;
		S30Log("[BSPCOLL] first draw: %d boxes, %d tris, %d lines, nodes %d, origin %.1f %.1f %.1f\n",
			w.nBoxes, w.nTris, w.nLines, nNodeCount, pOrigin[0], pOrigin[1], pOrigin[2]);
	}
}

int64_t Hook_OverlayPass(const uintptr_t pThis, const uintptr_t pPass)
{
	if (s_pflEnable && s_pflRadius && s_pflMaxLines && s_pflTris && *s_pflEnable >= 0.5f)
		DrawCollision(S30Image_Base());
	return v_OverlayPass(pThis, pPass);
}

} // namespace

bool S30BspCollDebug_Install(void)
{
	int nMatches = 0;
	uint8_t* const pPass = S30Pattern_FindUnique(kPatternOverlayPass, &nMatches);
	if (!pPass)
	{
		S30Log("[BSPCOLL] overlay pass pattern unresolved (%d matches) -- collision debug off\n", nMatches);
		return false;
	}

	v_OverlayPass = reinterpret_cast<OverlayPass_t>(pPass);
	DetourTransactionBegin();
	DetourUpdateThread(GetCurrentThread());
	DetourAttach(&reinterpret_cast<PVOID&>(v_OverlayPass), Hook_OverlayPass);
	const LONG nError = DetourTransactionCommit();
	if (nError != NO_ERROR)
	{
		S30Log("[BSPCOLL] overlay pass hook FAILED\n");
		return false;
	}
	S30Log("[BSPCOLL] overlay pass hook on 0x%llX\n", static_cast<unsigned long long>(S30Pattern_Rva(pPass)));
	return true;
}

void S30BspCollDebug_RegisterConVars(void)
{
	if (!S30ConCommand_RegisterConVarEx("bspcoll_debug", "0",
		"Draws the world collision BVH node bounds around the local player.",
		S30_FCVAR_DEVELOPMENTONLY, true, 0.0f, true, 1.0f))
	{
		S30Log("[BSPCOLL] bspcoll_debug not registered\n");
		return;
	}
	s_pflEnable = S30ConCommand_GetFloatSlot("bspcoll_debug");

	if (!S30ConCommand_RegisterConVarEx("bspcoll_debug_radius", "1024",
		"Half-extent of the box around the local player that bspcoll_debug searches.",
		S30_FCVAR_DEVELOPMENTONLY, true, 64.0f, true, 8192.0f))
	{
		S30Log("[BSPCOLL] bspcoll_debug_radius not registered\n");
		return;
	}
	s_pflRadius = S30ConCommand_GetFloatSlot("bspcoll_debug_radius");

	if (!S30ConCommand_RegisterConVarEx("bspcoll_debug_max_lines", "1536",
		"Line budget per frame for bspcoll_debug.",
		S30_FCVAR_DEVELOPMENTONLY, true, 96.0f, true, 16384.0f))
	{
		S30Log("[BSPCOLL] bspcoll_debug_max_lines not registered\n");
		return;
	}
	s_pflMaxLines = S30ConCommand_GetFloatSlot("bspcoll_debug_max_lines");

	if (!S30ConCommand_RegisterConVarEx("bspcoll_debug_tris", "0",
		"Also draws the float-vertex leaf triangles inside the bspcoll_debug radius.",
		S30_FCVAR_DEVELOPMENTONLY, true, 0.0f, true, 1.0f))
	{
		S30Log("[BSPCOLL] bspcoll_debug_tris not registered\n");
		return;
	}
	s_pflTris = S30ConCommand_GetFloatSlot("bspcoll_debug_tris");
}
