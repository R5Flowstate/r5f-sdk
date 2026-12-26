//=============================================================================//
//
// Purpose: S30 weapon shot counter on the wire. See header.
//
//=============================================================================//
#include "core/stdafx.h"
#include "weapon_shot_count.h"

#include "public/const.h"
#include "tier1/convar.h"
#include "game/shared/dt_extend.h"
#include "game/shared/edict_dirty.h"
#include "game/shared/sdk_entity_state.h"
#include "akimbo.h"
#include "pred_watch.h"

// CPlayer (server half).
static constexpr ptrdiff_t WSC_PLAYER_OFF_ACTIVEWEAPONS = 0x16CC; // m_inventory.activeWeapons[3]
static constexpr ptrdiff_t WSC_PLAYER_OFF_BUTTONS       = 0x60DC; // m_nButtons (held)

// CWeaponX (server half).
static constexpr ptrdiff_t WSC_WEAPON_OFF_SHOTCOUNT     = 0x1564; // m_shotCount, the dedi's single counter
static constexpr ptrdiff_t WSC_WEAPON_OFF_BURSTSIZE     = 0x155C; // burst length in effect; > 0 = burst weapon
static constexpr ptrdiff_t WSC_WEAPON_OFF_BURSTSHOTS    = 0x1560; // shots taken in the current burst
static constexpr ptrdiff_t WSC_WEAPON_OFF_WEAPSTATE     = 0x1234; // m_weapState
static constexpr ptrdiff_t WSC_WEAPON_OFF_STATE5FIRES   = 0x1CD0; // nonzero: weapon state 5 counts as firing
static constexpr ptrdiff_t WSC_WEAPON_OFF_ATTACKBUTTONS = 0x2930; // 1 = fires on the zoom buttons
static constexpr ptrdiff_t WSC_WEAPON_OFF_NAME          = 0x15B0; // m_weaponName[65]
static constexpr ptrdiff_t WSC_WEAPON_OFF_LASTATTACK    = 0x11F4; // m_lastPrimaryAttack
static constexpr ptrdiff_t WSC_WEAPON_OFF_NEXTATTACK    = 0x11FC; // m_nextPrimaryAttackTime

static constexpr int WSC_WEAPSTATE_FIRING = 9;
static constexpr int WSC_WEAPSTATE_ALT_FIRING = 5;
static constexpr int WSC_IN_ATTACK = 0x1;
static constexpr int WSC_IN_ATTACK_ZOOMBUTTONS = 0x30000;
static constexpr int WSC_COUNT_CAP = 255;

static ConVar bridge_weapon_shot_count_s30("bridge_weapon_shot_count_s30", "1", FCVAR_RELEASE,
	"Publish m_shotCount and m_attackTimeThisFrame with the S30 client's rule (cleared on trigger "
	"release). 0 = the dedi's own counter, which clears 0.1 s later.");

struct WeaponShotCountState_t
{
	uint32_t nHandle;
	int nCount;
	bool bAttackIdle;
	bool bActiveWire;
	bool bTurnActiveSet; // this frame only
	bool bTurnActive;
	bool bKeepCount; // this frame only
};

static WeaponShotCountState_t s_shotCount[MAX_EDICTS];
static WeaponShotCountProxyFn s_pfnNativeShotCount = nullptr;
static WeaponShotCountProxyFn s_pfnNativeAttackTime = nullptr;
static bool s_bNativeShotCountSet = false;
static bool s_bNativeAttackTimeSet = false;

bool WeaponShotCount_SetNativeProxy(bool bAttackTime, WeaponShotCountProxyFn pfnNative)
{
	WeaponShotCountProxyFn& slot = bAttackTime ? s_pfnNativeAttackTime : s_pfnNativeShotCount;
	bool& bSet = bAttackTime ? s_bNativeAttackTimeSet : s_bNativeShotCountSet;
	if (pfnNative == &WeaponShotCount_ShotCountProxy || pfnNative == &WeaponShotCount_AttackTimeProxy)
		return false;
	if (bSet && slot != pfnNative)
	{
		Warning(eDLL_T::SERVER, "[SHOTCOUNT] %s tables use different native proxies (%p, %p) -- prop left native\n",
			bAttackTime ? "m_attackTimeThisFrame" : "m_shotCount", reinterpret_cast<void*>(slot),
			reinterpret_cast<void*>(pfnNative));
		return false;
	}
	slot = pfnNative;
	bSet = true;
	return true;
}

// A NULL native proxy sends the field as stored.
template <typename T>
static void WeaponShotCount_CopyField(void* pProp, void* pStruct, void* pData, void* pOut)
{
	T value{};
	if (pData)
		value = *reinterpret_cast<const T*>(pData);
	else if (pProp && pStruct)
	{
		const uint32_t nOff = *reinterpret_cast<const uint32_t*>(reinterpret_cast<const uint8_t*>(pProp) + SP_OFFSET) & 0xFFFFF;
		value = *reinterpret_cast<const T*>(reinterpret_cast<const uint8_t*>(pStruct) + nOff);
	}
	*reinterpret_cast<T*>(pOut) = value;
}

static WeaponShotCountState_t* WeaponShotCount_Slot(const void* pWeapon, uint32_t* pnHandle)
{
	if (!pWeapon)
		return nullptr;
	const uint32_t nHandle = SDKEntityState_GetHandle(pWeapon).m_Index;
	if (nHandle == INVALID_EHANDLE_INDEX)
		return nullptr;
	const uint32_t nIndex = nHandle & 0xFFFF;
	if (nIndex >= MAX_EDICTS)
		return nullptr;
	if (pnHandle)
		*pnHandle = nHandle;
	return &s_shotCount[nIndex];
}

static const WeaponShotCountState_t* WeaponShotCount_Tracked(const void* pWeapon)
{
	uint32_t nHandle = 0;
	const WeaponShotCountState_t* const pSlot = WeaponShotCount_Slot(pWeapon, &nHandle);
	return (pSlot && pSlot->nHandle == nHandle) ? pSlot : nullptr;
}

static int WeaponShotCount_Native(const void* pWeapon)
{
	return *reinterpret_cast<const int*>(reinterpret_cast<const uint8_t*>(pWeapon) + WSC_WEAPON_OFF_SHOTCOUNT);
}

static void* WeaponShotCount_ActiveWeapon(void* pPlayer, int nHand)
{
	const uint32_t nHandle = *reinterpret_cast<const uint32_t*>(
		reinterpret_cast<const uint8_t*>(pPlayer) + WSC_PLAYER_OFF_ACTIVEWEAPONS + 4 * nHand);
	if (nHandle == INVALID_EHANDLE_INDEX)
		return nullptr;
	return SDKEntityState_Resolve(SDKEntityHandle(nHandle), ESide::Server);
}

void WeaponShotCount_SetTurnActive(const void* pWeapon, bool bActive)
{
	WeaponShotCountState_t* const pSlot = WeaponShotCount_Slot(pWeapon, nullptr);
	if (!pSlot)
		return;
	pSlot->bTurnActiveSet = true;
	pSlot->bTurnActive = bActive;
}

void WeaponShotCount_KeepCountThisFrame(const void* pWeapon)
{
	if (WeaponShotCountState_t* const pSlot = WeaponShotCount_Slot(pWeapon, nullptr))
		pSlot->bKeepCount = true;
}

void WeaponShotCount_BeginPlayerFrame(void* pPlayer, WeaponShotCountFrame_t& frame)
{
	for (int h = 0; h < WEAPON_SHOT_COUNT_MAX_HANDS; ++h)
	{
		frame.pWeapon[h] = pPlayer ? WeaponShotCount_ActiveWeapon(pPlayer, h) : nullptr;
		if (WeaponShotCountState_t* const pSlot = WeaponShotCount_Slot(frame.pWeapon[h], nullptr))
		{
			pSlot->bTurnActiveSet = false;
			pSlot->bKeepCount = false;
		}
		const uint8_t* const w = static_cast<const uint8_t*>(frame.pWeapon[h]);
		frame.nCountBefore[h] = w ? WeaponShotCount_Native(w) : 0;
		frame.bActiveBefore[h] = w && WeaponShotCount_IsActivelyFiring(w);
		frame.flLastAttackBefore[h] = w ? *reinterpret_cast<const float*>(w + WSC_WEAPON_OFF_LASTATTACK) : 0.0f;
		frame.flNextAttackBefore[h] = w ? *reinterpret_cast<const float*>(w + WSC_WEAPON_OFF_NEXTATTACK) : 0.0f;
	}
}

void WeaponShotCount_EndPlayerFrame(void* pPlayer, const WeaponShotCountFrame_t& frame, const WeaponShotCountProbe_t& probe)
{
	if (!pPlayer)
		return;

	const int nButtons = *reinterpret_cast<const int*>(reinterpret_cast<const uint8_t*>(pPlayer) + WSC_PLAYER_OFF_BUTTONS);
	for (int h = 0; h < WEAPON_SHOT_COUNT_MAX_HANDS; ++h)
	{
		void* const pWeapon = frame.pWeapon[h];
		if (!pWeapon || WeaponShotCount_ActiveWeapon(pPlayer, h) != pWeapon)
			continue;

		uint32_t nHandle = 0;
		WeaponShotCountState_t* const pSlot = WeaponShotCount_Slot(pWeapon, &nHandle);
		if (!pSlot)
			continue;

		const uint8_t* const w = reinterpret_cast<const uint8_t*>(pWeapon);
		const int nNative = WeaponShotCount_Native(pWeapon);
		const int nBefore = frame.nCountBefore[h];
		const int nShots = (nNative >= nBefore) ? nNative - nBefore : nNative;

		const bool bNew = pSlot->nHandle != nHandle;
		const int nPrev = bNew ? nNative : pSlot->nCount;
		const bool bPrevIdle = bNew ? false : pSlot->bAttackIdle;

		const int nBurstSize = *reinterpret_cast<const int*>(w + WSC_WEAPON_OFF_BURSTSIZE);
		const int nBurstShots = *reinterpret_cast<const int*>(w + WSC_WEAPON_OFF_BURSTSHOTS);

		const float flLastAttack = *reinterpret_cast<const float*>(w + WSC_WEAPON_OFF_LASTATTACK);
		if (flLastAttack != frame.flLastAttackBefore[h] && PredWatch_ShouldLog())
			Warning(eDLL_T::SERVER, "[FIRE-SHOT] cmd=%u ct=%.4f fire=%.4f clamped=%d next=%.4f\n",
				probe.nCmd, probe.flCmdTime, flLastAttack, probe.bClamped ? 1 : 0, frame.flNextAttackBefore[h]);
		if (nBurstSize > 0 && nPrev > 0 && nNative == 0 && PredWatch_ShouldLog())
			Warning(eDLL_T::SERVER, "[SHOTCOUNT-ZERO] cmd=%u prev=%d native before=%d after=%d shots=%d burst=%d/%d state=%d\n",
				probe.nCmd, nPrev, nBefore, nNative, nShots, nBurstSize, nBurstShots,
				*reinterpret_cast<const int*>(w + WSC_WEAPON_OFF_WEAPSTATE));

		int nCount = (nNative == 0 && !pSlot->bKeepCount) ? 0 : nPrev + nShots;
		if (nCount > WSC_COUNT_CAP)
			nCount = WSC_COUNT_CAP;
		if (!pSlot->bKeepCount && (nBurstSize <= 0 || nBurstShots < 1))
		{
			const int nMask = (*reinterpret_cast<const int*>(w + WSC_WEAPON_OFF_ATTACKBUTTONS) == 1)
				&& !AkimboBridge_AltHandUsesAttack() ? WSC_IN_ATTACK_ZOOMBUTTONS : WSC_IN_ATTACK;
			const int nState = *reinterpret_cast<const int*>(w + WSC_WEAPON_OFF_WEAPSTATE);
			const bool bFiring = nState == WSC_WEAPSTATE_FIRING
				|| (*(w + WSC_WEAPON_OFF_STATE5FIRES) && nState == WSC_WEAPSTATE_ALT_FIRING);
			const bool bHeld = (nButtons & nMask) != 0;
			if (!bHeld || (!bFiring && nShots == 0))
				nCount = 0;
		}
		// Burst weapons take the attack time from the burst counter on both engines. The rest take it at
		// the top of the frame from the count the last frame left, or from the shot fired this frame.
		const bool bAttackIdle = nBurstSize <= 0 && nPrev == 0 && nShots == 0;

		pSlot->nHandle = nHandle;
		const bool bPrevActive = pSlot->bActiveWire;
		pSlot->bActiveWire = pSlot->bTurnActiveSet ? pSlot->bTurnActive : frame.bActiveBefore[h];
		const bool bChanged = bNew || pSlot->nCount != nCount || bPrevIdle != bAttackIdle || bPrevActive != pSlot->bActiveWire;
		pSlot->nCount = nCount;
		pSlot->bAttackIdle = bAttackIdle;
		if (frame.bActiveBefore[h] != WeaponShotCount_IsActivelyFiring(pWeapon) && PredWatch_ShouldLog())
			Warning(eDLL_T::SERVER, "[ACTIVE-FLAG] cmd=%u %.32s pre %d post %d count %d burst %d/%d\n", probe.nCmd,
				reinterpret_cast<const char*>(w + WSC_WEAPON_OFF_NAME), frame.bActiveBefore[h] ? 1 : 0,
				WeaponShotCount_IsActivelyFiring(pWeapon) ? 1 : 0, nCount, nBurstSize, nBurstShots);
		if (!bChanged)
			continue;
		MarkEntityEdictDirty(pWeapon);

		static volatile LONG s_nLogged = 0;
		if (nCount != nNative && InterlockedIncrement(&s_nLogged) <= 24)
		{
			const char* const pszName = reinterpret_cast<const char*>(w + WSC_WEAPON_OFF_NAME);
			Msg(eDLL_T::SERVER, "[SHOTCOUNT] %.32s dedi %d -> s30 %d (shots %d, attack idle %d)\n",
				pszName, nNative, nCount, nShots, bAttackIdle ? 1 : 0);
		}
	}
}

bool WeaponShotCount_IsActivelyFiring(const void* pWeapon)
{
	if (!pWeapon)
		return false;
	const uint8_t* const w = reinterpret_cast<const uint8_t*>(pWeapon);
	if (*reinterpret_cast<const int*>(w + WSC_WEAPON_OFF_BURSTSIZE) > 0)
		return *reinterpret_cast<const int*>(w + WSC_WEAPON_OFF_BURSTSHOTS) > 0;
	const WeaponShotCountState_t* const pSlot = bridge_weapon_shot_count_s30.GetBool() ? WeaponShotCount_Tracked(pWeapon) : nullptr;
	return (pSlot ? pSlot->nCount : WeaponShotCount_Native(pWeapon)) > 0;
}

bool WeaponShotCount_PublishedActivelyFiring(const void* pWeapon)
{
	const WeaponShotCountState_t* const pSlot = pWeapon ? WeaponShotCount_Tracked(pWeapon) : nullptr;
	return pSlot ? pSlot->bActiveWire : WeaponShotCount_IsActivelyFiring(pWeapon);
}

void __fastcall WeaponShotCount_ShotCountProxy(void* pProp, void* pStruct, void* pData, void* pOut,
	int iElement, int objectID)
{
	if (!pOut)
		return;
	if (s_pfnNativeShotCount)
		s_pfnNativeShotCount(pProp, pStruct, pData, pOut, iElement, objectID);
	else
		WeaponShotCount_CopyField<int>(pProp, pStruct, pData, pOut);
	if (!pStruct || !bridge_weapon_shot_count_s30.GetBool())
		return;
	if (const WeaponShotCountState_t* const pSlot = WeaponShotCount_Tracked(pStruct))
		*reinterpret_cast<int*>(pOut) = pSlot->nCount;
}

void __fastcall WeaponShotCount_AttackTimeProxy(void* pProp, void* pStruct, void* pData, void* pOut,
	int iElement, int objectID)
{
	if (!pOut)
		return;
	if (s_pfnNativeAttackTime)
		s_pfnNativeAttackTime(pProp, pStruct, pData, pOut, iElement, objectID);
	else
		WeaponShotCount_CopyField<float>(pProp, pStruct, pData, pOut);
	if (!pStruct || !bridge_weapon_shot_count_s30.GetBool())
		return;
	const WeaponShotCountState_t* const pSlot = WeaponShotCount_Tracked(pStruct);
	if (pSlot && pSlot->bAttackIdle)
		*reinterpret_cast<float*>(pOut) = 0.0f;
}
