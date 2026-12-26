//=============================================================================//
//
// Purpose: S30 weapon shot counter on the wire.
// The dedi keeps one shot counter for spread and fire timing and clears it
// 0.1 s after the trigger is released. The S30 client splits it in two:
// m_shotIndexForSpread keeps that rule, m_shotCount clears as soon as the
// trigger is released or the weapon leaves its firing state, and
// m_attackTimeThisFrame follows m_shotCount. The dedi tracks the S30 count
// per weapon and publishes it in place of its own.
//
//=============================================================================//
#ifndef WEAPON_SHOT_COUNT_H
#define WEAPON_SHOT_COUNT_H

#include <cstdint>

constexpr int WEAPON_SHOT_COUNT_MAX_HANDS = 3;

struct WeaponShotCountFrame_t
{
	void* pWeapon[WEAPON_SHOT_COUNT_MAX_HANDS];
	int nCountBefore[WEAPON_SHOT_COUNT_MAX_HANDS];
	bool bActiveBefore[WEAPON_SHOT_COUNT_MAX_HANDS];
	float flLastAttackBefore[WEAPON_SHOT_COUNT_MAX_HANDS];
	float flNextAttackBefore[WEAPON_SHOT_COUNT_MAX_HANDS];
};

// The executing command, for the probe lines.
struct WeaponShotCountProbe_t
{
	uint32_t nCmd;
	float flCmdTime;
	bool bClamped;
};

// Around the player weapon frame: snapshot the dedi counters, then fold the
// shots fired and the S30 reset rule into each active weapon's count.
void WeaponShotCount_BeginPlayerFrame(void* pPlayer, WeaponShotCountFrame_t& frame);
void WeaponShotCount_EndPlayerFrame(void* pPlayer, const WeaponShotCountFrame_t& frame, const WeaponShotCountProbe_t& probe);

// Inside the frame. The client samples the firing flag at each weapon's own turn and clears it
// when a burst ends; a turn the burst consumed skips the release reset of the count.
void WeaponShotCount_SetTurnActive(const void* pWeapon, bool bActive);
void WeaponShotCount_KeepCountThisFrame(const void* pWeapon);

// True while the published counter of the weapon's fire mode is above zero.
bool WeaponShotCount_IsActivelyFiring(const void* pWeapon);

// m_weaponIsActivelyFiring: the same rule taken before the command's shot and release reset,
// which is where the client samples it, so it follows the count by one command.
bool WeaponShotCount_PublishedActivelyFiring(const void* pWeapon);

// Send proxies for DT_WeaponX* m_shotCount (DPT_Int) and m_attackTimeThisFrame (DPT_Float / DPT_Time).
// Each runs the prop's own proxy first (or copies the field when it has none); pass it in before install.
using WeaponShotCountProxyFn = void(__fastcall*)(void*, void*, void*, void*, int, int);
bool WeaponShotCount_SetNativeProxy(bool bAttackTime, WeaponShotCountProxyFn pfnNative);
void __fastcall WeaponShotCount_ShotCountProxy(void* pProp, void* pStruct, void* pData, void* pOut,
	int iElement, int objectID);
void __fastcall WeaponShotCount_AttackTimeProxy(void* pProp, void* pStruct, void* pData, void* pOut,
	int iElement, int objectID);

#endif // WEAPON_SHOT_COUNT_H
