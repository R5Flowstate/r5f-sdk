//=============================================================================//
//
// Purpose: let the S30 client reach the 120 FOV its video menu already offers.
//
// The slider's max (cl_fovScale 1.6875) maps to 120, but every first-person
// FOV path clamps to a shared 115.0f constant, and the text box snaps anything
// above 110 back. The constant pool holds 120.0f in the next dword, so each FOV
// clamp is pointed 4 bytes further on. The shared 115.0f stays as it is: it is
// also a plain multiplier elsewhere. The text box limit becomes 120.
//
//=============================================================================//
#include <windows.h>
#include <cstdint>
#include <cstring>
#include "s30_log.h"
#include "s30_pattern.h"
#include "fov_limit.h"

struct FovSite_t
{
	const char* pszPattern;
	int nDispOffset; // rel32 of the SSE op that reads the cap
};

// minss/movss against the shared cap; each pattern has one hit.
static const FovSite_t s_fovSites[] =
{
	{ "41 0F 28 C1 0F 28 D8 F3 0F 5D 1D ?? ?? ?? ?? F3 41 0F 59 DD", 11 },
	{ "F3 0F 10 D0 F3 0F 10 05 ?? ?? ?? ?? F3 0F 5D D0 0F 28 C8", 8 },
	{ "F3 0F 58 0D ?? ?? ?? ?? 0F 28 C1 F3 0F 5D 05 ?? ?? ?? ?? F3 0F 5C C3", 15 },
	{ "F3 0F 58 0D ?? ?? ?? ?? 0F 28 C1 F3 0F 5D 05 ?? ?? ?? ?? E9", 15 },
	{ "F3 0F 10 40 24 0F 2F D0 F3 0F 5D 25 ?? ?? ?? ?? 0F 86", 12 },
	{ "C1 E8 12 A8 01 74 0D F3 0F 10 05 ?? ?? ?? ?? E9", 11 },
	{ "44 0F 28 54 24 40 F3 0F 10 D0 F3 0F 5D 15 ?? ?? ?? ?? 44 0F 28 4C 24 50", 14 },
};

// mov ecx, 110 (+1) ... cmp ebx, 110 (83 FB 6E at +0x4C).
static const char* const s_pszPatternTextClamp = "B9 6E 00 00 00 8B D8 B8 46 00 00 00 3B D0 0F 4C D0 3B D1 0F 4C CA";

static const uint32_t kBits115 = 0x42E60000u;
static const uint32_t kBits120 = 0x42F00000u;

static bool Fov_Write(uint8_t* pDst, const void* pSrc, size_t nLen)
{
	DWORD nOld = 0;
	if (!VirtualProtect(pDst, nLen, PAGE_EXECUTE_READWRITE, &nOld))
		return false;
	memcpy(pDst, pSrc, nLen);
	VirtualProtect(pDst, nLen, nOld, &nOld);
	FlushInstructionCache(GetCurrentProcess(), pDst, nLen);
	return true;
}

static const uint8_t* Fov_DispTarget(const uint8_t* pDisp)
{
	int32_t nRel = 0;
	memcpy(&nRel, pDisp, sizeof(nRel));
	return pDisp + 4 + nRel;
}

bool S30FovLimit_Install(void)
{
	// Resolve every site first; patch only when all of them read the same 115.0f with 120.0f after it.
	uint8_t* pDisps[ARRAYSIZE(s_fovSites)] = {};
	const uint8_t* pCap = nullptr;
	for (size_t i = 0; i < ARRAYSIZE(s_fovSites); ++i)
	{
		int nMatches = 0;
		uint8_t* const pHit = S30Pattern_FindUnique(s_fovSites[i].pszPattern, &nMatches);
		if (!pHit)
		{
			S30Log("[FOV-LIMIT] clamp site %zu unresolved (matches=%d) -- FOV stays capped at 115\n", i, nMatches);
			return false;
		}
		pDisps[i] = pHit + s_fovSites[i].nDispOffset;
		const uint8_t* const pTarget = Fov_DispTarget(pDisps[i]);
		if (!pCap)
			pCap = pTarget;
		if (pTarget != pCap)
		{
			S30Log("[FOV-LIMIT] clamp site %zu reads another constant -- FOV stays capped at 115\n", i);
			return false;
		}
	}
	uint32_t nCapBits = 0, nNextBits = 0;
	memcpy(&nCapBits, pCap, 4);
	memcpy(&nNextBits, pCap + 4, 4);
	if (nCapBits != kBits115 || nNextBits != kBits120)
	{
		S30Log("[FOV-LIMIT] cap constant is 0x%08X, next 0x%08X (expected 115.0f, 120.0f) -- FOV stays capped at 115\n", nCapBits, nNextBits);
		return false;
	}

	int nPatched = 0;
	for (uint8_t* pDisp : pDisps)
	{
		int32_t nRel = 0;
		memcpy(&nRel, pDisp, sizeof(nRel));
		nRel += 4;
		if (Fov_Write(pDisp, &nRel, sizeof(nRel)))
			++nPatched;
	}

	int nMatches = 0;
	uint8_t* const pText = S30Pattern_FindUnique(s_pszPatternTextClamp, &nMatches);
	bool bText = false;
	if (pText && pText[0x4C] == 0x83 && pText[0x4D] == 0xFB && pText[0x4E] == 110)
	{
		const uint8_t n120 = 120;
		bText = Fov_Write(pText + 1, &n120, 1) && Fov_Write(pText + 0x4E, &n120, 1);
	}
	S30Log("[FOV-LIMIT] %d of %zu FOV clamps raised to 120 (cap @ 0x%llX); text box limit %s\n", nPatched, ARRAYSIZE(s_fovSites),
		static_cast<unsigned long long>(S30Pattern_Rva(pCap)), bText ? "120" : "unchanged (110, site unresolved)");
	return nPatched == static_cast<int>(ARRAYSIZE(s_fovSites));
}
