//=============================================================================//
//
// Purpose: Tactical and ultimate ability use for server-driven bots.
//
//=============================================================================//
#ifndef BOT_ABILITIES_H
#define BOT_ABILITIES_H

class CPlayer;

void BotAbilities_Reset(int nSlot);
void BotAbilities_ResetAll(void);

// Script, each strategic think: the player setfile (picks the handler) and
// the facts the handlers read that live in script.
void BotAbilities_SetState(CPlayer* pPlayer, const char* pszSetFile, bool bTacReady, bool bUltReady,
	float flShieldFrac, float flHealthFrac, bool bSafeZone, bool bHumanMateHurt);
void BotAbilities_SetEnabled(CPlayer* pPlayer, bool bOn);

// Brain, every think while alive on foot.
void BotAbilities_Think(CPlayer* pPlayer);

// Hurt by a player: a Crypto flying its drone returns to its body.
void BotAbilities_OnDamaged(CPlayer* pPlayer);
// Dead or downed: forget any ability in progress.
void BotAbilities_OnDeath(int nSlot);
// True while an ability drives the player (Crypto drone): the body stays put.
bool BotAbilities_HoldsBody(int nSlot);

#endif // BOT_ABILITIES_H
