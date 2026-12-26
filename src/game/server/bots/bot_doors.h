//=============================================================================//
//
// Purpose: Door handling for server-driven bots following a path.
//
//=============================================================================//
#ifndef BOT_DOORS_H
#define BOT_DOORS_H

class CPlayer;

void BotDoors_Reset(int nSlot);
void BotDoors_ResetAll(void);

// Called by path following each think while the bot walks a path.
void BotDoors_Think(CPlayer* pPlayer, int nSlot);

#endif // BOT_DOORS_H
