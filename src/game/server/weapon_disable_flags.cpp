//=============================================================================//
//
// Purpose: compute the player's weapon disable mask the way the S30 client
// does.
//
// Both engines run the same decision tree over the same state, but the S3 one
// never includes WEAPON_DISABLE_FLAGS_UTILITY: where the client starts from
// every hand (7) it starts from MAIN|ALTHAND (3), and where a melee attack keeps
// only the main hand it says ALTHAND (2) for the client's ALTHAND|UTILITY (6).
// The burst-weapon pass clears bits 0/1 from either, so the starting values are
// patched rather than the result. The both-weapon-hands result (2) agrees.
//
//=============================================================================//
#include "core/stdafx.h"
#include "tier1/cvar.h"
#include "weapon_disable_flags.h"

struct WdfImmediate_t
{
	ptrdiff_t nOffset;     // from the function start
	const char* pszWhat;
	uint8_t nStock;
	uint8_t nClient;
};

static const WdfImmediate_t s_wdfImmediates[] =
{
	{ 0x01F, "all hands (disable delay / no weapons)", 3, 7 },
	{ 0x074, "all hands (decision start)", 3, 7 },
	{ 0x135, "melee keeps main", 2, 6 },
	{ 0x4D6, "melee keeps main (tail)", 2, 6 },
};

static void* s_pDetermineWeaponsToDisable = nullptr;

void VWeaponDisableFlags::GetAdr(void) const
{
	LogFunAdr("CPlayer::DetermineWeaponsToDisable", s_pDetermineWeaponsToDisable);
}

void VWeaponDisableFlags::GetFun(void) const
{
	// Server half: CPlayer +0x1708 / +0x1704 are the disable delay and count.
	Module_FindPattern(g_GameDll,
		"40 57 48 83 EC 70 48 8B 05 ?? ?? ?? ?? 48 8B F9 F3 0F 10 81 08 17 00 00 0F 2F 40 10 76 08 B0 ??")
		.GetPtr(s_pDetermineWeaponsToDisable);
}

void VWeaponDisableFlags::Detour(const bool bAttach) const
{
	if (!bAttach)
		return;
	if (!s_pDetermineWeaponsToDisable)
	{
		Warning(eDLL_T::SERVER, "[WDF] DetermineWeaponsToDisable unresolved -- utility hand never disabled\n");
		return;
	}

	uint8_t* const pFn = static_cast<uint8_t*>(s_pDetermineWeaponsToDisable);
	for (const WdfImmediate_t& imm : s_wdfImmediates)
	{
		if (pFn[imm.nOffset] != imm.nStock && pFn[imm.nOffset] != imm.nClient)
		{
			Warning(eDLL_T::SERVER, "[WDF] %s at +0x%zX reads %u, expected %u -- mask left stock\n",
				imm.pszWhat, static_cast<size_t>(imm.nOffset), pFn[imm.nOffset], imm.nStock);
			return;
		}
	}

	DWORD nOldProt = 0;
	if (!VirtualProtect(pFn, 0x500, PAGE_EXECUTE_READWRITE, &nOldProt))
	{
		Warning(eDLL_T::SERVER, "[WDF] VirtualProtect failed @ %p (gle=%lu)\n", pFn, GetLastError());
		return;
	}
	for (const WdfImmediate_t& imm : s_wdfImmediates)
		pFn[imm.nOffset] = imm.nClient;
	VirtualProtect(pFn, 0x500, nOldProt, &nOldProt);
	FlushInstructionCache(GetCurrentProcess(), pFn, 0x500);

	Msg(eDLL_T::SERVER, "[WDF] disable mask includes the utility hand (%zu sites)\n",
		sizeof(s_wdfImmediates) / sizeof(s_wdfImmediates[0]));
}
