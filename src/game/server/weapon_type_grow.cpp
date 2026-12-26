//=============================================================================//
//
// Purpose: raise the dedi's precached weapon type cap from 255 to S21's 511.
//
//=============================================================================//
#include "core/stdafx.h"
#include "tier0/dbg.h"
#include "tier0/commandline.h"
#include "tier1/convar.h"
#include "public/tier0/memaddr.h"
#include "weapon_type_grow.h"

#include <cstdint>
#include <cstdlib>
#include <cstring>

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

static ConVar sv_weapon_type_grow("sv_weapon_type_grow", "1", FCVAR_RELEASE,
	"Raise the precached weapon type cap from 255 to 511. Read at boot "
	"(+sv_weapon_type_grow 0 on the command line keeps the stock cap).");

// Weapon classes are WeaponNames string table rows. The S21 client indexes them in 9 bits
// and loads a weapon asset for every row it receives, so every row must be a real class;
// the wire props are widened in dt_extend.
static constexpr uint32_t kStockTableEntries = 0x100;
static constexpr uint32_t kGrownTableEntries = 0x200;
static constexpr uint32_t kStockTypeCap = 0xFF;
static constexpr uint32_t kGrownTypeCap = 0x1FF;
// The dedi marks "no weapon name" with 255 on weapons and survival props. 511 is the one row
// the grown guard never hands out, and S21's own no-weapon value.
static constexpr uint32_t kStockNoWeapon = 0xFF;
static constexpr uint32_t kGrownNoWeapon = 0x1FF;

struct WeaponTypeSite_t
{
	const char* pszName;
	int nImmOffset[2];  // -1 = unused
	uint32_t nStock;
	uint32_t nGrown;
	uint8_t* pImm[2];
};

static WeaponTypeSite_t s_sites[] =
{
	// CreateStringTable("WeaponNames", 0x100, ...): the name LEA is unique.
	{ "WeaponNames size", { 16, -1 }, kStockTableEntries, kGrownTableEntries },
	// Weapon and survival-prop SetWeaponName precache guards: cmp eax, imm32 and the logged max.
	{ "weapon precache guard", { 28, 36 }, kStockTypeCap, kGrownTypeCap },
	{ "prop precache guard", { 28, 36 }, kStockTypeCap, kGrownTypeCap },
	// CWeaponX ctor: m_weaponNameIndex (+0x1590) starts as no-weapon (compare, then store).
	{ "weapon ctor name index", { 6, 0x32 }, kStockNoWeapon, kGrownNoWeapon },
	// Survival prop reset: weapon name index (+0x11FC) back to no-weapon (compare, then store).
	{ "prop reset name index", { 6, 0x3B }, kStockNoWeapon, kGrownNoWeapon },
	{ "prop GetMods check", { 6, -1 }, kStockNoWeapon, kGrownNoWeapon },
	{ "prop SetMods check", { 6, -1 }, kStockNoWeapon, kGrownNoWeapon },
	{ "prop weapon name check", { 8, -1 }, kStockNoWeapon, kGrownNoWeapon },
	{ "prop script weapon name check", { 8, -1 }, kStockNoWeapon, kGrownNoWeapon },
	{ "projectile weapon class check", { 18, -1 }, kStockNoWeapon, kGrownNoWeapon },
	{ "weapon projectile model check", { 16, -1 }, kStockNoWeapon, kGrownNoWeapon },
};

static bool WeaponTypeGrow_Enabled(void)
{
	bool enabled = sv_weapon_type_grow.GetBool();
	const char* pszVal = nullptr;
	if (CommandLine() && CommandLine()->CheckParm("+sv_weapon_type_grow", &pszVal) && pszVal)
		enabled = atoi(pszVal) != 0;
	return enabled;
}

static uint32_t WeaponTypeGrow_ReadImm32(const uint8_t* pImm)
{
	uint32_t value = 0;
	memcpy(&value, pImm, sizeof(value));
	return value;
}

static bool WeaponTypeGrow_WriteImm32(uint8_t* pImm, const uint32_t value)
{
	DWORD oldProt = 0;
	if (!VirtualProtect(pImm, sizeof(value), PAGE_EXECUTE_READWRITE, &oldProt))
	{
		Warning(eDLL_T::SERVER, "[WEAPON-TYPES] VirtualProtect failed @ %p (gle=%lu)\n", pImm, GetLastError());
		return false;
	}
	memcpy(pImm, &value, sizeof(value));
	VirtualProtect(pImm, sizeof(value), oldProt, &oldProt);
	FlushInstructionCache(GetCurrentProcess(), pImm, sizeof(value));
	return true;
}

void VWeaponTypeGrow::GetAdr(void) const
{
	for (const WeaponTypeSite_t& site : s_sites)
		LogVarAdr(site.pszName, site.pImm[0]);
}

void VWeaponTypeGrow::GetFun(void) const
{
	// Same order as s_sites.
	const CMemory hits[] =
	{
		Module_FindPattern(g_GameDll, "4C 8D 05 48 3B 65 00 48 89 05 ?? ?? ?? ?? 41 B9 00 01 00 00"),
		Module_FindPattern(g_GameDll, "8B D7 48 8D 0D ?? ?? ?? ?? E8 ?? ?? ?? ?? 48 8B 0D ?? ?? ?? ?? 48 8B 01 FF 50 18 3D FF 00 00 00 7C ?? 41 B8 FF 00 00 00"),
		Module_FindPattern(g_GameDll, "8B D3 48 8D 0D ?? ?? ?? ?? E8 ?? ?? ?? ?? 48 8B 0D ?? ?? ?? ?? 48 8B 01 FF 50 18 3D FF 00 00 00 7C ?? 41 B8 FF 00 00 00"),
		Module_FindPattern(g_GameDll, "81 BF 90 15 00 00 FF 00 00 00 74"),
		Module_FindPattern(g_GameDll, "81 B9 FC 11 00 00 FF 00 00 00 48 8B D9"),
		Module_FindPattern(g_GameDll, "81 BD FC 11 00 00 FF 00 00 00"),
		Module_FindPattern(g_GameDll, "81 B9 FC 11 00 00 FF 00 00 00 4C 8B D2"),
		Module_FindPattern(g_GameDll, "8B 91 FC 11 00 00 81 FA FF 00 00 00"),
		Module_FindPattern(g_GameDll, "8B 90 FC 11 00 00 81 FA FF 00 00 00"),
		Module_FindPattern(g_GameDll, "41 BC FF FF 00 00 8B EA 4C 8B F9 41 3B D4 74 ?? 81 FA FF 00 00 00"),
		Module_FindPattern(g_GameDll, "8B 91 90 15 00 00 81 FA FF FF 00 00 74 ?? 81 FA FF 00 00 00"),
	};
	static_assert(ARRAYSIZE(hits) == ARRAYSIZE(s_sites), "one pattern per site");

	for (size_t s = 0; s < ARRAYSIZE(s_sites); ++s)
	{
		if (!hits[s])
			continue;
		for (int i = 0; i < 2; ++i)
		{
			if (s_sites[s].nImmOffset[i] >= 0)
				s_sites[s].pImm[i] = reinterpret_cast<uint8_t*>(hits[s].GetPtr() + s_sites[s].nImmOffset[i]);
		}
	}
}

void VWeaponTypeGrow::Detour(const bool bAttach) const
{
	if (!bAttach)
		return;

	if (!WeaponTypeGrow_Enabled())
	{
		Msg(eDLL_T::SERVER, "[WEAPON-TYPES] grow disabled (sv_weapon_type_grow 0) -- stock 255 cap\n");
		return;
	}

	// All or nothing: a grown table with a stock 255 sentinel left anywhere turns row 255 into "no weapon".
	for (const WeaponTypeSite_t& site : s_sites)
	{
		for (int i = 0; i < 2; ++i)
		{
			if (site.nImmOffset[i] < 0)
				continue;
			if (!site.pImm[i])
			{
				Warning(eDLL_T::SERVER, "[WEAPON-TYPES] site '%s' unresolved -- stock 255 cap\n", site.pszName);
				return;
			}
			const uint32_t current = WeaponTypeGrow_ReadImm32(site.pImm[i]);
			if (current != site.nStock)
			{
				Warning(eDLL_T::SERVER, "[WEAPON-TYPES] site '%s' imm32 @ %p is 0x%X, expected 0x%X -- stock 255 cap\n",
					site.pszName, site.pImm[i], current, site.nStock);
				return;
			}
		}
	}

	int patched = 0;
	for (const WeaponTypeSite_t& site : s_sites)
	{
		for (int i = 0; i < 2; ++i)
		{
			if (site.nImmOffset[i] >= 0 && WeaponTypeGrow_WriteImm32(site.pImm[i], site.nGrown))
				++patched;
		}
	}

	Msg(eDLL_T::SERVER, "[WEAPON-TYPES] weapon type cap 255 -> 511 (WeaponNames 0x%X -> 0x%X rows, no-weapon 0x%X -> 0x%X, %d sites)\n",
		kStockTableEntries, kGrownTableEntries, kStockNoWeapon, kGrownNoWeapon, patched);
}
