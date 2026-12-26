//=============================================================================//
//
// Purpose: DEDI aim trainer strafe tracker. Feeds the shared strafe classifier
// from every usercmd and every frame for players a script enabled it for, in
// challenge and freeplay runs alike.
//
//=============================================================================//
#ifndef AIMTRAINER_STRAFE_SERVER_H
#define AIMTRAINER_STRAFE_SERVER_H

class CPlayer;
class CUserCmd;
struct ScriptClassDescriptor_t;

void AimTStrafe_PostRunCommand(CPlayer* pPlayer, const CUserCmd* pCmd);
void AimTStrafe_Frame(void);
void AimTStrafe_LevelShutdown(void);
// True while this player has a tracker running; the run record samples targets every frame then.
bool AimTStrafe_IsTracking(const void* pPlayer);

void AimTStrafe_RegisterPlayerFuncs(ScriptClassDescriptor_t* pPlayerStruct);

#endif // AIMTRAINER_STRAFE_SERVER_H
