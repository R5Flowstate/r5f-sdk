//=============================================================================//
//
// Purpose: Registry of server-driven bot players (autoplayers).
//
//=============================================================================//
#ifndef BOT_MANAGER_H
#define BOT_MANAGER_H

class CPlayer;

// True when this player is a fake client the bot system currently drives.
bool BotManager_IsAutoPlayer(const void* pEntity);
int  BotManager_GetAutoPlayerCount(void);
// True while this player slot holds a registered autoplayer.
bool BotManager_IsAutoPlayerSlot(int nSlot);

// Marks or clears a fake client as an autoplayer. Refuses human players.
bool BotManager_SetAutoPlayer(CPlayer* pPlayer, const bool bAutoPlayer);

void BotManager_Think(void);
void BotManager_LevelShutdown(void);

#endif // BOT_MANAGER_H
