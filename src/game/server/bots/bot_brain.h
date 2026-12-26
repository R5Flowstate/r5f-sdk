//=============================================================================//
//
// Purpose: Per-bot decision loop for server-driven bots.
//
//=============================================================================//
#ifndef BOT_BRAIN_H
#define BOT_BRAIN_H

class CPlayer;
class Vector3D;

// What stops a player (TRACE_MASK_PLAYERSOLID: solid, window, grate, moveable,
// player clip, monster). Floors and many walls carry no CONTENTS_SOLID at all:
// movement traces with SOLID alone found no floor anywhere and saw through walls.
static constexpr unsigned int BOT_MOVE_MASK = 0x201400B;

// World only, BOT_MOVE_MASK: nothing a player would bump into between the points.
bool BotBrain_MoveLineClear(const Vector3D& start, const Vector3D& end);

void BotBrain_Think(CPlayer* pPlayer);
void BotBrain_Reset(int nSlot);
void BotBrain_ResetAll(void);
// Slot the manager starts its next frame from: the one after the last bot that
// got a strategic think, so the per-frame call budget goes round every bot.
int  BotBrain_NextStartSlot(void);
bool BotBrain_GoTo(CPlayer* pPlayer, const Vector3D& pos);
bool BotBrain_SetGoal(CPlayer* pPlayer, const Vector3D& pos, float flArrive, int nFlags);
void BotBrain_ClearGoal(CPlayer* pPlayer);
void BotBrain_SetRoam(CPlayer* pPlayer, bool bRoam);
// The current ring from script: roaming squads rotate toward its center.
void BotBrain_SetRing(const Vector3D& center, float flRadius);
// The ring as last reported; false when the script has not reported one.
bool BotBrain_GetRing(Vector3D& center, float& flRadius);
// Something solid under this spot within a survivable drop of the bot's feet:
// an unstuck move never steps off a ledge into the void.
bool BotBrain_HasFloor(CPlayer* pPlayer, const Vector3D& pos);
int  BotBrain_GetGoalState(CPlayer* pPlayer);
void BotBrain_LookAt(CPlayer* pPlayer, const Vector3D& pos, float flSeconds);

// A primary objective handed in by script: action 0 walks to the point, any other
// value also presses that input action there.
bool BotBrain_GiveScriptObjective(CPlayer* pPlayer, int nAction, const Vector3D& pos);
// True while that objective owns the legs (standing on the point, pressing).
bool BotBrain_ScriptObjectiveThink(CPlayer* pPlayer);
void BotBrain_ClearScriptObjective(int nSlot);

#endif // BOT_BRAIN_H
