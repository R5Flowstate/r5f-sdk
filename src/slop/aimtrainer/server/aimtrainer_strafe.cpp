//=============================================================================//
//
// Purpose: DEDI aim trainer strafe tracker (see aimtrainer_strafe.h).
//
// Usercmds can run on worker threads (sv_parallel_movement) while the frame
// thread samples targets, so every tracker touch holds s_Lock. Players with no
// tracker pay one atomic load per usercmd.
//
//=============================================================================//
#include "core/stdafx.h"
#include "tier0/dbg.h"
#include "tier1/cvar.h"
#include "mathlib/vector.h"
#include "game/shared/usercmd.h"
#include "game/shared/vscript_gamedll_defs.h"
#include "game/shared/sdk_entity_state.h"
#include "game/server/game_globals.h"
#include "game/server/player.h"
#include "game/server/baseentity.h"
#include "game/server/vscript_server.h"
#include "vscript/vscript.h"
#include "vscript/languages/squirrel_re/include/sqvm.h"
#include "vscript/languages/squirrel_re/include/squirrel.h"
#include "vscript/languages/squirrel_re/vsquirrel.h"
#include "public/vscript/ivscript.h"
#include "slop/aimtrainer/shared/aimtrainer_strafe.h"
#include "aimtrainer_record.h"
#include "aimtrainer_strafe.h"

#include <atomic>
#include <cmath>
#include <mutex>

static ConVar aimt_strafe_log("aimt_strafe_log", "1", FCVAR_DEVELOPMENTONLY,
	"[AIMT-STRAFE] one line per target strafe reversal and a summary per run.");

static constexpr int kMaxTrackers = 16;
static constexpr int kMaxLogLinesPerRun = 120;

struct Tracker_s
{
	bool active;
	SDKEntityHandle player;
	CAimTStrafe sim;
	int nTargets;
	SDKEntityHandle targets[AIMT_STRAFE_MAX_TARGETS];
	bool scored[AIMT_STRAFE_MAX_TARGETS];
	int nLogLines;
};

static Tracker_s s_Trackers[kMaxTrackers];
static std::mutex s_Lock;
static std::atomic<int> s_nActive{ 0 };

static Tracker_s* FindTracker(const void* pPlayer)
{
	if (!pPlayer)
		return nullptr;
	const SDKEntityHandle h = SDKEntityState_GetHandle(pPlayer);
	if (!h.IsValid())
		return nullptr;
	for (Tracker_s& t : s_Trackers)
	{
		if (t.active && t.player == h)
			return &t;
	}
	return nullptr;
}

static void Release(Tracker_s& t)
{
	if (!t.active)
		return;
	t.active = false;
	t.nTargets = 0;
	s_nActive.fetch_sub(1);
}

void AimTStrafe_PostRunCommand(CPlayer* pPlayer, const CUserCmd* pCmd)
{
	if (s_nActive.load(std::memory_order_relaxed) == 0 || !pPlayer || !pCmd)
		return;
	const std::lock_guard<std::mutex> lock(s_Lock);
	Tracker_s* const t = FindTracker(pPlayer);
	if (!t)
		return;
	const float flCmdTime = pCmd->command_time;
	const float flFrameTime = pCmd->frametime;
	const float flYaw = pCmd->viewangles.y;
	if (!std::isfinite(flCmdTime) || !std::isfinite(flFrameTime) || !std::isfinite(flYaw)
		|| !std::isfinite(pCmd->forwardmove) || !std::isfinite(pCmd->sidemove))
		return;
	Vector3D eye;
	CPlayer__EyePosition(pPlayer, &eye);
	t->sim.Cmd(flCmdTime, flFrameTime, eye.x, eye.y, flYaw, pCmd->forwardmove, pCmd->sidemove);
}

void AimTStrafe_Frame(void)
{
	if (s_nActive.load(std::memory_order_relaxed) == 0 || !gpGlobals)
		return;
	const std::lock_guard<std::mutex> lock(s_Lock);
	const double flNow = gpGlobals->curTime;
	for (Tracker_s& t : s_Trackers)
	{
		if (!t.active)
			continue;
		if (!SDKEntityState_Resolve(t.player, ESide::Server))
		{
			Release(t);
			continue;
		}

		AimTStrafeTarget list[AIMT_STRAFE_MAX_TARGETS];
		int n = 0;
		for (int i = 0; i < t.nTargets; i++)
		{
			const CBaseEntity* const pEnt = static_cast<const CBaseEntity*>(SDKEntityState_Resolve(t.targets[i], ESide::Server));
			if (!pEnt)
				continue;
			const Vector3D& o = pEnt->Diag_AbsOrigin();
			list[n++] = AimTStrafeTarget{ t.targets[i].Raw(), o.x, o.y, t.scored[i] };
		}
		t.sim.Sample(flNow, list, n);

		double times[8], reacts[8];
		const int nLog = t.sim.TakeReversalLog(times, reacts, 8);
		for (int i = 0; i < nLog && aimt_strafe_log.GetBool() && t.nLogLines < kMaxLogLinesPerRun; i++, t.nLogLines++)
		{
			if (reacts[i] < 0.0)
				Msg(eDLL_T::SERVER, "[AIMT-STRAFE] reversal t=%.3f missed state=%d\n", times[i], static_cast<int>(t.sim.State()));
			else
				Msg(eDLL_T::SERVER, "[AIMT-STRAFE] reversal t=%.3f answered %.0f ms\n", times[i], reacts[i]);
		}
	}
}

void AimTStrafe_LevelShutdown(void)
{
	const std::lock_guard<std::mutex> lock(s_Lock);
	for (Tracker_s& t : s_Trackers)
		Release(t);
}

bool AimTStrafe_IsTracking(const void* pPlayer)
{
	if (s_nActive.load(std::memory_order_relaxed) == 0)
		return false;
	const std::lock_guard<std::mutex> lock(s_Lock);
	return FindTracker(pPlayer) != nullptr;
}

//-----------------------------------------------------------------------------
// Script: player methods
//-----------------------------------------------------------------------------
static CPlayer* ThisPlayer(HSQUIRRELVM v)
{
	void* pEntity = nullptr;
	if (!v_sq_getentity(v, reinterpret_cast<SQEntity*>(&pEntity)) || !pEntity)
		return nullptr;
	return reinterpret_cast<CPlayer*>(pEntity);
}

// player.AimT_StrafeBegin( int want ): 0 stats only, 1 mirror, 2 anti-mirror. Restarts the tracker.
static SQRESULT Script_AimT_StrafeBegin(HSQUIRRELVM v)
{
	CPlayer* const pPlayer = ThisPlayer(v);
	SQInteger nWant = 0;
	sq_getinteger(v, 2, &nWant);
	if (!pPlayer || nWant < 0 || nWant > 2)
	{
		sq_pushbool(v, false);
		SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
	}
	const std::lock_guard<std::mutex> lock(s_Lock);
	Tracker_s* t = FindTracker(pPlayer);
	if (!t)
	{
		for (Tracker_s& slot : s_Trackers)
		{
			if (!slot.active)
			{
				t = &slot;
				break;
			}
		}
		if (t)
		{
			t->active = true;
			t->player = SDKEntityState_GetHandle(pPlayer);
			s_nActive.fetch_add(1);
		}
	}
	if (t)
	{
		t->sim.Reset(static_cast<AimTStrafeWant_t>(nWant));
		t->nTargets = 0;
		t->nLogLines = 0;
	}
	else
		Warning(eDLL_T::SERVER, "[AIMT-STRAFE] every tracker slot is in use, no strafe stats for this run\n");
	sq_pushbool(v, t != nullptr);
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

// player.AimT_StrafeTarget( int encodedHandle, bool scored ): registers a spawned target.
static SQRESULT Script_AimT_StrafeTarget(HSQUIRRELVM v)
{
	CPlayer* const pPlayer = ThisPlayer(v);
	SQInteger nEncoded = -1;
	SQBool bScored = SQFalse;
	sq_getinteger(v, 2, &nEncoded);
	sq_getbool(v, 3, &bScored);
	uint32_t raw = 0;
	if (!pPlayer || !AimTRecord_ResolveScriptHandle(nEncoded, raw))
		SCRIPT_CHECK_AND_RETURN(v, SQ_OK);

	const std::lock_guard<std::mutex> lock(s_Lock);
	Tracker_s* const t = FindTracker(pPlayer);
	if (!t)
		SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
	const SDKEntityHandle h(raw);
	int nFree = -1;
	for (int i = 0; i < t->nTargets; i++)
	{
		if (t->targets[i] == h)
		{
			t->scored[i] = bScored != SQFalse;
			SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
		}
		if (nFree < 0 && !SDKEntityState_Resolve(t->targets[i], ESide::Server))
			nFree = i;
	}
	if (nFree < 0 && t->nTargets < AIMT_STRAFE_MAX_TARGETS)
		nFree = t->nTargets++;
	if (nFree >= 0)
	{
		t->targets[nFree] = h;
		t->scored[nFree] = bScored != SQFalse;
	}
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

// player.AimT_StrafeState(): the classifier state of the last usercmd (0 none .. 5 anti-mirror).
static SQRESULT Script_AimT_StrafeState(HSQUIRRELVM v)
{
	CPlayer* const pPlayer = ThisPlayer(v);
	int nState = 0;
	if (pPlayer)
	{
		const std::lock_guard<std::mutex> lock(s_Lock);
		const Tracker_s* const t = FindTracker(pPlayer);
		if (t)
			nState = static_cast<int>(t->sim.State());
	}
	sq_pushinteger(v, nState);
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

// player.AimT_StrafeStat( int id ): see AimTStrafeStat_t.
static SQRESULT Script_AimT_StrafeStat(HSQUIRRELVM v)
{
	CPlayer* const pPlayer = ThisPlayer(v);
	SQInteger nStat = -1;
	sq_getinteger(v, 2, &nStat);
	double flOut = 0.0;
	if (pPlayer && nStat >= 0 && nStat < static_cast<SQInteger>(AimTStrafeStat_t::COUNT))
	{
		const std::lock_guard<std::mutex> lock(s_Lock);
		const Tracker_s* const t = FindTracker(pPlayer);
		if (t)
			flOut = t->sim.Stat(static_cast<AimTStrafeStat_t>(nStat));
	}
	sq_pushfloat(v, static_cast<float>(flOut));
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

// player.AimT_StrafeEnd(): stops the tracker. Read the stats first.
static SQRESULT Script_AimT_StrafeEnd(HSQUIRRELVM v)
{
	CPlayer* const pPlayer = ThisPlayer(v);
	if (pPlayer)
	{
		const std::lock_guard<std::mutex> lock(s_Lock);
		Tracker_s* const t = FindTracker(pPlayer);
		if (t)
		{
			if (aimt_strafe_log.GetBool())
			{
				const CAimTStrafe& s = t->sim;
				Msg(eDLL_T::SERVER, "[AIMT-STRAFE] end want=%d sync=%.2f strafe=%.1fs mirror=%.1fs anti=%.1fs idle=%.1fs radial=%.1fs "
					"reversals=%.0f caught=%.0f missed=%.0f react med=%.0f p90=%.0f ms mirrorDist=%.0f antiDist=%.0f\n",
					static_cast<int>(s.Stat(AimTStrafeStat_t::WANT)), s.Stat(AimTStrafeStat_t::SYNC), s.Stat(AimTStrafeStat_t::STRAFE_TIME),
					s.Stat(AimTStrafeStat_t::MIRROR_TIME), s.Stat(AimTStrafeStat_t::ANTI_TIME), s.Stat(AimTStrafeStat_t::IDLE_TIME),
					s.Stat(AimTStrafeStat_t::RADIAL_TIME), s.Stat(AimTStrafeStat_t::REVERSALS), s.Stat(AimTStrafeStat_t::CAUGHT),
					s.Stat(AimTStrafeStat_t::MISSED), s.Stat(AimTStrafeStat_t::REACT_MEDIAN_MS), s.Stat(AimTStrafeStat_t::REACT_P90_MS),
					s.Stat(AimTStrafeStat_t::MIRROR_DIST), s.Stat(AimTStrafeStat_t::ANTI_DIST));
			}
			Release(*t);
		}
	}
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

void AimTStrafe_RegisterPlayerFuncs(ScriptClassDescriptor_t* pPlayerStruct)
{
	if (!pPlayerStruct)
		return;
	pPlayerStruct->AddFunction("AimT_StrafeBegin", "Script_AimT_StrafeBegin",
		"Starts strafe tracking: 0 stats only, 1 mirror, 2 anti-mirror. False when no tracker slot is free.", "bool", "int want", false, Script_AimT_StrafeBegin);
	pPlayerStruct->AddFunction("AimT_StrafeTarget", "Script_AimT_StrafeTarget",
		"Registers a spawned target for strafe tracking.", "void", "int encodedHandle, bool scored", false, Script_AimT_StrafeTarget);
	pPlayerStruct->AddFunction("AimT_StrafeState", "Script_AimT_StrafeState",
		"Strafe state of the last usercmd: 0 none, 1 idle, 2 radial, 3 neutral, 4 mirror, 5 anti-mirror.", "int", "", false, Script_AimT_StrafeState);
	pPlayerStruct->AddFunction("AimT_StrafeStat", "Script_AimT_StrafeStat",
		"One strafe stat of the running tracker.", "float", "int id", false, Script_AimT_StrafeStat);
	pPlayerStruct->AddFunction("AimT_StrafeEnd", "Script_AimT_StrafeEnd",
		"Stops strafe tracking.", "void", "", false, Script_AimT_StrafeEnd);
}
