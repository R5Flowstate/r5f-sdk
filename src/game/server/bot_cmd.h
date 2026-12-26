//=============================================================================//
//
// Purpose: Drives fake players with user commands: replay of a recorded input
// stream, or a synthesized program (look, move, strafe, waypoint).
//
//=============================================================================//
#ifndef BOT_CMD_H
#define BOT_CMD_H

class CPlayer;
class Vector3D;
class QAngle;
struct ScriptClassDescriptor_t;

// True when the bot consumed this server frame (the caller must not run the
// null command). False when the bot has no program.
bool BotCmd_RunFrame(CPlayer* pPlayer);

void BotCmd_OnRecordingFreed(int nRecordingId);

class CUserCmd;
// Per executed command; writes the replay trace when botcmd_trace armed it.
void BotCmd_OnCommandRan(CPlayer* pPlayer, const CUserCmd* pCmd);
void BotCmd_OnPlayerGone(int nSlot);
void BotCmd_LevelShutdown(void);

// Load-test program: strafe in place, track a player, hold the trigger when bFire.
void BotCmd_BenchArm(CPlayer* pPlayer, int nFaceEdict, bool bFire);
void BotCmd_BenchDisarm(CPlayer* pPlayer);
bool BotCmd_IsProgrammed(const CPlayer* pPlayer);

bool BotCmd_DriveMoveTo(CPlayer* pPlayer, const Vector3D& pos, float speedFrac, bool sprint);
bool BotCmd_DriveLook(CPlayer* pPlayer, const QAngle& ang);
bool BotCmd_DriveFacePlayer(CPlayer* pPlayer, int edict, float flAimDropZ);
// Turn to a world point and let the trigger fire at it (suppressive fire).
bool BotCmd_DriveFacePoint(CPlayer* pPlayer, const Vector3D& pos);
bool BotCmd_DriveTrigger(CPlayer* pPlayer, bool bOn);
bool BotCmd_DriveFireProfile(CPlayer* pPlayer, int mode, float shotInterval, float aimErrorDeg);
// Aim-model bots: trigger held for flHold seconds per volley, then flPause seconds released.
bool BotCmd_DriveFireWindow(CPlayer* pPlayer, float flHold, float flPause);
bool BotCmd_DriveStrafe(CPlayer* pPlayer, float halfWidth, bool bHard, float speedMult);
bool BotCmd_DriveStrafeTiming(CPlayer* pPlayer, float flWaitMin, float flWaitMax, bool bCrouch, float flCrouchTime);
bool BotCmd_DriveZoom(CPlayer* pPlayer, bool bOn);
bool BotCmd_DriveStrafeAdvance(CPlayer* pPlayer, float flForward);
bool BotCmd_DriveStop(CPlayer* pPlayer);
// Holds this look for flSeconds over any face target or path look.
bool BotCmd_DriveLookOverride(CPlayer* pPlayer, const QAngle& ang, float flSeconds);
bool BotCmd_IsHoldingFire(const CPlayer* pPlayer);
bool BotCmd_DrivePressButtons(CPlayer* pPlayer, int nButtons);
bool BotCmd_DriveHoldButtons(CPlayer* pPlayer, int nButtons, float flSeconds);
bool BotCmd_DriveDuck(CPlayer* pPlayer, bool bOn);
// Backpack slot 0..4 to select on the next command; false when the slot is out
// of range.
bool BotCmd_DriveSelectWeapon(CPlayer* pPlayer, int nSlot);

void BotCmd_RegisterPlayerFuncs(ScriptClassDescriptor_t* pPlayerStruct);

#endif // BOT_CMD_H
