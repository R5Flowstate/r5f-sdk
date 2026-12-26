//=============================================================================//
//
// Purpose: weapon_regen.h implementation.
//
// The S21 client holds an ammo_drains_to_empty_on_fire weapon in its drain
// window for regen_ammo_forced_delay seconds after the last primary attack,
// and backdates a regen reset by the same amount. The dedi server uses
// fireDuration for both; the key replaces it for the length of the regen call.
//
//=============================================================================//
#include "core/stdafx.h"

#include "tier1/cvar.h"
#include "weapon_regen.h"
#include "weapon_kv_s21_ext.h"
#include "game/shared/offhand_slots_ext.h"
#include "game/shared/sdk_entity_state.h"
#include "game/shared/edict_dirty.h"
#include "game/shared/weapon_heat.h"

// Server CWeaponX layout.
static constexpr ptrdiff_t WR_WEAPON_OFF_CLASSNAME    = 0x15B0;
static constexpr ptrdiff_t WR_WEAPON_OFF_FIREDURATION = 0x180C; // m_modVars.fireDuration
static constexpr ptrdiff_t WR_WEAPON_OFF_LASTREGEN    = 0x1548; // m_lastRegenTime
static constexpr ptrdiff_t WR_WEAPON_OFF_WEAPSTATE    = 0x1234; // m_weapState
static constexpr ptrdiff_t WR_WEAPON_OFF_REGENRATE    = 0x1B10; // m_modVars.regen_ammo_refill_rate
static constexpr ptrdiff_t WR_WEAPON_OFF_CLIPSIZE     = 0x1AC8; // m_modVars.ammo_clip_size
static constexpr ptrdiff_t WR_WEAPON_OFF_OWNER        = 0x11F0; // owner handle
static constexpr ptrdiff_t WR_WEAPON_OFF_AMMOINCLIP   = 0x1224; // m_ammoInClip
static constexpr ptrdiff_t WR_WEAPON_OFF_DRAINONFIRE  = 0x1AF7; // ammo_drains_to_empty_on_fire
static constexpr ptrdiff_t WR_WEAPON_OFF_STOCKPILEMAX = 0x1B18; // non-zero routes regen to the stockpile body

// The regen clock is gpGlobals+0x28 (the weapon-sim time); the client regens on its command time.
static constexpr ptrdiff_t WR_GLOBALS_OFF_WEAPON_TIME  = 0x28;
static constexpr ptrdiff_t WR_PLAYER_OFF_CURRENTCOMMAND = 0x6578;
static constexpr ptrdiff_t WR_CMD_OFF_NUMBER           = 0x00;
static constexpr ptrdiff_t WR_CMD_OFF_TIME             = 0x08;

static constexpr float WR_REGEN_EPSILON = 1.1920929e-7f;
static constexpr uint32_t WR_REGEN_ARMED = 0xC0000000u; // -2.0f: reset requested, not yet converted

// Dedi weapon states the client's idle-only stockpile regen refuses (attack, reload, overheat cooldown).
static constexpr int WR_STATE_ATTACK            = 9;
static constexpr int WR_STATE_RELOAD            = 10;
static constexpr int WR_STATE_COOLDOWN          = 19;
static constexpr int WR_STATE_COOLDOWN_OVERHEAT = 20;

static ConVar bridge_regen_extended_offhands("bridge_regen_extended_offhands", "1", FCVAR_RELEASE,
	"Run ammo regen for offhand slots 6 and 7 each weapon frame, as the client predicts them.");

static ConVar bridge_regen_forced_delay("bridge_regen_forced_delay", "1", FCVAR_RELEASE,
	"Apply the S21 regen_ammo_forced_delay weapon key to server clip regen, matching the client's prediction.");

static ConVar bridge_regen_stockpile_ext("bridge_regen_stockpile_ext", "1", FCVAR_RELEASE,
	"Apply regen_ammo_refill_rate_per_clip, regen_ammo_directly_to_stockpile and regen_ammo_stockpile_only_when_idle to server stockpile regen.");

static ConVar bridge_regen_drain_empty_stop("bridge_regen_drain_empty_stop", "1", FCVAR_RELEASE,
	"Stop clip regen of a drain-on-fire weapon that is empty inside its drain window, as the client does (it then latches m_lastRegenTime to -1).");

static ConVar bridge_regen_tick_probe("bridge_regen_tick_probe", "0", FCVAR_DEVELOPMENTONLY,
	"[REGEN-TICK] log server clip regen ticks of player weapons against the executing command's time; "
	"[REGEN-LAG] when the command time has crossed a regen boundary the server clock has not. Rate limited.");

#include "game/server/game_globals.h"

static int64_t (*v_WeaponX_RegenerateAmmo)(void* pWeapon) = nullptr;
static bool (*v_WeaponX_CanRegenClip)(void* pWeapon) = nullptr;
static int64_t (*v_WeaponX_RegenStockpile)(void* pWeapon) = nullptr;
static void (*v_WeaponX_RegenReset)(void* pWeapon) = nullptr;

static float WeaponRegen_PerClip(void* pWeapon)
{
	const float flPerClip = WeaponKVS21Ext_GetRegenPerClip(pWeapon);
	return (isfinite(flPerClip) && flPerClip > WR_REGEN_EPSILON) ? flPerClip : 0.0f;
}

// Entered only when regen_ammo_stockpile_max_fraction is non-zero.
static int64_t Hook_WeaponX_RegenStockpile(void* pWeapon)
{
	if (!pWeapon || !bridge_regen_stockpile_ext.GetBool())
		return v_WeaponX_RegenStockpile(pWeapon);

	uint8_t* const pBytes = static_cast<uint8_t*>(pWeapon);
	const WeaponKVS21Ext_t& ext = WeaponKVS21Ext_Get(reinterpret_cast<const char*>(pBytes + WR_WEAPON_OFF_CLASSNAME));

	if (ext.bRegenStockpileOnlyWhenIdle)
	{
		const int nState = *reinterpret_cast<const int*>(pBytes + WR_WEAPON_OFF_WEAPSTATE);
		if (nState == WR_STATE_ATTACK || nState == WR_STATE_RELOAD || nState == WR_STATE_COOLDOWN_OVERHEAT
			|| (nState == WR_STATE_COOLDOWN && WeaponHeat_IsChargeOverheated(pWeapon)))
			return -1;
	}

	float* const pRate = reinterpret_cast<float*>(pBytes + WR_WEAPON_OFF_REGENRATE);
	int* const pClipSize = reinterpret_cast<int*>(pBytes + WR_WEAPON_OFF_CLIPSIZE);
	const float flSavedRate = *pRate;
	const int nSavedClip = *pClipSize;

	// A rate set by the file or a mod wins over the per-clip rate.
	const float flPerClip = WeaponRegen_PerClip(pWeapon);
	if (flPerClip > 0.0f && fabsf(flSavedRate) < WR_REGEN_EPSILON && nSavedClip > 0)
		*pRate = static_cast<float>(nSavedClip) / flPerClip;
	// Clip size 0 makes the native refill up to the stockpile max a round at a time.
	if (ext.bRegenDirectlyToStockpile && nSavedClip != 0)
		*pClipSize = 0;

	const int64_t nResult = v_WeaponX_RegenStockpile(pWeapon);

	*pRate = flSavedRate;
	*pClipSize = nSavedClip;
	return nResult;
}

// The native only arms a reset for a non-zero refill rate; per-clip weapons have none.
static void Hook_WeaponX_RegenReset(void* pWeapon)
{
	v_WeaponX_RegenReset(pWeapon);
	if (!pWeapon || !bridge_regen_stockpile_ext.GetBool())
		return;
	if (WeaponRegen_PerClip(pWeapon) <= 0.0f)
		return;

	uint32_t* const pStamp = reinterpret_cast<uint32_t*>(static_cast<uint8_t*>(pWeapon) + WR_WEAPON_OFF_LASTREGEN);
	if (*pStamp == WR_REGEN_ARMED)
		return;
	MarkEntityEdictDirty(pWeapon);
	*pStamp = WR_REGEN_ARMED;
}

// The dedi's clip-regen gate skips the clip check inside the drain window, so an empty
// weapon keeps re-stamping. The client refuses there. With the clip size zeroed the
// gate's normal branch always refuses, so a pass means the drain branch passed.
static bool WeaponRegen_DrainedEmpty(void* pWeapon)
{
	uint8_t* const pBytes = static_cast<uint8_t*>(pWeapon);
	if (!v_WeaponX_CanRegenClip || !bridge_regen_drain_empty_stop.GetBool()
		|| *reinterpret_cast<const int*>(pBytes + WR_WEAPON_OFF_AMMOINCLIP) != 0
		|| !*(pBytes + WR_WEAPON_OFF_DRAINONFIRE)
		|| *reinterpret_cast<const float*>(pBytes + WR_WEAPON_OFF_STOCKPILEMAX) != 0.0f
		|| *reinterpret_cast<const uint32_t*>(pBytes + WR_WEAPON_OFF_LASTREGEN) == WR_REGEN_ARMED)
		return false;

	int* const pClipSize = reinterpret_cast<int*>(pBytes + WR_WEAPON_OFF_CLIPSIZE);
	const int nSavedClip = *pClipSize;
	*pClipSize = 0;
	const bool bDrainPass = v_WeaponX_CanRegenClip(pWeapon);
	*pClipSize = nSavedClip;
	return bDrainPass;
}

static int64_t WeaponRegen_Native(void* pWeapon)
{
	return WeaponRegen_DrainedEmpty(pWeapon) ? -1 : v_WeaponX_RegenerateAmmo(pWeapon);
}

static int64_t WeaponRegen_RegenerateAmmo(void* pWeapon)
{
	if (!pWeapon || !bridge_regen_forced_delay.GetBool())
		return WeaponRegen_Native(pWeapon);

	const char* const pszName = static_cast<const char*>(pWeapon) + WR_WEAPON_OFF_CLASSNAME;
	const float flForced = WeaponKVS21Ext_Get(pszName).flRegenAmmoForcedDelay;
	if (flForced <= 0.0f)
		return WeaponRegen_Native(pWeapon);

	float* const pFireDuration = reinterpret_cast<float*>(static_cast<uint8_t*>(pWeapon) + WR_WEAPON_OFF_FIREDURATION);
	const float flSaved = *pFireDuration;
	*pFireDuration = flForced;
	const int64_t nResult = WeaponRegen_Native(pWeapon);
	*pFireDuration = flSaved;
	return nResult;
}

// Command number and time of the owning player's executing command; false outside one.
static bool WeaponRegen_OwnerCommand(void* pWeapon, uint32_t& nCmd, float& flCmdTime)
{
	const uint32_t nOwner = *reinterpret_cast<const uint32_t*>(static_cast<const uint8_t*>(pWeapon) + WR_WEAPON_OFF_OWNER);
	if (nOwner == 0xFFFFFFFFu)
		return false;
	const uint8_t* const pOwner = static_cast<const uint8_t*>(SDKEntityState_Resolve(SDKEntityHandle(nOwner), ESide::Server));
	if (!pOwner)
		return false;
	const uint8_t* const pCmd = *reinterpret_cast<const uint8_t* const*>(pOwner + WR_PLAYER_OFF_CURRENTCOMMAND);
	if (!pCmd)
		return false;
	nCmd = *reinterpret_cast<const uint32_t*>(pCmd + WR_CMD_OFF_NUMBER);
	flCmdTime = *reinterpret_cast<const float*>(pCmd + WR_CMD_OFF_TIME);
	return isfinite(flCmdTime) && flCmdTime > 0.0f;
}

static int64_t Hook_WeaponX_RegenerateAmmo(void* pWeapon)
{
	if (!pWeapon || !gpGlobals || !bridge_regen_tick_probe.GetBool())
		return WeaponRegen_RegenerateAmmo(pWeapon);

	uint8_t* const pBytes = static_cast<uint8_t*>(pWeapon);
	const float flStamp0 = *reinterpret_cast<const float*>(pBytes + WR_WEAPON_OFF_LASTREGEN);
	const int nClip0 = *reinterpret_cast<const int*>(pBytes + WR_WEAPON_OFF_AMMOINCLIP);

	const int64_t nResult = WeaponRegen_RegenerateAmmo(pWeapon);

	const float flRate = *reinterpret_cast<const float*>(pBytes + WR_WEAPON_OFF_REGENRATE);
	if (flStamp0 <= 0.0f || !(flRate > WR_REGEN_EPSILON))
		return nResult;

	uint32_t nCmd = 0;
	float flCmdTime = 0.0f;
	if (!WeaponRegen_OwnerCommand(pWeapon, nCmd, flCmdTime))
		return nResult;

	const float flNow = *reinterpret_cast<const float*>(reinterpret_cast<const uint8_t*>(gpGlobals) + WR_GLOBALS_OFF_WEAPON_TIME);
	const float flStamp1 = *reinterpret_cast<const float*>(pBytes + WR_WEAPON_OFF_LASTREGEN);
	const int nClip1 = *reinterpret_cast<const int*>(pBytes + WR_WEAPON_OFF_AMMOINCLIP);
	const char* const pszName = reinterpret_cast<const char*>(pBytes + WR_WEAPON_OFF_CLASSNAME);

	if (nClip1 != nClip0)
	{
		static uint32_t s_nTicks = 0;
		if (++s_nTicks <= 48 || (s_nTicks % 64) == 0)
			Msg(eDLL_T::SERVER, "[REGEN-TICK] #%u '%s' cmd %u clip %d -> %d stamp %.4f -> %.4f now %.4f cmdTime %.4f (cmd-now %+.4f)\n",
				s_nTicks, pszName, nCmd, nClip0, nClip1, flStamp0, flStamp1, flNow, flCmdTime, flCmdTime - flNow);
		return nResult;
	}

	// The client predicts this command at its command time: past the boundary it has already refilled.
	static float s_flLastLagStamp = -1.0f;
	if ((flCmdTime - flStamp0) * flRate >= 1.0f && (flNow - flStamp0) * flRate < 1.0f && flStamp0 != s_flLastLagStamp)
	{
		s_flLastLagStamp = flStamp0;
		static uint32_t s_nLags = 0;
		if (++s_nLags <= 48 || (s_nLags % 64) == 0)
			Warning(eDLL_T::SERVER, "[REGEN-LAG] #%u '%s' cmd %u clip %d stamp %.4f boundary %.4f: now %.4f has not crossed, cmdTime %.4f has (cmd-now %+.4f)\n",
				s_nLags, pszName, nCmd, nClip0, flStamp0, flStamp0 + 1.0f / flRate, flNow, flCmdTime, flCmdTime - flNow);
	}
	return nResult;
}

void WeaponRegen_TickExtendedOffhands(void* pPlayer)
{
	if (!pPlayer || !v_WeaponX_RegenerateAmmo || !bridge_regen_extended_offhands.GetBool())
		return;

	for (int slot = kOffhandSlotExtFirst; slot <= kOffhandSlotExtLast; ++slot)
	{
		const uint32_t nHandle = OffhandSlotsExt_GetServer(pPlayer, slot);
		if (nHandle == kOffhandSlotExtInvalidHandle)
			continue;
		void* const pWeapon = SDKEntityState_Resolve(SDKEntityHandle(nHandle), ESide::Server);
		if (!pWeapon)
			continue;

		// The engine's per-slot frame latches -1 the same way after a full-clip return.
		float* const pLastRegen = reinterpret_cast<float*>(static_cast<uint8_t*>(pWeapon) + WR_WEAPON_OFF_LASTREGEN);
		if (Hook_WeaponX_RegenerateAmmo(pWeapon) == -1 && *pLastRegen > -1.0f)
		{
			MarkEntityEdictDirty(pWeapon);
			*pLastRegen = -1.0f;
		}
	}
}

void VWeaponRegen::GetAdr(void) const
{
	LogFunAdr("WeaponX_RegenerateAmmo", v_WeaponX_RegenerateAmmo);
	LogFunAdr("WeaponX_CanRegenClip", v_WeaponX_CanRegenClip);
	LogFunAdr("WeaponX_RegenStockpile", v_WeaponX_RegenStockpile);
	LogFunAdr("WeaponX_RegenReset", v_WeaponX_RegenReset);
}

void VWeaponRegen::GetFun(void) const
{
	// Server twin: m_lastRegenTime at +0x1548, m_modVars.burstFireCount at +0x1814.
	Module_FindPattern(g_GameDll,
		"40 53 48 83 EC 40 F3 0F 10 81 48 15 00 00 48 8B D9 0F 2E 05 ?? ?? ?? ?? 0F 8A ?? ?? ?? ?? 0F 85 ?? ?? ?? ?? 83 B9 14 18 00 00 00")
		.GetPtr(v_WeaponX_RegenerateAmmo);
	if (!v_WeaponX_RegenerateAmmo)
		Warning(eDLL_T::SERVER,
			"[WeaponRegen] CWeaponX regen pattern unresolved -- regen_ammo_forced_delay ignored, client cooldown will fight the server\n");

	// Server twin: clip-regen gate, refill rate at +0x1B10 and last-fire time at +0x11F4.
	Module_FindPattern(g_GameDll,
		"40 53 48 83 EC 30 0F 57 C9 48 8B D9 0F 2F 89 10 1B 00 00 0F 83 ?? ?? ?? ?? F3 0F 10 81 F4 11 00 00")
		.GetPtr(v_WeaponX_CanRegenClip);
	if (!v_WeaponX_CanRegenClip)
		Warning(eDLL_T::SERVER,
			"[WeaponRegen] clip-regen gate unresolved -- empty drain-on-fire weapons keep re-stamping m_lastRegenTime\n");

	// Server twin: charge drain at +0x1B1C (the client half reads a different offset).
	Module_FindPattern(g_GameDll,
		"48 89 5C 24 18 48 89 74 24 20 41 56 48 83 EC 50 F3 0F 10 25 ?? ?? ?? ?? 48 8B D9 0F 29 74 24 40 F3 0F 10 B1 1C 1B 00 00")
		.GetPtr(v_WeaponX_RegenStockpile);
	// Server twin: refill rate at +0x1B10, m_lastRegenTime at +0x1548.
	Module_FindPattern(g_GameDll,
		"0F 57 C0 4C 8B C1 0F 2F 81 10 1B 00 00 73 ?? F3 0F 10 81 48 15 00 00")
		.GetPtr(v_WeaponX_RegenReset);
	if (!v_WeaponX_RegenStockpile || !v_WeaponX_RegenReset)
		Warning(eDLL_T::SERVER,
			"[WeaponRegen] stockpile regen patterns unresolved (stockpile %p reset %p) -- per-clip / idle-only regen off, energy weapon stockpiles will mispredict\n",
			v_WeaponX_RegenStockpile, v_WeaponX_RegenReset);
}

void VWeaponRegen::Detour(const bool bAttach) const
{
	if (v_WeaponX_RegenerateAmmo)
		DetourSetup(&v_WeaponX_RegenerateAmmo, &Hook_WeaponX_RegenerateAmmo, bAttach);
	if (v_WeaponX_RegenStockpile && v_WeaponX_RegenReset)
	{
		DetourSetup(&v_WeaponX_RegenStockpile, &Hook_WeaponX_RegenStockpile, bAttach);
		DetourSetup(&v_WeaponX_RegenReset, &Hook_WeaponX_RegenReset, bAttach);
	}
}
