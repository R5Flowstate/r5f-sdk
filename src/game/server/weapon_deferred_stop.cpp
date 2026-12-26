//=============================================================================//
//
// Purpose: DT_WeaponX.m_fireDeferredStopsStartTime stamps. See weapon_deferred_stop.h.
//
//=============================================================================//
#include "core/stdafx.h"
#include "game/server/weapon_deferred_stop.h"
#include "game/server/game_globals.h"
#include "game/shared/edict_dirty.h"
#include "game/shared/sdk_entity_state.h"

#include <atomic>
#include <cstdint>
#include <cstdio>

static ConVar bridge_weapon_deferred_stop("bridge_weapon_deferred_stop", "1", FCVAR_RELEASE,
	"Send m_fireDeferredStopsStartTime on weapons (weapon state changes, custom activity end, owner death) so the "
	"S30 client stops other players' weapon anim-event sounds. 0 = never sent (looping sounds keep playing).");

static ConVar bridge_weapon_deferred_stop_log("bridge_weapon_deferred_stop_log", "0", FCVAR_DEVELOPMENTONLY,
	"Log every m_fireDeferredStopsStartTime stamp: reason, weapon class, edict and time (capped).");

// Server CWeaponX: edict index (int16) at +0x58, m_weaponName[65] at +0x15B0, m_weapState at +0x1234.
static constexpr ptrdiff_t kEntityEdictIndex = 0x58;
static constexpr ptrdiff_t kWeaponClassNameOffset = 0x15B0;
static constexpr ptrdiff_t kWeaponStateOffset = 0x1234;
static constexpr ptrdiff_t kPlayerActiveWeaponsOffset = 0x16CC; // activeWeapons[3] handles

static constexpr int kMaxEdicts = 0x4000;

struct DeferredStopSlot_t
{
	std::atomic<const void*> pWeapon;
	std::atomic<float> flTime;
};
static DeferredStopSlot_t s_slots[kMaxEdicts];

static std::atomic<uint32_t> s_nStamps{ 0 };

static int DeferredStop_EdictIndex(const void* pWeapon)
{
	const int nIndex = *reinterpret_cast<const int16_t*>(reinterpret_cast<uintptr_t>(pWeapon) + kEntityEdictIndex);
	return (nIndex > 0 && nIndex < kMaxEdicts) ? nIndex : -1;
}

static void DeferredStop_Stamp(void* pWeapon, const char* pszReason)
{
	if (!pWeapon || !gpGlobals || !bridge_weapon_deferred_stop.GetBool())
		return;

	const int nIndex = DeferredStop_EdictIndex(pWeapon);
	if (nIndex < 0)
		return;

	const float flNow = gpGlobals->curTime;
	DeferredStopSlot_t& slot = s_slots[nIndex];
	slot.flTime.store(flNow, std::memory_order_relaxed);
	slot.pWeapon.store(pWeapon, std::memory_order_release);
	MarkEntityEdictDirty(pWeapon);

	const uint32_t n = s_nStamps.fetch_add(1, std::memory_order_relaxed) + 1;
	if (n == 1)
		Msg(eDLL_T::SERVER, "[DEFERRED-STOP] first stamp: edict %d %s at %.3f\n", nIndex, pszReason, flNow);
	if (bridge_weapon_deferred_stop_log.GetBool() && n <= 64)
		Warning(eDLL_T::SERVER, "[DEFERRED-STOP] #%u '%s' edict %d %s at %.3f\n",
			n, static_cast<const char*>(pWeapon) + kWeaponClassNameOffset, nIndex, pszReason, flNow);
}

static const char* DeferredStop_StateName(const unsigned int nState)
{
	switch (nState)
	{
	case 0: return "idle";
	case 1: return "deploy";
	case 2: return "holster";
	case 3: return "raise";
	case 4: return "lower";
	case 8: return "sprint";
	case 9: return "attack";
	case 12: return "custom activity";
	case 14: return "toss";
	case 19: return "post toss loop";
	default: return "state";
	}
}

void WeaponDeferredStop_OnSetWeaponState(void* pWeapon, const unsigned int nNewState)
{
	if (!pWeapon)
		return;

	const unsigned int nOldState = *reinterpret_cast<const unsigned int*>(reinterpret_cast<uintptr_t>(pWeapon) + kWeaponStateOffset);
	if (nOldState == nNewState)
		return;

	char szReason[48];
	snprintf(szReason, sizeof(szReason), "weapon state %s", DeferredStop_StateName(nNewState));
	DeferredStop_Stamp(pWeapon, szReason);
}

void WeaponDeferredStop_OnCustomActivityFinished(void* pWeapon)
{
	DeferredStop_Stamp(pWeapon, "custom activity end");
}

void WeaponDeferredStop_OnOwnerDeath(void* pPlayer)
{
	if (!pPlayer || !bridge_weapon_deferred_stop.GetBool())
		return;

	for (int hand = 0; hand < 3; ++hand)
	{
		const uint32_t handle = *reinterpret_cast<const uint32_t*>(
			reinterpret_cast<const uint8_t*>(pPlayer) + kPlayerActiveWeaponsOffset + 4 * hand);
		if (handle == 0xFFFFFFFFu)
			continue;
		void* const pWeapon = SDKEntityState_Resolve(SDKEntityHandle(handle), ESide::Server);
		if (pWeapon && pWeapon != pPlayer)
			DeferredStop_Stamp(pWeapon, "owner death");
	}
}

float WeaponDeferredStop_GetTime(const void* pWeapon)
{
	if (!pWeapon)
		return 0.0f;

	const int nIndex = DeferredStop_EdictIndex(pWeapon);
	if (nIndex < 0)
		return 0.0f;

	const DeferredStopSlot_t& slot = s_slots[nIndex];
	if (slot.pWeapon.load(std::memory_order_acquire) != pWeapon)
		return 0.0f;
	return slot.flTime.load(std::memory_order_relaxed);
}
