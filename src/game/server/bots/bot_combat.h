//=============================================================================//
//
// Purpose: Perception, target choice and fire control for server-driven bots.
//
//=============================================================================//
#ifndef BOT_COMBAT_H
#define BOT_COMBAT_H

#include "bot_difficulty.h"

class CPlayer;
class Vector3D;
class CGameTrace;
class ITraceFilter;
struct Ray_t;

enum BotTraceSite_t
{
	BOTTRACE_SIGHT,
	BOTTRACE_COVER,
	BOTTRACE_MOVE,
	BOTTRACE_DOOR,
	BOTTRACE_COUNT
};

// Every bot trace goes through here so its cost is measured; sight and cover
// traces also draw on the bot line-of-sight time budget.
void BotTrace_Run(BotTraceSite_t eSite, const Ray_t& ray, unsigned int nMask, ITraceFilter* pFilter, CGameTrace* pTrace);

void BotCombat_Reset(int nSlot);
void BotCombat_ResetAll(void);
void BotCombat_OnDeath(int nSlot);
void BotCombat_Suspend(CPlayer* pPlayer);
bool BotCombat_Think(CPlayer* pPlayer, bool bAllowLegs = true);
void BotCombat_NotifyDamaged(CPlayer* pVictim, CPlayer* pAttacker);
void BotCombat_SetSkill(CPlayer* pPlayer, float flSkill);
// Per-autoplayer difficulty this slot carries; 0 when the slot holds none.
float BotCombat_GetSkill(int nSlot);
// Shield and health fractions the script last reported; false when it never did.
bool BotCombat_GetVitals(int nSlot, float& flShieldFrac, float& flHealthFrac);

// What this autoplayer plays with right now, in the order a difficulty profile
// writes over it: value from the playlist or setup file, then default.
float BotProfile_ReadKey(BotProfileKey_t eKey, float flSkill);
void  BotProfile_WriteKey(BotProfileKey_t eKey, float flValue);
void  BotProfile_ResetWrites(void);
// World only, blocked by whatever stops bullets (solid, moveable, bullet clip):
// sight, shots and cover. Much of the map's walls are bullet clip only.
bool BotCombat_SightLineClear(const Vector3D& start, const Vector3D& end);
// Name of the difficulty profile this autoplayer plays with ("" when not one).
const char* BotCombat_GetProfileName(CPlayer* pPlayer);
void BotCombat_SetEnabled(CPlayer* pPlayer, bool bOn);
bool BotCombat_IsInCombat(const CPlayer* pPlayer);
CPlayer* BotCombat_GetTarget(const CPlayer* pPlayer);
bool BotCombat_HasTargetLos(const CPlayer* pPlayer);
bool BotCombat_GetTargetPos(const CPlayer* pPlayer, Vector3D& out);
int  BotCombat_TargetSlot(int nSlot);
// Active weapon facts from script: subclass KV, damage falloff distances,
// optional per-weapon ranges in meters (-1 = unset) and whether it may ADS.
void BotCombat_SetWeaponInfo(CPlayer* pPlayer, const char* pszSubClass, float flVeryFar, float flNear,
	float flOptimalM, float flMaxEngageM, bool bCanZoom);
bool BotCombat_CanZoom(const CPlayer* pPlayer);
// Active weapon's charge time from script (0 = not a charge weapon).
void BotCombat_SetWeaponCharge(CPlayer* pPlayer, float flChargeTime);

// Whether the bot holds a main weapon. Unarmed, it keeps track of enemies but
// picks no target and does not fight (retail does not seek a fight without a gun).
void BotCombat_SetArmed(CPlayer* pPlayer, bool bArmed);
bool BotCombat_IsArmed(const CPlayer* pPlayer);
// Own shield and health fractions from script (cover choice).
void BotCombat_SetVitals(CPlayer* pPlayer, float flShieldFrac, float flHealthFrac);
// Any player's health fraction from script (human pity timer).
void BotCombat_SetPlayerHealth(CPlayer* pPlayer, float flHealthFrac);
// Holding a cover spot, out of the target's sight.
bool BotCombat_IsInCover(const CPlayer* pPlayer);
// Stay in the current cover at least this long (healing).
void BotCombat_HoldCover(CPlayer* pPlayer, float flSeconds);
// Last known spots of enemies this bot remembers within flRange.
int  BotCombat_GetThreats(int nSlot, Vector3D* pOut, int nMax, float flRange);

struct BotCombatFacts_s
{
	bool  m_bHasTarget;
	bool  m_bInFight;
	bool  m_bPursuing;
	bool  m_bHoldingFire;
	bool  m_bShortRangeWeapon;
	bool  m_bWeaponDown;     // no weapon in hand, or its magazine is empty
	float m_flTargetDist;
	float m_flSinceTarget;   // seconds since the bot last had any target
};
bool BotCombat_GetFacts(const CPlayer* pPlayer, BotCombatFacts_s& out);

#endif // BOT_COMBAT_H
