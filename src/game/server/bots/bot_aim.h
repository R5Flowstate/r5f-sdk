//=============================================================================//
//
// Purpose: Aim point, hit chance and view turning for server-driven bots.
//
//=============================================================================//
#ifndef BOT_AIM_H
#define BOT_AIM_H

class CPlayer;
class Vector3D;
class QAngle;

void BotAim_Reset(int nSlot);
void BotAim_ResetAll(void);

// Brain side, once per think while engaging.
void  BotAim_SetParams(int nSlot, float flDifficulty, float flShootRange, bool bPursuingLost);
// While on, every hit roll misses (human pity timer).
void  BotAim_SetHoldHits(int nSlot, bool bOn);
void  BotAim_SetEnabled(int nSlot, bool bOn);
bool  BotAim_IsEnabled(int nSlot);
float BotAim_GetAimDistance(int nSlot);
bool  BotAim_IsAimGoodEnough(int nSlot);

// Motor side, every frame the bot faces a player. Writes the look angles for
// this frame and reports whether the aim is close enough to shoot.
bool BotAim_Frame(CPlayer* pBot, int nSlot, CPlayer* pTarget, bool bHoldingFire, float dt, QAngle& ioLook);

// Eased turn toward a look goal, shared by aim and path looking.
void BotAim_Turn(int nSlot, const QAngle& want, float dt, QAngle& ioLook);

#endif // BOT_AIM_H
