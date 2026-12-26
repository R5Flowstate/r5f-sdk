//======== Copyright (c) Valve Corporation, All rights reserved. ============//
//
// Purpose
//
//===========================================================================//
#include "core/stdafx.h"
#include <cfloat>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include "common/protocol.h"
#include "game/shared/shareddefs.h"
#include "game/shared/usercmd.h"
#include "game/shared/in_buttons.h"
#include "game/shared/weapon_types.h"
#include "game/shared/weapon_script_vars.h"
#include "game/server/movehelper_server.h"
#include "game/server/parallel_movement.h"
#include "gameinterface.h"
#include "player.h"
#include "player_command.h"
#include "bridge_cmd_chain.h"
#include "game/shared/dt_extend.h"
#include "game/shared/edict_dirty.h"
#include "game/shared/player_extend_sidecar.h"
#include "game/shared/activity_s3_to_s21.h"
#include "trigger_cannon.h"
#include "translocation.h"
#include "weapon_deferred_stop.h"
#include "bot_buttons.h"
#if defined(SDK_WIP)
#include "slop/portal/server/weapon_portalgun.h"
#endif // SDK_WIP

#include "engine/server/server.h"
#include "engine/shared/cmdq_shed.h"
#include "game/shared/sdk_entity_state.h"
#include "common/netmessages.h"
#include "vscript/vscript.h"

// NOTE[ AMOS ]: default tick interval (0.05) * default cvar value (10) = total time buffer of 0.5, which is the default of cvar 'sv_maxunlag'.
static ConVar sv_maxUserCmdProcessTicks("sv_maxUserCmdProcessTicks", "10", FCVAR_NONE, "Maximum number of client-issued UserCmd ticks that can be replayed in packet loss conditions, 0 to allow no restrictions.");

// The tick budget above was sized for a 20Hz tick; this floor keeps it in seconds so a
// faster tick never shrinks it below a client's largest legal command frametime.
static constexpr float USERCMD_PROCESS_BUDGET_MIN_SEC = 0.5f;

static ConVar bridge_usercmd_keep_ms("bridge_usercmd_keep_ms", "300", FCVAR_RELEASE,
	"[CMDQ-TRIM] unexecuted input the engine may keep queued per player, milliseconds. "
	"Converted to sv_usercmd_max_queued at the fastest legal command rate "
	"(usercmd_frametime_min) so the trim is a time window at any frame rate. 0 = stock count.",
	true, 0.f, true, 1200.f);

// Stock engine keep-cap (sv_usercmd_max_queued default).
static constexpr int USERCMD_KEEP_STOCK = 40;

//------------------------------------------------------------------------------
// Purpose: executes a null command for this player
//------------------------------------------------------------------------------
void CPlayer::RunNullCommand(void)
{
	IMoveHelper* const pMover = MoveHelperServer();
	if (!pMover)
		return;

	const edict_t nEdict = GetEdict();
	if (nEdict < 1 || nEdict == FL_EDICT_INVALID)
		return;

	CUserCmd cmd;

	float flOldFrameTime = gpGlobals->frameTime;
	float flOldCurTime = gpGlobals->curTime;

	cmd.frametime = flOldFrameTime;
	cmd.command_time = flOldCurTime;

	pl.fixangle = FIXANGLE_NONE;
	EyeAngles(&cmd.viewangles);

	SetTimeBase(gpGlobals->curTime);
	pMover->SetHost(this);

	PlayerRunCommand(&cmd, pMover);
	SetLastUserCommand(&cmd);

	gpGlobals->frameTime = flOldFrameTime;
	gpGlobals->curTime = flOldCurTime;

	pMover->SetHost(NULL);
}

//------------------------------------------------------------------------------
// Purpose: gets the eye angles of this player
// Input: *pAngles - 
// Output: QAngle*
//------------------------------------------------------------------------------
QAngle* CPlayer::EyeAngles(QAngle* pAngles)
{
	return CPlayer__EyeAngles(this, pAngles);
}

Vector3D* CPlayer::EyePosition(Vector3D* pPosition)
{
	return CPlayer__EyePosition(this, pPosition);
}

//------------------------------------------------------------------------------
// Purpose: sets the time base for this player
// Input: flTimeBase -
//------------------------------------------------------------------------------
// Seconds split into ticks + remainder. GetTimeBase is TICKS_TO_TIME(ticks)+remainder.
inline void CPlayer::SetTimeBase(float flTimeBase)
{
	const float flClamped = Max(flTimeBase, 0.0f);
	const int nTicks = static_cast<int>(flClamped / TICK_INTERVAL);

	SetLastUCmdSimulationTicks(nTicks);
	SetLastUCmdSimulationRemainderTime(Max(flClamped - TICKS_TO_TIME(nTicks), 0.0f));
	SetTotalExtraClientCmdTimeAttempted(0.0f);
}

//------------------------------------------------------------------------------
// Purpose: gets the time base for this player
//------------------------------------------------------------------------------
float CPlayer::GetTimeBase() const
{
	return TICKS_TO_TIME(m_lastUCmdSimulationTicks) + m_lastUCmdSimulationRemainderTime;
}

//------------------------------------------------------------------------------
// Purpose: sets the last user cmd simulation ticks
// Input: nTicks -
//------------------------------------------------------------------------------
void CPlayer::SetLastUCmdSimulationTicks(int nTicks)
{
	if (m_lastUCmdSimulationTicks != nTicks)
	{
		const edict_t nEdict = NetworkProp()->GetEdict();

		if (nEdict != FL_EDICT_INVALID)
		{
			_InterlockedOr16((SHORT*)gpGlobals->m_pEdicts + nEdict + 32, 0x200u);
		}

		m_lastUCmdSimulationTicks = nTicks;
	}
}

//------------------------------------------------------------------------------
// Purpose: sets the last user cmd simulation remainder time
// Input: nRemainderTime -
//------------------------------------------------------------------------------
void CPlayer::SetLastUCmdSimulationRemainderTime(float fRemainderTime)
{
	if (m_lastUCmdSimulationRemainderTime != fRemainderTime)
	{
		const edict_t nEdict = NetworkProp()->GetEdict();

		if (nEdict != FL_EDICT_INVALID)
		{
			_InterlockedOr16((SHORT*)gpGlobals->m_pEdicts + nEdict + 32, 0x200u);
		}

		m_lastUCmdSimulationRemainderTime = fRemainderTime;
	}
}

//------------------------------------------------------------------------------
// Purpose: sets the total extra client cmd time attempted
// Input: flAttemptedTime - 
//------------------------------------------------------------------------------
void CPlayer::SetTotalExtraClientCmdTimeAttempted(float flAttemptedTime)
{
	if (m_totalExtraClientCmdTimeAttempted != flAttemptedTime)
	{
		const edict_t nEdict = NetworkProp()->GetEdict();

		if (nEdict != FL_EDICT_INVALID)
		{
			_InterlockedOr16((SHORT*)gpGlobals->m_pEdicts + nEdict + 32, 0x200u);
		}

		m_totalExtraClientCmdTimeAttempted = flAttemptedTime;
	}
}

//------------------------------------------------------------------------------
// Purpose: processes user cmd's for this player
// Input: *cmds - 
// numCmds - 
// totalCmds - 
// droppedPackets - 
// paused - 
//------------------------------------------------------------------------------
// TODO: this code is experimental and has reported problems from players with
// high latency, needs to be debugged or a different approach needs to be taken!
// Defaulted to OFF for now
static ConVar sv_unlag_clamp("sv_unlag_clamp", "1", FCVAR_RELEASE, "Clamp the difference between player's time base and received command time to sv_maxunlag.");

// If command_time is still <=0 after the wire parse, derive it from tick_count.
// Do not add command_number.
static ConVar bridge_cmdtime_from_tick("bridge_cmdtime_from_tick", "1", FCVAR_RELEASE,
	"S21 bridge: if command_time is still <=0 after the wire parse, derive it from "
	"tick_count (TICKS_TO_TIME). Client emit (bridge_c2s_cmdtime_emit) wins when "
	"present. 1 = on (default fallback). 0 = never overwrite (wire-only).");

//------------------------------------------------------------------------------
// Clamp each command frametime into [0, bridge_usercmd_frametime_max] at intake.
//------------------------------------------------------------------------------
static ConVar bridge_usercmd_frametime_max("bridge_usercmd_frametime_max", "0.100", FCVAR_RELEASE,
	"[SUPPLY] largest per-command usercmd frametime this server accepts, seconds. Mirrors "
	"the client's own generation clamp; raise only if the client runs a timescale above 1.",
	true, 0.01f, true, 1.f);

static ConVar bridge_supply_enforce("bridge_supply_enforce", "1", FCVAR_RELEASE,
	"[SUPPLY] clamp each accepted usercmd frametime into [0, bridge_usercmd_frametime_max] "
	"at intake. 0 = accept the wire value unchanged (hostile-client hazard).");

static ConVar bridge_supply_wall("bridge_supply_wall", "0", FCVAR_DEVELOPMENTONLY,
	"[SUPPLY-WALL] log a slot-0 windowed summary (~4s) of accepted usercmd frametime vs "
	"wall clock at intake. 0 = off.");

struct SupplySlot_s
{
	double   m_dWinStartWall;
	int      m_nWinCmds;
	double   m_dWinFtSum;
	float    m_flWinFtMin;
	float    m_flWinFtMax;
	int      m_nWinClamped;
};
static SupplySlot_s s_supplySlots[MAX_PLAYERS];
static double s_dSupplyClampWarnWall = 0.0;

void CPlayer::ProcessUserCmds(CUserCmd* cmds, int numCmds, int totalCmds,
	int droppedPackets, bool paused)
{
	CmdChain_Bump(CMDCHAIN_INTAKE_CALLS);

	if (totalCmds <= 0)
		return;

	CmdChain_Bump(CMDCHAIN_INTAKE_CMDS, static_cast<uint64_t>(totalCmds));

	CUserCmd* lastCmd = &m_Commands[MAX_QUEUED_COMMANDS_PROCESS];
	const float maxUnlag = sv_maxunlag->GetFloat();
	const float timeBase = GetTimeBase();

	const bool bSupplyEnforce = bridge_supply_enforce.GetBool();
	const bool bSupplyWall = bridge_supply_wall.GetBool();
	const int nSupplySlot = GetEdict() - 1;
	const bool bSupplyActive = (bSupplyEnforce || bSupplyWall)
		&& nSupplySlot >= 0 && nSupplySlot < MAX_PLAYERS;
	const double dNowWall = bSupplyActive ? Plat_FloatTime() : 0.0;
	const float flFrameTimeMax = bridge_usercmd_frametime_max.GetFloat();

	// Re-assert laserSightColor / laserSightColorCustomized into DT_Player.
	LaserSightColorBridge_Think(this);
	CmdChain_Bump(CMDCHAIN_TICK_LASER);

	for (int i = totalCmds - 1; i >= 0; i--)
	{
		CUserCmd* cmd = &cmds[i];
		const int commandNumber = cmd->command_number;

		if (commandNumber <= m_latestCommandQueued)
			continue;

		// Claim the number only after the queue takes it; claiming first made dedupe discard the backup copy.
		const int lastCommandNumber = lastCmd->command_number;

		if (lastCommandNumber == MAX_QUEUED_COMMANDS_PROCESS)
			return;

		m_latestCommandQueued = commandNumber;

		// TODO: why are grenades not clamped to sv_maxunlag ???
		// TODO: the command_time is set from the client itself in CInput::CreateMove
		// to gpGlobals->curtime in the ucmd packet, perhaps just calculate it from
		// the server based on ucmd ticks ???
		// 
		// Possible solutions that need to be explored and worked out further
		// 
		// cmd->command_time = TICKS_TO_TIME(cmd->command_number + cmd->tick_count) // seems to be the closest, but also still manipulatable from the client.
		// cmd->command_time = TICKS_TO_TIME(client->GetDeltaTick + cmd->command_number) // delta tick is not necessarily the same as actual ucmd tick, and will be -1 on baseline request.
		// cmd->command_time = TICKS_TO_TIME(m_lastUCmdSimulationRemainderTime) + m_totalExtraClientCmdTimeAttempted; // player timebase; also up to 100ms difference between orig sent value.
		// 
		//... reverse more ticks and floats in CClient since there seem to be a
		// bunch still in the padded bytes, possibly one of them is what we could
		// and should actually use to get the remote client time since ucmd was sent.
		// Prefer client-emitted command_time (sub-tick via snapshot_interp_acc).
		// Only synthesize from tick when the wire left it empty (legacy gate-0).
		if (cmd->command_time <= 0.0f
			&& bridge_cmdtime_from_tick.GetBool()
			&& cmd->tick_count > 0)
		{
			cmd->command_time = TICKS_TO_TIME(cmd->tick_count);
		}

		if (sv_unlag_clamp.GetBool())
			cmd->command_time = Min(Max(cmd->command_time, Max(timeBase - maxUnlag, 0.0f)), timeBase + maxUnlag);

		if (bSupplyActive)
		{
			SupplySlot_s& s = s_supplySlots[nSupplySlot];
			const float flRawFrameTime = cmd->frametime; // the window stats report the wire value

			if (bSupplyEnforce)
			{
				const float flAllowed = Clamp(cmd->frametime, 0.0f, flFrameTimeMax);

				if (flAllowed != cmd->frametime)
				{
					cmd->frametime = flAllowed;
					++s.m_nWinClamped;
					CmdChain_Bump(CMDCHAIN_INTAKE_CLAMPED);

					if ((dNowWall - s_dSupplyClampWarnWall) > 2.0)
					{
						s_dSupplyClampWarnWall = dNowWall;
						Warning(eDLL_T::SERVER,
							"[SUPPLY] slot %d cmd=%u frametime %.5f out of range, clamped to %.5f\n",
							nSupplySlot, static_cast<uint32_t>(cmd->command_number),
							flRawFrameTime, flAllowed);
					}
				}
			}

			if (s.m_dWinStartWall == 0.0)
				s.m_dWinStartWall = dNowWall;

			++s.m_nWinCmds;
			s.m_dWinFtSum += flRawFrameTime;
			s.m_flWinFtMin = Min(s.m_flWinFtMin, flRawFrameTime);
			s.m_flWinFtMax = Max(s.m_flWinFtMax, flRawFrameTime);

			const double dWinDur = dNowWall - s.m_dWinStartWall;

			if (dWinDur >= 4.0 && s.m_nWinCmds > 0)
			{
				if (bSupplyWall && nSupplySlot == 0)
				{
					Msg(eDLL_T::SERVER,
						"[SUPPLY-WALL] slot0 win=%.2fs cmds=%d ftSum=%.4f lead=%+.4f ftMin=%.5f "
						"ftMax=%.5f clamped=%d\n",
						dWinDur, s.m_nWinCmds, s.m_dWinFtSum, s.m_dWinFtSum - dWinDur,
						s.m_flWinFtMin, s.m_flWinFtMax, s.m_nWinClamped);
				}

				s.m_dWinStartWall = dNowWall;
				s.m_nWinCmds = 0;
				s.m_dWinFtSum = 0.0;
				s.m_flWinFtMin = FLT_MAX;
				s.m_flWinFtMax = -FLT_MAX;
				s.m_nWinClamped = 0;
			}
		}

		CUserCmd* queuedCmd = &m_Commands[lastCommandNumber];
		queuedCmd->Copy(cmd);

		if (++lastCmd->command_number > player_userCmdsQueueWarning->GetInt())
		{
			const float curTime = float(Plat_FloatTime());

			if ((curTime - m_lastCommandCountWarnTime) > 0.5f)
				m_lastCommandCountWarnTime = curTime;
		}
	}

	lastCmd->tick_count += droppedPackets;
	m_bGamePaused = paused;
}

//------------------------------------------------------------------------------
// Purpose: runs user command for this player
// Input: *pUserCmd - 
// *pMover - 
//------------------------------------------------------------------------------
void CPlayer::PlayerRunCommand(CUserCmd* pUserCmd, IMoveHelper* pMover)
{
	CPlayer__PlayerRunCommand(this, pUserCmd, pMover);
	Translocation_OnPlayerRunCommand(this);
#if defined(SDK_WIP)
	Portal_OnPlayerRunCommand(this);
#endif // SDK_WIP
	SetLastUserCommand(pUserCmd);
}

//------------------------------------------------------------------------------
// Purpose: stores off a user command
// Input: *pUserCmd - 
//------------------------------------------------------------------------------
void CPlayer::SetLastUserCommand(CUserCmd* pUserCmd)
{
	m_LastCmd.Copy(pUserCmd);
}

const CUserCmd* CPlayer::GetPlacementUserCommand() const
{
	if (m_pCurrentCommand)
		return m_pCurrentCommand;

	if (m_LastCmd.command_number > 0)
		return &m_LastCmd;

	return nullptr;
}

static ConVar player_applyViewPunch("player_applyViewPunch", "0", FCVAR_RELEASE, "Whether to apply view punch from damage.");
static ConVar player_applyViewPunchDuringAim("player_applyViewPunchDuringAim", "0", FCVAR_RELEASE, "Whether to apply view punch from damage while aiming.");

//------------------------------------------------------------------------------
// Purpose: applies view punch to player view angles when taking damage
// Input: *player (this) - 
// inputInfo - 
//------------------------------------------------------------------------------
void Player_ApplyViewPunch(CPlayer* thisptr, const CTakeDamageInfo* inputInfo)
{
	if (!player_applyViewPunch.GetBool())
		return;

	if (thisptr->IsZooming() && !player_applyViewPunchDuringAim.GetBool())
		return;

	CPlayer__ApplyViewPunch(thisptr, inputInfo);
}

// The S30 client builds its client ragdoll from m_ragdollCreationOrigin/Yaw; the S3 dedi has no
// such props, so publish the dying player's point in the same tick the ragdoll request goes out.
static bool __fastcall Player_BecomeRagdoll(CPlayer* pPlayer, const float* pVelocity)
{
	if (pPlayer)
	{
		TriggerPass_EnsureAbsOrigin(pPlayer);
		const CBaseEntity* const pEntity = reinterpret_cast<const CBaseEntity*>(pPlayer);
		const Vector3D& origin = pEntity->Diag_AbsOrigin();
		const Vector3D& angles = pEntity->Diag_AbsRotation();
		if (std::isfinite(origin.x) && std::isfinite(origin.y) && std::isfinite(origin.z)
			&& std::isfinite(angles.y))
		{
			const float xyz[3] = { origin.x, origin.y, origin.z };
			PlayerExtend_SetVecAndF32(pPlayer, offsetof(PlayerExtendWire, m_ragdollCreationOrigin), xyz,
				offsetof(PlayerExtendWire, m_ragdollCreationYaw), angles.y);
			MarkEntityEdictDirty(pPlayer);
		}
		WeaponDeferredStop_OnOwnerDeath(pPlayer);
	}
	return CPlayer__BecomeRagdoll(pPlayer, pVelocity);
}

// Mode 1 disables timeBase rewind so the clock is a per-command accumulator.
// The push-up must stay on: it is what lifts a joining player's clock from 0 to
// server time, and script stamps effect and weapon times in server time.
static ConVar bridge_timebase_native("bridge_timebase_native", "1", FCVAR_RELEASE,
	"[TB-NATIVE] player sim clock model: 1 = disable the engine timeBase rewind so the "
	"clock is a pure per-command accumulator the client can reproduce; "
	"0 = stock engine clock (rewind on).",
	true, 0.f, true, 1.f);

// The push-up lands the clock half this window behind server time. The client
// carries hitch time into its next commands, so only time it could not carry
// (a hitch past two commands' worth, lost commands) reaches the push-up.
static ConVar bridge_clock_pushup_ms("bridge_clock_pushup_ms", "100", FCVAR_RELEASE,
	"[TB-NATIVE] mode 1: player clock lag (ms) before the engine push-up correction fires "
	"(stock 100). Lag is bounded by this value.", true, 100.f, true, 5000.f);

//------------------------------------------------------------------------------
// Recompute desired clock mode every call so a live convar flip stays consistent.
//------------------------------------------------------------------------------
static void Bridge_ApplyTimebaseMode(void)
{
	const int nMode = bridge_timebase_native.GetInt();

	const int nWantShift = (nMode >= 1) ? 0 : 1;
	const int nWantPush = bridge_clock_pushup_ms.GetInt();
	// The S30 client restores its clock on a push-up but never shifts its timers,
	// so the engine's player/weapon timer rebase leaves every timer one push ahead.
	const int nWantRebase = (nMode >= 1 && Bridge_ClientIsS30()) ? 0 : 1;

	static int s_nAppliedShift = -1;
	static int s_nAppliedPush = -1;
	static int s_nAppliedRebase = -1;

	if (s_nAppliedShift == nWantShift && s_nAppliedPush == nWantPush && s_nAppliedRebase == nWantRebase)
		return;

	ConVar* const pShift = g_pCVar->FindVar("sv_shiftPlayerSimTimeBackwards");
	ConVar* const pPush = g_pCVar->FindVar("sv_clockcorrection_msecs");
	ConVar* const pRebase = g_pCVar->FindVar("player_adjustTimersWithTimeBase");

	if (!pShift || !pPush || !pRebase)
	{
		static bool s_bWarnedUnregistered = false;

		if (!s_bWarnedUnregistered)
		{
			s_bWarnedUnregistered = true;
			Warning(eDLL_T::SERVER, "[TB-NATIVE] engine clock convars not registered yet -- retrying\n");
		}

		return; // do not mark applied; retry next call
	}

	pShift->SetValue(nWantShift);
	pPush->SetValue(nWantPush);
	pRebase->SetValue(nWantRebase);
	s_nAppliedShift = nWantShift;
	s_nAppliedPush = nWantPush;
	s_nAppliedRebase = nWantRebase;

	Msg(eDLL_T::SERVER, "[TB-NATIVE] clock mode applied: rewind=%s pushup=%d ms timer rebase=%s\n",
		(nWantShift == 0) ? "OFF" : "stock", nWantPush, (nWantRebase == 0) ? "OFF" : "stock");

	// host_limitlocal must stay 1: one usercmd per client frame. Never override it.
	static bool s_bCheckedCmdPerFrame = false;

	if (!s_bCheckedCmdPerFrame)
	{
		const ConVar* const pOneCmd = g_pCVar->FindVar("move_one_cmd_per_client_frame");

		if (pOneCmd)
		{
			s_bCheckedCmdPerFrame = true;

			if (!pOneCmd->GetBool())
				Warning(eDLL_T::SERVER,
					"[TB-NATIVE] move_one_cmd_per_client_frame is 0 -- the player sim clock will "
					"outrun server time and starve the execution gate\n");
		}
	}
}

//------------------------------------------------------------------------------
// The engine trims the queue to the newest sv_usercmd_max_queued commands on every
// simulate call, executed or not. Keep that a time window, not a command count.
//------------------------------------------------------------------------------
static void Bridge_ApplyUserCmdKeepCap(void)
{
	static ConVar* s_pKeep = nullptr;
	static ConVar* s_pFtMin = nullptr;
	static int s_nApplied = -1;

	if (!s_pKeep)
		s_pKeep = g_pCVar->FindVar("sv_usercmd_max_queued");
	if (!s_pFtMin)
		s_pFtMin = g_pCVar->FindVar("usercmd_frametime_min");
	if (!s_pKeep || !s_pFtMin)
		return;

	int nWant = USERCMD_KEEP_STOCK;
	const float flKeep = bridge_usercmd_keep_ms.GetFloat() * 0.001f;
	const float flFtMin = s_pFtMin->GetFloat();

	if (flKeep > 0.0f && flFtMin > 0.0f)
	{
		nWant = static_cast<int>(ceilf(flKeep / flFtMin));
		nWant = Clamp(nWant, USERCMD_KEEP_STOCK, MAX_QUEUED_COMMANDS_PROCESS);
	}

	if (nWant == s_nApplied && s_pKeep->GetInt() == nWant)
		return;

	s_pKeep->SetValue(nWant);
	s_nApplied = nWant;

	Msg(eDLL_T::SERVER, "[CMDQ-TRIM] sv_usercmd_max_queued = %d (%.0fms at %.1f cmd/s)\n",
		nWant, static_cast<double>(flKeep * 1000.0f),
		flFtMin > 0.0f ? static_cast<double>(1.0f / flFtMin) : 0.0);
}

static ConVar bridge_gate_trace("bridge_gate_trace", "0", FCVAR_DEVELOPMENTONLY,
	"[SIMCLOCK] log a slot-0 queue/clock line every N player simulations (0 = off).",
	true, 0.f, true, 8192.f);

//------------------------------------------------------------------------------
// Standing queue drain: bounded curTime slack while unexecuted time exceeds the target.
//------------------------------------------------------------------------------
static ConVar bridge_cmdqueue_drain("bridge_cmdqueue_drain", "1", FCVAR_RELEASE,
	"[CMDQ] burn off a standing usercmd queue by granting the execution gate a "
	"bounded curTime slack while the queue holds more unexecuted player time than "
	"the standing target. 0 = stock, queue depth unregulated.");

static ConVar bridge_cmdqueue_target_ms("bridge_cmdqueue_target_ms", "25", FCVAR_RELEASE,
	"[CMDQ] most unexecuted player time the queue may stand at, milliseconds. This "
	"is the client's jitter buffer and equally its input-latency floor. With "
	"bridge_cmdqueue_adaptive it is the ceiling of the RTT-scaled target; without "
	"it, the constant target.",
	true, 0.f, true, 500.f);

static ConVar bridge_cmdqueue_adaptive("bridge_cmdqueue_adaptive", "1", FCVAR_RELEASE,
	"[CMDQ] rest the standing queue at bridge_cmdqueue_rtt_frac of the client's "
	"measured RTT instead of a constant bridge_cmdqueue_target_ms, capped by that "
	"convar and floored at one command on loopback, two on a measured path. "
	"Unknown RTT (bots, stats not yet primed) keeps the cap. 0 = constant target.");

static ConVar bridge_cmdqueue_rtt_frac("bridge_cmdqueue_rtt_frac", "0.5", FCVAR_RELEASE,
	"[CMDQ] fraction of the measured RTT held as the adaptive standing-queue target.",
	true, 0.f, true, 2.f);

//------------------------------------------------------------------------------
// Bound standing charge by shaving queued command frametimes, oldest first.
//------------------------------------------------------------------------------
static ConVar bridge_cmdqueue_govern("bridge_cmdqueue_govern", "1", FCVAR_RELEASE,
	"[CMDQ-GOV] bound the standing charge (queued frametime + sim clock beyond "
	"curTime) by shaving queued command frametimes, oldest first, down to the "
	"engine's own per-command floor. 0 = unbounded, oversupply parks as standing "
	"input latency.");

// The dedi raises a smaller executed frametime back to ~2.857ms (1/350), so a
// shave below that re-inflates at execute time.
static constexpr float CMDQ_MIN_FRAMETIME = 0.003f;

// Below this speed (units/s, squared) a grounded player with no input is at rest.
static constexpr float CMDQ_REST_SPEED_SQR = 1.0f;

static ConVar bridge_cmdqueue_move_shave_frac("bridge_cmdqueue_move_shave_frac", "0.25", FCVAR_RELEASE,
	"[CMDQ-GOV] while the queued window only moves (no fire, zoom or switch), shave at most "
	"this fraction of each command's frametime. The execution gate admits exactly the arrival "
	"rate, so without it a backlog from any stall stands as input latency for as long as the "
	"player keeps moving. 0 = never shave while moving.",
	true, 0.f, true, 1.f);

static ConVar bridge_cmdqueue_move_shave_min_ms("bridge_cmdqueue_move_shave_min_ms", "50", FCVAR_RELEASE,
	"[CMDQ-GOV] smallest backlog over the target, milliseconds, that the movement shave acts on. "
	"Every shaved command shows up as a prediction correction, so ordinary queue jitter is left "
	"alone and only a stall's backlog is drained.",
	true, 0.f, true, 1000.f);

static ConVar bridge_cmdqueue_slack_ms("bridge_cmdqueue_slack_ms", "15", FCVAR_RELEASE,
	"[CMDQ] largest curTime slack granted per simulate call, milliseconds. Raised to "
	"the head command's own frametime when that is larger, and never above one tick.",
	true, 0.f, true, 50.f);

//------------------------------------------------------------------------------
// Purpose: unexecuted player time held in the queue.
// Output: head command's frametime -- a slack below it admits nothing, so it is
//         the floor on any grant worth making.
//------------------------------------------------------------------------------
static float Player_QueuedCommandTime(const CPlayer* const player, const int nQueued,
	float& flHeadFrameTime)
{
	flHeadFrameTime = 0.0f;

	const int nCount = Min(nQueued, MAX_QUEUED_COMMANDS_PROCESS);
	if (nCount <= 0)
		return 0.0f;

	float flPending = 0.0f;
	for (int i = 0; i < nCount; ++i)
		flPending += player->Cmdq_QueuedCommandFrameTime(i);

	flHeadFrameTime = player->Cmdq_QueuedCommandFrameTime(0);
	return flPending;
}

//------------------------------------------------------------------------------
// Purpose: unexecuted player time the drain rests at.
//------------------------------------------------------------------------------
static float Player_CmdQueueTargetTime(const CPlayer* const player, const float flHeadFrameTime)
{
	const float flCap = bridge_cmdqueue_target_ms.GetFloat() * 0.001f;

	if (!bridge_cmdqueue_adaptive.GetBool())
		return flCap;

	const int nSlot = player->GetEdict() - 1;

	if (nSlot < 0 || nSlot >= MAX_PLAYERS)
		return flCap;

	const CClient* const pClient = g_pServer->GetClient(nSlot);
	const CNetChan* const pChan = (pClient && pClient->IsHumanPlayer())
		? pClient->GetNetChan() : nullptr;

	if (!pChan)
		return flCap;

	const float flRtt = pChan->GetAvgLatency(FLOW_OUTGOING);

	if (flRtt < 0.0f)
		return flCap;

	if (flRtt == 0.0f && pChan->GetTotalPackets(FLOW_INCOMING) < NET_FRAMES_BACKUP)
		return flCap;

	// A path that measures above zero has real arrival jitter; one standing
	// command is no buffer against a single late packet, so rest at two.
	// Loopback (primed zero) keeps the single-command floor.
	float flFloor = flHeadFrameTime;

	if (flHeadFrameTime > 0.0f && flRtt > 0.0f)
		flFloor = flHeadFrameTime * 2.0f;

	return Max(flFloor, Min(flCap, flRtt * bridge_cmdqueue_rtt_frac.GetFloat()));
}

//------------------------------------------------------------------------------
// Purpose: true while the queued window carries time-critical input: attack or
// zoom held, or a weapon-switch edge. Shaving frametimes there rewrites hold
// durations and switch timing the client already predicted (first-pull bow lag:
// a weapon-Give stall parked q=87, the shave cost 0.34s of hold and the client
// mispredicted timeBase/origin/punch/zoom on first release).
//------------------------------------------------------------------------------
static bool Player_QueuedCommandsHoldFireOrSwitch(const CPlayer* const player, const int nCount)
{
	if (!player || nCount <= 0)
		return false;

	const int nBaseSlot = player->Cmdq_QueuedCommandCycleslot(0);
	const int nBaseIndex = player->Cmdq_QueuedCommandWeaponIndex(0);
	const int nBaseSelect = player->Cmdq_QueuedCommandWeaponSelect(0);
	const int nBaseImpulse = player->Cmdq_QueuedCommandImpulse(0);

	for (int i = 0; i < nCount; ++i)
	{
		if (player->Cmdq_QueuedCommandButtons(i) & (IN_ATTACK | BOTBTN_ZOOM | BOTBTN_ZOOM_TOGGLE))
			return true;

		if (player->Cmdq_QueuedCommandCycleslot(i) != nBaseSlot
			|| player->Cmdq_QueuedCommandWeaponIndex(i) != nBaseIndex
			|| player->Cmdq_QueuedCommandWeaponSelect(i) != nBaseSelect
			|| player->Cmdq_QueuedCommandImpulse(i) != nBaseImpulse)
			return true;
	}

	// Switch issued on the head command itself: no edge across the window yet,
	// but the weapon frame is still being re-timed.
	return nBaseSlot != WEAPON_INVENTORY_SLOT_INVALID;
}

//------------------------------------------------------------------------------
// Purpose: true unless the player rests on the ground with no input across the
// queued window. Movement integrates each command's frametime, so a shaved
// command lands somewhere the client did not predict; only a resting player
// ends up in the same place either way.
//------------------------------------------------------------------------------
static bool Player_QueuedCommandsMove(const CPlayer* const player, const int nCount)
{
	if (!player || nCount <= 0)
		return false;

	if (!(player->GetFlags() & FL_ONGROUND) || player->Diag_AbsVelocity().LengthSqr() > CMDQ_REST_SPEED_SQR)
		return true;

	for (int i = 0; i < nCount; ++i)
	{
		if (player->Cmdq_QueuedCommandButtons(i) || player->Cmdq_QueuedCommandHasMove(i))
			return true;
	}
	return false;
}

static ConVar bridge_cmdqueue_shed("bridge_cmdqueue_shed", "1", FCVAR_RELEASE,
	"[CMDQ-SHED] a client that announces sdk_cmdq_shed drops the oversupply from its own coming "
	"commands, which it predicts, instead of the server shaving commands it already predicted. "
	"The server shave stays the fallback past bridge_cmdqueue_shed_fallback_ms. 0 = server shave only.");

static ConVar bridge_cmdqueue_shed_frac("bridge_cmdqueue_shed_frac", "0.25", FCVAR_RELEASE,
	"[CMDQ-SHED] most of each client command's frametime a shed request may drop.",
	true, 0.05f, true, 0.9f);

static ConVar bridge_cmdqueue_shed_min_ms("bridge_cmdqueue_shed_min_ms", "5", FCVAR_RELEASE,
	"[CMDQ-SHED] smallest unrequested excess over the target, milliseconds, worth a request.",
	true, 1.f, true, 100.f);

static ConVar bridge_cmdqueue_shed_fallback_ms("bridge_cmdqueue_shed_fallback_ms", "250", FCVAR_RELEASE,
	"[CMDQ-SHED] excess over the target, milliseconds, past which the server also shaves for a "
	"shedding client: one that stops paying, or a stall too large to wait out.",
	true, 50.f, true, 2000.f);

struct CmdqShed_s
{
	uint32_t m_nOwner;   // entity handle of the player this slot belongs to
	uint32_t m_nSeq;
	double   m_dSentAt;  // Plat_FloatTime of the last request
	float    m_flAmount; // seconds asked for by the last request
	float    m_flWindow; // seconds the client needs to pay it
	float    m_flRtt;
};
static CmdqShed_s s_cmdqShed[MAX_PLAYERS];

//------------------------------------------------------------------------------
// Purpose: the client's shed capability, from its connect userinfo.
//------------------------------------------------------------------------------
static bool Player_CmdqShedCapable(const CPlayer* const player)
{
	const int nSlot = player->GetEdict() - 1;
	if (!bridge_cmdqueue_shed.GetBool() || nSlot < 0 || nSlot >= MAX_PLAYERS || player->IsBot())
		return false;
	return g_pServer->GetClientExtended(nSlot)->IsCmdqShedCapable();
}

static CmdqShed_s& Player_CmdqShedSlot(const CPlayer* const player)
{
	CmdqShed_s& s = s_cmdqShed[player->GetEdict() - 1];
	const uint32_t nOwner = SDKEntityState_GetHandle(player).Raw();
	if (s.m_nOwner != nOwner)
	{
		s = CmdqShed_s{};
		s.m_nOwner = nOwner;
	}
	return s;
}

//------------------------------------------------------------------------------
// Purpose: requested time the queue cannot show yet: the request travels one way,
// the shortened commands travel back, and the client pays over m_flWindow.
//------------------------------------------------------------------------------
static float Player_CmdqShedOutstanding(const CmdqShed_s& s, const double dNow)
{
	if (s.m_flAmount <= 0.0f)
		return 0.0f;
	const float flPaid = static_cast<float>(dNow - s.m_dSentAt) - s.m_flRtt;
	if (flPaid <= 0.0f)
		return s.m_flAmount;
	if (flPaid >= s.m_flWindow)
		return 0.0f;
	return s.m_flAmount * (1.0f - flPaid / s.m_flWindow);
}

//------------------------------------------------------------------------------
// Purpose: ask the client to drop flExcess from its coming commands.
// Output: false when the request could not be sent.
//------------------------------------------------------------------------------
static bool Player_CmdqShedRequest(const CPlayer* const player, CmdqShed_s& s, float flExcess, const double dNow)
{
	const int nSlot = player->GetEdict() - 1;
	CClient* const pClient = g_pServer->GetClient(nSlot);
	CNetChan* const pChan = pClient ? pClient->GetNetChan() : nullptr;
	if (!pClient || !pClient->IsActive() || !pChan)
		return false;

	const float flFrac = bridge_cmdqueue_shed_frac.GetFloat();
	flExcess = Min(flExcess, CMDQ_SHED_MAX_REQUEST);

	CmdqShedFrame_t frame;
	frame.nMagic = CMDQ_SHED_MAGIC;
	frame.nSeq = ++s.m_nSeq;
	frame.flShed = flExcess;
	frame.flFrac = flFrac;

	NET_ScriptMessage msg;
	msg.InitWrite();
	msg.m_bIsTyped = false;
	msg.SetReliable(false);
	msg.m_DataOut.WriteBytes(&frame, sizeof(frame));
	if (msg.m_DataOut.IsOverflowed() || !pClient->SendNetMsgEx(&msg, false, false, false))
		return false;

	const float flRtt = pChan->GetAvgLatency(FLOW_OUTGOING);
	s.m_dSentAt = dNow;
	s.m_flAmount = flExcess;
	s.m_flRtt = (flRtt > 0.0f && flRtt < 1.0f) ? flRtt : 0.1f;
	// Commands come at least every tick; the client drops flFrac of each.
	s.m_flWindow = flExcess / flFrac + TICK_INTERVAL * 2.0f;

	static uint32_t s_nRequests = 0;
	if (++s_nRequests <= 64 || (s_nRequests % 256) == 0)
		Msg(eDLL_T::SERVER, "[CMDQ-SHED] #%u slot %d seq %u asked the client to drop %.4fs (at most %.0f%% of each command)\n",
			s_nRequests, nSlot, frame.nSeq, flExcess, flFrac * 100.0f);
	return true;
}

static ConVar bridge_clock_jump_probe("bridge_clock_jump_probe", "1", FCVAR_RELEASE,
	"[TB-JUMP] log when a player's sim clock moves by more than the frametimes of the "
	"commands that ran (engine clock correction). Rate limited.");

static constexpr int CLOCK_PROBE_CMDS = 64;

//------------------------------------------------------------------------------
// Purpose: report a sim clock step that the executed commands do not explain.
// Output: the step, 0 when the commands explain the clock.
//------------------------------------------------------------------------------
static float Player_ClockJumpProbe(const CPlayer* const player, const float flBefore,
	const float* const pFt, const int nFt, const int nQueuedBefore, const int nQueuedAfter,
	const float flCurTime)
{
	const int nRun = Max(0, nQueuedBefore - nQueuedAfter);
	if (nRun > nFt)
		return 0.0f;

	float flExpected = 0.0f;
	for (int i = 0; i < nRun; ++i)
		flExpected += Max(pFt[i], 0.0f);

	const float flAfter = player->GetTimeBase();
	const float flJump = (flAfter - flBefore) - flExpected;

	// The remainder quantizes to 1/1023 of a tick per command.
	if (fabsf(flJump) < 0.005f)
		return 0.0f;

	static uint32_t s_nJumps = 0;
	if (++s_nJumps <= 64 || (s_nJumps % 256) == 0)
		Warning(eDLL_T::SERVER,
			"[TB-JUMP] #%u slot %d clock %.4f -> %.4f, commands ran %.4f, jump %+.4f "
			"(q=%d run=%d curTime=%.4f lag=%.4f)\n",
			s_nJumps, player->GetEdict() - 1, flBefore, flAfter, flExpected, flJump,
			nQueuedBefore, nRun, flCurTime, flCurTime - (flBefore + flExpected));
	return flJump;
}

static ConVar bridge_clock_lag_probe("bridge_clock_lag_probe", "0", FCVAR_DEVELOPMENTONLY,
	"[CLOCK-LAG] every 10 s: how far human players' sim clocks sit behind server time "
	"after their commands ran, and how many clock jumps the engine made.");

struct ClockLagWindow_s
{
	double m_dStartWall;
	double m_dLagSum;
	float  m_flLagMax;
	int    m_nSamples;
	int    m_nPushUps;
	int    m_nBackSteps;
};
static ClockLagWindow_s s_clockLag;

//------------------------------------------------------------------------------
// Purpose: sample one human simulate: lag = server time - sim clock after the run.
//------------------------------------------------------------------------------
static void Player_ClockLagProbe(const CPlayer* const player, const float flCurTime, const float flJump)
{
	const double dNow = Plat_FloatTime();
	ClockLagWindow_s& w = s_clockLag;

	if (w.m_dStartWall == 0.0)
		w.m_dStartWall = dNow;

	const float flLag = flCurTime - player->GetTimeBase();
	w.m_dLagSum += flLag;
	w.m_flLagMax = (w.m_nSamples == 0) ? flLag : Max(w.m_flLagMax, flLag);
	++w.m_nSamples;

	if (flJump > 0.0f)
		++w.m_nPushUps;
	else if (flJump < 0.0f)
		++w.m_nBackSteps;

	if (dNow - w.m_dStartWall < 10.0)
		return;

	Msg(eDLL_T::SERVER,
		"[CLOCK-LAG] %.0f s: humans' sim clock behind server time avg %.4f max %.4f over %d simulates, "
		"%d push-up(s), %d back-step(s) (push-up at %d ms)\n",
		dNow - w.m_dStartWall, w.m_dLagSum / w.m_nSamples, w.m_flLagMax, w.m_nSamples,
		w.m_nPushUps, w.m_nBackSteps, bridge_clock_pushup_ms.GetInt());

	w = {};
	w.m_dStartWall = dNow;
}

//------------------------------------------------------------------------------
// Purpose: run physics simulation for player
// Input: *player (this) -
// numPerIteration -
// adjustTimeBase -
//------------------------------------------------------------------------------
// Positive lead: sim clock is ahead of server time, so queued cmds are held.
static bool Player_PhysicsSimulateBody(CPlayer* player, int numPerIteration, bool adjustTimeBase);

bool Player_PhysicsSimulate(CPlayer* player, int numPerIteration, bool adjustTimeBase)
{
	if (ParallelMove_Enabled())
		return ParallelMove_PlayerRound(player, numPerIteration, adjustTimeBase, &Player_PhysicsSimulateBody);
	return Player_PhysicsSimulateBody(player, numPerIteration, adjustTimeBase);
}

static bool Player_PhysicsSimulateBody(CPlayer* player, int numPerIteration, bool adjustTimeBase)
{
	if (!player->IsBot())
	{
		static int s_nLastPredState = -1;
		const uint8_t* const pRaw = reinterpret_cast<const uint8_t*>(player);
		const int nState = pRaw[0x6104] | (pRaw[0x6105] << 8) | (pRaw[0x6106] << 16);
		if (nState != s_nLastPredState)
		{
			s_nLastPredState = nState;
			const char* const pszPredict = g_pEngineServer ? g_pEngineServer->GetClientConVarValue(player->GetEdict(), "cl_predict") : nullptr;
			const char* const pszWeapons = g_pEngineServer ? g_pEngineServer->GetClientConVarValue(player->GetEdict(), "cl_predictweapons") : nullptr;
			const char* const pszLag = g_pEngineServer ? g_pEngineServer->GetClientConVarValue(player->GetEdict(), "cl_lagcompensation") : nullptr;
			const char* const pszRate = g_pEngineServer ? g_pEngineServer->GetClientConVarValue(player->GetEdict(), "cl_updaterate_mp") : nullptr;
			const char* const pszFov = g_pEngineServer ? g_pEngineServer->GetClientConVarValue(player->GetEdict(), "cl_fovScale") : nullptr;
			const char* const pszMods = g_pEngineServer ? g_pEngineServer->GetClientConVarValue(player->GetEdict(), "sdk_mods") : nullptr;
			Warning(eDLL_T::SERVER, "[PRED-STATE] slot %d lag %d predicts %d predEnabled %d | userinfo cl_predict='%s' cl_predictweapons='%s' cl_lagcompensation='%s' | rate='%s' fov='%s' mods='%.40s'\n",
				player->GetEdict() - 1, pRaw[0x6104], pRaw[0x6105], pRaw[0x6106],
				pszPredict ? pszPredict : "", pszWeapons ? pszWeapons : "", pszLag ? pszLag : "",
				pszRate ? pszRate : "", pszFov ? pszFov : "", pszMods ? pszMods : "");
		}
	}

	CClientExtended* const cle = g_pServer->GetClientExtended(player->GetEdict() - 1);
	int numUserCmdProcessTicksMax = sv_maxUserCmdProcessTicks.GetInt();

	if (numUserCmdProcessTicksMax > 0 && TICK_INTERVAL > 0.0f)
		numUserCmdProcessTicksMax = Max(numUserCmdProcessTicksMax,
			static_cast<int>(ceilf(USERCMD_PROCESS_BUDGET_MIN_SEC / TICK_INTERVAL)));

	Bridge_ApplyTimebaseMode();
	Bridge_ApplyUserCmdKeepCap();

	if (numUserCmdProcessTicksMax && gpGlobals->gameMode != GameMode_t::SP_MODE) // don't apply this filter in SP games
		cle->InitializeMovementTimeForUserCmdProcessing(numUserCmdProcessTicksMax, TICK_INTERVAL);
	else // Otherwise we don't care to track time
		cle->SetRemainingMovementTimeForUserCmdProcessing(FLT_MAX);

	CmdChain_Bump(CMDCHAIN_SIM_CALLS);
	CmdChain_Bump(player->IsBot() ? CMDCHAIN_SIM_BOT : CMDCHAIN_SIM_STOCK);

	const int nQueuedBefore = player->Cmdq_QueuedCommandCount();

	// An empty queue here means the native body runs a null command: a missed
	// server tick for this player. Bots idle empty all the time; humans should
	// almost never starve, so count humans only to keep the signal readable.
	if (nQueuedBefore == 0 && !player->IsBot())
		CmdChain_Bump(CMDCHAIN_SIM_STARVED);

	const float flSavedCurTime = gpGlobals->curTime;
	float flSlack = 0.0f;
	float flPending = 0.0f;
	float flTarget = -1.0f; // negative = drain did not evaluate this call
	const bool bWorldFreeze = GameTimescale_WorldScale() < 1.0f;

	if (!bWorldFreeze && nQueuedBefore > 1 &&
		(bridge_cmdqueue_drain.GetBool() || bridge_cmdqueue_govern.GetBool()))
	{
		float flHeadFrameTime = 0.0f;
		flPending = Player_QueuedCommandTime(player, nQueuedBefore, flHeadFrameTime);

		flTarget = Player_CmdQueueTargetTime(player, flHeadFrameTime);

		if (bridge_cmdqueue_govern.GetBool() && !player->IsBot())
		{
			const float flCharge = player->GetTimeBase() + flPending - flSavedCurTime;
			float flExcess = flCharge
				- (flTarget + bridge_cmdqueue_slack_ms.GetFloat() * 0.001f);

			// A shedding client pays the excess on commands it has not predicted yet; the
			// server shave below then only takes what lies past the fallback.
			if (Player_CmdqShedCapable(player))
			{
				CmdqShed_s& shed = Player_CmdqShedSlot(player);
				const double dNow = Plat_FloatTime();
				const float flUnrequested = flExcess - Player_CmdqShedOutstanding(shed, dNow);
				if (flUnrequested >= bridge_cmdqueue_shed_min_ms.GetFloat() * 0.001f)
					Player_CmdqShedRequest(player, shed, flUnrequested, dNow);
				flExcess -= bridge_cmdqueue_shed_fallback_ms.GetFloat() * 0.001f;
			}

			// A compressed hold is a corrupted hold: while the window carries
			// attack/zoom input or a weapon-switch edge the backlog drains with
			// intact frametimes instead of being shaved.
			const int nWindow = Min(nQueuedBefore, MAX_QUEUED_COMMANDS_PROCESS);
			const bool bFireWindow = Player_QueuedCommandsHoldFireOrSwitch(player, nWindow);
			const bool bMoveWindow = !bFireWindow && Player_QueuedCommandsMove(player, nWindow);
			const float flMoveFrac = bridge_cmdqueue_move_shave_frac.GetFloat();
			const bool bHoldWindow = bFireWindow || (bMoveWindow && (flMoveFrac <= 0.0f
				|| flExcess < bridge_cmdqueue_move_shave_min_ms.GetFloat() * 0.001f));

			if (bHoldWindow)
			{
				static uint32_t s_nGovSkips = 0;
				if (++s_nGovSkips <= 4 || (s_nGovSkips % 512) == 0)
					DevMsg(eDLL_T::SERVER, "[CMDQ-GOV] skip shave: %s window (q=%d charge=%.4f)\n",
						bFireWindow ? "fire/switch" : "movement", nQueuedBefore, flCharge);
			}

			if (!bHoldWindow && flExcess > 0.001f)
			{
				const int nCount = Min(nQueuedBefore, MAX_QUEUED_COMMANDS_PROCESS);
				float flShaved = 0.0f;

				for (int i = 0; i < nCount && flExcess > 0.0f; ++i)
				{
					const float flFt = player->Cmdq_QueuedCommandFrameTime(i);
					// A moving player lands where the client did not predict by the
					// shaved time times speed; a bounded cut keeps that under a unit.
					const float flRoom = bMoveWindow
						? Min(flFt * flMoveFrac, flFt - CMDQ_MIN_FRAMETIME)
						: flFt - CMDQ_MIN_FRAMETIME;
					const float flCut = Min(flExcess, flRoom);

					if (flCut <= 0.0f)
						continue;

					player->Cmdq_SetQueuedCommandFrameTime(i, flFt - flCut);
					flShaved += flCut;
					flExcess -= flCut;
				}

				if (flShaved > 0.0f)
				{
					flPending -= flShaved;
					flHeadFrameTime = player->Cmdq_QueuedCommandFrameTime(0);

					static uint32_t s_nGovLogs = 0;
					if (++s_nGovLogs <= 64 || (s_nGovLogs % 256) == 0)
						Warning(eDLL_T::SERVER,
							"[CMDQ-GOV] #%u slot %d shaved %.4fs of oversupply "
							"(q=%d charge=%.4f target=%.4f move=%d)\n",
							s_nGovLogs, player->GetEdict() - 1, flShaved,
							nQueuedBefore, flCharge, flTarget, bMoveWindow ? 1 : 0);
				}
			}
		}

		if (bridge_cmdqueue_drain.GetBool() && flPending > flTarget && flHeadFrameTime > 0.0f)
		{
			const float flCap = Min(Max(bridge_cmdqueue_slack_ms.GetFloat() * 0.001f,
				flHeadFrameTime), TICK_INTERVAL);

			flSlack = Min(flPending - flTarget, flCap);
			gpGlobals->curTime = flSavedCurTime + flSlack;

			static bool s_bDrainAnnounced = false;
			if (!s_bDrainAnnounced)
			{
				s_bDrainAnnounced = true;
				Warning(eDLL_T::SERVER,
					"[CMDQ] FIRST FIRE -- draining standing usercmd queue (slot %d q=%d "
					"pending=%.4fs target=%.4fs slack=%.4fs)\n",
					player->GetEdict() - 1, nQueuedBefore, flPending, flTarget, flSlack);
			}
		}
	}

	const int nRunCountBefore = PlayerMove_RunCount(player);
	// The client advances its clock by exactly the frametimes it predicted; any
	// other step here (push-up correction) desyncs every absolute stamp.
	const bool bClockProbe = bridge_clock_jump_probe.GetBool() && !player->IsBot();
	const float flTimeBaseBefore = bClockProbe ? player->GetTimeBase() : 0.0f;
	float flQueuedFt[CLOCK_PROBE_CMDS];
	const int nProbeCmds = bClockProbe ? Min(nQueuedBefore, CLOCK_PROBE_CMDS) : 0;
	for (int i = 0; i < nProbeCmds; ++i)
		flQueuedFt[i] = player->Cmdq_QueuedCommandFrameTime(i);

	const bool bResult = CPlayer__PhysicsSimulate(player, numPerIteration, adjustTimeBase);
	const int nRanNow = PlayerMove_RunCount(player) - nRunCountBefore;

	if (bClockProbe)
	{
		const float flJump = Player_ClockJumpProbe(player, flTimeBaseBefore, flQueuedFt, nProbeCmds,
			nQueuedBefore, player->Cmdq_QueuedCommandCount(), flSavedCurTime + flSlack);

		if (bridge_clock_lag_probe.GetBool())
			Player_ClockLagProbe(player, flSavedCurTime, flJump);
	}

	if (flSlack > 0.0f)
	{
		gpGlobals->curTime = flSavedCurTime;
		player->SetLastSimulateTime(flSavedCurTime);
	}

	const int nQueuedAfter = player->Cmdq_QueuedCommandCount();
	const int nDequeued = Max(0, nQueuedBefore - nQueuedAfter);
	const int nRun = Min(nDequeued, Max(0, nRanNow));
	const int nTrimmed = nDequeued - nRun;

	CmdChain_Bump(CMDCHAIN_SIM_EXECUTED, static_cast<uint64_t>(nRun));

	if (nTrimmed > 0)
	{
		CmdChain_Bump(CMDCHAIN_SIM_TRIMMED, static_cast<uint64_t>(nTrimmed));

		static uint32_t s_nTrimLogs = 0;
		if (!player->IsBot() && (++s_nTrimLogs <= 8 || (s_nTrimLogs % 256) == 0))
			Warning(eDLL_T::SERVER,
				"[CMDQ-TRIM] #%u slot %d: engine discarded %d unexecuted command(s) (q=%d -> %d)\n",
				s_nTrimLogs, player->GetEdict() - 1, nTrimmed, nQueuedBefore, nQueuedAfter);
	}
	CmdChain_Bump(CMDCHAIN_SIM_QUEUE_LEFT, static_cast<uint64_t>(Max(0, nQueuedAfter)));

	if ((player->GetEdict() - 1) == 0)
	{
		const double dLead = static_cast<double>(player->GetTimeBase())
			- static_cast<double>(gpGlobals->curTime);

		CmdChain_NoteGate(nQueuedBefore, nRun, dLead);

		static uint32_t s_nSimCalls = 0;
		const int nTrace = bridge_gate_trace.GetInt();

		++s_nSimCalls;

		if (nTrace > 0)
		{
			// charge = lead + pending, both post-run. A step here is a supply/wall mismatch at ingest.
			float flHeadPost = 0.0f;
			const float flPendPost =
				Player_QueuedCommandTime(player, nQueuedAfter, flHeadPost);
			const float flCharge = static_cast<float>(dLead) + flPendPost;

			static float s_flLastCharge = 0.0f;
			if (fabsf(flCharge - s_flLastCharge) > 0.008f)
			{
				Warning(eDLL_T::SERVER,
					"[CMDQ-CHARGE] slot0 chg %.4f -> %.4f (q=%d run=%d headFt=%.4f)\n",
					s_flLastCharge, flCharge, nQueuedBefore, nRun, flHeadPost);
				s_flLastCharge = flCharge;
			}

			if ((s_nSimCalls % static_cast<uint32_t>(nTrace)) == 0)
			{
				if (flTarget < 0.0f)
					flTarget = Player_CmdQueueTargetTime(player, 0.0f);

				float flRttOut = -1.0f, flRttIn = -1.0f;
				int64_t nTpIn = -1;
				const CClient* const pClient = g_pServer->GetClient(0);
				const CNetChan* const pChan = (pClient && pClient->IsHumanPlayer())
					? pClient->GetNetChan() : nullptr;

				if (pChan)
				{
					flRttOut = pChan->GetAvgLatency(FLOW_OUTGOING);
					flRttIn = pChan->GetAvgLatency(FLOW_INCOMING);
					nTpIn = pChan->GetTotalPackets(FLOW_INCOMING);
				}

				Msg(eDLL_T::SERVER,
					"[SIMCLOCK] slot0 calls=%u q=%d->%d run=%d nPerIter=%d lead=%+.4f "
					"pend=%.4f tgt=%.4f slack=%.4f chg=%.4f rttO=%.4f rttI=%.4f tpI=%lld\n",
					s_nSimCalls, nQueuedBefore, nQueuedAfter, nRun, numPerIteration, dLead,
					static_cast<double>(flPending), static_cast<double>(flTarget),
					static_cast<double>(flSlack), static_cast<double>(flCharge),
					static_cast<double>(flRttOut), static_cast<double>(flRttIn), nTpIn);
			}
		}
	}

	CmdChain_Report();

	return bResult;
}

/*
=====================
CC_CreateFakePlayer_f

  Creates a fake player
  on the server
=====================
*/
static void CC_CreateFakePlayer_f(const CCommand& args)
{
	if (UTIL_GetCommandClient() != nullptr)
	{
		Warning(eDLL_T::SERVER, "sv_addbot: rejected, server console only\n");
		return;
	}

	if (!g_pServer->IsActive())
		return;

	if (args.ArgC() < 3)
	{
		// No name and team: the script spawner picks a playable team and names the bot.
		const int count = args.ArgC() == 2 ? atoi(args.Arg(1)) : 1;
		if (count < 1 || count > g_ServerGlobalVariables->maxClients)
		{
			Msg(eDLL_T::SERVER, "usage 'sv_addbot': [count] | name(string) teamid(int)\n");
			return;
		}

		char szCode[32];
		V_snprintf(szCode, sizeof(szCode), "SpawnBots(%d)", count);
		ThreadJoinServerJob();
		Script_Execute(szCode, SQCONTEXT::SERVER);
		return;
	}

	const int numPlayers = g_pServer->GetNumClients();

	// Already at max, don't create.
	if (numPlayers >= g_ServerGlobalVariables->maxClients)
		return;

	const char* const playerName = args.Arg(1);
	int teamNum = atoi(args.Arg(2));

	// 0 = TEAM_UNASSIGNED, 1 = TEAM_SPECTATOR: a bot there holds a server slot and never plays.
	if (teamNum == 0 || teamNum == 1)
	{
		Msg(eDLL_T::SERVER, "sv_addbot: team %d is not a playing team; using auto (-1)\n", teamNum);
		teamNum = -1;
	}

	// The following code must either run inside the server frame thread, or
	// after it has finished. Lock here and help with other jobs until the
	// server has finished running the frame.
	ThreadJoinServerJob();

	// note(amos): if you call CServer::CreateFakeClient directly, you also
	// need to lock the string tables with LockNetworkStringTables. The 
	// CVEngineServer method automatically locks and unlocks the string tables.
	const edict_t nHandle = g_pEngineServer->CreateFakeClient(playerName, teamNum);
	g_pServerGameClients->ClientFullyConnect(nHandle, false);
}

static ConCommand sv_addbot("sv_addbot", CC_CreateFakePlayer_f, "Creates bots on the server. Usage: sv_addbot [count] | sv_addbot <name> <teamid>", FCVAR_RELEASE);

void VPlayer::Detour(const bool bAttach) const
{
	DetourSetup(&CPlayer__PhysicsSimulate, &Player_PhysicsSimulate, bAttach);
	DetourSetup(&CPlayer__ApplyViewPunch, &Player_ApplyViewPunch, bAttach);
	if (CPlayer__BecomeRagdoll)
		DetourSetup(&CPlayer__BecomeRagdoll, &Player_BecomeRagdoll, bAttach);
}
