//=============================================================================//
// Purpose: return-address-scoped OR-escape on IsOffhandInInteruptResumeableState.
//=============================================================================//
#include "core/stdafx.h"
#include "offhand_instant_swap.h"
#include "public/tier0/memaddr.h"
#include "public/tier0/module.h"
#include "public/tier0/tier0_iface.h"
#include "thirdparty/detours/include/detours.h"

#if !defined(CLIENT_DLL)
#include "game/server/weapon_kv_s21_ext.h"
#include "game/shared/activity_s3_to_s21.h"
#include "game/shared/edict_dirty.h"
#include "game/shared/sdk_entity_state.h"
#include "public/globalvars_base.h"
#endif // !CLIENT_DLL

#include <intrin.h>
#include <cstdint>

static char (*v_IsOffhandInInteruptResumeableState)(int64_t pWeapon) = nullptr;
static const void* s_pGateRetAddr = nullptr; // dispatcher call site + 5 (see GetFun)

static constexpr uintptr_t OFFHANDISWAP_WEAPNAME_OFF = 0x15B0; // server CWeapon m_weaponName[65]

#if !defined(CLIENT_DLL)
// Lowers the weapon a switch leaves (state 4, ACT_VM_LOWER for its sequence length).
static char (*v_WeaponX_LowerForSwitch)(void* pWeapon) = nullptr;
static char (*v_WeaponX_SetIdealActivityTranslated)(void* pWeapon, unsigned int nActivity) = nullptr;
static const void* s_pSwitchLowerRetAddr = nullptr; // ChangeWeaponsIfNecessary, offhand switch-away

static ConVar bridge_instant_swap_to("bridge_instant_swap_to", "1", FCVAR_RELEASE | FCVAR_GAMEDLL,
	"S30 clients: switching to a weapon with instant_swap_to puts the previous weapon away with no lower "
	"animation (idle, ready now) and switches at once, as the client predicts.");

static constexpr ptrdiff_t ISWAPTO_WEAPON_OFF_OWNER      = 0x11F0;
static constexpr ptrdiff_t ISWAPTO_WEAPON_OFF_NEXTREADY  = 0x11F8;
static constexpr ptrdiff_t ISWAPTO_WEAPON_OFF_TIMEIDLE   = 0x1230;
static constexpr ptrdiff_t ISWAPTO_WEAPON_OFF_WEAPSTATE  = 0x1234;
static constexpr ptrdiff_t ISWAPTO_WEAPON_OFF_INSTANTTO  = 0x1964; // settings block 0x17E0 + instant_swap_to 0x184
static constexpr ptrdiff_t ISWAPTO_PLAYER_OFF_OFFHANDS   = 0x16B4; // m_inventory.offhandWeapons[6]
static constexpr ptrdiff_t ISWAPTO_PLAYER_OFF_ACTIVE     = 0x16CC; // m_inventory.activeWeapons[3]
static constexpr ptrdiff_t ISWAPTO_PLAYER_OFF_PENDING    = 0x16EE; // per active slot: offhand index being switched to
static constexpr unsigned int ISWAPTO_ACT_VM_IDLE        = 468;

// The weapon the owner is switching to in the slot pWeapon is leaving, or null.
static const uint8_t* InstantSwapTo_PendingWeapon(const uint8_t* const pWeapon)
{
	const void* const pOwner = SDKEntityState_Resolve(
		SDKEntityHandle(*reinterpret_cast<const uint32_t*>(pWeapon + ISWAPTO_WEAPON_OFF_OWNER)), ESide::Server);
	if (!pOwner)
		return nullptr;
	const uint8_t* const pPlayer = static_cast<const uint8_t*>(pOwner);

	for (int nSlot = 0; nSlot < 3; ++nSlot)
	{
		const void* const pActive = SDKEntityState_Resolve(
			SDKEntityHandle(*reinterpret_cast<const uint32_t*>(pPlayer + ISWAPTO_PLAYER_OFF_ACTIVE + 4 * nSlot)), ESide::Server);
		if (pActive != pWeapon)
			continue;

		const int8_t nPending = *reinterpret_cast<const int8_t*>(pPlayer + ISWAPTO_PLAYER_OFF_PENDING + nSlot);
		if (nPending < 0 || nPending >= 6)
			return nullptr;
		const void* const pNew = SDKEntityState_Resolve(
			SDKEntityHandle(*reinterpret_cast<const uint32_t*>(pPlayer + ISWAPTO_PLAYER_OFF_OFFHANDS + 4 * nPending)), ESide::Server);
		return pNew != pWeapon ? static_cast<const uint8_t*>(pNew) : nullptr;
	}
	return nullptr;
}

// The S30 switch passes the incoming weapon's instant_swap_to into the lower: the outgoing weapon
// goes to state 4 on ACT_VM_IDLE with no delay, and the lower reports no animation so the switch
// completes in the same command. The dedi engine always plays the full lower here.
static char Hook_WeaponX_LowerForSwitch(void* pWeapon)
{
	const uint8_t* const pBytes = static_cast<const uint8_t*>(pWeapon);
	const int nStateIn = pBytes ? *reinterpret_cast<const int*>(pBytes + ISWAPTO_WEAPON_OFF_WEAPSTATE) : -1;
	const char result = v_WeaponX_LowerForSwitch(pWeapon);

	if (_ReturnAddress() != s_pSwitchLowerRetAddr || !pBytes || !result || nStateIn == 4 || nStateIn == 11
		|| !bridge_instant_swap_to.GetBool() || !Bridge_ClientIsS30() || !gpGlobals)
		return result;
	if (*reinterpret_cast<const int*>(pBytes + ISWAPTO_WEAPON_OFF_WEAPSTATE) != 4)
		return result;

	const uint8_t* const pNew = InstantSwapTo_PendingWeapon(pBytes);
	if (!pNew || !*(pNew + ISWAPTO_WEAPON_OFF_INSTANTTO))
		return result;

	v_WeaponX_SetIdealActivityTranslated(pWeapon, ISWAPTO_ACT_VM_IDLE);
	const float flNow = gpGlobals->curTime;
	MarkEntityEdictDirty(pWeapon);
	*reinterpret_cast<float*>(static_cast<uint8_t*>(pWeapon) + ISWAPTO_WEAPON_OFF_NEXTREADY) = flNow;
	*reinterpret_cast<float*>(static_cast<uint8_t*>(pWeapon) + ISWAPTO_WEAPON_OFF_TIMEIDLE) = flNow;

	static int s_nLog = 0;
	if (s_nLog < 32)
	{
		++s_nLog;
		Msg(eDLL_T::SERVER, "[INSTANT-SWAP-TO] '%.64s' put away instantly for '%.64s' at %.3f (state %d -> 4)\n",
			reinterpret_cast<const char*>(pBytes + OFFHANDISWAP_WEAPNAME_OFF),
			reinterpret_cast<const char*>(pNew + OFFHANDISWAP_WEAPNAME_OFF), flNow, nStateIn);
	}
	return 0;
}
#endif // !CLIENT_DLL

//-----------------------------------------------------------------------------
static ConVar bridge_offhand_instant_swap("bridge_offhand_instant_swap", "1", FCVAR_RELEASE | FCVAR_GAMEDLL,
	"Honor the S21 'offhand_instant_swap_to_offhand' weapon KV in the S3 offhand "
	"dispatcher's switch-away gate (S3 predates the modvar; without this, "
	"entry-shim tacticals like Vantage's block their real weapon's activation).");
static ConVar bridge_offhand_instant_swap_diag("bridge_offhand_instant_swap_diag", "0", FCVAR_DEVELOPMENTONLY | FCVAR_GAMEDLL,
	"Log the switch-away gate override once per active offhand.");

// offhand_instant_swap_to_offhand as the weapon's active mods resolve it.
static bool OffhandISwap_WeaponHasFlag(int64_t pWeapon)
{
#if !defined(CLIENT_DLL)
	return WeaponKVS21Ext_GetBool(reinterpret_cast<const void*>(pWeapon), WeaponS21Bool_e::OFFHAND_INSTANT_SWAP_TO_OFFHAND);
#else
	return false;
#endif // !CLIENT_DLL
}

//-----------------------------------------------------------------------------
static char Hook_IsOffhandInInteruptResumeableState(int64_t pWeapon)
{
	const char result = v_IsOffhandInInteruptResumeableState(pWeapon);
	if (result)
		return result;

	if (_ReturnAddress() != s_pGateRetAddr) // only the dispatcher's switch-away gate; other callers keep bare semantics
		return result;

	if (!pWeapon || !bridge_offhand_instant_swap.GetBool())
		return result;

	if (!OffhandISwap_WeaponHasFlag(pWeapon))
		return result;

	// The dispatcher reaches this gate every command while the offhand is up.
	static int64_t s_nLastLogged = 0;
	if (bridge_offhand_instant_swap_diag.GetBool() && pWeapon != s_nLastLogged)
	{
		s_nLastLogged = pWeapon;
		Msg(eDLL_T::SERVER, "[OFFHAND-ISWAP] switch-away gate override: active offhand '%s' has "
			"offhand_instant_swap_to_offhand\n", reinterpret_cast<const char*>(pWeapon + OFFHANDISWAP_WEAPNAME_OFF));
	}

	return 1;
}

//-----------------------------------------------------------------------------
void VOffhandInstantSwap::GetAdr(void) const
{
	LogFunAdr("IsOffhandInInteruptResumeableState", v_IsOffhandInInteruptResumeableState);
	LogVarAdr("OffhandISwapGateRetAddr", s_pGateRetAddr);
#if !defined(CLIENT_DLL)
	LogFunAdr("WeaponX_LowerForSwitch", v_WeaponX_LowerForSwitch);
	LogFunAdr("WeaponX_SetIdealActivityTranslated", v_WeaponX_SetIdealActivityTranslated);
	LogVarAdr("InstantSwapToRetAddr", s_pSwitchLowerRetAddr);
#endif // !CLIENT_DLL
}

void VOffhandInstantSwap::GetFun(void) const
{
	// IsOffhandInInteruptResumeableState prologue (fireMode/weapState gate).
	Module_FindPattern(g_GameDll,
		"48 83 EC 28 83 B9 50 27 00 00 03 75 4F 8B 91 34 12 00 00")
		.GetPtr(v_IsOffhandInInteruptResumeableState);

	// Dispatcher switch-away gate call site (modvar-union path).
	CMemory gate = Module_FindPattern(g_GameDll,
		"41 8B 8C 24 50 27 00 00 8D 41 FF 83 F8 04 77 3F 4D 3B EC 75 2C 83 F9 05 74 10 49 8B CC E8");

	if (gate)
		s_pGateRetAddr = gate.Offset(0x22).RCast<const void*>(); // E8 at +0x1D; return address = +0x22

	Msg(eDLL_T::SERVER, "[OFFHAND-ISWAP] GetFun() resolution: predicate=%p gateRetAddr=%p\n",
		reinterpret_cast<void*>(v_IsOffhandInInteruptResumeableState), s_pGateRetAddr);

	if (!v_IsOffhandInInteruptResumeableState)
	{
		Warning(eDLL_T::SERVER, "[OFFHAND-ISWAP] PATTERN MISS -- "
			"IsOffhandInInteruptResumeableState unresolved, instant-swap escape will NOT fire.\n");
	}

	if (!s_pGateRetAddr)
	{
		Warning(eDLL_T::SERVER, "[OFFHAND-ISWAP] PATTERN MISS -- dispatcher switch-away gate call "
			"site unresolved, instant-swap escape will NOT fire.\n");
	}

#if !defined(CLIENT_DLL)
	// Server half: owner handle at +0x11F0.
	Module_FindPattern(g_GameDll,
		"48 89 5C 24 18 57 48 83 EC 50 48 8B D9 8B 89 F0 11 00 00 8B C1 83 F9 FF 0F 84")
		.GetPtr(v_WeaponX_LowerForSwitch);
	// Its own no-lower-sequence fallback: ACT_VM_IDLE through the activity translation.
	const CMemory idle = Module_FindPattern(g_GameDll,
		"BA D4 01 00 00 48 8B CB E8 ?? ?? ?? ?? 80 BF 08 03 00 00 0C");
	if (idle)
		idle.Offset(0x08).FollowNearCallSelf().GetPtr(v_WeaponX_SetIdealActivityTranslated);
	// ChangeWeaponsIfNecessary lowering the weapon an offhand switch replaces (weapState 11 skip, then the call).
	const CMemory site = Module_FindPattern(g_GameDll,
		"41 83 BC 24 34 12 00 00 0B 74 0C 49 8B CC E8 ?? ?? ?? ?? 84 C0 74 08 84 DB 0F 84");
	if (site)
		s_pSwitchLowerRetAddr = site.Offset(0x13).RCast<const void*>(); // E8 at +0x0E; return address = +0x13

	if (!v_WeaponX_LowerForSwitch || !v_WeaponX_SetIdealActivityTranslated || !s_pSwitchLowerRetAddr
		|| site.Offset(0x0E).FollowNearCallSelf().RCast<void*>() != reinterpret_cast<void*>(v_WeaponX_LowerForSwitch))
	{
		Warning(eDLL_T::SERVER, "[INSTANT-SWAP-TO] PATTERN MISS (lower %p idle %p site %p) -- instant_swap_to "
			"switches keep the full lower\n", reinterpret_cast<void*>(v_WeaponX_LowerForSwitch),
			reinterpret_cast<void*>(v_WeaponX_SetIdealActivityTranslated), s_pSwitchLowerRetAddr);
		v_WeaponX_LowerForSwitch = nullptr;
	}
#endif // !CLIENT_DLL
}

void VOffhandInstantSwap::GetVar(void) const
{
}

void VOffhandInstantSwap::Detour(const bool bAttach) const
{
#if !defined(CLIENT_DLL)
	if (v_WeaponX_LowerForSwitch)
		DetourSetup(&v_WeaponX_LowerForSwitch, &Hook_WeaponX_LowerForSwitch, bAttach);
#endif // !CLIENT_DLL

	// Without the gate return address the override cannot be scoped to the
	// single -parity call site -- attaching would wrongly widen all 4 dedi
	// callers of the predicate. Skip loudly instead.
	if (!v_IsOffhandInInteruptResumeableState || !s_pGateRetAddr)
	{
		Warning(eDLL_T::SERVER, "[OFFHAND-ISWAP] Detour() skipped -- missing resolved "
			"predicate and/or gate return address (see GetFun() warnings above).\n");
		return;
	}

	DetourSetup(&v_IsOffhandInInteruptResumeableState, &Hook_IsOffhandInInteruptResumeableState, bAttach);
}
