//=============================================================================//
//
// Purpose: mouse-wheel weapon cycle on the KBM path. See weap_cycle_kbm_s30.h.
//
// Mouse wheel up and down (key codes 113 and 114) cycle weapons on the KBM
// path. The +weaponCycle key-down handler reads its key code from the first
// int of the command argument.
//
//=============================================================================//
#include <windows.h>
#include <cstdint>
#include "thirdparty/detours/include/detours.h"
#include "weap_cycle_kbm.h"
#include "concommand.h"
#include "s30_log.h"
#include "s30_pattern.h"

static const char* const s_pszPatternControllerMode =
	"40 53 48 83 EC 20 48 8B D9 48 8B 0D ?? ?? ?? ?? 48 8B 01 FF 90 08 01 00 00 84 C0 74 0E 80 7B 0B 00 74 08 B0 01";
static const char* const s_pszPatternCycleRead = "F6 C1 03 75 ?? 80 3D ?? ?? ?? ?? 00 74 ?? 0F BA EB 13";
// Shared by every +key down handler; the right one loads the cycle key's down[0] at +0x28.
static const char* const s_pszPatternKeyDown = "40 53 48 83 EC 20 83 79 04 00 48 8D 05 ?? ?? ?? ?? 7E 07 48 8B 81 10 04 00 00";
static const ptrdiff_t kKeyDownLoad = 0x28;
static const ptrdiff_t kKeyDownFromState = -8;
static const int kMouseWheelUp = 113;
static const int kMouseWheelDown = 114;

typedef bool (*ControllerMode_t)(void* pInput);
typedef void (*KeyDown_t)(void* pArgs);

static ControllerMode_t v_ControllerMode = nullptr;
static KeyDown_t v_CycleDown = nullptr;
static const uint32_t* s_pCycleState = nullptr;
static const uint8_t* s_pCyclePressed = nullptr;
static bool s_bCycleFromWheel = false;
static const float* s_pflEnabled = nullptr;

static uint8_t* Rip(uint8_t* pInsn, int nDispOffset, int nLen)
{
	return pInsn + nLen + *reinterpret_cast<const int32_t*>(pInsn + nDispOffset);
}

static bool Cycle_ForceKbm(void)
{
	if (s_pflEnabled && *s_pflEnabled == 0.0f)
		return false;
	const bool bPressed = (*s_pCyclePressed != 0) || (*s_pCycleState & 3u) != 0;
	if (!bPressed)
	{
		s_bCycleFromWheel = false;
		return false;
	}
	return s_bCycleFromWheel;
}

static void h_CycleDown(void* pArgs)
{
	if (pArgs)
	{
		const int nKey = *static_cast<const int*>(pArgs);
		s_bCycleFromWheel = nKey == kMouseWheelUp || nKey == kMouseWheelDown;
	}
	v_CycleDown(pArgs);
}

static bool h_ControllerMode(void* pInput)
{
	if (Cycle_ForceKbm())
		return false;
	return v_ControllerMode(pInput);
}

void S30WeapCycleKbm_RegisterConVars(void)
{
	if (S30ConCommand_RegisterConVar("bridge_weap_cycle_kbm", "1",
		"Mouse-wheel +weaponCycle uses the KBM cycle path when a pad is connected. Gamepad Y stays native. 0 = always native."))
		s_pflEnabled = S30ConCommand_GetFloatSlot("bridge_weap_cycle_kbm");
}

bool S30WeapCycleKbm_Install(void)
{
	int nMode = 0, nRead = 0;
	v_ControllerMode = reinterpret_cast<ControllerMode_t>(S30Pattern_FindUnique(s_pszPatternControllerMode, &nMode));
	uint8_t* const pRead = S30Pattern_FindUnique(s_pszPatternCycleRead, &nRead);
	if (!v_ControllerMode || !pRead || pRead[-13] != 0x8B || pRead[-12] != 0x0D || pRead[5] != 0x80 || pRead[6] != 0x3D)
	{
		S30Log("[WEAP-CYCLE] unresolved (controller mode %d, cycle read %d matches) -- wheel cycle stays native\n", nMode, nRead);
		return false;
	}
	s_pCycleState = reinterpret_cast<const uint32_t*>(Rip(pRead - 13, 2, 6));
	s_pCyclePressed = Rip(pRead + 5, 2, 7);

	uint8_t* hits[64];
	const int nHits = S30Pattern_FindAll(s_pszPatternKeyDown, hits, 64);
	const uint8_t* const pWant = reinterpret_cast<const uint8_t*>(s_pCycleState) + kKeyDownFromState;
	for (int i = 0; i < nHits; ++i)
	{
		uint8_t* const pLoad = hits[i] + kKeyDownLoad;
		if (pLoad[0] == 0x8B && Rip(pLoad, 2, 6) == pWant)
		{
			v_CycleDown = reinterpret_cast<KeyDown_t>(hits[i]);
			break;
		}
	}
	if (!v_CycleDown)
	{
		S30Log("[WEAP-CYCLE] +weaponCycle handler not found among %d key handlers -- wheel cycle stays native\n", nHits);
		return false;
	}

	DetourTransactionBegin();
	DetourUpdateThread(GetCurrentThread());
	DetourAttach(&reinterpret_cast<PVOID&>(v_ControllerMode), h_ControllerMode);
	DetourAttach(&reinterpret_cast<PVOID&>(v_CycleDown), h_CycleDown);
	const LONG nError = DetourTransactionCommit();
	S30Log("[WEAP-CYCLE] wheel cycle KBM path %s\n", nError == NO_ERROR ? "hooked" : "FAILED");
	return nError == NO_ERROR;
}
