//=============================================================================//
//
// Purpose: Drives fake players with user commands: replay of a recorded input
// stream, or a synthesized program (look, move, strafe, waypoint).
//
//=============================================================================//
#include "core/stdafx.h"
#include "core/logdef.h"
#include "tier0/dbg.h"
#include "tier1/cvar.h"
#include "mathlib/mathlib.h"
#include "common/protocol.h"
#include "vscript/vscript.h"
#include "vscript/languages/squirrel_re/include/sqvm.h"
#include "game/shared/vscript_gamedll_defs.h"
#include "vscript/languages/squirrel_re/vsquirrel.h"
#include "public/vscript/ivscript.h"
#include "game/shared/shareddefs.h"
#include "public/game/shared/in_buttons.h"
#include "game/server/player.h"
#include "game/server/util_server.h"
#include "engine/server/server.h"
#include "engine/client/client.h"
#include "game/server/movehelper_server.h"
#include "game/server/command_redirect.h"
#include "game/server/vscript_server_natives.h"
#include "game/shared/sdk_entity_state.h"
#include "game/server/cmd_recorder.h"
#include "bot_cmd.h"
#include "game/server/bots/bot_aim.h"
#include "game/server/bots/bot_brain.h"
#include "bot_buttons.h"
#include "game/shared/usercmd.h"

static ConVar botcmd_diag("botcmd_diag", "0", FCVAR_DEVELOPMENTONLY,
	"Log bot command feed: batches, queue fallbacks, loop wraps.");
static ConVar botcmd_trace("botcmd_trace", "0", FCVAR_DEVELOPMENTONLY,
	"Write one CSV row per executed command of a recording's first replay pass "
	"(platform/logs/botcmd_trace_*.csv) for comparing runs across tick rates.");
static ConVar botcmd_max_batch("botcmd_max_batch", "24", FCVAR_RELEASE,
	"Most commands handed to one bot per server frame.", true, 1.f, true, 48.f);
static ConVar botcmd_program_substeps("botcmd_program_substeps", "0", FCVAR_RELEASE,
	"Commands a program bot runs per server frame; 0 = one per 1/120 s of frame like a human "
	"client (6 at 20 Hz, 1 at 120 Hz), or one per 1/60 s when commands run on the frame thread alone.",
	true, 0.f, true, 16.f);
static ConVar botcmd_fire_bursts("botcmd_fire_bursts", "1", FCVAR_RELEASE,
	"Program bots on automatic weapons fire in bursts of 0.6-2 s with 40-160 ms releases like a player; "
	"0 = hold the trigger without letting go (bots armed together then fire every shot on the same tick).");
// The engine only acts on use (doors, loot bins, ziplines) for commands that
// come through the player command queue: run directly, a bot's held IN_USE is
// seen by script but never opens anything.
static ConVar botcmd_use_queue("botcmd_use_queue", "1", FCVAR_RELEASE,
	"1 = feed bot commands through the player command queue like a network client (needed for use: doors, bins, ziplines); "
	"0 = run them directly the way the engine runs bot null commands.");

enum BotCmdMode_t
{
	BOTCMD_NONE = 0,
	BOTCMD_PLAYBACK,
	BOTCMD_PROGRAM
};

enum BotMoveMode_t
{
	BOTMOVE_NONE = 0,
	BOTMOVE_CONSTANT,
	BOTMOVE_TO,
	BOTMOVE_STRAFE
};

struct BotProgram_s
{
	int      m_nMoveMode;
	bool     m_bFaceTarget;
	int      m_nFaceEdict;
	bool     m_bFacePoint;     // native brain: aim at m_vecFacePoint, trigger allowed
	Vector3D m_vecFacePoint;
	float    m_flAimDropZ;
	QAngle   m_angLook;
	bool     m_bLookGoal;      // native brain: turn toward m_angLookGoal at the turn-rate cap
	QAngle   m_angLookGoal;
	float    m_flForward;
	float    m_flSide;
	int      m_nButtons;
	Vector3D m_vecMoveTo;
	float    m_flMoveSpeedFrac;
	bool     m_bSprint;
	Vector3D m_vecStrafeAnchor;
	float    m_flStrafeHalfWidth;
	int      m_nLastStrafeSide;
	bool     m_bStrafeHard;
	float    m_flStrafeWaitMin;
	float    m_flStrafeWaitMax;
	bool     m_bStrafeTimingSet; // script chose the leg times; BotCmd_Strafe keeps them
	float    m_flStrafeCrouchTime; // seconds a crouched leg is held; 0 keeps the leg time
	float    m_flStrafeSpeedMult;
	int      m_nLegSide;        // -1 left, 0 hold, +1 right
	float    m_flLegForward;    // -1..1, depth steps
	bool     m_bLegCrouch;
	int      m_nStrafeCrouch;   // BotStrafeCrouch_t
	float    m_flLegEnd;        // curTime when this leg ends
	int      m_nLegsQueued;     // pending ADAD burst legs
	int      m_nFlipStreak;
	Vector3D m_vecOscOrigin;
	Vector3D m_vecLegStart;
	float    m_flLegStartTime;
	bool     m_bTrigger;        // script wants the gun firing (LOS, ammo, target alive)
	int      m_nFireMode;       // BotFireMode_t
	float    m_flShotInterval;  // seconds between trigger pulls for tap and burst modes
	float    m_flNextPull;
	bool     m_bPullHeld;
	float    m_flAimErrorDeg;
	QAngle   m_angAimErr;
	QAngle   m_angAimErrGoal;
	float    m_flAimErrNext;
	int      m_nOneShotButtons;
	int      m_nWeaponSelect;   // backpack slot + 1 for one command, 0 = none
	bool     m_bBurstReleased;  // hold mode: trigger let go between bursts
	float    m_flBurstEnd;
	int      m_nHoldButtons;
	float    m_flHoldUntil;
	bool     m_bDuck;
	bool     m_bHoldingFire;    // trigger was down on the last command
	bool     m_bAimGood;        // aim model: close enough to the target to shoot
	float    m_flFireHold;      // aim model: seconds the trigger stays down per volley
	float    m_flFirePause;     // aim model: seconds between volleys
	float    m_flHoldEnd;
	float    m_flPauseEnd;
	bool     m_bZoom;
	float    m_flStrafeAdvance; // -1..1 forward push added to strafe legs
	QAngle   m_angOverride;
	float    m_flOverrideUntil;
};

enum BotFireMode_t
{
	BOTFIRE_HOLD = 0,   // automatic: hold the trigger
	BOTFIRE_TAP,        // semi-auto: one pull per shot
	BOTFIRE_BURST       // burst weapons: one pull per burst
};

// Zero is the memset default, so a fresh program keeps the brain's own mix.
enum BotStrafeCrouch_t
{
	BOTCROUCH_BRAIN = 0, // hard brain crouches on some legs, easy never
	BOTCROUCH_OFF,
	BOTCROUCH_ON         // both brains mix crouched legs in
};

static constexpr int BOTCMD_EASY_CROUCH_PCT = 25;

struct BotCmdState_s
{
	int      m_nMode;
	SDKEntityHandle m_hOwner;
	int      m_nRecordingId;
	int      m_nCursor;
	float    m_flCursorTime;   // recorded-timeline seconds already due
	float    m_flAccum;        // recorded-timeline seconds already emitted
	bool     m_bLoop;
	float    m_flRate;
	int      m_nLoops;
	int      m_nNextCmdNumber; // never reset: intake dedupes by strictly increasing number
	bool     m_bQueueFallbackLogged;
	float    m_flUseHeldSince;  // IN_USE held continuously since, 0 = released
	float    m_flStatWall;
	int      m_nStatCmds;
	float    m_flStatFt;
	int      m_nStatFrames;
	Vector3D m_vecStatOrigin;
	FILE*    m_pTrace;
	int      m_nTraceIndex;
	BotProgram_s m_Prog;
};

static BotCmdState_s s_bots[MAX_PLAYERS];
static bool s_bInited = false;

// Full stick. The S3 movement code reads forwardmove/sidemove as -1..1 (Valve's
// 450 saturated both axes, so every move snapped to one of 8 directions).
static constexpr float BOTCMD_MAX_MOVE = 1.0f;
static constexpr float BOTCMD_ARRIVE_DIST = 3.9370098f; // 0.1 m
static constexpr float BOTCMD_MAX_TURN_DEG_PER_SEC = 720.0f;
static constexpr float BOTCMD_FIRE_CONE_DEG = 12.0f;
static constexpr float BOTCMD_AIM_ERR_APPROACH = 6.0f;
static constexpr float BOTCMD_TAP_SLACK_MIN = 1.0f;
static constexpr float BOTCMD_TAP_SLACK_MAX = 1.35f;
static constexpr float BOTCMD_HUMAN_CMD_RATE = 120.0f;
// Without the command workers every bot command is frame-thread time: 60 bots at
// 120 commands a second do not fit a 20 Hz tick.
static constexpr float BOTCMD_SERIAL_CMD_RATE = 60.0f;
static constexpr float BOTCMD_FACE_POINT_TOL_DEG = 3.0f;
static constexpr float BOTCMD_USE_LONG_AFTER = 0.4f;     // a door press is 0.25 s
static constexpr float BOTCMD_STRAFE_FLOOR_PROBE = 118.11029f; // 3 m

static void BotCmd_EnsureInit(void)
{
	if (s_bInited)
		return;
	s_bInited = true;
	memset(s_bots, 0, sizeof(s_bots));
}

static int BotCmd_SlotOf(const CPlayer* pPlayer)
{
	if (!pPlayer)
		return -1;
	const int nSlot = static_cast<int>(pPlayer->GetEdict()) - 1;
	if (nSlot < 0 || nSlot >= MAX_PLAYERS)
		return -1;
	return nSlot;
}

static CPlayer* BotCmd_LivePlayerByEdict(int nEdict)
{
	if (!g_pServer || nEdict < 1 || nEdict > MAX_PLAYERS)
		return nullptr;
	const CClient* const pClient = g_pServer->GetClient(nEdict - 1);
	if (!pClient || !pClient->IsActive())
		return nullptr;
	CPlayer* const pPlayer = UTIL_PlayerByIndex(pClient->GetHandle());
	if (!pPlayer || pPlayer->GetEdict() != static_cast<edict_t>(nEdict))
		return nullptr;
	if (!ServerScript_EntityIsPlayer(pPlayer))
		return nullptr;
	return pPlayer;
}

static void BotCmd_BindOwner(BotCmdState_s& st, CPlayer* pPlayer)
{
	st.m_hOwner = pPlayer ? SDKEntityState_GetHandle(pPlayer) : SDKEntityHandle();
}

static int s_nReapTick = -1;

static void BotCmd_ReapDeadSlots(void)
{
	if (!s_bInited || !g_pServer)
		return;
	if (gpGlobals && gpGlobals->tickCount == s_nReapTick)
		return;
	if (gpGlobals)
		s_nReapTick = gpGlobals->tickCount;
	for (int i = 0; i < MAX_PLAYERS; ++i)
	{
		BotCmdState_s& st = s_bots[i];
		if (st.m_nMode == BOTCMD_NONE)
			continue;
		const CClient* const pClient = g_pServer->GetClient(i);
		if (!pClient || !pClient->IsActive() || !pClient->IsFakeClient())
		{
			BotCmd_OnPlayerGone(i);
			continue;
		}
		CPlayer* const pPlayer = UTIL_PlayerByIndex(pClient->GetHandle());
		if (!pPlayer || !ServerScript_EntityIsPlayer(pPlayer)
			|| pPlayer->GetEdict() != static_cast<edict_t>(i + 1)
			|| (st.m_hOwner.IsValid() && SDKEntityState_GetHandle(pPlayer) != st.m_hOwner))
		{
			BotCmd_OnPlayerGone(i);
		}
	}
}

static void BotCmd_CloseTrace(BotCmdState_s& st)
{
	if (st.m_pTrace)
	{
		fclose(st.m_pTrace);
		st.m_pTrace = nullptr;
	}
}

static void BotCmd_OpenTrace(BotCmdState_s& st, const int nSlot)
{
	BotCmd_CloseTrace(st);
	if (!botcmd_trace.GetBool())
		return;

	const int nHz = (TICK_INTERVAL > 0.0f) ? static_cast<int>(1.0f / TICK_INTERVAL + 0.5f) : 0;
	char szPath[MAX_PATH];
	V_snprintf(szPath, sizeof(szPath), "platform/logs/botcmd_trace_rec%d_slot%d_%dhz.csv",
		st.m_nRecordingId, nSlot, nHz);

	if (fopen_s(&st.m_pTrace, szPath, "w") != 0 || !st.m_pTrace)
	{
		Warning(eDLL_T::SERVER, "[BOTCMD] could not open trace '%s'\n", szPath);
		st.m_pTrace = nullptr;
		return;
	}

	st.m_nTraceIndex = 0;
	fprintf(st.m_pTrace, "index,frametime,x,y,z,vx,vy,vz,onground,buttons\n");
	Msg(eDLL_T::SERVER, "[BOTCMD] tracing recording %d at %d Hz -> %s\n", st.m_nRecordingId, nHz, szPath);
}

static void BotCmd_StopState(BotCmdState_s& st)
{
	BotCmd_CloseTrace(st);
	st.m_flStatWall = 0.0f;
	st.m_nStatCmds = 0;
	st.m_flStatFt = 0.0f;
	st.m_nStatFrames = 0;
	st.m_nMode = BOTCMD_NONE;
	st.m_hOwner = SDKEntityHandle();
	st.m_nRecordingId = -1;
	st.m_nCursor = 0;
	st.m_flCursorTime = 0.0f;
	st.m_flAccum = 0.0f;
	st.m_nLoops = 0;
}

static void BotCmd_StampCommon(BotCmdState_s& st, CUserCmd* pCmd, float flCommandTime)
{
	pCmd->command_number = ++st.m_nNextCmdNumber;
	pCmd->tick_count = gpGlobals->tickCount;
	pCmd->command_time = flCommandTime;
	pCmd->randomseed = st.m_nNextCmdNumber;
	memset(pCmd->m_pingCommands, 0, sizeof(pCmd->m_pingCommands));
}

//-----------------------------------------------------------------------------
// Direct run, used only when the bot has no command queue to feed.
//-----------------------------------------------------------------------------
static void BotCmd_RunDirect(CPlayer* pPlayer, CUserCmd* pCmds, int nCount)
{
	IMoveHelper* const pMover = MoveHelperServer();
	if (!pMover)
		return;

	const float flOldFrameTime = gpGlobals->frameTime;
	const float flOldCurTime = gpGlobals->curTime;

	// Same shape as the engine's bot null command: the clock is the server
	// clock, the time base follows it, only the frametime is the command's.
	float flTotal = 0.0f;
	for (int i = 0; i < nCount; ++i)
		flTotal += pCmds[i].frametime;
	float flClock = flOldCurTime - flTotal;

	pMover->SetHost(pPlayer);
	for (int i = 0; i < nCount; ++i)
	{
		CUserCmd* const cmd = &pCmds[i];
		flClock += cmd->frametime;
		gpGlobals->frameTime = cmd->frametime;
		gpGlobals->curTime = flClock;
		cmd->command_time = flClock;
		pPlayer->SetTimeBase(flClock);
		pPlayer->PlayerRunCommand(cmd, pMover);
		pPlayer->SetLastUserCommand(cmd);
	}
	pMover->SetHost(nullptr);

	gpGlobals->frameTime = flOldFrameTime;
	gpGlobals->curTime = flOldCurTime;
}

static void BotCmd_Deliver(CPlayer* pPlayer, BotCmdState_s& st, CUserCmd* pCmds, int nCount)
{
	if (nCount <= 0)
		return;

	if (botcmd_use_queue.GetBool() && pPlayer->Cmdq_QueuedCommandCount() >= 0)
	{
		// Packet order: newest command first. The intake walks the array from
		// the end and drops any command numbered at or below the last one it
		// queued, so an oldest-first batch would queue only its newest command.
		CUserCmd packet[48];
		const int nPacket = Min(nCount, static_cast<int>(sizeof(packet) / sizeof(packet[0])));
		for (int i = 0; i < nPacket; ++i)
			packet[i] = pCmds[nCount - 1 - i];
		pPlayer->ProcessUserCmds(packet, nPacket, nPacket, 0, false);
		return;
	}

	if (!botcmd_use_queue.GetBool())
	{
		BotCmd_RunDirect(pPlayer, pCmds, nCount);
		return;
	}

	if (!st.m_bQueueFallbackLogged)
	{
		st.m_bQueueFallbackLogged = true;
		Warning(eDLL_T::SERVER, "[BOTCMD] slot %d has no command queue, running commands directly\n",
			BotCmd_SlotOf(pPlayer));
	}
	BotCmd_RunDirect(pPlayer, pCmds, nCount);
}

//-----------------------------------------------------------------------------
// Playback
//-----------------------------------------------------------------------------
static bool BotCmd_FramePlayback(CPlayer* pPlayer, BotCmdState_s& st)
{
	const CmdRecording_s* const rec = CmdRecorder_Get(st.m_nRecordingId);
	if (!rec || rec->m_nCount <= 0)
	{
		BotCmd_StopState(st);
		return false;
	}

	const int nMaxBatch = botcmd_max_batch.GetInt();
	CUserCmd batch[48];
	int nBatch = 0;

	st.m_flCursorTime += gpGlobals->frameTime * st.m_flRate;

	while (st.m_nCursor < rec->m_nCount && nBatch < nMaxBatch)
	{
		const CUserCmd& src = rec->m_pCmds[st.m_nCursor];
		const float flEnd = st.m_flAccum + src.frametime;
		if (flEnd > st.m_flCursorTime)
			break;

		CUserCmd* const dst = &batch[nBatch++];
		memcpy(dst, &src, sizeof(CUserCmd));
		dst->frametime = src.frametime * st.m_flRate;

		st.m_flAccum = flEnd;
		++st.m_nCursor;
	}

	for (int i = 0; i < nBatch; ++i)
		ClampUserCmd(&batch[i]);

	// The drain only runs commands whose time has arrived. Stamp the batch
	// like a client packet: the newest command lands on the server clock,
	// the older ones trail it by their frametimes.
	float flTrail = 0.0f;
	for (int i = nBatch - 1; i >= 0; --i)
	{
		flTrail += batch[i].frametime;
	}
	for (int i = 0; i < nBatch; ++i)
	{
		flTrail -= batch[i].frametime;
		BotCmd_StampCommon(st, &batch[i], gpGlobals->curTime - flTrail);
	}

	BotCmd_Deliver(pPlayer, st, batch, nBatch);

	{
		float flFt = 0.0f;
		for (int i = 0; i < nBatch; ++i)
			flFt += batch[i].frametime;
		st.m_nStatCmds += nBatch;
		st.m_flStatFt += flFt;
		++st.m_nStatFrames;
		const float flNow = gpGlobals->curTime;
		if (st.m_flStatWall == 0.0f)
		{
			st.m_flStatWall = flNow;
			st.m_vecStatOrigin = pPlayer->Diag_AbsOrigin();
		}
		else if (flNow - st.m_flStatWall >= 1.0f)
		{
			const Vector3D& org = pPlayer->Diag_AbsOrigin();
			const float dx = org.x - st.m_vecStatOrigin.x, dy = org.y - st.m_vecStatOrigin.y;
			Msg(eDLL_T::SERVER,
				"[BOTCMD] slot %d 1s: frames=%d cmds=%d cmdTime=%.3f wall=%.3f moved=%.1f cursor=%d/%d rate=%.2f\n",
				BotCmd_SlotOf(pPlayer), st.m_nStatFrames, st.m_nStatCmds, st.m_flStatFt, flNow - st.m_flStatWall,
				sqrtf(dx * dx + dy * dy), st.m_nCursor, rec->m_nCount, st.m_flRate);
			st.m_flStatWall = flNow;
			st.m_nStatCmds = 0;
			st.m_flStatFt = 0.0f;
			st.m_nStatFrames = 0;
			st.m_vecStatOrigin = org;
		}
	}

	if (st.m_nCursor >= rec->m_nCount)
	{
		if (!st.m_bLoop)
		{
			if (botcmd_diag.GetBool())
				Msg(eDLL_T::SERVER, "[BOTCMD] slot %d finished recording %d\n", BotCmd_SlotOf(pPlayer), st.m_nRecordingId);
			BotCmd_StopState(st);
			return true;
		}

		++st.m_nLoops;
		BotCmd_CloseTrace(st);
		st.m_nCursor = 0;
		st.m_flAccum = 0.0f;
		st.m_flCursorTime = 0.0f;
		if (botcmd_diag.GetBool())
			Msg(eDLL_T::SERVER, "[BOTCMD] slot %d loop %d\n", BotCmd_SlotOf(pPlayer), st.m_nLoops);
	}

	return true;
}

//-----------------------------------------------------------------------------
// Program
//-----------------------------------------------------------------------------
static float BotCmd_AngleDiff(float a, float b)
{
	float d = fmodf(a - b, 360.0f);
	if (d > 180.0f) d -= 360.0f;
	if (d < -180.0f) d += 360.0f;
	return d;
}

static void BotCmd_ProgramLook(CPlayer* pPlayer, BotProgram_s& prog, float dt)
{
	const int nSlot = BotCmd_SlotOf(pPlayer);
	const bool bAimModel = BotAim_IsEnabled(nSlot);
	if (prog.m_flOverrideUntil > 0.0f && gpGlobals && gpGlobals->curTime < prog.m_flOverrideUntil)
	{
		if (bAimModel)
			BotAim_Turn(nSlot, prog.m_angOverride, dt, prog.m_angLook);
		else
			prog.m_angLook = prog.m_angOverride;
		return;
	}
	if (prog.m_bFacePoint)
	{
		Vector3D vecEye;
		if (!pPlayer->EyePosition(&vecEye))
			return;
		const Vector3D d = prog.m_vecFacePoint - vecEye;
		const float flDist2D = sqrtf(d.x * d.x + d.y * d.y);
		const QAngle want(-RAD2DEG(atan2f(d.z, Max(flDist2D, 1.0f))), RAD2DEG(atan2f(d.y, d.x)), 0.0f);
		if (bAimModel)
			BotAim_Turn(nSlot, want, dt, prog.m_angLook);
		else
			prog.m_angLook = want;
		prog.m_bAimGood = fabsf(BotCmd_AngleDiff(want.y, prog.m_angLook.y)) < BOTCMD_FACE_POINT_TOL_DEG
			&& fabsf(BotCmd_AngleDiff(want.x, prog.m_angLook.x)) < BOTCMD_FACE_POINT_TOL_DEG;
		return;
	}
	if (!prog.m_bFaceTarget)
	{
		if (prog.m_bLookGoal && bAimModel)
		{
			BotAim_Turn(nSlot, prog.m_angLookGoal, dt, prog.m_angLook);
		}
		else if (prog.m_bLookGoal)
		{
			const float flStep = BOTCMD_MAX_TURN_DEG_PER_SEC * Max(dt, 0.0f);
			prog.m_angLook.y = AngleNormalize(prog.m_angLook.y
				+ Clamp(BotCmd_AngleDiff(prog.m_angLookGoal.y, prog.m_angLook.y), -flStep, flStep));
			prog.m_angLook.x = Clamp(prog.m_angLook.x
				+ Clamp(BotCmd_AngleDiff(prog.m_angLookGoal.x, prog.m_angLook.x), -flStep, flStep), -89.0f, 89.0f);
			prog.m_angLook.z = 0.0f;
		}
		return;
	}

	CPlayer* const pTarget = BotCmd_LivePlayerByEdict(prog.m_nFaceEdict);
	if (!pTarget || pTarget == pPlayer)
	{
		prog.m_bFaceTarget = false;
		return;
	}

	if (bAimModel)
	{
		prog.m_bAimGood = BotAim_Frame(pPlayer, nSlot, pTarget, prog.m_bHoldingFire, dt, prog.m_angLook);
		return;
	}

	Vector3D vecEye;
	pPlayer->EyePosition(&vecEye);
	Vector3D vecTarget;
	pTarget->EyePosition(&vecTarget);
	vecTarget.z -= prog.m_flAimDropZ;

	const Vector3D d(vecTarget.x - vecEye.x, vecTarget.y - vecEye.y, vecTarget.z - vecEye.z);
	const float flDist2D = sqrtf(d.x * d.x + d.y * d.y);
	if (flDist2D < 1.0f && fabsf(d.z) < 1.0f)
		return;

	const float flWantYaw = RAD2DEG(atan2f(d.y, d.x));
	const float flWantPitch = -RAD2DEG(atan2f(d.z, flDist2D));

	const float flMaxStep = BOTCMD_MAX_TURN_DEG_PER_SEC * Max(dt, 0.0f);
	const float dy = Clamp(BotCmd_AngleDiff(flWantYaw, prog.m_angLook.y), -flMaxStep, flMaxStep);
	const float dp = Clamp(BotCmd_AngleDiff(flWantPitch, prog.m_angLook.x), -flMaxStep, flMaxStep);

	prog.m_angLook.y = AngleNormalize(prog.m_angLook.y + dy);
	prog.m_angLook.x = Clamp(prog.m_angLook.x + dp, -89.0f, 89.0f);
	prog.m_angLook.z = 0.0f;
}

static void BotCmd_WorldDirToMove(float flYawDeg, float dx, float dy, float& flForward, float& flSide)
{
	if (!IsFinite(flYawDeg) || !IsFinite(dx) || !IsFinite(dy))
	{
		flForward = 0.0f;
		flSide = 0.0f;
		return;
	}

	const float yaw = DEG2RAD(flYawDeg);
	const float fx = cosf(yaw), fy = sinf(yaw);
	const float rx = sinf(yaw), ry = -cosf(yaw);
	flForward = dx * fx + dy * fy;
	flSide = dx * rx + dy * ry;
}

static float BotCmd_Rand(float lo, float hi)
{
	return lo + (hi - lo) * (static_cast<float>(rand() % 10000) / 10000.0f);
}

// Tempo: weighted slow / normal / fast / spike, scaled by the Lab speed slider.
// Lane check along the bot's right axis; a leg that would leave the lane
// turns around instead.
static float BotCmd_StrafeOffset(const CPlayer* pPlayer, const BotProgram_s& prog)
{
	const Vector3D& org = pPlayer->Diag_AbsOrigin();
	const float yaw = DEG2RAD(prog.m_angLook.y);
	const float rx = sinf(yaw), ry = -cosf(yaw);
	return (org.x - prog.m_vecStrafeAnchor.x) * rx + (org.y - prog.m_vecStrafeAnchor.y) * ry;
}

static int BotCmd_StrafeOpenSide(const CPlayer* pPlayer, const BotProgram_s& prog, int want)
{
	if (BotCmd_StrafeOffset(pPlayer, prog) * want > prog.m_flStrafeHalfWidth)
		return -want;
	return want;
}

// A leg is far shorter than the lane, so the side only flips at the lane
// edge (or on a small random early flip); otherwise the width never binds.
static int BotCmd_StrafeNextSide(const CPlayer* pPlayer, const BotProgram_s& prog, int lastSide, bool blocked)
{
	if (blocked)
		return -lastSide;
	const float off = BotCmd_StrafeOffset(pPlayer, prog);
	const float edge = Max(prog.m_flStrafeHalfWidth - 24.0f, 8.0f);
	if (off * lastSide >= edge)
		return -lastSide;
	if ((rand() % 100) < 15)
		return -lastSide;
	return lastSide;
}

// Floor where this leg would take the bot (about 3 m out): a strafe at a cliff
// edge never walks off it.
static bool BotCmd_StrafeLegHasFloor(const CPlayer* pPlayer, const BotProgram_s& prog, int side, float forward)
{
	if (side == 0 && forward == 0.0f)
		return true;
	const float yaw = DEG2RAD(prog.m_angLook.y);
	float dx = cosf(yaw) * forward + sinf(yaw) * static_cast<float>(side);
	float dy = sinf(yaw) * forward - cosf(yaw) * static_cast<float>(side);
	const float len = sqrtf(dx * dx + dy * dy);
	if (len < 0.001f)
		return true;
	const Vector3D& org = pPlayer->Diag_AbsOrigin();
	const Vector3D probe(org.x + dx / len * BOTCMD_STRAFE_FLOOR_PROBE, org.y + dy / len * BOTCMD_STRAFE_FLOOR_PROBE, org.z);
	return BotBrain_HasFloor(const_cast<CPlayer*>(pPlayer), probe);
}

static void BotCmd_StrafeSetLeg(BotProgram_s& prog, const CPlayer* pPlayer, int side, float forward, float dur, bool crouch)
{
	if (!BotCmd_StrafeLegHasFloor(pPlayer, prog, side, forward))
	{
		if (BotCmd_StrafeLegHasFloor(pPlayer, prog, -side, -forward))
		{
			side = -side;
			forward = -forward;
		}
		else
		{
			side = 0;
			forward = 0.0f;
		}
	}
	prog.m_nLegSide = side;
	if (side != 0)
		prog.m_nLastStrafeSide = side;
	prog.m_flLegForward = forward;
	prog.m_bLegCrouch = crouch;
	// A crouched leg is held for the profile's crouch time when it sets one.
	if (crouch && prog.m_flStrafeCrouchTime > 0.0f)
		dur = prog.m_flStrafeCrouchTime;
	prog.m_flLegEnd = gpGlobals->curTime + dur;
	prog.m_vecLegStart = pPlayer->Diag_AbsOrigin();
	prog.m_flLegStartTime = gpGlobals->curTime;
}

static bool BotCmd_StrafeRollCrouch(const BotProgram_s& prog, int brainPct)
{
	if (prog.m_nStrafeCrouch == BOTCROUCH_OFF)
		return false;
	if (!prog.m_bStrafeHard && prog.m_nStrafeCrouch == BOTCROUCH_ON)
		brainPct = BOTCMD_EASY_CROUCH_PCT;
	return brainPct > 0 && (rand() % 100) < brainPct;
}

// Same decision table as the NPC strafer: the easy brain alternates sides on a
// random 0.22..0.5 s cadence; the hard brain mixes holds, depth steps, ADAD
// bursts, crouch and long commits, and breaks out of place-buzz oscillation.
static void BotCmd_StrafePickLeg(CPlayer* pPlayer, BotProgram_s& prog)
{
	const Vector3D& org = pPlayer->Diag_AbsOrigin();

	// The previous leg barely moved us: treat as blocked and reverse.
	bool blocked = false;
	if (prog.m_nLegSide != 0 && prog.m_flLegStartTime > 0.0f && (gpGlobals->curTime - prog.m_flLegStartTime) > 0.15f)
	{
		const float dx = org.x - prog.m_vecLegStart.x, dy = org.y - prog.m_vecLegStart.y;
		blocked = (dx * dx + dy * dy) < (12.0f * 12.0f);
	}

	const int lastSide = prog.m_nLegSide != 0 ? prog.m_nLegSide : (prog.m_nLastStrafeSide != 0 ? prog.m_nLastStrafeSide : 1);
	int side = BotCmd_StrafeNextSide(pPlayer, prog, lastSide, blocked);

	if (!prog.m_bStrafeHard)
	{
		side = BotCmd_StrafeOpenSide(pPlayer, prog, -lastSide);
		BotCmd_StrafeSetLeg(prog, pPlayer, side, 0.0f, BotCmd_Rand(prog.m_flStrafeWaitMin, prog.m_flStrafeWaitMax), BotCmd_StrafeRollCrouch(prog, 0));
		return;
	}

	// Place-buzz breakout: many flips with almost no net travel.
	if (side != lastSide)
		++prog.m_nFlipStreak;
	const float ox = org.x - prog.m_vecOscOrigin.x, oy = org.y - prog.m_vecOscOrigin.y;
	if (prog.m_nFlipStreak >= 3 && (ox * ox + oy * oy) < 2500.0f)
	{
		prog.m_nFlipStreak = 0;
		prog.m_vecOscOrigin = org;
		if (rand() % 2)
			BotCmd_StrafeSetLeg(prog, pPlayer, 0, (rand() % 2) ? 1.0f : -1.0f, BotCmd_Rand(0.2f, 0.35f), false);
		else
			BotCmd_StrafeSetLeg(prog, pPlayer, BotCmd_StrafeOpenSide(pPlayer, prog, side), 0.0f, BotCmd_Rand(0.35f, 0.6f), false);
		return;
	}

	if (prog.m_nLegsQueued > 0)
	{
		--prog.m_nLegsQueued;
		side = BotCmd_StrafeOpenSide(pPlayer, prog, side);
		BotCmd_StrafeSetLeg(prog, pPlayer, side, 0.0f, BotCmd_Rand(0.22f, 0.38f), prog.m_bLegCrouch);
		return;
	}

	const int roll = rand() % 100;
	if (roll < 12)
	{
		// micro hold / peek
		BotCmd_StrafeSetLeg(prog, pPlayer, 0, 0.0f, BotCmd_Rand(0.08f, 0.26f), false);
		prog.m_nFlipStreak = 0;
		prog.m_vecOscOrigin = org;
	}
	else if (roll < 22)
	{
		// depth step
		BotCmd_StrafeSetLeg(prog, pPlayer, 0, (rand() % 2) ? 1.0f : -1.0f, BotCmd_Rand(0.18f, 0.3f), false);
		prog.m_nFlipStreak = 0;
		prog.m_vecOscOrigin = org;
	}
	else if (roll < 26)
	{
		// ADAD burst: three quick legs, sometimes crouched
		side = BotCmd_StrafeOpenSide(pPlayer, prog, side);
		const bool crouch = BotCmd_StrafeRollCrouch(prog, 20);
		BotCmd_StrafeSetLeg(prog, pPlayer, side, 0.0f, BotCmd_Rand(0.28f, 0.45f), crouch);
		prog.m_nLegsQueued = 2;
	}
	else if (roll < 40)
	{
		// long commit
		side = BotCmd_StrafeOpenSide(pPlayer, prog, side);
		BotCmd_StrafeSetLeg(prog, pPlayer, side, 0.0f, BotCmd_Rand(0.5f, 0.75f), false);
		prog.m_nFlipStreak = 0;
		prog.m_vecOscOrigin = org;
	}
	else
	{
		side = BotCmd_StrafeOpenSide(pPlayer, prog, side);
		BotCmd_StrafeSetLeg(prog, pPlayer, side, 0.0f, BotCmd_Rand(prog.m_flStrafeWaitMin, prog.m_flStrafeWaitMax), BotCmd_StrafeRollCrouch(prog, 8));
	}
}

static void BotCmd_ProgramMove(CPlayer* pPlayer, BotProgram_s& prog, CUserCmd* cmd, float dt)
{
	const Vector3D& org = pPlayer->Diag_AbsOrigin();

	switch (prog.m_nMoveMode)
	{
	case BOTMOVE_CONSTANT:
		cmd->forwardmove = Clamp(prog.m_flForward, -1.0f, 1.0f) * BOTCMD_MAX_MOVE;
		cmd->sidemove = Clamp(prog.m_flSide, -1.0f, 1.0f) * BOTCMD_MAX_MOVE;
		cmd->buttons |= prog.m_nButtons;
		break;

	case BOTMOVE_TO:
	{
		const float dx = prog.m_vecMoveTo.x - org.x;
		const float dy = prog.m_vecMoveTo.y - org.y;
		if (!IsFinite(dx) || !IsFinite(dy) || !IsFinite(prog.m_angLook.y) || !IsFinite(prog.m_flMoveSpeedFrac))
		{
			prog.m_nMoveMode = BOTMOVE_NONE;
			break;
		}
		const float dist = sqrtf(dx * dx + dy * dy);
		if (!IsFinite(dist) || dist <= BOTCMD_ARRIVE_DIST)
		{
			prog.m_nMoveMode = BOTMOVE_NONE;
			break;
		}
		float f, s;
		BotCmd_WorldDirToMove(prog.m_angLook.y, dx / dist, dy / dist, f, s);
		const float scale = Clamp(prog.m_flMoveSpeedFrac, 0.05f, 1.0f) * BOTCMD_MAX_MOVE;
		cmd->forwardmove = f * scale;
		cmd->sidemove = s * scale;
		if (prog.m_bSprint && !prog.m_bZoom)
			cmd->buttons |= BOTBTN_SPEED;
		break;
	}

	case BOTMOVE_STRAFE:
	{
		if (gpGlobals->curTime >= prog.m_flLegEnd)
			BotCmd_StrafePickLeg(pPlayer, prog);

		// Side input in the bot's own view frame, the way a keyboard player
		// strafes. The speed multiplier scales the stick below 1.0 (a legend
		// already runs at the cap, so above 1.0 it stays full deflection).
		const float deflect = BOTCMD_MAX_MOVE * Clamp(prog.m_flStrafeSpeedMult, 0.25f, 1.0f);
		cmd->forwardmove = Clamp(prog.m_flLegForward + prog.m_flStrafeAdvance, -1.0f, 1.0f) * deflect;
		cmd->sidemove = static_cast<float>(prog.m_nLegSide) * deflect;
		if (prog.m_bLegCrouch)
			cmd->buttons |= IN_DUCK;
		break;
	}

	default:
		break;
	}
}

// Trigger: script owns the decision to fire (line of sight, ammo, target
// alive); the program owns the cadence. Automatic weapons hold the trigger,
// semi-auto and burst weapons get one pull per shot at the weapon's rate
// with a little human slack. The aim wanders inside the error cone and eases
// toward a fresh goal every few hundred ms, so shots spread like a hand on a
// mouse instead of a laser. Everything waits until the look has settled on
// the target.
static void BotCmd_ProgramFireCadence(BotProgram_s& prog, CUserCmd* cmd, float now);

// Aim model: a volley starts only on good aim, then holds for its full length.
static void BotCmd_ProgramVolley(BotProgram_s& prog, CUserCmd* cmd, const float now)
{
	if (now >= prog.m_flHoldEnd && now >= prog.m_flPauseEnd && prog.m_bAimGood)
	{
		prog.m_flHoldEnd = now + Max(prog.m_flFireHold, 0.05f);
		prog.m_flPauseEnd = prog.m_flHoldEnd + Max(prog.m_flFirePause, 0.0f);
	}
	if (now < prog.m_flHoldEnd)
	{
		cmd->buttons |= IN_ATTACK;
		prog.m_bHoldingFire = true;
	}
}

static void BotCmd_ProgramFire(CPlayer* pPlayer, BotProgram_s& prog, CUserCmd* cmd, float dt)
{
	prog.m_bHoldingFire = false;
	if (!prog.m_bTrigger || (!prog.m_bFaceTarget && !prog.m_bFacePoint))
	{
		prog.m_bPullHeld = false;
		return;
	}

	const float now = gpGlobals->curTime;
	if (prog.m_bFacePoint)
	{
		if (BotAim_IsEnabled(BotCmd_SlotOf(pPlayer)))
			BotCmd_ProgramVolley(prog, cmd, now);
		return;
	}

	CPlayer* const pTarget = BotCmd_LivePlayerByEdict(prog.m_nFaceEdict);
	if (!pTarget || pTarget == pPlayer)
	{
		prog.m_bPullHeld = false;
		return;
	}

	if (BotAim_IsEnabled(BotCmd_SlotOf(pPlayer)))
	{
		BotCmd_ProgramVolley(prog, cmd, now);
		return;
	}

	if (now >= prog.m_flAimErrNext)
	{
		const float e = Max(prog.m_flAimErrorDeg, 0.0f);
		prog.m_angAimErrGoal.y = BotCmd_Rand(-e, e);
		prog.m_angAimErrGoal.x = BotCmd_Rand(-e, e) * 0.6f;
		prog.m_flAimErrNext = now + BotCmd_Rand(0.2f, 0.5f);
	}
	const float k = Min(dt * BOTCMD_AIM_ERR_APPROACH, 1.0f);
	prog.m_angAimErr.y += (prog.m_angAimErrGoal.y - prog.m_angAimErr.y) * k;
	prog.m_angAimErr.x += (prog.m_angAimErrGoal.x - prog.m_angAimErr.x) * k;
	// A client sends yaw in [-180, 180]; scripts hand EyeAngles().y to SetAngles, which rejects |yaw| > 360.
	cmd->viewangles.y = AngleNormalize(cmd->viewangles.y + prog.m_angAimErr.y);
	cmd->viewangles.x = Clamp(cmd->viewangles.x + prog.m_angAimErr.x, -89.0f, 89.0f);

	Vector3D vecEye;
	pPlayer->EyePosition(&vecEye);
	Vector3D vecTarget;
	pTarget->EyePosition(&vecTarget);
	vecTarget.z -= prog.m_flAimDropZ;
	const Vector3D d(vecTarget.x - vecEye.x, vecTarget.y - vecEye.y, vecTarget.z - vecEye.z);
	const float flWantYaw = RAD2DEG(atan2f(d.y, d.x));
	if (fabsf(BotCmd_AngleDiff(flWantYaw, prog.m_angLook.y)) > BOTCMD_FIRE_CONE_DEG)
	{
		prog.m_bPullHeld = false;
		return;
	}

	BotCmd_ProgramFireCadence(prog, cmd, now);
}

static void BotCmd_ProgramFireCadence(BotProgram_s& prog, CUserCmd* cmd, float now)
{
	if (prog.m_nFireMode == BOTFIRE_HOLD)
	{
		// Bots armed together hold their triggers from the same tick and fire every shot in
		// lockstep; short releases between bursts spread their shots over the fire interval.
		if (botcmd_fire_bursts.GetBool())
		{
			if (now >= prog.m_flBurstEnd)
			{
				prog.m_bBurstReleased = !prog.m_bBurstReleased;
				prog.m_flBurstEnd = now + (prog.m_bBurstReleased ? BotCmd_Rand(0.04f, 0.16f) : BotCmd_Rand(0.6f, 2.0f));
			}
			if (prog.m_bBurstReleased)
				return;
		}
		cmd->buttons |= IN_ATTACK;
		return;
	}

	// One pull = attack held for one frame, released the next; the weapon
	// fires on the press edge.
	if (prog.m_bPullHeld)
	{
		prog.m_bPullHeld = false;
		return;
	}
	if (now < prog.m_flNextPull)
		return;

	cmd->buttons |= IN_ATTACK;
	prog.m_bPullHeld = true;
	prog.m_flNextPull = now + Max(prog.m_flShotInterval, 0.05f) * BotCmd_Rand(BOTCMD_TAP_SLACK_MIN, BOTCMD_TAP_SLACK_MAX);
}

// The movement code reads the direction keys as buttons too, not just the
// analog axes; a bot that only drives the axes never registers a key press.
static void BotCmd_MoveButtons(CUserCmd* cmd)
{
	if (cmd->forwardmove > 0.0f) cmd->buttons |= IN_FORWARD;
	if (cmd->forwardmove < 0.0f) cmd->buttons |= IN_BACK;
	if (cmd->sidemove > 0.0f)    cmd->buttons |= IN_MOVERIGHT;
	if (cmd->sidemove < 0.0f)    cmd->buttons |= IN_MOVELEFT;
}

static bool BotCmd_FrameProgram(CPlayer* pPlayer, BotCmdState_s& st)
{
	const float dt = Max(gpGlobals->frameTime, 0.001f);
	BotProgram_s& prog = st.m_Prog;

	BotCmd_ProgramLook(pPlayer, prog, dt);

	CUserCmd cmd;
	cmd.Reset();
	cmd.frametime = dt;
	cmd.viewangles = prog.m_angLook;
	cmd.buttons = 0;
	BotCmd_ProgramMove(pPlayer, prog, &cmd, dt);
	BotCmd_MoveButtons(&cmd);
	BotCmd_ProgramFire(pPlayer, prog, &cmd, dt);
	if (prog.m_nHoldButtons != 0 && prog.m_flHoldUntil > 0.0f
		&& gpGlobals && gpGlobals->curTime < prog.m_flHoldUntil)
		cmd.buttons |= prog.m_nHoldButtons;
	if (prog.m_bDuck)
		cmd.buttons |= IN_DUCK;
	if (prog.m_bZoom)
		cmd.buttons |= BOTBTN_ZOOM;
	cmd.buttons |= prog.m_nOneShotButtons;
	prog.m_nOneShotButtons = 0;

	// Like a client: a use held past the tap window becomes a long use as well.
	// Revive, self-revive, banners and respawn beacons only answer long use; a
	// door or loot press stays a plain use.
	if (cmd.buttons & IN_USE)
	{
		if (st.m_flUseHeldSince <= 0.0f)
			st.m_flUseHeldSince = gpGlobals->curTime;
		else if (gpGlobals->curTime - st.m_flUseHeldSince >= BOTCMD_USE_LONG_AFTER)
			cmd.buttons |= BOTBTN_USE_LONG;
	}
	else
		st.m_flUseHeldSince = 0.0f;

	const int nFixedSteps = botcmd_program_substeps.GetInt();
	const float flCmdRate = CommandRedirect_Installed() ? BOTCMD_HUMAN_CMD_RATE : BOTCMD_SERIAL_CMD_RATE;
	const int nSteps = Clamp(nFixedSteps > 0 ? nFixedSteps
		: static_cast<int>(dt * flCmdRate + 0.5f), 1, 16);
	CUserCmd batch[16];
	const float flStep = dt / static_cast<float>(nSteps);
	const float flBase = gpGlobals->curTime - dt;
	for (int i = 0; i < nSteps; ++i)
	{
		batch[i] = cmd;
		batch[i].frametime = flStep;
		BotCmd_StampCommon(st, &batch[i], flBase + flStep * static_cast<float>(i + 1));
	}
	// A switch is an edge, not a hold: one command carries it, so the engine
	// sees a single select rather than one per substep.
	if (prog.m_nWeaponSelect > 0)
	{
		batch[0].weaponselect = static_cast<__int16>(prog.m_nWeaponSelect);
		prog.m_nWeaponSelect = 0;
	}
	BotCmd_Deliver(pPlayer, st, batch, nSteps);
	return true;
}

//-----------------------------------------------------------------------------
bool BotCmd_RunFrame(CPlayer* pPlayer)
{
	BotCmd_ReapDeadSlots();
	if (!s_bInited || !pPlayer || !pPlayer->IsBot())
		return false;

	const int nSlot = BotCmd_SlotOf(pPlayer);
	if (nSlot < 0)
		return false;

	BotCmdState_s& st = s_bots[nSlot];
	switch (st.m_nMode)
	{
	case BOTCMD_PLAYBACK: return BotCmd_FramePlayback(pPlayer, st);
	case BOTCMD_PROGRAM:  return BotCmd_FrameProgram(pPlayer, st);
	default:              return false;
	}
}

void BotCmd_OnRecordingFreed(int nRecordingId)
{
	if (!s_bInited)
		return;
	for (int i = 0; i < MAX_PLAYERS; ++i)
		if (s_bots[i].m_nMode == BOTCMD_PLAYBACK && s_bots[i].m_nRecordingId == nRecordingId)
			BotCmd_StopState(s_bots[i]);
}

void BotCmd_OnCommandRan(CPlayer* pPlayer, const CUserCmd* pCmd)
{
	BotCmd_ReapDeadSlots();
	if (!s_bInited || !pCmd)
		return;
	const int nSlot = BotCmd_SlotOf(pPlayer);
	if (nSlot < 0)
		return;

	BotCmdState_s& st = s_bots[nSlot];
	if (!st.m_pTrace || st.m_nMode != BOTCMD_PLAYBACK)
		return;

	const Vector3D& org = pPlayer->Diag_AbsOrigin();
	const Vector3D& vel = pPlayer->Diag_AbsVelocity();
	fprintf(st.m_pTrace, "%d,%.6f,%.4f,%.4f,%.4f,%.4f,%.4f,%.4f,%d,%d\n",
		st.m_nTraceIndex++, pCmd->frametime, org.x, org.y, org.z, vel.x, vel.y, vel.z,
		(pPlayer->GetFlags() & FL_ONGROUND) ? 1 : 0, pCmd->buttons);
}

void BotCmd_OnPlayerGone(int nSlot)
{
	if (!s_bInited || nSlot < 0 || nSlot >= MAX_PLAYERS)
		return;
	BotCmd_StopState(s_bots[nSlot]);
	memset(&s_bots[nSlot].m_Prog, 0, sizeof(BotProgram_s));
}

void BotCmd_LevelShutdown(void)
{
	if (!s_bInited)
		return;
	for (int i = 0; i < MAX_PLAYERS; ++i)
	{
		BotCmd_StopState(s_bots[i]);
		memset(&s_bots[i].m_Prog, 0, sizeof(BotProgram_s));
	}
}

//-----------------------------------------------------------------------------
// Squirrel
//-----------------------------------------------------------------------------
static BotCmdState_s* BotCmd_ThisBot(HSQUIRRELVM v, CPlayer** ppPlayer)
{
	void* pEntity = nullptr;
	if (!v_sq_getentity(v, reinterpret_cast<SQEntity*>(&pEntity)) || !pEntity)
		return nullptr;
	if (!ServerScript_EntityIsPlayer(pEntity))
		return nullptr;

	CPlayer* const pPlayer = reinterpret_cast<CPlayer*>(pEntity);
	if (!pPlayer->IsBot())
		return nullptr;

	const int nSlot = BotCmd_SlotOf(pPlayer);
	if (nSlot < 0)
		return nullptr;

	if (ppPlayer)
		*ppPlayer = pPlayer;
	return &s_bots[nSlot];
}

static void BotCmd_EnterProgram(CPlayer* pPlayer, BotCmdState_s& st)
{
	if (st.m_nMode == BOTCMD_PROGRAM)
		return;
	BotCmd_StopState(st);
	memset(&st.m_Prog, 0, sizeof(BotProgram_s));
	pPlayer->EyeAngles(&st.m_Prog.m_angLook);
	st.m_Prog.m_angLook.z = 0.0f;
	st.m_nMode = BOTCMD_PROGRAM;
	BotCmd_BindOwner(st, pPlayer);
}

void BotCmd_BenchArm(CPlayer* pPlayer, int nFaceEdict, bool bFire)
{
	BotCmd_EnsureInit();
	const int nSlot = BotCmd_SlotOf(pPlayer);
	if (nSlot < 0 || !pPlayer->IsBot())
		return;

	BotCmdState_s& st = s_bots[nSlot];
	BotCmd_EnterProgram(pPlayer, st);

	BotProgram_s& prog = st.m_Prog;
	prog.m_nMoveMode = BOTMOVE_STRAFE;
	prog.m_vecStrafeAnchor = pPlayer->Diag_AbsOrigin();
	prog.m_vecOscOrigin = prog.m_vecStrafeAnchor;
	prog.m_flStrafeHalfWidth = 160.0f;
	prog.m_bStrafeHard = true;
	prog.m_flStrafeWaitMin = 0.22f;
	prog.m_flStrafeWaitMax = 0.42f;
	prog.m_flStrafeSpeedMult = 1.0f;
	prog.m_nLegSide = (rand() % 2) ? 1 : -1;
	prog.m_nLastStrafeSide = prog.m_nLegSide;
	prog.m_flLegEnd = 0.0f;

	prog.m_bFaceTarget = BotCmd_LivePlayerByEdict(nFaceEdict) != nullptr;
	prog.m_nFaceEdict = nFaceEdict;

	if (bFire && !prog.m_bTrigger)
	{
		prog.m_bPullHeld = false;
		prog.m_flNextPull = gpGlobals->curTime;
	}
	prog.m_bTrigger = bFire;
}

void BotCmd_BenchDisarm(CPlayer* pPlayer)
{
	const int nSlot = BotCmd_SlotOf(pPlayer);
	if (!s_bInited || nSlot < 0)
		return;
	BotCmd_StopState(s_bots[nSlot]);
	memset(&s_bots[nSlot].m_Prog, 0, sizeof(BotProgram_s));
}

bool BotCmd_IsProgrammed(const CPlayer* pPlayer)
{
	const int nSlot = BotCmd_SlotOf(pPlayer);
	return s_bInited && nSlot >= 0 && s_bots[nSlot].m_nMode == BOTCMD_PROGRAM;
}

static BotCmdState_s* BotCmd_DriveBegin(CPlayer* pPlayer)
{
	if (!pPlayer || !pPlayer->IsBot())
		return nullptr;

	BotCmd_EnsureInit();

	const int nSlot = BotCmd_SlotOf(pPlayer);
	if (nSlot < 0)
		return nullptr;

	return &s_bots[nSlot];
}

static void BotCmd_ApplyFace(BotProgram_s& prog, const int edict, const float flAimDropZ)
{
	prog.m_bFaceTarget = false;
	prog.m_bFacePoint = false;
	prog.m_flAimDropZ = flAimDropZ;
	if (edict >= 1)
	{
		CPlayer* const pTarget = BotCmd_LivePlayerByEdict(edict);
		if (pTarget)
		{
			prog.m_bFaceTarget = true;
			prog.m_nFaceEdict = edict;
		}
	}
}

static void BotCmd_ApplyTrigger(BotProgram_s& prog, const bool bOn)
{
	if (bOn && !prog.m_bTrigger)
	{
		prog.m_bPullHeld = false;
		prog.m_flNextPull = gpGlobals ? gpGlobals->curTime : 0.0f;
		prog.m_angAimErr.Init();
		prog.m_angAimErrGoal.Init();
		prog.m_flAimErrNext = 0.0f;
	}
	if (!bOn)
		prog.m_flHoldEnd = 0.0f;
	prog.m_bTrigger = bOn;
}

static void BotCmd_ApplyFireProfile(BotProgram_s& prog, const int nMode, const float flShotInterval, const float flAimErr)
{
	prog.m_nFireMode = Clamp(nMode, static_cast<int>(BOTFIRE_HOLD), static_cast<int>(BOTFIRE_BURST));
	prog.m_flShotInterval = Clamp(flShotInterval, 0.05f, 5.0f);
	prog.m_flAimErrorDeg = Clamp(flAimErr, 0.0f, 45.0f);
}

static void BotCmd_ApplyStrafe(CPlayer* pPlayer, BotProgram_s& prog, const float flHalfWidth, const bool bHard, const float flSpeedMult)
{
	prog.m_nMoveMode = BOTMOVE_STRAFE;
	prog.m_vecStrafeAnchor = pPlayer->Diag_AbsOrigin();
	prog.m_vecOscOrigin = prog.m_vecStrafeAnchor;
	prog.m_flStrafeHalfWidth = Clamp(flHalfWidth, 16.0f, 2048.0f);
	prog.m_bStrafeHard = bHard;
	if (!prog.m_bStrafeTimingSet)
	{
		prog.m_flStrafeWaitMin = 0.22f;
		prog.m_flStrafeWaitMax = bHard ? 0.42f : 0.5f;
	}
	prog.m_flStrafeSpeedMult = Clamp(flSpeedMult, 0.5f, 2.0f);
	prog.m_nLegSide = (rand() % 2) ? 1 : -1;
	prog.m_nLastStrafeSide = prog.m_nLegSide;
	prog.m_flLegEnd = 0.0f;
	prog.m_nLegsQueued = 0;
	prog.m_nFlipStreak = 0;
}

bool BotCmd_DriveMoveTo(CPlayer* pPlayer, const Vector3D& pos, float speedFrac, bool sprint)
{
	BotCmdState_s* const pSt = BotCmd_DriveBegin(pPlayer);
	if (!pSt)
		return false;
	if (!IsFinite(pos.x) || !IsFinite(pos.y) || !IsFinite(pos.z) || !IsFinite(speedFrac))
		return false;

	BotCmd_EnterProgram(pPlayer, *pSt);
	pSt->m_Prog.m_nMoveMode = BOTMOVE_TO;
	pSt->m_Prog.m_vecMoveTo = pos;
	pSt->m_Prog.m_flMoveSpeedFrac = speedFrac;
	pSt->m_Prog.m_bSprint = sprint;
	return true;
}

bool BotCmd_DriveLook(CPlayer* pPlayer, const QAngle& ang)
{
	BotCmdState_s* const pSt = BotCmd_DriveBegin(pPlayer);
	if (!pSt)
		return false;
	if (!IsFinite(ang.x) || !IsFinite(ang.y) || !IsFinite(ang.z))
		return false;

	BotCmd_EnterProgram(pPlayer, *pSt);
	pSt->m_Prog.m_bFaceTarget = false;
	pSt->m_Prog.m_bFacePoint = false;
	pSt->m_Prog.m_bLookGoal = true;
	pSt->m_Prog.m_angLookGoal = QAngle(Clamp(ang.x, -89.0f, 89.0f), AngleNormalize(ang.y), 0.0f);
	return true;
}

bool BotCmd_DriveFacePlayer(CPlayer* pPlayer, int edict, float flAimDropZ)
{
	BotCmdState_s* const pSt = BotCmd_DriveBegin(pPlayer);
	if (!pSt)
		return false;
	if (!IsFinite(flAimDropZ))
		return false;

	BotCmd_EnterProgram(pPlayer, *pSt);
	BotCmd_ApplyFace(pSt->m_Prog, edict, flAimDropZ);
	return true;
}

bool BotCmd_DriveFacePoint(CPlayer* pPlayer, const Vector3D& pos)
{
	BotCmdState_s* const pSt = BotCmd_DriveBegin(pPlayer);
	if (!pSt)
		return false;
	if (!IsFinite(pos.x) || !IsFinite(pos.y) || !IsFinite(pos.z))
		return false;

	BotCmd_EnterProgram(pPlayer, *pSt);
	BotProgram_s& prog = pSt->m_Prog;
	if (!prog.m_bFacePoint)
		prog.m_bAimGood = false;
	prog.m_bFaceTarget = false;
	prog.m_bLookGoal = false;
	prog.m_bFacePoint = true;
	prog.m_vecFacePoint = pos;
	return true;
}

bool BotCmd_DriveTrigger(CPlayer* pPlayer, bool bOn)
{
	BotCmdState_s* const pSt = BotCmd_DriveBegin(pPlayer);
	if (!pSt)
		return false;

	BotCmd_EnterProgram(pPlayer, *pSt);
	BotCmd_ApplyTrigger(pSt->m_Prog, bOn);
	return true;
}

bool BotCmd_DriveFireWindow(CPlayer* pPlayer, float flHold, float flPause)
{
	BotCmdState_s* const pSt = BotCmd_DriveBegin(pPlayer);
	if (!pSt)
		return false;
	if (!IsFinite(flHold) || !IsFinite(flPause))
		return false;

	BotCmd_EnterProgram(pPlayer, *pSt);
	pSt->m_Prog.m_flFireHold = Clamp(flHold, 0.05f, 5.0f);
	pSt->m_Prog.m_flFirePause = Clamp(flPause, 0.0f, 5.0f);
	return true;
}

bool BotCmd_DriveFireProfile(CPlayer* pPlayer, int mode, float shotInterval, float aimErrorDeg)
{
	BotCmdState_s* const pSt = BotCmd_DriveBegin(pPlayer);
	if (!pSt)
		return false;
	if (!IsFinite(shotInterval) || !IsFinite(aimErrorDeg))
		return false;

	BotCmd_EnterProgram(pPlayer, *pSt);
	BotCmd_ApplyFireProfile(pSt->m_Prog, mode, shotInterval, aimErrorDeg);
	return true;
}

bool BotCmd_DriveStrafe(CPlayer* pPlayer, float halfWidth, bool bHard, float speedMult)
{
	BotCmdState_s* const pSt = BotCmd_DriveBegin(pPlayer);
	if (!pSt)
		return false;
	if (!IsFinite(halfWidth) || !IsFinite(speedMult))
		return false;

	BotCmd_EnterProgram(pPlayer, *pSt);
	BotCmd_ApplyStrafe(pPlayer, pSt->m_Prog, halfWidth, bHard, speedMult);
	return true;
}

bool BotCmd_DriveStrafeTiming(CPlayer* pPlayer, float flWaitMin, float flWaitMax, bool bCrouch, float flCrouchTime)
{
	BotCmdState_s* const pSt = BotCmd_DriveBegin(pPlayer);
	if (!pSt)
		return false;
	if (!IsFinite(flWaitMin) || !IsFinite(flWaitMax) || !IsFinite(flCrouchTime))
		return false;

	BotCmd_EnterProgram(pPlayer, *pSt);
	BotProgram_s& prog = pSt->m_Prog;
	const float lo = Clamp(Min(flWaitMin, flWaitMax), 0.05f, 3.0f);
	const float hi = Clamp(Max(flWaitMin, flWaitMax), 0.05f, 3.0f);
	prog.m_flStrafeWaitMin = lo;
	prog.m_flStrafeWaitMax = hi;
	prog.m_bStrafeTimingSet = true;
	prog.m_flStrafeCrouchTime = Clamp(flCrouchTime, 0.0f, 3.0f);
	prog.m_nStrafeCrouch = bCrouch ? BOTCROUCH_ON : BOTCROUCH_OFF;
	if (!bCrouch)
		prog.m_bLegCrouch = false;
	return true;
}

bool BotCmd_DriveZoom(CPlayer* pPlayer, bool bOn)
{
	BotCmdState_s* const pSt = BotCmd_DriveBegin(pPlayer);
	if (!pSt)
		return false;

	BotCmd_EnterProgram(pPlayer, *pSt);
	pSt->m_Prog.m_bZoom = bOn;
	return true;
}

bool BotCmd_DriveStrafeAdvance(CPlayer* pPlayer, float flForward)
{
	BotCmdState_s* const pSt = BotCmd_DriveBegin(pPlayer);
	if (!pSt)
		return false;
	if (!IsFinite(flForward))
		return false;

	BotCmd_EnterProgram(pPlayer, *pSt);
	pSt->m_Prog.m_flStrafeAdvance = Clamp(flForward, -1.0f, 1.0f);
	return true;
}

bool BotCmd_DriveLookOverride(CPlayer* pPlayer, const QAngle& ang, float flSeconds)
{
	BotCmdState_s* const pSt = BotCmd_DriveBegin(pPlayer);
	if (!pSt || !gpGlobals)
		return false;
	if (!IsFinite(ang.x) || !IsFinite(ang.y) || !IsFinite(flSeconds))
		return false;

	BotCmd_EnterProgram(pPlayer, *pSt);
	pSt->m_Prog.m_angOverride = QAngle(Clamp(ang.x, -89.0f, 89.0f), AngleNormalize(ang.y), 0.0f);
	pSt->m_Prog.m_flOverrideUntil = gpGlobals->curTime + Clamp(flSeconds, 0.0f, 5.0f);
	return true;
}

bool BotCmd_IsHoldingFire(const CPlayer* pPlayer)
{
	const int nSlot = BotCmd_SlotOf(pPlayer);
	return s_bInited && nSlot >= 0 && s_bots[nSlot].m_nMode == BOTCMD_PROGRAM && s_bots[nSlot].m_Prog.m_bHoldingFire;
}

bool BotCmd_DriveStop(CPlayer* pPlayer)
{
	BotCmdState_s* const pSt = BotCmd_DriveBegin(pPlayer);
	if (!pSt)
		return false;

	if (pSt->m_nMode == BOTCMD_PROGRAM)
	{
		const QAngle look = pSt->m_Prog.m_angLook;
		const int nHold = pSt->m_Prog.m_nHoldButtons;
		const float flHoldUntil = pSt->m_Prog.m_flHoldUntil;
		const int nOneShot = pSt->m_Prog.m_nOneShotButtons;
		const int nSelect = pSt->m_Prog.m_nWeaponSelect;
		memset(&pSt->m_Prog, 0, sizeof(BotProgram_s));
		pSt->m_Prog.m_angLook = look;
		pSt->m_Prog.m_nHoldButtons = nHold;
		pSt->m_Prog.m_flHoldUntil = flHoldUntil;
		pSt->m_Prog.m_nOneShotButtons = nOneShot;
		pSt->m_Prog.m_nWeaponSelect = nSelect;
	}
	return true;
}

bool BotCmd_DrivePressButtons(CPlayer* pPlayer, int nButtons)
{
	BotCmdState_s* const pSt = BotCmd_DriveBegin(pPlayer);
	if (!pSt)
		return false;

	BotCmd_EnterProgram(pPlayer, *pSt);
	pSt->m_Prog.m_nOneShotButtons |= nButtons;
	return true;
}

bool BotCmd_DriveHoldButtons(CPlayer* pPlayer, int nButtons, float flSeconds)
{
	BotCmdState_s* const pSt = BotCmd_DriveBegin(pPlayer);
	if (!pSt)
		return false;
	if (!IsFinite(flSeconds))
		return false;

	BotCmd_EnterProgram(pPlayer, *pSt);
	const float flHold = Clamp(flSeconds, 0.0f, 10.0f);
	if (flHold <= 0.0f)
	{
		pSt->m_Prog.m_nHoldButtons = 0;
		pSt->m_Prog.m_flHoldUntil = 0.0f;
		return true;
	}

	pSt->m_Prog.m_nHoldButtons = nButtons;
	pSt->m_Prog.m_flHoldUntil = gpGlobals ? gpGlobals->curTime + flHold : flHold;
	return true;
}

bool BotCmd_DriveDuck(CPlayer* pPlayer, bool bOn)
{
	BotCmdState_s* const pSt = BotCmd_DriveBegin(pPlayer);
	if (!pSt)
		return false;

	BotCmd_EnterProgram(pPlayer, *pSt);
	pSt->m_Prog.m_bDuck = bOn;
	return true;
}

// The engine reads weaponselect as "this backpack slot + 1" on the command it
// arrives on; 0 means no selection.
bool BotCmd_DriveSelectWeapon(CPlayer* pPlayer, const int nSlot)
{
	BotCmdState_s* const pSt = BotCmd_DriveBegin(pPlayer);
	if (!pSt || nSlot < 0 || nSlot > 4)
		return false;

	BotCmd_EnterProgram(pPlayer, *pSt);
	pSt->m_Prog.m_nWeaponSelect = nSlot + 1;
	return true;
}

static SQRESULT Script_BotCmd_PlayRecording(HSQUIRRELVM v)
{
	CPlayer* pPlayer = nullptr;
	BotCmdState_s* const st = BotCmd_ThisBot(v, &pPlayer);
	SQInteger nId = -1;
	SQBool bLoop = false;
	SQFloat flRate = 1.0f;
	sq_getinteger(v, 2, &nId);
	sq_getbool(v, 3, &bLoop);
	sq_getfloat(v, 4, &flRate);

	const CmdRecording_s* const rec = CmdRecorder_Get(static_cast<int>(nId));
	if (!st || !rec)
	{
		sq_pushbool(v, false);
		SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
	}

	BotCmd_StopState(*st);
	st->m_nMode = BOTCMD_PLAYBACK;
	st->m_nRecordingId = static_cast<int>(nId);
	st->m_bLoop = bLoop != 0;
	st->m_flRate = Clamp(static_cast<float>(flRate), 0.1f, 4.0f);
	BotCmd_BindOwner(*st, pPlayer);
	BotCmd_OpenTrace(*st, BotCmd_SlotOf(pPlayer));

	if (botcmd_diag.GetBool())
		Msg(eDLL_T::SERVER, "[BOTCMD] slot %d play recording %d loop=%d rate=%.2f cmds=%d\n",
			BotCmd_SlotOf(pPlayer), st->m_nRecordingId, st->m_bLoop, st->m_flRate, rec->m_nCount);

	sq_pushbool(v, true);
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT Script_BotCmd_Stop(HSQUIRRELVM v)
{
	BotCmdState_s* const st = BotCmd_ThisBot(v, nullptr);
	if (st)
	{
		BotCmd_StopState(*st);
		memset(&st->m_Prog, 0, sizeof(BotProgram_s));
	}
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT Script_BotCmd_IsPlaying(HSQUIRRELVM v)
{
	BotCmdState_s* const st = BotCmd_ThisBot(v, nullptr);
	sq_pushbool(v, st && st->m_nMode == BOTCMD_PLAYBACK);
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT Script_BotCmd_GetPlaybackTime(HSQUIRRELVM v)
{
	BotCmdState_s* const st = BotCmd_ThisBot(v, nullptr);
	sq_pushfloat(v, (st && st->m_nMode == BOTCMD_PLAYBACK) ? st->m_flAccum : 0.0f);
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT Script_BotCmd_GetLoopCount(HSQUIRRELVM v)
{
	BotCmdState_s* const st = BotCmd_ThisBot(v, nullptr);
	sq_pushinteger(v, st ? st->m_nLoops : 0);
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT Script_BotCmd_SetLook(HSQUIRRELVM v)
{
	CPlayer* pPlayer = nullptr;
	BotCmdState_s* const st = BotCmd_ThisBot(v, &pPlayer);
	const SQVector3D* pVec = nullptr;
	sq_getvector(v, 2, &pVec);
	if (st && pVec && IsFinite(pVec->x) && IsFinite(pVec->y))
	{
		BotCmd_EnterProgram(pPlayer, *st);
		st->m_Prog.m_bFaceTarget = false;
		st->m_Prog.m_bFacePoint = false;
		st->m_Prog.m_angLook = QAngle(Clamp(pVec->x, -89.0f, 89.0f), AngleNormalize(pVec->y), 0.0f);
	}
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT Script_BotCmd_SetMove(HSQUIRRELVM v)
{
	CPlayer* pPlayer = nullptr;
	BotCmdState_s* const st = BotCmd_ThisBot(v, &pPlayer);
	SQFloat f = 0.0f, s = 0.0f;
	SQInteger buttons = 0;
	sq_getfloat(v, 2, &f);
	sq_getfloat(v, 3, &s);
	sq_getinteger(v, 4, &buttons);
	if (st)
	{
		BotCmd_EnterProgram(pPlayer, *st);
		st->m_Prog.m_nMoveMode = BOTMOVE_CONSTANT;
		st->m_Prog.m_flForward = static_cast<float>(f);
		st->m_Prog.m_flSide = static_cast<float>(s);
		st->m_Prog.m_nButtons = static_cast<int>(buttons);
	}
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT Script_BotCmd_MoveTo(HSQUIRRELVM v)
{
	CPlayer* pPlayer = nullptr;
	BotCmdState_s* const st = BotCmd_ThisBot(v, &pPlayer);
	const SQVector3D* pVec = nullptr;
	SQFloat flSpeed = 1.0f;
	SQBool bSprint = false;
	sq_getvector(v, 2, &pVec);
	sq_getfloat(v, 3, &flSpeed);
	sq_getbool(v, 4, &bSprint);
	if (st && pVec && IsFinite(pVec->x) && IsFinite(pVec->y) && IsFinite(pVec->z) && IsFinite(static_cast<float>(flSpeed)))
	{
		BotCmd_EnterProgram(pPlayer, *st);
		st->m_Prog.m_nMoveMode = BOTMOVE_TO;
		st->m_Prog.m_vecMoveTo = Vector3D(pVec->x, pVec->y, pVec->z);
		st->m_Prog.m_flMoveSpeedFrac = static_cast<float>(flSpeed);
		st->m_Prog.m_bSprint = bSprint != 0;
	}
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT Script_BotCmd_Strafe(HSQUIRRELVM v)
{
	CPlayer* pPlayer = nullptr;
	BotCmdState_s* const st = BotCmd_ThisBot(v, &pPlayer);
	SQFloat flHalfWidth = 256.0f, flSpeedMult = 1.0f;
	SQBool bHard = false;
	sq_getfloat(v, 2, &flHalfWidth);
	sq_getbool(v, 3, &bHard);
	sq_getfloat(v, 4, &flSpeedMult);
	if (st)
	{
		BotCmd_EnterProgram(pPlayer, *st);
		BotCmd_ApplyStrafe(pPlayer, st->m_Prog, static_cast<float>(flHalfWidth), bHard != 0, static_cast<float>(flSpeedMult));
	}
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT Script_BotCmd_SetStrafeSpeed(HSQUIRRELVM v)
{
	BotCmdState_s* const st = BotCmd_ThisBot(v, nullptr);
	SQFloat flSpeedMult = 1.0f;
	sq_getfloat(v, 2, &flSpeedMult);
	if (st && st->m_nMode == BOTCMD_PROGRAM)
		st->m_Prog.m_flStrafeSpeedMult = Clamp(static_cast<float>(flSpeedMult), 0.5f, 2.0f);
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

// Leg time bounds in seconds: how long one strafe direction is held.
static SQRESULT Script_BotCmd_SetStrafeTiming(HSQUIRRELVM v)
{
	BotCmdState_s* const st = BotCmd_ThisBot(v, nullptr);
	SQFloat flMin = 0.22f, flMax = 0.5f;
	sq_getfloat(v, 2, &flMin);
	sq_getfloat(v, 3, &flMax);
	if (st && st->m_nMode == BOTCMD_PROGRAM)
	{
		BotProgram_s& prog = st->m_Prog;
		float lo = Clamp(static_cast<float>(flMin), 0.05f, 3.0f);
		float hi = Clamp(static_cast<float>(flMax), 0.05f, 3.0f);
		if (lo > hi)
		{
			const float t = lo;
			lo = hi;
			hi = t;
		}
		prog.m_flStrafeWaitMin = lo;
		prog.m_flStrafeWaitMax = hi;
		prog.m_bStrafeTimingSet = true;
		prog.m_flLegEnd = 0.0f;
	}
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT Script_BotCmd_SetStrafeCrouch(HSQUIRRELVM v)
{
	BotCmdState_s* const st = BotCmd_ThisBot(v, nullptr);
	SQInteger nMode = BOTCROUCH_BRAIN;
	sq_getinteger(v, 2, &nMode);
	if (st && st->m_nMode == BOTCMD_PROGRAM)
	{
		BotProgram_s& prog = st->m_Prog;
		prog.m_nStrafeCrouch = Clamp(static_cast<int>(nMode), static_cast<int>(BOTCROUCH_BRAIN), static_cast<int>(BOTCROUCH_ON));
		if (prog.m_nStrafeCrouch == BOTCROUCH_OFF)
			prog.m_bLegCrouch = false;
	}
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT Script_BotCmd_SetFireProfile(HSQUIRRELVM v)
{
	CPlayer* pPlayer = nullptr;
	BotCmdState_s* const st = BotCmd_ThisBot(v, &pPlayer);
	SQInteger nMode = BOTFIRE_HOLD;
	SQFloat flShotInterval = 0.2f;
	SQFloat flAimErr = 3.0f;
	sq_getinteger(v, 2, &nMode);
	sq_getfloat(v, 3, &flShotInterval);
	sq_getfloat(v, 4, &flAimErr);
	if (st)
	{
		BotCmd_EnterProgram(pPlayer, *st);
		BotCmd_ApplyFireProfile(st->m_Prog, static_cast<int>(nMode), static_cast<float>(flShotInterval), static_cast<float>(flAimErr));
	}
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT Script_BotCmd_SetTrigger(HSQUIRRELVM v)
{
	CPlayer* pPlayer = nullptr;
	BotCmdState_s* const st = BotCmd_ThisBot(v, &pPlayer);
	SQBool bOn = false;
	sq_getbool(v, 2, &bOn);
	if (st && st->m_nMode == BOTCMD_PROGRAM)
		BotCmd_ApplyTrigger(st->m_Prog, bOn != 0);
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT Script_BotCmd_PressButtons(HSQUIRRELVM v)
{
	BotCmdState_s* const st = BotCmd_ThisBot(v, nullptr);
	SQInteger buttons = 0;
	sq_getinteger(v, 2, &buttons);
	if (st && st->m_nMode == BOTCMD_PROGRAM)
		st->m_Prog.m_nOneShotButtons |= static_cast<int>(buttons);
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT Script_BotCmd_Face(HSQUIRRELVM v)
{
	CPlayer* pPlayer = nullptr;
	BotCmdState_s* const st = BotCmd_ThisBot(v, &pPlayer);
	void* pTargetEnt = ServerScript_EntityPtrFromStackIdx(v, 2);
	if (pTargetEnt
		&& SDKEntityState_Resolve(SDKEntityState_GetHandle(pTargetEnt), ESide::Server) != pTargetEnt)
		pTargetEnt = nullptr;
	if (pTargetEnt && !ServerScript_EntityIsPlayer(pTargetEnt))
		pTargetEnt = nullptr;
	if (st)
	{
		BotCmd_EnterProgram(pPlayer, *st);
		int nEdict = 0;
		if (pTargetEnt)
		{
			nEdict = static_cast<int>(reinterpret_cast<CBaseEntity*>(pTargetEnt)->GetEdict());
			if (BotCmd_LivePlayerByEdict(nEdict) != pTargetEnt)
				nEdict = 0;
		}
		BotCmd_ApplyFace(st->m_Prog, nEdict, 0.0f);
	}
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT Script_BotCmd_ClearProgram(HSQUIRRELVM v)
{
	BotCmdState_s* const st = BotCmd_ThisBot(v, nullptr);
	if (st && st->m_nMode == BOTCMD_PROGRAM)
	{
		const QAngle look = st->m_Prog.m_angLook;
		memset(&st->m_Prog, 0, sizeof(BotProgram_s));
		st->m_Prog.m_angLook = look;
	}
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT Script_BotCmd_Kick(HSQUIRRELVM v)
{
	CPlayer* pPlayer = nullptr;
	BotCmdState_s* const st = BotCmd_ThisBot(v, &pPlayer);
	bool bKicked = false;
	if (st && pPlayer)
	{
		const int nSlot = BotCmd_SlotOf(pPlayer);
		CClient* const pClient = (nSlot >= 0) ? g_pServer->GetClient(nSlot) : nullptr;
		if (pClient && pClient->IsConnected() && pClient->IsFakeClient())
		{
			BotCmd_StopState(*st);
			memset(&st->m_Prog, 0, sizeof(BotProgram_s));
			pClient->Disconnect(Reputation_t::REP_NONE, "Recorder bot removed");
			bKicked = true;
		}
	}
	sq_pushbool(v, bKicked);
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

void BotCmd_RegisterPlayerFuncs(ScriptClassDescriptor_t* pPlayerStruct)
{
	if (!pPlayerStruct)
		return;

	BotCmd_EnsureInit();

	pPlayerStruct->AddFunction("BotCmd_PlayRecording", "Script_BotCmd_PlayRecording",
		"Replay a recorded input stream on this bot.", "bool", "int recordingId, bool loop, float rate", false, Script_BotCmd_PlayRecording);
	pPlayerStruct->AddFunction("BotCmd_Stop", "Script_BotCmd_Stop",
		"Stop replay or program; the bot idles.", "void", "", false, Script_BotCmd_Stop);
	pPlayerStruct->AddFunction("BotCmd_IsPlaying", "Script_BotCmd_IsPlaying",
		"True while a recording is replaying on this bot.", "bool", "", false, Script_BotCmd_IsPlaying);
	pPlayerStruct->AddFunction("BotCmd_GetPlaybackTime", "Script_BotCmd_GetPlaybackTime",
		"Seconds of the recording replayed so far in the current loop.", "float", "", false, Script_BotCmd_GetPlaybackTime);
	pPlayerStruct->AddFunction("BotCmd_GetLoopCount", "Script_BotCmd_GetLoopCount",
		"Completed loops of the current replay.", "int", "", false, Script_BotCmd_GetLoopCount);
	pPlayerStruct->AddFunction("BotCmd_SetLook", "Script_BotCmd_SetLook",
		"Program: hold these view angles.", "void", "vector angles", false, Script_BotCmd_SetLook);
	pPlayerStruct->AddFunction("BotCmd_SetMove", "Script_BotCmd_SetMove",
		"Program: constant input, forward/side in -1..1 plus IN_ buttons.", "void", "float forward, float side, int buttons", false, Script_BotCmd_SetMove);
	pPlayerStruct->AddFunction("BotCmd_MoveTo", "Script_BotCmd_MoveTo",
		"Program: walk to a world position.", "void", "vector pos, float speedFrac, bool sprint", false, Script_BotCmd_MoveTo);
	pPlayerStruct->AddFunction("BotCmd_Strafe", "Script_BotCmd_Strafe",
		"Program: strafe like the training strafer; hard adds holds, depth steps and bursts.", "void", "float halfWidth, bool hard, float speedMult", false, Script_BotCmd_Strafe);
	pPlayerStruct->AddFunction("BotCmd_SetStrafeSpeed", "Script_BotCmd_SetStrafeSpeed",
		"Program: change the strafe tempo multiplier on a live strafer.", "void", "float speedMult", false, Script_BotCmd_SetStrafeSpeed);
	pPlayerStruct->AddFunction("BotCmd_SetStrafeTiming", "Script_BotCmd_SetStrafeTiming",
		"Program: seconds one strafe direction is held, random between min and max per leg.", "void", "float minSec, float maxSec", false, Script_BotCmd_SetStrafeTiming);
	pPlayerStruct->AddFunction("BotCmd_SetStrafeCrouch", "Script_BotCmd_SetStrafeCrouch",
		"Program: crouched strafe legs, 0 the brain's own mix, 1 never, 2 mixed into either brain.", "void", "int mode", false, Script_BotCmd_SetStrafeCrouch);
	pPlayerStruct->AddFunction("BotCmd_SetFireProfile", "Script_BotCmd_SetFireProfile",
		"Program: trigger cadence for the held weapon (0 hold, 1 tap per shot, 2 pull per burst), seconds between pulls, aim error cone in degrees.", "void",
		"int mode, float shotInterval, float aimErrorDeg", false, Script_BotCmd_SetFireProfile);
	pPlayerStruct->AddFunction("BotCmd_SetTrigger", "Script_BotCmd_SetTrigger",
		"Program: fire at the faced player while true; script decides on sight, ammo and target.", "void", "bool on", false, Script_BotCmd_SetTrigger);
	pPlayerStruct->AddFunction("BotCmd_PressButtons", "Script_BotCmd_PressButtons",
		"Program: hold these IN_ buttons for the next frame only.", "void", "int buttons", false, Script_BotCmd_PressButtons);
	pPlayerStruct->AddFunction("BotCmd_Face", "Script_BotCmd_Face",
		"Program: keep looking at a player.", "void", "entity target", false, Script_BotCmd_Face);
	pPlayerStruct->AddFunction("BotCmd_Kick", "Script_BotCmd_Kick",
		"Disconnect this fake client. Returns false for a human or an unknown slot.", "bool", "", false, Script_BotCmd_Kick);
	pPlayerStruct->AddFunction("BotCmd_ClearProgram", "Script_BotCmd_ClearProgram",
		"Program: stop moving and tracking, keep the current look.", "void", "", false, Script_BotCmd_ClearProgram);
}
