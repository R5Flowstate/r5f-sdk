//=============================================================================//
//
// Purpose: Map interactables for server-driven bots: survey beacons, charge
// pylons, XP stations, harvesters, replicators, loot vaults, Marvins, loot
// drones, jump pads and hover vehicles.
//
// The script owns the candidate pool and the per-bot eligibility: it is the
// only side that can ask the game whether a player may use an entity, and it
// knows the script names and the offsets each use prompt lands at. This module
// owns the query timers, the arming delays, the distance / ring / visited
// gates, the approach, the use input, and the observation that the use landed.
//
// An action that decides to run pushes one objective into the task queue at the
// priority the engine used for it, and drives the bot only while that objective
// is the one running: the queue, not this module, decides whether the bot goes.
//
//=============================================================================//
#ifndef BOT_INTERACT_H
#define BOT_INTERACT_H

class CPlayer;
class CBaseEntity;
class Vector3D;

// Kinds, in the order the actions run. The numbers are the script's
// eAPInteractKind and must stay in step with it.
enum BotInteractKind_t : int
{
	BOTINT_SURVEY_ENEMY = 0,
	BOTINT_SURVEY_NEXTZONE,
	BOTINT_CHARGE_PYLON,
	BOTINT_XP_STATION,
	BOTINT_HARVESTER,
	BOTINT_REPLICATOR,
	BOTINT_LOOT_VAULT,
	BOTINT_MARVIN,
	BOTINT_LOOT_DRONE,
	BOTINT_JUMP_PAD,
	BOTINT_VEHICLE,
	BOTINT_KIND_COUNT
};

void BotInteract_Reset(int nSlot);
void BotInteract_ResetAll(void);

// Candidate pool, refreshed whole by the script, one kind at a time. The two
// positions are what the action needs: the spot the bot stands on and the spot
// it looks at, both worked out once so the entity transform is never sampled
// mid-approach.
void BotInteract_ClearPool(int nKind);
void BotInteract_AddCandidate(int nKind, CBaseEntity* pEnt, const Vector3D& vecNav, const Vector3D& vecAim);
int  BotInteract_GetPoolCount(int nKind);

// Per-bot, per-kind veto from the script: a use the game would refuse is never
// approached. A veto that arrives while this bot is using an entity of that
// kind is the confirmation that the use landed.
void BotInteract_SetEligible(CPlayer* pPlayer, int nKind, bool bEligible);

// Ring the gates test. The current ring comes from the brain; this one is the
// ring the map is closing toward.
void BotInteract_SetNextRing(const Vector3D& vecCenter, float flRadius);

// -1 not an autoplayer, 0 idle, 1 going, 2 using, 3 done, 4 gave up.
int  BotInteract_GetStatus(CPlayer* pPlayer);
// Kind the status refers to, -1 when none.
int  BotInteract_GetKind(CPlayer* pPlayer);
// Force a target: the entity must be in that kind's pool.
bool BotInteract_SetTarget(CPlayer* pPlayer, int nKind, CBaseEntity* pEnt);
void BotInteract_ClearTarget(CPlayer* pPlayer);
// The entity the running objective is about, null when there is none.
CBaseEntity* BotInteract_GetTarget(CPlayer* pPlayer);
// The script saw the use land (the game's own per-entity state says so).
void BotInteract_Confirm(CPlayer* pPlayer);
// Numbers of the running objective, 0 when there is none.
float BotInteract_GetStartRadius(CPlayer* pPlayer);
float BotInteract_GetHoldTime(CPlayer* pPlayer);

// The per-tick action set. True while the handler owns the legs.
bool BotInteract_Think(CPlayer* pPlayer);

#endif // BOT_INTERACT_H
