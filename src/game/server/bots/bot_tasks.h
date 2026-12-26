//=============================================================================//
//
// Purpose: The autoplayer task queue. A bot's own objectives are the primary;
// anything that wants to interrupt it pushes a task with a priority, and the
// per-tick resolver decides what runs.
//
// The priority table, highest first (the script pushes these numbers):
//
//   255 self revive, follow-for-revive, urgent human revive
//    10 assist a teammate who acquired a target
//     9 revive a downed teammate
//     8 recover a banner
//     7 follow the leader to the safezone
//     6 heal with a consumable (no engine type: ours)
//     5 respawn beacon
//     4 Lifeline heal a teammate   3 Lifeline heal self
//     0 a generic objective (loot)
//
// A task with an equal or lower priority never takes the slot from the current
// one; the new task is queued instead, and the current one goes back to the
// queue with its life timer still running when a higher priority preempts it.
//
//=============================================================================//
#ifndef BOT_TASKS_H
#define BOT_TASKS_H

#include "mathlib/mathlib.h"

class CPlayer;

// Objective types, by the engine's own numbers: the masks that exempt a type
// from the drop rules and the Scripty ids key on them. Types no producer in this
// build pushes are left unnamed.
enum BotObjectiveType_t
{
	BOTOBJ_MOVE = 0,
	BOTOBJ_RESPAWN_BEACON = 11,
	BOTOBJ_REVIVE_FRIENDLY = 12,
	BOTOBJ_RECOVER_BANNER = 13,
	BOTOBJ_USE_HARVESTER = 14,
	BOTOBJ_USE_REPLICATOR = 15,
	BOTOBJ_FLYING_TARGET = 16,
	BOTOBJ_USE_VEHICLE = 17,
	BOTOBJ_LIFELINE_HEAL = 18,
	BOTOBJ_OPEN_LOOT_VAULT = 20,
	BOTOBJ_ASSIST_TEAMMATE = 23,
	BOTOBJ_FOLLOW_LEADER_SAFEZONE = 25,
	BOTOBJ_PING_COMMAND = 26,
	BOTOBJ_USE_SURVEY_BEACON = 27,
	BOTOBJ_USE_JUMP_PAD = 28,
	BOTOBJ_USE_XP_STATION = 29,
	BOTOBJ_USE_CHARGE_STATION = 30,
	BOTOBJ_USE_LOOT_MARVIN = 31,
	BOTOBJ_REVIVE_SELF = 32,
	BOTOBJ_TYPE_COUNT = 34
};

enum BotMoveMode_t
{
	BOTMOVE_AGGRESSIVE = 0,
	BOTMOVE_DEFENSIVE = 1,
	BOTMOVE_PASSIVE = 2,
	BOTMOVE_SURVIVAL = 3
};

enum BotObjectiveEvent_t
{
	BOTEV_TIME_THRESHOLD = 0,
	BOTEV_SUCCESS = 1,
	BOTEV_FAILURE = 2
};

// What a task carries into the queue.
struct BotObjective
{
	unsigned char m_Type;
	unsigned char m_Priority;
	unsigned char m_RuntimePriority;   // 0 primary, 1 secondary
	unsigned char m_Kind;              // interned name; -1 when the push gave none
	bool   m_bStarted;
	bool   m_bLifeRunning;
	bool   m_bDone;
	bool   m_bDoneOk;
	bool   m_bDoneRunning;
	bool   m_bTimeThresholdFired;
	bool   m_bAllowSecondaries;
	int    m_nMoveMode;
	int    m_nNavStatus;
	int    m_nResumeCount;
	unsigned int m_nRuntimeId;
	float  m_flLifeStart;
	float  m_flDoneStart;
	float  m_flTimeThreshold;
	float  m_flRadius;
	Vector3D m_vecObjectivePos;
	Vector3D m_vecNavPos;
};

void BotTasks_Reset(int nSlot);
void BotTasks_ResetAll(void);

// The per-tick resolver: expiry, the primary veto, the drop rules, the dequeue.
void BotTasks_Think(CPlayer* pPlayer);

// Pushes an objective. True when the task took the slot or joined the queue,
// false when it was refused (a duplicate, or no free slot).
bool BotTasks_Push(CPlayer* pPlayer, const char* pszKind, int nPriority, int nType,
	const Vector3D& vecPos, float flRadius, float flTimeThreshold);

// Wipes the current secondary and the whole queue. bTriggerDone reports every
// dropped objective as a success first.
void BotTasks_Clear(CPlayer* pPlayer, bool bTriggerDone);
// Installs the primary objective. An empty kind removes it.
void BotTasks_SetPrimary(CPlayer* pPlayer, const char* pszKind, const Vector3D& vecPos,
	float flTimeThreshold, bool bAllowSecondaries);
// Completes the objective in the slot (the secondary when one runs, else the
// primary) and fires its event.
void BotTasks_SetDone(CPlayer* pPlayer, bool bSuccess);

void BotTasks_SetMoveMode(CPlayer* pPlayer, int nMode);
// Move mode of the objective in the slot, -1 when there is none.
int  BotTasks_GetMoveMode(CPlayer* pPlayer);

int  BotTasks_GetTypeCount(CPlayer* pPlayer, int nType);
// Type of the objective in the slot (primary or secondary), -1 when none.
int  BotTasks_GetObjectiveType(CPlayer* pPlayer);
// Type of the current secondary task, -1 when none.
int  BotTasks_GetCurrentType(CPlayer* pPlayer);
bool BotTasks_InFlight(CPlayer* pPlayer, int nType);
bool BotTasks_KindInFlight(CPlayer* pPlayer, const char* pszKind);
// Drops the current secondary when it carries this type.
void BotTasks_Delete(CPlayer* pPlayer, int nType);
void BotTasks_FinishKind(CPlayer* pPlayer, const char* pszKind, bool bSuccess);
unsigned int BotTasks_GetObjectiveId(CPlayer* pPlayer);

// The squad leader, from script: the drop radius applies to a bot that is not
// leading.
void BotTasks_SetLeader(CPlayer* pPlayer, CPlayer* pLeader);
// Origin of that leader; false when this bot leads or has none.
bool BotTasks_GetLeaderPos(CPlayer* pPlayer, Vector3D& vecOut);

// Kind of the objective in the slot ("" when it has none).
const char* BotTasks_GetObjectiveKind(CPlayer* pPlayer);
// Position the objective in the slot was pushed with.
bool BotTasks_GetObjectivePos(CPlayer* pPlayer, Vector3D& vecOut);
// Event fired since the last call: a BotObjectiveEvent_t, -1 when none. The kind
// that fired it is BotTasks_GetEventKind.
int BotTasks_TakeEvent(CPlayer* pPlayer);
const char* BotTasks_GetEventKind(CPlayer* pPlayer);

// Respawn beacons this bot already tried: each one is used once per bot, for the
// rest of the match.
bool BotTasks_BeaconTried(CPlayer* pPlayer, const Vector3D& vecPos);
void BotTasks_MarkBeacon(CPlayer* pPlayer, const Vector3D& vecPos);

// The secondary generator window: true once per rolled 2..5 s (also restarted by
// every objective change), so a producer that has nothing event-driven to react
// to re-arms on the same cadence the engine used.
bool BotTasks_GenerateReady(CPlayer* pPlayer);

// Interact actions: the priority 1 and 2 objectives the interact module and the
// script push. False when the queue refused it.
bool BotTasks_PushInteract(CPlayer* pPlayer, const char* pszKind, int nPriority, int nType,
	const Vector3D& vecPos, float flRadius);

// The match found its winner: objective generation stops for the rest of it.
void BotTasks_SetWinnerDetermined(bool bDone);
bool BotTasks_WinnerDetermined(void);

#endif // BOT_TASKS_H
