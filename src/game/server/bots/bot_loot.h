//=============================================================================//
//
// Purpose: Loot pickup for server-driven bots: walk up, look at it, use it.
//
//=============================================================================//
#ifndef BOT_LOOT_H
#define BOT_LOOT_H

class CPlayer;
class CBaseEntity;
class Vector3D;
struct SDKEntityHandle;

void BotLoot_Reset(int nSlot);
void BotLoot_ResetAll(void);

// Candidates the script knows about, refreshed as a whole.
void BotLoot_ClearPool(void);
void BotLoot_AddCandidate(CBaseEntity* pEnt, bool bBin);

// Nearest candidates within range this bot has not tried yet.
int  BotLoot_GetUnvisited(CPlayer* pPlayer, bool bBins, SDKEntityHandle* pOut, int nMax);
// Every candidate of one kind, nearest first, whatever this bot already tried.
int  BotLoot_GetAll(CPlayer* pPlayer, bool bBins, SDKEntityHandle* pOut, int nMax);

// Points of interest: a second, smaller pool with its own per-bot priority queue.
void BotLoot_ClearPoiPool(void);
void BotLoot_AddPoiCandidate(CBaseEntity* pEnt);
// Nearest points of interest, ascending distance, capped per bot.
int  BotLoot_GetUnvisitedPoi(CPlayer* pPlayer, SDKEntityHandle* pOut, int nMax);
// Fills the pools from the entity list once the level's entities exist.
void BotLoot_CacheEntities(void);

bool BotLoot_SetTarget(CPlayer* pPlayer, CBaseEntity* pLoot);
void BotLoot_ClearTarget(CPlayer* pPlayer);
// -1 not an autoplayer, 0 idle, 1 going to the loot, 2 using it.
int  BotLoot_GetStatus(CPlayer* pPlayer);
bool BotLoot_GetNavPos(CPlayer* pPlayer, Vector3D& out);
bool BotLoot_GetAimPos(CPlayer* pPlayer, Vector3D& out);

// Brain, every think while alive on foot. True while the handler owns the look.
bool BotLoot_Think(CPlayer* pPlayer);

#endif // BOT_LOOT_H
