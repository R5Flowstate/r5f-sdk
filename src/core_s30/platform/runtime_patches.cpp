//=============================================================================//
//
// Purpose: boot-time code patches. See runtime_patches_s30.h.
//
// Stretched resolutions need the engine to accept a mode below 1152x720, keep a
// mode the display does not list, and not bar a window narrower than the
// minimum aspect. A display scaler then stretches the frame; rui_stretch_s30
// keeps the HUD round.
//
//=============================================================================//
#include <windows.h>
#include <cstdint>
#include <cstring>
#include "runtime_patches.h"
#include "s30_image.h"
#include "s30_log.h"
#include "s30_pattern.h"

// Below this the boot check still reports the resolution as invalid. 0x0 from a
// failed video init must keep reaching it.
static const uint32_t kMinBootWidth = 320;
static const uint32_t kMinBootHeight = 320;
// Smallest mode the settings menu offers.
static const uint32_t kMinListedWidth = 640;
static const uint32_t kMinListedHeight = 480;

static const uint32_t kStockMinWidth = 1152;
static const uint32_t kStockMinHeight = 720;

static bool Patch_Write(uint8_t* const pDst, const void* const pExpected, const void* const pNew, const size_t nBytes)
{
	if (memcmp(pDst, pExpected, nBytes) != 0)
		return false;
	DWORD nOld = 0;
	if (!VirtualProtect(pDst, nBytes, PAGE_EXECUTE_READWRITE, &nOld))
		return false;
	memcpy(pDst, pNew, nBytes);
	VirtualProtect(pDst, nBytes, nOld, &nOld);
	FlushInstructionCache(GetCurrentProcess(), pDst, nBytes);
	return true;
}

static bool Patch_U32(uint8_t* const pDst, const uint32_t nExpected, const uint32_t nNew)
{
	return Patch_Write(pDst, &nExpected, &nNew, sizeof(nNew));
}

static uint8_t* Patch_Find(const char* const pszName, const char* const pszPattern)
{
	int nMatches = 0;
	uint8_t* const p = S30Pattern_FindUnique(pszPattern, &nMatches);
	if (!p)
		S30Log("[RUNTIME-PATCH] %s unresolved (%d matches)\n", pszName, nMatches);
	return p;
}

static void Patch_Report(const char* const pszName, const bool bOk)
{
	S30Log("[RUNTIME-PATCH] %s %s\n", pszName, bOk ? "applied" : "bytes unexpected, left stock");
}

static void Patch_NarrowAspectBars(void)
{
	// comiss min aspect, window aspect / jbe: the taken branch is the no-bars path.
	static const char* const pszName = "narrow aspect bars";
	uint8_t* const p = Patch_Find(pszName, "0F 2F FC 76 ?? F3 0F 10 05 ?? ?? ?? ?? F3 0F 5E D5 F3 0F 58 D0");
	if (!p)
		return;
	const uint8_t nExpected = 0x76, nNew = 0xEB;
	Patch_Report(pszName, Patch_Write(p + 3, &nExpected, &nNew, 1));
}

static void Patch_WindowedFloor(void)
{
	static const char* const pszName = "windowed height floor";
	uint8_t* const p = Patch_Find(pszName, "81 7B 20 D0 02 00 00 73 ?? 8B 05 ?? ?? ?? ?? 8B 0D ?? ?? ?? ?? 89 43 20 89 43 38");
	if (!p)
		return;
	Patch_Report(pszName, Patch_U32(p + 3, kStockMinHeight, kMinBootHeight));
}

static void Patch_ExclusiveModeMiss(void)
{
	// A mode the display does not list is overwritten with the desktop size, which
	// ends stretching. Dropping the two stores and the jump falls into the windowed
	// floor and desktop clamp, so the requested size survives within those bounds.
	static const char* const pszName = "exclusive mode miss";
	uint8_t* const p = Patch_Find(pszName, "8B 0D ?? ?? ?? ?? 8B 15 ?? ?? ?? ?? 89 4B 1C 89 53 20 E9 ?? ?? ?? ?? 81 7B 20");
	if (!p)
		return;
	uint8_t* const pStores = p + 12;
	const size_t kBytes = 11;
	uint8_t nops[kBytes];
	memset(nops, 0x90, sizeof(nops));
	Patch_Report(pszName, Patch_Write(pStores, pStores, nops, kBytes));
}

static void Patch_BootMinimum(void)
{
	static const char* const pszCheck = "boot resolution minimum";
	uint8_t* const pCheck = Patch_Find(pszCheck, "41 81 F8 80 04 00 00 0F 82 ?? ?? ?? ?? 81 78 20 D0 02 00 00 0F 82");
	if (!pCheck)
		return;
	const bool bWidth = Patch_U32(pCheck + 3, kStockMinWidth, kMinBootWidth);
	const bool bHeight = Patch_U32(pCheck + 16, kStockMinHeight, kMinBootHeight);
	Patch_Report(pszCheck, bWidth && bHeight);

	// The numbers the "Invalid resolution" box prints.
	static const char* const pszText = "boot resolution minimum text";
	uint8_t* const pText = Patch_Find(pszText, "C7 44 24 28 D0 02 00 00 48 8D 4C 24 30 C7 44 24 20 80 04 00 00");
	if (!pText)
		return;
	const bool bTextH = Patch_U32(pText + 4, kStockMinHeight, kMinBootHeight);
	const bool bTextW = Patch_U32(pText + 17, kStockMinWidth, kMinBootWidth);
	Patch_Report(pszText, bTextH && bTextW);
}

static void Patch_ModeListMinimum(void)
{
	static const char* const pszName = "mode list minimum";
	uint8_t* const p = Patch_Find(pszName, "41 81 FB 80 04 00 00 0F 82 ?? ?? ?? ?? 8B 4F 10 81 F9 D0 02 00 00 0F 82");
	if (!p)
		return;
	const bool bWidth = Patch_U32(p + 3, kStockMinWidth, kMinListedWidth);
	const bool bHeight = Patch_U32(p + 18, kStockMinHeight, kMinListedHeight);
	Patch_Report(pszName, bWidth && bHeight);
}

static void Patch_CompileErrorNotFatal(void)
{
	// The compile error handler opens and closes its script error with "fatal" set,
	// which logs at the severity that ends the process. With the flag clear it takes
	// the same path as a runtime script error. Both or neither: a begin without its
	// end leaves the VM's error capture open.
	static const char* const pszName = "script compile error severity";
	uint8_t* const pBegin = Patch_Find(pszName, "B2 01 41 8B F1 49 8B E8 49 8B 0C C7 48 81 C1 ?? ?? ?? ?? E8");
	uint8_t* const pEnd = Patch_Find(pszName, "41 B0 01 48 8B CB 49 8B 14 C7 48 81 C2 ?? ?? ?? ?? E8");
	if (!pBegin || !pEnd)
		return;
	const uint8_t nFatal = 1, nNotFatal = 0;
	const bool bBegin = Patch_Write(pBegin + 1, &nFatal, &nNotFatal, 1);
	const bool bEnd = bBegin && Patch_Write(pEnd + 2, &nFatal, &nNotFatal, 1);
	Patch_Report(pszName, bBegin && bEnd);
}

static void Patch_BlurNullDestroy(void)
{
	// The screen-blur copy countdown queues a pool destroy even when the copy
	// is absent (never created or already cleared); the render thread then
	// frees NULL. Keep the pool bump, skip the free and return.
	static const char* const pszName = "blur null destroy";
	static const uint8_t kStock[13] = { 0xFF, 0x05, 0x6A, 0xFA, 0xA8, 0x03, 0xB2, 0x01, 0xE9, 0x53, 0x01, 0x07, 0x00 };
	uint8_t* const p = Patch_Find(pszName, "FF 05 6A FA A8 03 B2 01 E9 53 01 07 00");
	if (!p)
		return;
	uint8_t* const pCave = S30Image_AllocNear(0x40, PAGE_EXECUTE_READWRITE);
	if (!pCave)
	{
		Patch_Report(pszName, false);
		return;
	}

	int32_t nCounterDisp = 0;
	memcpy(&nCounterDisp, p + 2, sizeof(nCounterDisp));
	uint8_t* const pCounter = p + 6 + nCounterDisp;
	int32_t nDestroyRel = 0;
	memcpy(&nDestroyRel, p + 9, sizeof(nDestroyRel));
	uint8_t* const pDestroy = p + 13 + nDestroyRel;

	uint8_t* const c = pCave;
	c[0] = 0x48; c[1] = 0x85; c[2] = 0xC9; // test rcx, rcx
	c[3] = 0x74; c[4] = 0x0D;               // jz short .ret
	c[5] = 0xFF; c[6] = 0x05;               // inc dword ptr [pCounter]
	const int32_t nInc = static_cast<int32_t>(pCounter - (c + 11));
	memcpy(c + 7, &nInc, sizeof(nInc));
	c[11] = 0xB2; c[12] = 0x01;             // mov dl, 1
	c[13] = 0xE9;                           // jmp pDestroy
	const int32_t nJmp = static_cast<int32_t>(pDestroy - (c + 18));
	memcpy(c + 14, &nJmp, sizeof(nJmp));
	c[18] = 0xC3;                           // ret
	FlushInstructionCache(GetCurrentProcess(), c, 19);

	uint8_t nNew[13];
	nNew[0] = 0xE9;
	const int32_t nCaveRel = static_cast<int32_t>(pCave - (p + 5));
	memcpy(nNew + 1, &nCaveRel, sizeof(nCaveRel));
	memset(nNew + 5, 0x90, 8);
	Patch_Report(pszName, Patch_Write(p, kStock, nNew, sizeof(nNew)));
}

void S30RuntimePatches_Install(void)
{
	Patch_NarrowAspectBars();
	Patch_WindowedFloor();
	Patch_ExclusiveModeMiss();
	Patch_BootMinimum();
	Patch_ModeListMinimum();
	Patch_CompileErrorNotFatal();
	Patch_BlurNullDestroy();
}
