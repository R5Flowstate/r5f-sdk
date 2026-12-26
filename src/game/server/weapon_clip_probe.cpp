//=============================================================================//
//
// Purpose: weapon_clip_probe.h implementation. See that header.
//
//=============================================================================//
#include "core/stdafx.h"
#include "tier0/dbg.h"
#include "tier0/module.h"

#include "weapon_clip_probe.h"
#include "game/shared/weapon_script_vars.h"

static constexpr ptrdiff_t WCP_WEAPON_OFF_EDICT      = 0x58;   // edict index (word)
static constexpr ptrdiff_t WCP_WEAPON_OFF_AMMOINCLIP = 0x1224; // m_ammoInClip
static constexpr ptrdiff_t WCP_WEAPON_OFF_CLASSNAME  = 0x15B0;
static constexpr ptrdiff_t WCP_WEAPON_OFF_CLIPSIZE   = 0x1AC8; // m_modVars.ammo_clip_size
static constexpr ptrdiff_t WCP_WEAPON_OFF_PERSHOT    = 0x1AD8; // m_modVars.ammo_per_shot
static constexpr ptrdiff_t WCP_WEAPON_OFF_STOCK      = 0x1228; // m_ammoInStockpile
static constexpr ptrdiff_t WCP_WEAPON_OFF_LASTREGEN  = 0x1548; // m_lastRegenTime
static constexpr ptrdiff_t WCP_WEAPON_OFF_REGENRATE  = 0x1B10; // m_modVars.regen_ammo_refill_rate
static constexpr ptrdiff_t WCP_WEAPON_OFF_NOREMOVE   = 0x1AF4; // m_modVars.ammo_no_remove_from_clip

static ConVar bridge_clip_probe("bridge_clip_probe", "0", FCVAR_DEVELOPMENTONLY,
	"Log dedi magazine changes per primary attack and per refill, plus clips that "
	"rose between shots with no refill (rate-limited).");

struct WeaponClipSlot_t
{
	const void* pWeapon;
	int         clipAfterShot;
	uint32_t    fillsSinceShot;
	int         clipBusyIn;
	int         clipBusyOut;
};

static constexpr uint32_t WCP_SLOTS = 0x4000;
static WeaponClipSlot_t s_clipSlots[WCP_SLOTS];

static bool WeaponClipProbe_ShouldLog(uint32_t& counter)
{
	++counter;
	return counter <= 48 || (counter % 64) == 0;
}

static WeaponClipSlot_t* WeaponClipProbe_Slot(const void* pWeapon)
{
	const uint16_t edict = *reinterpret_cast<const uint16_t*>(static_cast<const uint8_t*>(pWeapon) + WCP_WEAPON_OFF_EDICT);
	if (edict == 0xFFFF || edict >= WCP_SLOTS)
		return nullptr;

	WeaponClipSlot_t& slot = s_clipSlots[edict];
	if (slot.pWeapon != pWeapon)
	{
		slot.pWeapon = pWeapon;
		slot.clipAfterShot = -1;
		slot.fillsSinceShot = 0;
		slot.clipBusyIn = -1;
		slot.clipBusyOut = -1;
	}
	return &slot;
}

static int WeaponClipProbe_ReadInt(const void* pWeapon, ptrdiff_t offset)
{
	return *reinterpret_cast<const int*>(static_cast<const uint8_t*>(pWeapon) + offset);
}

static int WeaponClipProbe_Edict(const void* pWeapon)
{
	return *reinterpret_cast<const uint16_t*>(static_cast<const uint8_t*>(pWeapon) + WCP_WEAPON_OFF_EDICT);
}

static const char* WeaponClipProbe_Name(const void* pWeapon)
{
	return static_cast<const char*>(pWeapon) + WCP_WEAPON_OFF_CLASSNAME;
}

static uint32_t s_nPhase = 0;

int WeaponClipProbe_GetClip(const void* pWeapon)
{
	return pWeapon ? WeaponClipProbe_ReadInt(pWeapon, WCP_WEAPON_OFF_AMMOINCLIP) : -1;
}

void WeaponClipProbe_OnBusyPhase(void* pWeapon, bool bExit)
{
	if (!pWeapon || !bridge_clip_probe.GetBool() || WeaponClipProbe_ReadInt(pWeapon, WCP_WEAPON_OFF_CLIPSIZE) <= 0)
		return;
	if (WeaponClipSlot_t* const pSlot = WeaponClipProbe_Slot(pWeapon))
		(bExit ? pSlot->clipBusyOut : pSlot->clipBusyIn) = WeaponClipProbe_GetClip(pWeapon);
}

void WeaponClipProbe_OnReloadPromoted(const void* pWeapon)
{
	static uint32_t s_nPromoted = 0;
	if (!pWeapon || !bridge_clip_probe.GetBool() || !WeaponClipProbe_ShouldLog(s_nPromoted))
		return;
	Msg(eDLL_T::SERVER, "[RELOAD-GATE] #%u '%s' reload allowed on infinite ammo: clip %d size %d stock %d\n", s_nPromoted,
		WeaponClipProbe_Name(pWeapon), WeaponClipProbe_GetClip(pWeapon), WeaponClipProbe_ReadInt(pWeapon, WCP_WEAPON_OFF_CLIPSIZE),
		WeaponClipProbe_ReadInt(pWeapon, WCP_WEAPON_OFF_STOCK));
}

void WeaponClipProbe_OnPrimaryAttack(void* pWeapon, int clipBefore, char result)
{
	if (!pWeapon || !bridge_clip_probe.GetBool())
		return;
	if (WeaponClipProbe_ReadInt(pWeapon, WCP_WEAPON_OFF_CLIPSIZE) <= 0)
		return;

	WeaponClipSlot_t* const pSlot = WeaponClipProbe_Slot(pWeapon);
	const int clipAfter = WeaponClipProbe_GetClip(pWeapon);

	if (pSlot && pSlot->clipAfterShot >= 0 && clipBefore > pSlot->clipAfterShot && pSlot->fillsSinceShot == 0)
	{
		static uint32_t s_nRestored = 0;
		if (WeaponClipProbe_ShouldLog(s_nRestored))
			Msg(eDLL_T::SERVER, "[CLIP-PROBE] #%u restored '%s' ent %d clip %d -> %d between shots with no refill\n",
				s_nRestored, WeaponClipProbe_Name(pWeapon), WeaponClipProbe_Edict(pWeapon),
				pSlot->clipAfterShot, clipBefore);
		if (WeaponClipProbe_ShouldLog(s_nPhase))
		{
			const uint8_t* const w = static_cast<const uint8_t*>(pWeapon);
			Msg(eDLL_T::SERVER, "[CLIP-PHASE] '%s' ent %d afterShot %d busyIn %d busyOut %d before %d inf %d regen %.3f lastRegen %.3f stock %d\n",
				WeaponClipProbe_Name(pWeapon), WeaponClipProbe_Edict(pWeapon), pSlot->clipAfterShot, pSlot->clipBusyIn, pSlot->clipBusyOut,
				clipBefore, WeaponScriptVars_GetInfiniteAmmoState(pWeapon), *reinterpret_cast<const float*>(w + WCP_WEAPON_OFF_REGENRATE),
				*reinterpret_cast<const float*>(w + WCP_WEAPON_OFF_LASTREGEN), WeaponClipProbe_ReadInt(pWeapon, WCP_WEAPON_OFF_STOCK));
		}
	}

	static uint32_t s_nShots = 0;
	if (WeaponClipProbe_ShouldLog(s_nShots))
		Msg(eDLL_T::SERVER, "[CLIP-PROBE] #%u shot '%s' ent %d fired %d clip %d -> %d (per_shot %d size %d no_remove %d inf %d)\n",
			s_nShots, WeaponClipProbe_Name(pWeapon), WeaponClipProbe_Edict(pWeapon), result ? 1 : 0,
			clipBefore, clipAfter,
			WeaponClipProbe_ReadInt(pWeapon, WCP_WEAPON_OFF_PERSHOT),
			WeaponClipProbe_ReadInt(pWeapon, WCP_WEAPON_OFF_CLIPSIZE),
			static_cast<int>(*(static_cast<const uint8_t*>(pWeapon) + WCP_WEAPON_OFF_NOREMOVE)),
			WeaponScriptVars_GetInfiniteAmmoState(pWeapon));

	if (pSlot)
	{
		pSlot->clipAfterShot = clipAfter;
		pSlot->fillsSinceShot = 0;
	}
}

void WeaponClipProbe_OnFillClip(void* pWeapon, int clipBefore, const void* pCaller)
{
	if (!pWeapon || !bridge_clip_probe.GetBool())
		return;

	WeaponClipSlot_t* const pSlot = WeaponClipProbe_Slot(pWeapon);
	if (pSlot)
		++pSlot->fillsSinceShot;

	static uint32_t s_nFills = 0;
	if (WeaponClipProbe_ShouldLog(s_nFills))
		Msg(eDLL_T::SERVER, "[CLIP-PROBE] #%u fill '%s' ent %d clip %d -> %d caller +0x%llX\n",
			s_nFills, WeaponClipProbe_Name(pWeapon), WeaponClipProbe_Edict(pWeapon),
			clipBefore, WeaponClipProbe_GetClip(pWeapon),
			static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(pCaller) - g_GameDll.GetModuleBase()));
}

