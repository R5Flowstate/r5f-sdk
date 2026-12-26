//=============================================================================//
//
// Purpose: let a titan switch to its offhand weapons.
//
// The weapon's can-switch-to-offhand test refuses any owner whose class is a
// titan, so a fire_mode "offhand" weapon is never selected for one while the
// client predicts the switch. offhandInstant weapons do not take this test.
//
//=============================================================================//
#include "core/stdafx.h"
#include "tier1/cvar.h"
#include "titan_offhand_switch.h"

static ConVar bridge_titan_offhand_switch("bridge_titan_offhand_switch", "1", FCVAR_RELEASE,
	"Titans may switch to fire_mode \"offhand\" weapons. Read at boot.");

// jnz rel32 taken when the owner is a titan.
static constexpr ptrdiff_t TOS_OFF_TITAN_BRANCH = 0x1B;
static constexpr size_t TOS_BRANCH_SIZE = 6;

static uint8_t* s_pOwnerGate = nullptr;

void VTitanOffhandSwitch::GetAdr(void) const
{
	LogVarAdr("TitanOffhandSwitch::OwnerGate", s_pOwnerGate);
}

void VTitanOffhandSwitch::GetFun(void) const
{
	// Server half: the owner byte tested first is CPlayer +0x499.
	const CMemory gate = Module_FindPattern(g_GameDll,
		"40 38 AF 99 04 00 00 0F 85 ?? ?? ?? ?? 48 8B 07 48 8B CF FF 90 F0 02 00 00 84 C0 0F 85");
	s_pOwnerGate = gate ? gate.RCast<uint8_t*>() : nullptr;
}

void VTitanOffhandSwitch::Detour(const bool bAttach) const
{
	if (!bAttach || !bridge_titan_offhand_switch.GetBool())
		return;
	if (!s_pOwnerGate)
	{
		Warning(eDLL_T::SERVER, "[TITAN-OFFHAND] owner gate unresolved -- titans cannot select offhand weapons\n");
		return;
	}

	uint8_t* const pBranch = s_pOwnerGate + TOS_OFF_TITAN_BRANCH;
	if (pBranch[0] != 0x0F || pBranch[1] != 0x85)
	{
		Warning(eDLL_T::SERVER, "[TITAN-OFFHAND] branch at %p reads %02X %02X -- left stock\n", pBranch, pBranch[0], pBranch[1]);
		return;
	}

	DWORD nOldProt = 0;
	if (!VirtualProtect(pBranch, TOS_BRANCH_SIZE, PAGE_EXECUTE_READWRITE, &nOldProt))
	{
		Warning(eDLL_T::SERVER, "[TITAN-OFFHAND] VirtualProtect failed @ %p (gle=%lu)\n", pBranch, GetLastError());
		return;
	}
	memset(pBranch, 0x90, TOS_BRANCH_SIZE);
	VirtualProtect(pBranch, TOS_BRANCH_SIZE, nOldProt, &nOldProt);
	FlushInstructionCache(GetCurrentProcess(), pBranch, TOS_BRANCH_SIZE);

	Msg(eDLL_T::SERVER, "[TITAN-OFFHAND] titans may switch to offhand weapons\n");
}
