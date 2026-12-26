//=============================================================================//
//
// Purpose: Per-bot decision loop for server-driven bots.
//
//=============================================================================//
#include "core/stdafx.h"
#include "tier0/dbg.h"
#include "tier0/threadtools.h"
#include "tier1/cvar.h"
#include "mathlib/mathlib.h"
#include "const.h"
#include "common/protocol.h"
#include "public/game/shared/in_buttons.h"
#include "public/vscript/ivscript.h"
#include "public/cmodel.h"
#include "public/bspflags.h"
#include "public/engine/IEngineTrace.h"
#include "common/global.h"
#include "engine/enginetrace.h"
#include "engine/host_state.h"
#include "vscript/languages/squirrel_re/vsquirrel.h"
#include "game/server/baseentity.h"
#include "game/server/player.h"
#include "game/server/bot_cmd.h"
#include "game/server/headglitch_detect.h"
#include "game/server/script_error_guard.h"
#include "bot_tunable.h"
#include "bot_nav.h"
#include "bot_combat.h"
#include "bot_abilities.h"
#include "bot_doors.h"
#include "bot_loot.h"
#include "bot_interact.h"
#include "bot_tasks.h"
#include "bot_brain.h"
#include "bot_manager.h"
#include "game/shared/sdk_entity_state.h"
#include "game/server/util_server.h"

static ConVar bot_think_hz("bot_think_hz", "10", FCVAR_RELEASE,
	"Times per second each autoplayer brain thinks.", true, 1.f, true, 30.f);
static ConVar bot_strategy_hz("bot_strategy_hz", "2", FCVAR_RELEASE,
	"Times per second each autoplayer runs AutoPlayer_StrategicThink.", true, 0.5f, true, 10.f);
static ConVar bot_strategy_calls_per_frame("bot_strategy_calls_per_frame", "6", FCVAR_RELEASE,
	"Most AutoPlayer_StrategicThink calls the bot system issues in one server frame.", true, 1.f, true, 64.f);
static ConVar bot_strategy_tick_share("bot_strategy_tick_share", "0.2", FCVAR_RELEASE,
	"Share of a server tick that AutoPlayer_StrategicThink calls may use; one call always runs. Keeps the strategy "
	"cost per second the same at any tick rate.", true, 0.02f, true, 1.f);
static ConVar bot_strategy_log("bot_strategy_log", "0", FCVAR_DEVELOPMENTONLY,
	"Log [BOT-STRAT] call cost (count, avg, max ms, deferrals by the tick budget) every 10 seconds.");
static ConVar bot_roam_radius("bot_roam_radius", "2500", FCVAR_RELEASE,
	"Radius around an autoplayer used to pick a roam destination.", true, 256.f, true, 20000.f);
static ConVar bot_stuck_escape("bot_stuck_escape", "1", FCVAR_RELEASE,
	"A stuck autoplayer probes around itself with three rays and walks out toward the most open side before it repaths.");
static ConVar bot_think_log("bot_think_log", "0", FCVAR_DEVELOPMENTONLY,
	"Log [BOT-THINK] once per autoplayer every 10 seconds.");
static BotTunable s_tun_bot_think_hz(bot_think_hz);
static BotTunable s_tun_bot_strategy_hz(bot_strategy_hz);
static BotTunable s_tun_bot_strategy_calls_per_frame(bot_strategy_calls_per_frame);
static BotTunable s_tun_bot_strategy_tick_share(bot_strategy_tick_share);
static BotTunable s_tun_bot_roam_radius(bot_roam_radius);
static BotTunable s_tun_bot_stuck_escape(bot_stuck_escape);


static constexpr float BOT_THINK_LOG_INTERVAL = 10.0f;
static constexpr float BOT_STUCK_SAMPLE = 3.0f;
static constexpr float BOT_STUCK_MOVE = 9.8425245f;          // 0.25 m
static constexpr float BOT_STUCK_TIME = 5.0f;
static constexpr float BOT_STUCK_PROGRESS = 5.0f;
static constexpr int   BOT_STUCK_GIVE_UP = 3;                // stuck this often on one destination
static constexpr float BOT_ESCAPE_INTERVAL = 1.3f;
static constexpr float BOT_ESCAPE_TIMEOUT = 5.0f;
static constexpr int   BOT_ESCAPE_RETRIES = 1;
static constexpr float BOT_ESCAPE_RESET = 15.0f;             // retries * timeout * 3
static constexpr float BOT_ESCAPE_SENSOR = 236.22058f;       // 6 m
static constexpr float BOT_ESCAPE_DIST = 118.11029f;         // 3 m
static constexpr float BOT_ESCAPE_EXIT = 23.622059f;         // 0.6 m
static constexpr float BOT_ESCAPE_ARRIVE = 19.685049f;       // 0.5 m
static constexpr float BOT_ESCAPE_HULL = 20.0f;
static constexpr float BOT_ESCAPE_ROTATE = 18.0f;            // half turn / 10 per update
static constexpr float BOT_ESCAPE_KNEE_Z = 18.0f;
static constexpr float BOT_ESCAPE_WAIST_Z = 36.0f;
static constexpr float BOT_ESCAPE_EYE_Z = 60.0f;
static constexpr float BOT_ESCAPE_VAULT_NEAR = 39.370098f;   // 1 m
static constexpr float BOT_ESCAPE_VAULT_CLEAR = 59.055145f;  // 1.5 m
static constexpr float BOT_ESCAPE_VAULT_HOLD = 0.4f;
static constexpr float BOT_FLOOR_DROP = 590.55145f;          // 15 m
static constexpr float BOT_SQUAD_KEEP = 590.55145f;          // 15 m: squadmates stay this close to the leader
static constexpr float BOT_ROAM_HUNT_RANGE = 5905.5146f;     // 150 m: remembered enemies the leader goes for
static constexpr float BOT_ROAM_ROTATE_MIN = 2362.2058f;     // 60 m legs toward the ring's center
static constexpr float BOT_ROAM_ROTATE_MAX = 4724.4116f;     // 120 m
static constexpr float BOT_ROAM_LEG_MIN = 1574.8039f;        // 40 m legs on a heading
static constexpr float BOT_ROAM_LEG_MAX = 3543.3088f;        // 90 m
static constexpr float BOT_ROAM_TURN = 45.0f;                // degrees off the heading per leg
static constexpr float BOT_ROAM_LOOT_BEYOND = 2362.2058f;    // 60 m: loot past the script's look radius
static constexpr float BOT_NOMOVE_DIST = 59.055145f;         // 1.5 m
static constexpr float BOT_NOMOVE_TIME = 95.0f;
static constexpr float BOT_FALL_TIME = 10.0f;
static constexpr float BOT_REPORT_INTERVAL = 10.0f;
static constexpr float BOT_ZONE_CHECK = 1.0f;
static constexpr float BOT_ZONE_SAME_POINT = 78.740196f;     // 2 m
static constexpr float BOT_STRATEGY_ERROR_SKIP = 10.0f;
static constexpr float BOT_STRATEGY_ERROR_LOG = 1.0f;
static constexpr float BOT_GOAL_LOG_INTERVAL = 10.0f;
static constexpr float BOT_GOAL_SAME_DIST = 78.740196f;      // 2 m
static constexpr float BOT_GOAL_CONTINUE_DIST = 393.70099f;  // 10 m
static constexpr int BOT_GOAL_PATH_TRIES = 3;
static constexpr int BOTGOAL_NONE = 0;
static constexpr int BOTGOAL_MOVING = 1;
static constexpr int BOTGOAL_ARRIVED = 2;
static constexpr int BOTGOAL_FAILED = 3;
static constexpr int BOTGOAL_SPRINT = 1;
static constexpr int BOTGOAL_KEEP = 2;
static constexpr int BOTGOAL_DIRECT = 4;
static constexpr int BOTGOAL_CROUCH = 8;
static constexpr int BOTGOAL_FLAG_MASK = BOTGOAL_SPRINT | BOTGOAL_KEEP | BOTGOAL_DIRECT | BOTGOAL_CROUCH;

struct BotBrain_s
{
	float    m_flNextThink;
	float    m_flNextLog;
	float    m_flPauseUntil;
	float    m_flNextRoamTry;
	float    m_flStuckSampleTime;
	float    m_flStuckStill;
	float    m_flAnchorSince;
	float    m_flAnchorSeen;
	Vector3D m_vecAnchor;
	Vector3D m_vecStuckSample;
	Vector3D m_vecDest;
	Vector3D m_vecGoTo;
	Vector3D m_vecStuckDest;
	int      m_nRoamFails;
	int      m_nStuckStep;
	int      m_nStuckOnDest;
	int      m_nGoalState;
	int      m_nGoalFlags;
	int      m_nGoalFails;
	int      m_nEscapeTries;
	float    m_flArrive;
	float    m_flNextStrategy;
	float    m_flStrategySkipUntil;
	float    m_flNextStratErrLog;
	float    m_flNextGoalLog;
	float    m_flLookAtUntil;
	float    m_flEscapeStart;
	float    m_flEscapeNext;
	float    m_flEscapeResetAt;
	float    m_flEscapeRayAngle;
	float    m_flMoveSampleTime;
	float    m_flAirSince;
	float    m_flNextReport;
	float    m_flNextZoneCheck;
	Vector3D m_vecGoal;
	Vector3D m_vecLookAt;
	Vector3D m_vecEscapeFrom;
	Vector3D m_vecEscapePoint;
	Vector3D m_vecMoveSample;
	bool     m_bHasDest;
	bool     m_bGoTo;
	bool     m_bRoamIdle;
	bool     m_bHasStuckSample;
	bool     m_bLookAt;
	bool     m_bStratOk;
	bool     m_bEscaping;
	bool     m_bLanded;        // touched the ground since spawning or leaving the ship
	bool     m_bGoalRepath;    // the goal moved: path to it when the cooldown allows
	bool     m_bNoRoam;        // script hold: stand still without a goal instead of roaming
	bool     m_bRoamHeading;   // a squad leader keeps a heading between roam legs
	float    m_flRoamYaw;
};

static BotBrain_s s_brains[MAX_PLAYERS];
static bool s_bStrategyMissing = false;
static bool s_bInStrategy = false;
static int s_nStratTick = -1;
static int s_nStratUsed = 0;
static double s_flStratTickMs = 0.0;
// Strategy time refills with real time, one tick share per tick interval, so a
// frame running catch-up ticks gets no extra and an expensive call is paid back
// on the frames after it instead of stacking onto one.
static double s_flStratTokensMs = 0.0;
static double s_flStratRefillAt = 0.0;
static double s_flStratAvgMs = 0.5;
static int s_nLastStratSlot = -1;

struct BotStratCost_s
{
	int    m_nCalls;
	int    m_nDeferred;
	double m_flTotalMs;
	double m_flMaxMs;
	float  m_flNextLog;
};
static BotStratCost_s s_stratCost;

//-----------------------------------------------------------------------------
// A primary objective handed in by script: walk to a point, or walk to a point
// and spam one input action there.
//-----------------------------------------------------------------------------
static constexpr float BOT_SCRIPT_START_RADIUS = 78.740196f;  // 2 m
static constexpr float BOT_SCRIPT_PRESS_EVERY = 0.3f;
static constexpr float BOT_SCRIPT_RADIUS_MIN = 0.25f;
static constexpr float BOT_SCRIPT_RADIUS_NAV = 19.685049f;    // 0.5 m, the path tolerance

struct BotScriptObjective_s
{
	Vector3D m_vecPos;
	float    m_flNextPress;
	int      m_nAction;
	bool     m_bActive;
};

static BotScriptObjective_s s_scriptObj[MAX_PLAYERS];

// Escape probes hit the world and entities such as props and doors, not the bot.
class CTraceFilterBotEscape : public CTraceFilter
{
public:
	explicit CTraceFilterBotEscape(const void* pSelf) : m_pSelf(pSelf) {}

	virtual bool ShouldHitEntity(IHandleEntity* const pEntity, const int contentsMask)
	{
		NOTE_UNUSED(contentsMask);
		return pEntity != m_pSelf;
	}

	virtual bool ShouldBlockTrace(trace_t* const pTrace)
	{
		NOTE_UNUSED(pTrace);
		return false;
	}

private:
	const void* m_pSelf;
};

static int BotBrain_SlotOf(const CPlayer* pPlayer)
{
	if (!pPlayer)
		return -1;

	const int nSlot = static_cast<int>(pPlayer->GetEdict()) - 1;
	if (nSlot < 0 || nSlot >= MAX_PLAYERS)
		return -1;
	return nSlot;
}

static float BotBrain_Dist2D(const Vector3D& a, const Vector3D& b)
{
	const float dx = a.x - b.x;
	const float dy = a.y - b.y;
	return sqrtf(dx * dx + dy * dy);
}

static float BotBrain_Dist3(const Vector3D& a, const Vector3D& b)
{
	const float dx = a.x - b.x;
	const float dy = a.y - b.y;
	const float dz = a.z - b.z;
	return sqrtf(dx * dx + dy * dy + dz * dz);
}

static bool BotBrain_GoalMoving(const BotBrain_s& brain)
{
	return brain.m_nGoalState == BOTGOAL_MOVING;
}

static bool BotBrain_IsBleedingOut(const CPlayer* pPlayer)
{
	if (!pPlayer)
		return false;
	return pPlayer->Diag_BleedoutState() != 0;
}

static void BotBrain_GoalLog(const int nSlot, BotBrain_s& brain, const char* const pszEvent)
{
	if (!pszEvent || !gpGlobals)
		return;
	if (brain.m_flNextGoalLog > 0.0f && gpGlobals->curTime < brain.m_flNextGoalLog)
		return;
	brain.m_flNextGoalLog = gpGlobals->curTime + BOT_GOAL_LOG_INTERVAL;
	Msg(eDLL_T::SERVER, "[BOT-GOAL] slot=%d %s\n", nSlot, pszEvent);
}

static void BotBrain_DriveLookPos(CPlayer* pPlayer, const Vector3D& pos)
{
	Vector3D eye;
	if (!pPlayer->EyePosition(&eye)
		|| !IsFinite(eye.x) || !IsFinite(eye.y) || !IsFinite(eye.z)
		|| !IsFinite(pos.x) || !IsFinite(pos.y) || !IsFinite(pos.z))
		return;

	const float dx = pos.x - eye.x;
	const float dy = pos.y - eye.y;
	const float dz = pos.z - eye.z;
	const float flDist2D = sqrtf(dx * dx + dy * dy);
	if (flDist2D < 1.0f && fabsf(dz) < 1.0f)
		return;

	const float flYaw = RAD2DEG(atan2f(dy, dx));
	const float flPitch = -RAD2DEG(atan2f(dz, Max(flDist2D, 1.0f)));
	BotCmd_DriveLook(pPlayer, QAngle(flPitch, flYaw, 0.0f));
}

// True when the call scheduled a host shutdown (a script error) and it was undone.
static bool BotBrain_CancelHostShutdown(const HostStates_t iStateBefore, const HostStates_t iNextBefore)
{
	if (!g_pHostState)
		return false;
	if (iStateBefore == HostStates_t::HS_GAME_SHUTDOWN || iNextBefore == HostStates_t::HS_GAME_SHUTDOWN)
		return false;
	if (g_pHostState->m_iCurrentState != HostStates_t::HS_GAME_SHUTDOWN
		&& g_pHostState->m_iNextState != HostStates_t::HS_GAME_SHUTDOWN)
		return false;

	g_pHostState->m_iCurrentState = iStateBefore;
	g_pHostState->m_iNextState = iNextBefore;
	Warning(eDLL_T::SERVER, "[BOT-STRAT] cancelled host shutdown scheduled by 'AutoPlayer_StrategicThink'\n");
	return true;
}

static void BotBrain_StrategyBudgetTick(void)
{
	if (!gpGlobals)
		return;
	if (s_nStratTick != gpGlobals->tickCount)
	{
		s_nStratTick = gpGlobals->tickCount;
		s_nStratUsed = 0;
		s_flStratTickMs = 0.0;
	}
}

static bool BotBrain_TakeStrategyBudget(void)
{
	BotBrain_StrategyBudgetTick();
	const int nMax = Clamp(s_tun_bot_strategy_calls_per_frame.GetInt(), 1, 64);
	const double flBudgetMs = 1000.0 * TICK_INTERVAL * Clamp(s_tun_bot_strategy_tick_share.GetFloat(), 0.02f, 1.0f);
	const double flNow = Plat_FloatTime();
	if (s_flStratRefillAt > 0.0)
	{
		const double flIntervalMs = TICK_INTERVAL > 0.0f ? 1000.0 * TICK_INTERVAL : 50.0;
		s_flStratTokensMs = Min(flBudgetMs, s_flStratTokensMs + 1000.0 * (flNow - s_flStratRefillAt) * flBudgetMs / flIntervalMs);
	}
	else
		s_flStratTokensMs = flBudgetMs;
	s_flStratRefillAt = flNow;

	// A call runs only when its expected cost fits what is left.
	if (s_nStratUsed >= nMax || s_flStratTokensMs < Min(s_flStratAvgMs, flBudgetMs))
	{
		++s_stratCost.m_nDeferred;
		return false;
	}
	++s_nStratUsed;
	return true;
}

static void BotBrain_StrategyCost(const double flMs)
{
	s_flStratTickMs += flMs;
	s_flStratTokensMs -= flMs;
	if (IsFinite(static_cast<float>(flMs)))
		s_flStratAvgMs = 0.9 * s_flStratAvgMs + 0.1 * flMs;
	BotStratCost_s& c = s_stratCost;
	++c.m_nCalls;
	c.m_flTotalMs += flMs;
	if (flMs > c.m_flMaxMs)
		c.m_flMaxMs = flMs;
	if (!bot_strategy_log.GetBool() || gpGlobals->curTime < c.m_flNextLog)
		return;
	if (c.m_flNextLog > 0.0f)
		Msg(eDLL_T::SERVER, "[BOT-STRAT] cost: %d calls avg %.2f ms max %.2f ms, %d deferrals by the tick budget (%.2f ms/tick)\n",
			c.m_nCalls, c.m_flTotalMs / c.m_nCalls, c.m_flMaxMs, c.m_nDeferred,
			1000.0 * TICK_INTERVAL * Clamp(s_tun_bot_strategy_tick_share.GetFloat(), 0.02f, 1.0f));
	c = BotStratCost_s();
	c.m_flNextLog = gpGlobals->curTime + 10.0f;
}

static void BotBrain_FireStrategy(CPlayer* pPlayer, const int nSlot, BotBrain_s& brain)
{
	if (!ThreadInMainOrServerFrameThread() || !g_pServerScript || !pPlayer || s_bInStrategy || s_bStrategyMissing)
		return;
	if (!gpGlobals)
		return;
	if (brain.m_flStrategySkipUntil > 0.0f && gpGlobals->curTime < brain.m_flStrategySkipUntil)
		return;

	const float flHz = Clamp(s_tun_bot_strategy_hz.GetFloat(), 0.5f, 10.0f);
	const float flInterval = 1.0f / flHz;
	const int nBucket = Max(1, static_cast<int>(flHz + 0.5f));

	if (brain.m_flNextStrategy <= 0.0f)
	{
		brain.m_flNextStrategy = gpGlobals->curTime
			+ static_cast<float>(nSlot % nBucket) * (flInterval / static_cast<float>(nBucket));
		if (gpGlobals->curTime < brain.m_flNextStrategy)
			return;
	}

	if (gpGlobals->curTime < brain.m_flNextStrategy)
		return;
	if (!BotBrain_TakeStrategyBudget())
		return;

	// The task layer resolves before the script picks: a task that finished or
	// fell out of reach is gone before the producers push the next one.
	BotTasks_Think(pPlayer);

	const HSCRIPT hFunc = g_pServerScript->FindFunction("AutoPlayer_StrategicThink", nullptr, nullptr);
	if (!hFunc)
	{
		s_bStrategyMissing = true;
		Warning(eDLL_T::SERVER, "[BOT-STRAT] AutoPlayer_StrategicThink not found in server VM -- skipped\n");
		return;
	}

	const HSCRIPT hPlayer = reinterpret_cast<CBaseEntity*>(pPlayer)->GetScriptInstance();
	if (!hPlayer)
		return;

	s_bInStrategy = true;
	const HostStates_t iStateBefore = g_pHostState ? g_pHostState->m_iCurrentState : HostStates_t::HS_RUN;
	const HostStates_t iNextBefore = g_pHostState ? g_pHostState->m_iNextState : HostStates_t::HS_RUN;

	ScriptVariant_t args[1];
	args[0] = hPlayer;
	ScriptErrorGuard_s guard;
	ScriptErrorGuard_Begin(guard);
	const double flStart = Plat_FloatTime();
	const bool bStatusError = g_pServerScript->ExecuteFunction(hFunc, args, 1, nullptr, nullptr) == SCRIPT_ERROR;
	BotBrain_StrategyCost(1000.0 * (Plat_FloatTime() - flStart));
	const bool bPendingCleared = ScriptErrorGuard_End(guard);
	const bool bShutdownUndone = BotBrain_CancelHostShutdown(iStateBefore, iNextBefore);
	if (bStatusError || bPendingCleared || bShutdownUndone)
	{
		if (brain.m_flNextStratErrLog <= 0.0f || gpGlobals->curTime >= brain.m_flNextStratErrLog)
		{
			brain.m_flNextStratErrLog = gpGlobals->curTime + BOT_STRATEGY_ERROR_LOG;
			Warning(eDLL_T::SERVER, "[BOT-STRAT] slot=%d SCRIPT_ERROR\n", nSlot);
		}
		brain.m_flStrategySkipUntil = gpGlobals->curTime + BOT_STRATEGY_ERROR_SKIP;
	}
	else if (!brain.m_bStratOk)
	{
		brain.m_bStratOk = true;
		Msg(eDLL_T::SERVER, "[BOT-STRAT] slot=%d first call ok\n", nSlot);
	}
	s_bInStrategy = false;
	brain.m_flNextStrategy = gpGlobals->curTime + flInterval;
	s_nLastStratSlot = nSlot;
}

int BotBrain_NextStartSlot(void)
{
	return (s_nLastStratSlot + 1) % MAX_PLAYERS;
}

static bool BotBrain_LookAtActive(const BotBrain_s& brain)
{
	return brain.m_bLookAt && gpGlobals && gpGlobals->curTime < brain.m_flLookAtUntil;
}

static void BotBrain_ApplyLook(CPlayer* pPlayer, BotBrain_s& brain, const Vector3D& fallback, const bool bFighting)
{
	if (bFighting)
		return;
	if (BotBrain_LookAtActive(brain))
		BotBrain_DriveLookPos(pPlayer, brain.m_vecLookAt);
	else
		BotBrain_DriveLookPos(pPlayer, fallback);
}

static void BotBrain_ClearGoalFields(BotBrain_s& brain)
{
	brain.m_nGoalState = BOTGOAL_NONE;
	brain.m_nGoalFlags = 0;
	brain.m_nGoalFails = 0;
	brain.m_flArrive = 0.0f;
	brain.m_vecGoal.Init();
	brain.m_bGoalRepath = false;
}

static void BotBrain_FinishGoal(CPlayer* pPlayer, const int nSlot, BotBrain_s& brain, const int nState, const char* const pszEvent)
{
	brain.m_nGoalState = nState;
	brain.m_bEscaping = false;
	brain.m_bGoalRepath = false;
	BotNav_ClearPath(nSlot);
	BotCmd_DriveStop(pPlayer);
	BotCmd_DriveDuck(pPlayer, false);
	BotBrain_GoalLog(nSlot, brain, pszEvent);
}

static bool BotBrain_GoalArrived(const BotBrain_s& brain, const Vector3D& org)
{
	if (!BotBrain_GoalMoving(brain))
		return false;
	if (brain.m_nGoalFlags & BOTGOAL_DIRECT)
		return BotBrain_Dist3(org, brain.m_vecGoal) <= brain.m_flArrive;
	return BotBrain_Dist2D(org, brain.m_vecGoal) <= brain.m_flArrive;
}

static BotNavPathResult_t BotBrain_RequestGoalPath(CPlayer* pPlayer, const int nSlot, BotBrain_s& brain, const Vector3D& org)
{
	if (gpGlobals && brain.m_flNextRoamTry > 0.0f && gpGlobals->curTime < brain.m_flNextRoamTry)
		return BOTNAV_WAIT;

	const BotNavPathResult_t e = BotNav_RequestPath(nSlot, org, brain.m_vecGoal, false);
	if (e == BOTNAV_WAIT)
		return e;
	if (e == BOTNAV_FAIL)
	{
		++brain.m_nGoalFails;
		if (gpGlobals)
			brain.m_flNextRoamTry = gpGlobals->curTime + 1.0f;
		if (brain.m_nGoalFails >= BOT_GOAL_PATH_TRIES)
			BotBrain_FinishGoal(pPlayer, nSlot, brain, BOTGOAL_FAILED, "failed");
		return e;
	}

	brain.m_nGoalFails = 0;
	brain.m_bHasDest = true;
	brain.m_vecDest = brain.m_vecGoal;
	return e;
}

static float BotBrain_Rand(const float lo, const float hi)
{
	return lo + (hi - lo) * (static_cast<float>(rand() % 10000) / 10000.0f);
}

static void BotBrain_ResetStuck(BotBrain_s& brain)
{
	brain.m_nStuckStep = 0;
	brain.m_nStuckOnDest = 0;
	brain.m_flStuckStill = 0.0f;
	brain.m_bEscaping = false;
}

static void BotBrain_StartPause(BotBrain_s& brain)
{
	brain.m_flPauseUntil = gpGlobals->curTime + BotBrain_Rand(1.0f, 3.0f);
	brain.m_bHasDest = false;
	BotBrain_ResetStuck(brain);
}

void BotBrain_Reset(const int nSlot)
{
	if (nSlot < 0 || nSlot >= MAX_PLAYERS)
		return;
	memset(&s_brains[nSlot], 0, sizeof(s_brains[nSlot]));
	BotBrain_ClearScriptObjective(nSlot);
	BotNav_Reset(nSlot);
	BotCombat_Reset(nSlot);
	BotAbilities_Reset(nSlot);
	BotDoors_Reset(nSlot);
	BotLoot_Reset(nSlot);
	BotInteract_Reset(nSlot);
	BotTasks_Reset(nSlot);
}

void BotBrain_ResetAll(void)
{
	memset(s_brains, 0, sizeof(s_brains));
	memset(s_scriptObj, 0, sizeof(s_scriptObj));
	s_bStrategyMissing = false;
	s_bInStrategy = false;
	s_nStratTick = -1;
	s_nStratUsed = 0;
	s_flStratTickMs = 0.0;
	s_stratCost = BotStratCost_s();
	BotNav_LevelShutdown();
	BotCombat_ResetAll();
	BotAbilities_ResetAll();
	BotDoors_ResetAll();
	BotLoot_ResetAll();
	BotInteract_ResetAll();
	BotTasks_ResetAll();
}

static void BotBrain_ThinkLog(const int nSlot, const BotBrain_s& brain, const Vector3D& org)
{
	if (!bot_think_log.GetBool())
		return;

	float flDist = 0.0f;
	Vector3D dest;
	if (BotNav_GetDest(nSlot, dest))
		flDist = BotBrain_Dist2D(org, dest);
	else if (brain.m_bHasDest)
		flDist = BotBrain_Dist2D(org, brain.m_vecDest);

	Msg(eDLL_T::SERVER, "[BOT-THINK] slot=%d wp=%d/%d dist=%.1f origin=%.1f %.1f %.1f target=%d\n",
		nSlot, BotNav_WaypointIndex(nSlot), BotNav_WaypointCount(nSlot),
		flDist, org.x, org.y, org.z, BotCombat_TargetSlot(nSlot));
}

// A bot that legitimate movement could not free: say where, so the cause can
// be fixed. Nothing moves the bot.
static void BotBrain_StuckReport(const int nSlot, BotBrain_s& brain, const Vector3D& org, const char* const pszWhy)
{
	if (!gpGlobals || (brain.m_flNextReport > 0.0f && gpGlobals->curTime < brain.m_flNextReport))
		return;
	brain.m_flNextReport = gpGlobals->curTime + BOT_REPORT_INTERVAL;

	Vector3D dest(0.0f, 0.0f, 0.0f);
	if (!BotNav_GetDest(nSlot, dest) && brain.m_bHasDest)
		dest = brain.m_vecDest;
	Vector3D way(0.0f, 0.0f, 0.0f);
	BotNav_GetCurrentWaypoint(nSlot, way);
	Warning(eDLL_T::SERVER, "[BOT-NAV] slot=%d stuck_report %s origin=%.0f %.0f %.0f wp=%d/%d way=%.0f %.0f %.0f dest=%.0f %.0f %.0f\n",
		nSlot, pszWhy, org.x, org.y, org.z, BotNav_WaypointIndex(nSlot), BotNav_WaypointCount(nSlot),
		way.x, way.y, way.z, dest.x, dest.y, dest.z);
}

static bool BotBrain_RoamFail(CPlayer* pPlayer, const int nSlot, BotBrain_s& brain)
{
	brain.m_flNextRoamTry = gpGlobals->curTime + 1.0f;
	++brain.m_nRoamFails;
	BotCmd_DriveStop(pPlayer);
	if (brain.m_nRoamFails >= 5)
	{
		brain.m_bRoamIdle = true;
		BotNav_Log(nSlot, "path_fail");
	}
	return false;
}

// The ring the script last reported (Bot_SetRing): rotation target for roaming squads.
static Vector3D s_vecRingCenter;
static float s_flRingRadius = 0.0f;

void BotBrain_SetRing(const Vector3D& center, const float flRadius)
{
	if (!IsFinite(center.x) || !IsFinite(center.y) || !IsFinite(center.z) || !IsFinite(flRadius))
		return;
	s_vecRingCenter = center;
	s_flRingRadius = Max(flRadius, 0.0f);
}

bool BotBrain_GetRing(Vector3D& center, float& flRadius)
{
	if (s_flRingRadius <= 0.0f)
		return false;
	center = s_vecRingCenter;
	flRadius = s_flRingRadius;
	return true;
}

// The squad's leader: a human teammate if one is alive, else the lowest-slot
// living autoplayer of the team. Null when this bot leads.
static CPlayer* BotBrain_SquadLeader(CPlayer* pPlayer, const int nSlot)
{
	const int nTeam = pPlayer->GetTeamNum();
	CPlayer* pBot = nullptr;
	for (int i = 0; i < MAX_PLAYERS; ++i)
	{
		CPlayer* const pMate = reinterpret_cast<CPlayer*>(UTIL_PlayerByIndex(i + 1));
		if (!pMate || pMate->GetTeamNum() != nTeam || pMate->GetLifeState() != 0)
			continue;
		if (!pMate->IsBot())
			return pMate == pPlayer ? nullptr : pMate;
		if (!pBot && BotManager_IsAutoPlayer(pMate))
			pBot = pMate;
	}
	NOTE_UNUSED(nSlot);
	return (pBot && pBot != pPlayer) ? pBot : nullptr;
}

// Roaming with a plan instead of random points. Squadmates stay with the
// leader; the leader hunts the nearest remembered enemy, else rotates toward
// the ring's center from its outer half, else keeps a heading so the squad
// covers ground instead of circling.
static bool BotBrain_PickRoamDest(CPlayer* pPlayer, const int nSlot, BotBrain_s& brain, const Vector3D& org, Vector3D& dest)
{
	// No gun that can shoot: go where loot is. The script only looks 63 m
	// around the bot, so the nearest unvisited loot past that is the way to go
	// (unarmed bots used to roam or tag along with nothing to pick up).
	if (!BotCombat_IsArmed(pPlayer))
	{
		SDKEntityHandle aLoot[16];
		const int nLoot = BotLoot_GetUnvisited(pPlayer, false, aLoot, 16);
		for (int i = 0; i < nLoot; ++i)
		{
			const CBaseEntity* const pLoot = reinterpret_cast<CBaseEntity*>(SDKEntityState_Resolve(aLoot[i], ESide::Server));
			if (!pLoot || BotBrain_Dist2D(org, pLoot->Diag_AbsOrigin()) < BOT_ROAM_LOOT_BEYOND)
				continue;
			if (BotNav_SnapToMesh(pLoot->Diag_AbsOrigin(), dest))
				return true;
		}
	}

	CPlayer* const pLeader = BotBrain_SquadLeader(pPlayer, nSlot);
	if (pLeader)
	{
		const Vector3D& lead = pLeader->Diag_AbsOrigin();
		if (BotBrain_Dist2D(org, lead) <= BOT_SQUAD_KEEP)
			return false;
		return BotNav_SnapToMesh(lead, dest);
	}

	Vector3D threats[8];
	const int nThreats = BotCombat_GetThreats(nSlot, threats, 8, BOT_ROAM_HUNT_RANGE);
	if (nThreats > 0 && BotCombat_IsArmed(pPlayer))
	{
		int nBest = 0;
		for (int i = 1; i < nThreats; ++i)
		{
			if (BotBrain_Dist2D(org, threats[i]) < BotBrain_Dist2D(org, threats[nBest]))
				nBest = i;
		}
		if (BotNav_SnapToMesh(threats[nBest], dest))
			return true;
	}

	if (s_flRingRadius > 0.0f)
	{
		const float flToCenter = BotBrain_Dist2D(org, s_vecRingCenter);
		if (flToCenter > s_flRingRadius * 0.5f)
		{
			const float flStep = Min(BotBrain_Rand(BOT_ROAM_ROTATE_MIN, BOT_ROAM_ROTATE_MAX), flToCenter);
			const float dx = (s_vecRingCenter.x - org.x) / flToCenter, dy = (s_vecRingCenter.y - org.y) / flToCenter;
			const Vector3D want(org.x + dx * flStep, org.y + dy * flStep, org.z);
			brain.m_flRoamYaw = RAD2DEG(atan2f(dy, dx));
			brain.m_bRoamHeading = true;
			if (BotNav_SnapToMesh(want, dest))
				return true;
		}
	}

	if (!brain.m_bRoamHeading)
	{
		brain.m_flRoamYaw = BotBrain_Rand(-180.0f, 180.0f);
		brain.m_bRoamHeading = true;
	}
	for (int i = 0; i < 4; ++i)
	{
		const float flYaw = brain.m_flRoamYaw + BotBrain_Rand(-BOT_ROAM_TURN, BOT_ROAM_TURN);
		const float flLen = BotBrain_Rand(BOT_ROAM_LEG_MIN, BOT_ROAM_LEG_MAX);
		const Vector3D want(org.x + cosf(DEG2RAD(flYaw)) * flLen, org.y + sinf(DEG2RAD(flYaw)) * flLen, org.z);
		if (BotNav_SnapToMesh(want, dest) && BotBrain_Dist2D(dest, org) > flLen * 0.5f)
		{
			brain.m_flRoamYaw = flYaw;
			return true;
		}
	}
	// Blocked that way (coast, cliff): turn around for next time.
	brain.m_flRoamYaw += 180.0f;
	const float flRadius = Clamp(s_tun_bot_roam_radius.GetFloat(), 256.0f, 20000.0f);
	return BotNav_RandomPointAround(org, flRadius, dest);
}

static bool BotBrain_PickRoam(CPlayer* pPlayer, const int nSlot, BotBrain_s& brain, const Vector3D& org)
{
	Vector3D dest;
	if (!BotBrain_PickRoamDest(pPlayer, nSlot, brain, org, dest))
	{
		// With the leader already: wait a moment, no failure counted.
		brain.m_flNextRoamTry = gpGlobals->curTime + 1.0f;
		BotCmd_DriveStop(pPlayer);
		return false;
	}

	const BotNavPathResult_t e = BotNav_RequestPath(nSlot, org, dest, false);
	if (e == BOTNAV_WAIT)
		return false;
	if (e == BOTNAV_FAIL)
		return BotBrain_RoamFail(pPlayer, nSlot, brain);

	brain.m_bHasDest = true;
	brain.m_vecDest = dest;
	brain.m_nRoamFails = 0;
	brain.m_vecStuckSample = org;
	brain.m_bHasStuckSample = true;
	brain.m_flStuckSampleTime = gpGlobals->curTime + BOT_STUCK_SAMPLE;
	brain.m_flStuckStill = 0.0f;
	return true;
}

// Clear distance along a flat ray from start, 0 when start is inside something.
static float BotBrain_RayClear(CPlayer* pPlayer, const Vector3D& start, const float flYaw, const float flLen)
{
	const float flRad = DEG2RAD(flYaw);
	const Vector3D end(start.x + cosf(flRad) * flLen, start.y + sinf(flRad) * flLen, start.z);

	Ray_t ray(start, end);
	CTraceFilterBotEscape filter(pPlayer);
	trace_t tr;
	memset(&tr, 0, sizeof(tr));
	tr.fraction = 1.0f;
	tr.endpos = end;
	BotTrace_Run(BOTTRACE_MOVE, ray, BOT_MOVE_MASK, &filter, &tr);
	if (tr.startsolid || tr.allsolid)
		return 0.0f;
	return Clamp(tr.fraction, 0.0f, 1.0f) * flLen;
}

class CTraceFilterBotMoveWorld : public CTraceFilter
{
public:
	virtual bool ShouldHitEntity(IHandleEntity* const pEntity, const int contentsMask)
	{
		NOTE_UNUSED(pEntity);
		NOTE_UNUSED(contentsMask);
		return false;
	}

	virtual bool ShouldBlockTrace(trace_t* const pTrace)
	{
		NOTE_UNUSED(pTrace);
		return false;
	}
};

bool BotBrain_MoveLineClear(const Vector3D& start, const Vector3D& end)
{
	if (!g_pEngineTraceServer)
		return false;
	Ray_t ray(start, end);
	CTraceFilterBotMoveWorld filter;
	trace_t tr;
	memset(&tr, 0, sizeof(tr));
	tr.fraction = 1.0f;
	tr.endpos = end;
	BotTrace_Run(BOTTRACE_MOVE, ray, BOT_MOVE_MASK, &filter, &tr);
	return tr.fraction >= 1.0f && !tr.startsolid && !tr.allsolid;
}

bool BotBrain_HasFloor(CPlayer* const pPlayer, const Vector3D& pos)
{
	if (!pPlayer || !g_pEngineTraceServer)
		return false;
	const Vector3D& org = pPlayer->Diag_AbsOrigin();
	const Vector3D start(pos.x, pos.y, Max(pos.z, org.z) + BOT_ESCAPE_KNEE_Z);
	const Vector3D end(pos.x, pos.y, org.z - BOT_FLOOR_DROP);
	Ray_t ray(start, end);
	CTraceFilterBotEscape filter(pPlayer);
	trace_t tr;
	memset(&tr, 0, sizeof(tr));
	tr.fraction = 1.0f;
	BotTrace_Run(BOTTRACE_MOVE, ray, BOT_MOVE_MASK, &filter, &tr);
	return !tr.allsolid && tr.fraction < 1.0f;
}

// Nothing between the bot and its waypoint at knee or waist height.
static bool BotBrain_WayVisible(const int nSlot, const Vector3D& org)
{
	Vector3D way;
	if (!BotNav_GetCurrentWaypoint(nSlot, way))
		return false;
	const Vector3D kneeA(org.x, org.y, org.z + BOT_ESCAPE_KNEE_Z);
	const Vector3D kneeB(way.x, way.y, way.z + BOT_ESCAPE_KNEE_Z);
	const Vector3D waistA(org.x, org.y, org.z + BOT_ESCAPE_WAIST_Z);
	const Vector3D waistB(way.x, way.y, way.z + BOT_ESCAPE_WAIST_Z);
	return BotBrain_MoveLineClear(kneeA, kneeB) && BotBrain_MoveLineClear(waistA, waistB);
}

// Three sensor rays from the waist, the first toward the waypoint, the fan
// turning a little every update. The bot walks up to 3 m toward the most open
// one, preferring the ones that still head toward the waypoint. Something
// waist-high right ahead with open space at eye height is climbed instead.
static void BotBrain_PickEscapePoint(CPlayer* pPlayer, const int nSlot, BotBrain_s& brain, const Vector3D& org)
{
	Vector3D toward;
	bool bToward = BotNav_GetCurrentWaypoint(nSlot, toward);
	if (!bToward && brain.m_bHasDest)
	{
		toward = brain.m_vecDest;
		bToward = true;
	}

	QAngle eye;
	pPlayer->EyeAngles(&eye);
	float flBase = eye.y;
	if (bToward && BotBrain_Dist2D(org, toward) > 1.0f)
		flBase = RAD2DEG(atan2f(toward.y - org.y, toward.x - org.x));

	const Vector3D waist(org.x, org.y, org.z + BOT_ESCAPE_WAIST_Z);
	if (bToward)
	{
		const Vector3D eyeLevel(org.x, org.y, org.z + BOT_ESCAPE_EYE_Z);
		if (BotBrain_RayClear(pPlayer, waist, flBase, BOT_ESCAPE_SENSOR) < BOT_ESCAPE_VAULT_NEAR
			&& BotBrain_RayClear(pPlayer, eyeLevel, flBase, BOT_ESCAPE_SENSOR) > BOT_ESCAPE_VAULT_CLEAR)
		{
			const float flRad = DEG2RAD(flBase);
			brain.m_vecEscapePoint.Init(org.x + cosf(flRad) * BOT_ESCAPE_VAULT_CLEAR,
				org.y + sinf(flRad) * BOT_ESCAPE_VAULT_CLEAR, org.z);
			BotCmd_DriveHoldButtons(pPlayer, IN_JUMP, BOT_ESCAPE_VAULT_HOLD);
			BotNav_Log(nSlot, "stuck escape climb");
			return;
		}
	}

	// The most open way at a cliff edge is the drop: a direction counts only
	// with floor under where the bot would end up.
	float flBestScore = -1.0e12f;
	float flBestClear = 0.0f;
	bool bFound = false;
	Vector3D best = org;
	for (int i = 0; i < 3; ++i)
	{
		const float flYaw = flBase + brain.m_flEscapeRayAngle + 120.0f * static_cast<float>(i);
		const float flClear = BotBrain_RayClear(pPlayer, waist, flYaw, BOT_ESCAPE_SENSOR);
		const float flGo = Clamp(flClear - BOT_ESCAPE_HULL, 0.0f, BOT_ESCAPE_DIST);
		const float flRad = DEG2RAD(flYaw);
		Vector3D want(org.x + cosf(flRad) * flGo, org.y + sinf(flRad) * flGo, org.z);
		Vector3D snapped;
		if (flGo > 1.0f && BotNav_SnapToMesh(want, snapped) && BotBrain_Dist2D(snapped, want) < BOT_ESCAPE_DIST * 0.5f)
			want = snapped;
		if (flGo > 1.0f && !BotBrain_HasFloor(pPlayer, want))
			continue;
		const float flScore = Min(flClear, BOT_ESCAPE_DIST * 2.0f)
			+ cosf(DEG2RAD(flYaw - flBase)) * BOT_ESCAPE_DIST * 0.5f;
		if (flScore > flBestScore)
		{
			flBestScore = flScore;
			flBestClear = flClear;
			best = want;
			bFound = true;
		}
	}
	brain.m_flEscapeRayAngle = AngleNormalize(brain.m_flEscapeRayAngle + BOT_ESCAPE_ROTATE);

	brain.m_vecEscapePoint = best;
	if (!bFound)
		BotNav_Log(nSlot, "stuck escape: only drops around, staying");
	if (!bFound || flBestClear < BOT_ESCAPE_HULL * 2.0f)
		BotCmd_DrivePressButtons(pPlayer, IN_JUMP);
}

static bool BotBrain_StartEscape(const int nSlot, BotBrain_s& brain, const Vector3D& org)
{
	if (!s_tun_bot_stuck_escape.GetBool())
		return false;
	const float flNow = gpGlobals->curTime;
	if (brain.m_flEscapeResetAt > 0.0f && flNow >= brain.m_flEscapeResetAt)
		brain.m_nEscapeTries = 0;
	if (brain.m_nEscapeTries > BOT_ESCAPE_RETRIES)
		return false;

	++brain.m_nEscapeTries;
	brain.m_flEscapeResetAt = flNow + BOT_ESCAPE_RESET;
	brain.m_bEscaping = true;
	brain.m_flEscapeStart = flNow;
	brain.m_flEscapeNext = 0.0f;
	brain.m_vecEscapeFrom = org;
	brain.m_vecEscapePoint = org;
	BotNav_Log(nSlot, "stuck escape");
	return true;
}

// True while the escape owns the legs this think. It ends once the bot has
// moved 0.6 m and reached its escape point or sees its waypoint again, or after
// 5 s; the path is then asked for again from the new spot.
static bool BotBrain_RunEscape(CPlayer* pPlayer, const int nSlot, BotBrain_s& brain, const Vector3D& org)
{
	if (!brain.m_bEscaping)
		return false;

	const float flNow = gpGlobals->curTime;
	const bool bMoved = BotBrain_Dist2D(org, brain.m_vecEscapeFrom) >= BOT_ESCAPE_EXIT;
	bool bDone = (flNow - brain.m_flEscapeStart) >= BOT_ESCAPE_TIMEOUT;
	if (!bDone && bMoved && (BotBrain_Dist2D(org, brain.m_vecEscapePoint) <= BOT_ESCAPE_ARRIVE || BotBrain_WayVisible(nSlot, org)))
		bDone = true;

	if (bDone)
	{
		brain.m_bEscaping = false;
		BotCmd_DriveStop(pPlayer);
		BotNav_Log(nSlot, bMoved ? "stuck escaped" : "stuck escape timeout");
		BotNav_ResetProgress(nSlot);
		brain.m_vecStuckSample = org;
		brain.m_flStuckSampleTime = flNow + BOT_STUCK_SAMPLE;
		brain.m_flStuckStill = 0.0f;
		if (brain.m_bHasDest)
			BotNav_RequestPath(nSlot, org, brain.m_vecDest, true);
		return false;
	}

	if (flNow >= brain.m_flEscapeNext)
	{
		brain.m_flEscapeNext = flNow + BOT_ESCAPE_INTERVAL;
		BotBrain_PickEscapePoint(pPlayer, nSlot, brain, org);
	}
	BotCmd_DriveMoveTo(pPlayer, brain.m_vecEscapePoint, 1.0f, true);
	const Vector3D look(brain.m_vecEscapePoint.x, brain.m_vecEscapePoint.y, org.z + BOT_ESCAPE_EYE_Z);
	BotBrain_DriveLookPos(pPlayer, look);
	return true;
}

static void BotBrain_RestartStuckSample(BotBrain_s& brain, const Vector3D& org)
{
	brain.m_flStuckStill = 0.0f;
	brain.m_vecStuckSample = org;
	brain.m_flStuckSampleTime = gpGlobals->curTime + BOT_STUCK_SAMPLE;
}

// Stuck ladder: escape procedure, then a forced repath with a second escape,
// then the destination is given up (a script goal fails, a roam picks a new
// spot) and the spot is reported.
static void BotBrain_OnStuck(CPlayer* pPlayer, const int nSlot, BotBrain_s& brain, const Vector3D& org)
{
	Vector3D dest = brain.m_vecDest;
	if (!brain.m_bHasDest)
		BotNav_GetDest(nSlot, dest);

	if (brain.m_nStuckOnDest > 0 && BotBrain_Dist2D(dest, brain.m_vecStuckDest) < 1.0f)
		++brain.m_nStuckOnDest;
	else
	{
		brain.m_nStuckOnDest = 1;
		brain.m_vecStuckDest = dest;
	}

	int nStep = brain.m_nStuckStep;
	if (nStep == 0)
	{
		brain.m_nStuckStep = 1;
		if (BotBrain_StartEscape(nSlot, brain, org))
		{
			BotBrain_RestartStuckSample(brain, org);
			return;
		}
		nStep = 1;
	}

	if (nStep == 1)
	{
		BotNav_Log(nSlot, "stuck repath");
		if (brain.m_bHasDest)
			BotNav_RequestPath(nSlot, org, brain.m_vecDest, true);
		brain.m_nStuckStep = 2;
		BotBrain_StartEscape(nSlot, brain, org);
		BotBrain_RestartStuckSample(brain, org);
		return;
	}

	BotBrain_StuckReport(nSlot, brain, org, "unreachable");
	BotNav_ClearPath(nSlot);
	brain.m_bGoTo = false;
	brain.m_nStuckStep = 0;
	brain.m_flPauseUntil = 0.0f;
	brain.m_flNextRoamTry = 0.0f;
	if (BotBrain_GoalMoving(brain))
	{
		if (brain.m_nStuckOnDest >= BOT_STUCK_GIVE_UP)
		{
			brain.m_nStuckOnDest = 0;
			BotBrain_FinishGoal(pPlayer, nSlot, brain, BOTGOAL_FAILED, "failed stuck");
		}
		else
		{
			brain.m_bHasDest = true;
			brain.m_vecDest = brain.m_vecGoal;
			BotBrain_RequestGoalPath(pPlayer, nSlot, brain, org);
		}
	}
	else
	{
		BotNav_Log(nSlot, "stuck new_dest");
		brain.m_bHasDest = false;
		brain.m_nStuckOnDest = 0;
		BotBrain_PickRoam(pPlayer, nSlot, brain, org);
	}
	BotBrain_RestartStuckSample(brain, org);
}

static void BotBrain_UpdateStuck(CPlayer* pPlayer, const int nSlot, BotBrain_s& brain, const Vector3D& org)
{
	if (!BotNav_HasPath(nSlot) || brain.m_bEscaping)
		return;

	// Goal changes reset the checks below, so a strategy that re-sends its goal
	// every few seconds would hide a wedged bot; this clock only restarts when the
	// bot moves or stops following a path.
	const float flNow = gpGlobals->curTime;
	if (flNow - brain.m_flAnchorSeen > 1.0f || BotBrain_Dist2D(org, brain.m_vecAnchor) >= BOT_STUCK_MOVE)
	{
		brain.m_vecAnchor = org;
		brain.m_flAnchorSince = flNow;
	}
	brain.m_flAnchorSeen = flNow;
	if (flNow - brain.m_flAnchorSince >= BOT_STUCK_TIME + BOT_STUCK_SAMPLE)
	{
		brain.m_flAnchorSince = flNow;
		BotNav_ResetProgress(nSlot);
		BotBrain_OnStuck(pPlayer, nSlot, brain, org);
		return;
	}

	// No progress toward the waypoint for 5 s.
	if (BotNav_SecondsWithoutProgress(nSlot) > BOT_STUCK_PROGRESS)
	{
		BotNav_ResetProgress(nSlot);
		BotBrain_OnStuck(pPlayer, nSlot, brain, org);
		return;
	}

	if (!brain.m_bHasStuckSample)
	{
		brain.m_vecStuckSample = org;
		brain.m_bHasStuckSample = true;
		brain.m_flStuckSampleTime = gpGlobals->curTime + BOT_STUCK_SAMPLE;
		return;
	}

	if (gpGlobals->curTime < brain.m_flStuckSampleTime)
		return;

	// Standing still: under 0.25 m between samples for 5 s.
	const float flMoved = BotBrain_Dist2D(org, brain.m_vecStuckSample);
	if (flMoved < BOT_STUCK_MOVE)
		brain.m_flStuckStill += BOT_STUCK_SAMPLE;
	else
		brain.m_flStuckStill = 0.0f;

	brain.m_vecStuckSample = org;
	brain.m_flStuckSampleTime = gpGlobals->curTime + BOT_STUCK_SAMPLE;

	if (brain.m_flStuckStill >= BOT_STUCK_TIME)
		BotBrain_OnStuck(pPlayer, nSlot, brain, org);
}

// Long-term checks retail answers with a suicide: no 1.5 m of movement in 95 s
// while trying to move, or falling for 10 s outside a skydive. Reported only.
static void BotBrain_WatchStuck(CPlayer* pPlayer, const int nSlot, BotBrain_s& brain, const Vector3D& org, const bool bWantsMove)
{
	const float flNow = gpGlobals->curTime;
	if (!bWantsMove || brain.m_flMoveSampleTime <= 0.0f || BotBrain_Dist3(org, brain.m_vecMoveSample) >= BOT_NOMOVE_DIST)
	{
		brain.m_vecMoveSample = org;
		brain.m_flMoveSampleTime = flNow;
	}
	else if ((flNow - brain.m_flMoveSampleTime) >= BOT_NOMOVE_TIME)
	{
		BotBrain_StuckReport(nSlot, brain, org, "no 1.5 m move in 95 s");
		brain.m_flMoveSampleTime = flNow;
	}

	// The drop from the ship is a long fall by design: only a bot that has
	// landed since can be falling out of the world.
	const bool bOnGround = (pPlayer->GetFlags() & FL_ONGROUND) != 0;
	if (bOnGround)
		brain.m_bLanded = true;
	const bool bDirect = BotBrain_GoalMoving(brain) && (brain.m_nGoalFlags & BOTGOAL_DIRECT) != 0;
	if (bOnGround || bDirect || !brain.m_bLanded)
		brain.m_flAirSince = 0.0f;
	else if (brain.m_flAirSince <= 0.0f)
		brain.m_flAirSince = flNow;
	else if ((flNow - brain.m_flAirSince) >= BOT_FALL_TIME)
	{
		BotBrain_StuckReport(nSlot, brain, org, "falling for 10 s");
		brain.m_flAirSince = flNow;
	}
}

// Standing in an exclusion zone (a bombardment): walk out of it first.
static void BotBrain_LeaveZone(CPlayer* pPlayer, const int nSlot, BotBrain_s& brain, const Vector3D& org)
{
	if (gpGlobals->curTime < brain.m_flNextZoneCheck)
		return;
	brain.m_flNextZoneCheck = gpGlobals->curTime + BOT_ZONE_CHECK;

	Vector3D out;
	if (!BotNav_ExclusionEscape(org, out))
		return;

	if (BotNav_HasPath(nSlot))
	{
		Vector3D way;
		if (BotNav_GetCurrentWaypoint(nSlot, way) && BotBrain_Dist2D(way, out) < BOT_ZONE_SAME_POINT)
			return;
		BotNav_InsertWaypoint(nSlot, out);
		BotNav_Log(nSlot, "leave exclusion zone");
		return;
	}
	if (brain.m_nGoalState != BOTGOAL_NONE || brain.m_bGoTo)
		return;
	if (BotNav_RequestPath(nSlot, org, out, true) == BOTNAV_FAIL)
		return;
	brain.m_bHasDest = true;
	brain.m_vecDest = out;
	brain.m_bRoamIdle = false;
	brain.m_flPauseUntil = 0.0f;
	BotNav_Log(nSlot, "leave exclusion zone");
}

bool BotBrain_GoTo(CPlayer* pPlayer, const Vector3D& pos)
{
	if (!pPlayer || !gpGlobals)
		return false;

	const int nSlot = BotBrain_SlotOf(pPlayer);
	if (nSlot < 0)
		return false;
	if (s_brains[nSlot].m_nGoalState != BOTGOAL_NONE)
		return false;

	const BotNavPathResult_t e = BotNav_InstallPath(nSlot, pPlayer->Diag_AbsOrigin(), pos);
	if (e == BOTNAV_FAIL)
		return false;

	BotBrain_s& brain = s_brains[nSlot];
	brain.m_bGoTo = true;
	brain.m_vecGoTo = pos;
	brain.m_vecDest = pos;
	brain.m_bHasDest = true;
	brain.m_bRoamIdle = false;
	brain.m_nRoamFails = 0;
	brain.m_flPauseUntil = 0.0f;
	brain.m_flNextRoamTry = 0.0f;
	BotBrain_ResetStuck(brain);
	brain.m_vecStuckSample = pPlayer->Diag_AbsOrigin();
	brain.m_bHasStuckSample = true;
	brain.m_flStuckSampleTime = gpGlobals->curTime + BOT_STUCK_SAMPLE;
	return true;
}

bool BotBrain_SetGoal(CPlayer* pPlayer, const Vector3D& pos, const float flArrive, const int nFlags)
{
	if (!pPlayer || !gpGlobals)
		return false;
	if (!IsFinite(pos.x) || !IsFinite(pos.y) || !IsFinite(pos.z) || !IsFinite(flArrive))
		return false;

	const int nSlot = BotBrain_SlotOf(pPlayer);
	if (nSlot < 0)
		return false;

	BotBrain_s& brain = s_brains[nSlot];
	const int nNewFlags = nFlags & BOTGOAL_FLAG_MASK;

	// The same trip with its end moved (a follow target, a downed teammate):
	// keep walking the current path, keep the stuck history, and repath when
	// the cooldown allows instead of standing still waiting for a new path.
	if (BotBrain_GoalMoving(brain) && BotNav_HasPath(nSlot)
		&& !(nNewFlags & BOTGOAL_DIRECT) && !(brain.m_nGoalFlags & BOTGOAL_DIRECT)
		&& BotBrain_Dist2D(pos, brain.m_vecGoal) <= BOT_GOAL_CONTINUE_DIST)
	{
		if (BotBrain_Dist2D(pos, brain.m_vecGoal) > BOT_GOAL_SAME_DIST)
			brain.m_bGoalRepath = true;
		brain.m_nGoalFlags = nNewFlags;
		brain.m_flArrive = Clamp(flArrive, 1.0f, 8192.0f);
		brain.m_vecGoal = pos;
		brain.m_vecDest = pos;
		return true;
	}

	// The same goal again keeps its stuck history, so an unreachable spot is
	// given up instead of retried forever.
	const bool bSameGoal = BotBrain_Dist2D(pos, brain.m_vecStuckDest) < 1.0f;
	const int nStuckOnDest = brain.m_nStuckOnDest;
	brain.m_nGoalState = BOTGOAL_MOVING;
	brain.m_nGoalFlags = nNewFlags;
	brain.m_bGoalRepath = false;
	brain.m_nGoalFails = 0;
	brain.m_flArrive = Clamp(flArrive, 1.0f, 8192.0f);
	brain.m_vecGoal = pos;
	brain.m_vecDest = pos;
	brain.m_bHasDest = true;
	brain.m_bGoTo = false;
	brain.m_bRoamIdle = false;
	brain.m_nRoamFails = 0;
	brain.m_flPauseUntil = 0.0f;
	brain.m_flNextRoamTry = 0.0f;
	BotBrain_ResetStuck(brain);
	if (bSameGoal)
		brain.m_nStuckOnDest = nStuckOnDest;
	brain.m_vecStuckSample = pPlayer->Diag_AbsOrigin();
	brain.m_bHasStuckSample = true;
	brain.m_flStuckSampleTime = gpGlobals->curTime + BOT_STUCK_SAMPLE;
	BotNav_ClearPath(nSlot);
	BotBrain_GoalLog(nSlot, brain, "set");
	if (!(brain.m_nGoalFlags & BOTGOAL_DIRECT))
		BotBrain_RequestGoalPath(pPlayer, nSlot, brain, pPlayer->Diag_AbsOrigin());
	return brain.m_nGoalState != BOTGOAL_FAILED;
}

void BotBrain_ClearGoal(CPlayer* pPlayer)
{
	const int nSlot = BotBrain_SlotOf(pPlayer);
	if (nSlot < 0)
		return;

	BotBrain_s& brain = s_brains[nSlot];
	BotBrain_ClearGoalFields(brain);
	brain.m_bHasDest = false;
	brain.m_bEscaping = false;
	BotNav_ClearPath(nSlot);
	BotCmd_DriveDuck(pPlayer, false);
}

// A script objective replaces the primary: the objective position is also the
// navigation position, move mode is passive, and the radius is at least a
// quarter inch.
bool BotBrain_GiveScriptObjective(CPlayer* pPlayer, const int nAction, const Vector3D& pos)
{
	if (!pPlayer || !gpGlobals)
		return false;
	if (!IsFinite(pos.x) || !IsFinite(pos.y) || !IsFinite(pos.z))
		return false;
	const int nSlot = BotBrain_SlotOf(pPlayer);
	if (nSlot < 0)
		return false;

	BotScriptObjective_s& so = s_scriptObj[nSlot];
	so.m_bActive = true;
	so.m_nAction = nAction;
	so.m_vecPos = pos;
	so.m_flNextPress = 0.0f;

	BotTasks_SetPrimary(pPlayer, nAction == 0 ? "script_move" : "script_interact", pos, 0.0f, false);
	BotTasks_SetMoveMode(pPlayer, BOTMOVE_PASSIVE);
	return BotBrain_SetGoal(pPlayer, pos, Max(BOT_SCRIPT_RADIUS_NAV, BOT_SCRIPT_RADIUS_MIN), 0);
}

void BotBrain_ClearScriptObjective(const int nSlot)
{
	if (nSlot < 0 || nSlot >= MAX_PLAYERS)
		return;
	s_scriptObj[nSlot] = BotScriptObjective_s();
}

// True while the script objective owns the legs: standing inside the start radius
// of an action objective and pressing that input action.
bool BotBrain_ScriptObjectiveThink(CPlayer* pPlayer)
{
	if (!pPlayer || !gpGlobals)
		return false;
	const int nSlot = BotBrain_SlotOf(pPlayer);
	if (nSlot < 0)
		return false;

	const BotScriptObjective_s& so = s_scriptObj[nSlot];
	if (!so.m_bActive || so.m_nAction == 0)
		return false;

	const Vector3D& org = pPlayer->Diag_AbsOrigin();
	if (!IsFinite(org.x) || !IsFinite(org.y) || !IsFinite(org.z))
		return false;
	if ((org - so.m_vecPos).Length() > BOT_SCRIPT_START_RADIUS)
		return false;

	BotScriptObjective_s& live = s_scriptObj[nSlot];
	BotNav_ClearPath(nSlot);
	BotBrain_ClearGoalFields(s_brains[nSlot]);
	BotCmd_DriveStop(pPlayer);
	BotBrain_LookAt(pPlayer, so.m_vecPos, 0.5f);
	if (gpGlobals->curTime >= live.m_flNextPress)
	{
		live.m_flNextPress = gpGlobals->curTime + BOT_SCRIPT_PRESS_EVERY;
		BotCmd_DrivePressButtons(pPlayer, so.m_nAction & 0x7FFFFFFF);
	}
	return true;
}

void BotBrain_SetRoam(CPlayer* pPlayer, const bool bRoam)
{
	const int nSlot = BotBrain_SlotOf(pPlayer);
	if (nSlot < 0)
		return;

	BotBrain_s& brain = s_brains[nSlot];
	if (brain.m_bNoRoam == !bRoam)
		return;
	brain.m_bNoRoam = !bRoam;
	if (!bRoam && !BotBrain_GoalMoving(brain) && !brain.m_bGoTo)
	{
		BotNav_ClearPath(nSlot);
		BotCmd_DriveStop(pPlayer);
	}
}

int BotBrain_GetGoalState(CPlayer* pPlayer)
{
	const int nSlot = BotBrain_SlotOf(pPlayer);
	if (nSlot < 0)
		return BOTGOAL_NONE;
	return s_brains[nSlot].m_nGoalState;
}

void BotBrain_LookAt(CPlayer* pPlayer, const Vector3D& pos, const float flSeconds)
{
	if (!pPlayer || !gpGlobals)
		return;
	if (!IsFinite(pos.x) || !IsFinite(pos.y) || !IsFinite(pos.z) || !IsFinite(flSeconds))
		return;

	const int nSlot = BotBrain_SlotOf(pPlayer);
	if (nSlot < 0)
		return;

	BotBrain_s& brain = s_brains[nSlot];
	const float flHold = Clamp(flSeconds, 0.0f, 60.0f);
	if (flHold <= 0.0f)
	{
		brain.m_bLookAt = false;
		brain.m_flLookAtUntil = 0.0f;
		return;
	}

	brain.m_bLookAt = true;
	brain.m_vecLookAt = pos;
	brain.m_flLookAtUntil = gpGlobals->curTime + flHold;
}

void BotBrain_Think(CPlayer* pPlayer)
{
	if (!pPlayer || !gpGlobals)
		return;

	const int nSlot = BotBrain_SlotOf(pPlayer);
	if (nSlot < 0)
		return;

	BotBrain_s& brain = s_brains[nSlot];
	const int nHz = Clamp(s_tun_bot_think_hz.GetInt(), 1, 30);
	const float flInterval = 1.0f / static_cast<float>(nHz);

	// Every frame, not only on this bot's 10 Hz think frames: the per-frame
	// script budget was spent by the bots ahead of it on exactly those frames,
	// and some bots never got a single strategic think (their squads rode the
	// ship to the end of its route).
	if (pPlayer->GetLifeState() == 0)
		BotBrain_FireStrategy(pPlayer, nSlot, brain);

	if (brain.m_flNextThink <= 0.0f)
	{
		brain.m_flNextThink = gpGlobals->curTime
			+ static_cast<float>(nSlot % nHz) * (flInterval / static_cast<float>(nHz));
		if (gpGlobals->curTime < brain.m_flNextThink)
			return;
	}

	if (gpGlobals->curTime < brain.m_flNextThink)
		return;

	brain.m_flNextThink = gpGlobals->curTime + flInterval;

	const Vector3D& org = pPlayer->Diag_AbsOrigin();
	const bool bLog = bot_think_log.GetBool() && gpGlobals->curTime >= brain.m_flNextLog;
	if (bLog)
		brain.m_flNextLog = gpGlobals->curTime + BOT_THINK_LOG_INTERVAL;

	if (pPlayer->GetLifeState() != 0)
	{
		BotCombat_OnDeath(nSlot);
		BotAbilities_OnDeath(nSlot);
		BotNav_ClearPath(nSlot);
		brain.m_bHasDest = false;
		brain.m_bGoTo = false;
		brain.m_bEscaping = false;
		brain.m_bLanded = false;
		brain.m_flMoveSampleTime = 0.0f;
		brain.m_flAirSince = 0.0f;
		BotCmd_DriveStop(pPlayer);
		if (bLog)
			BotBrain_ThinkLog(nSlot, brain, org);
		return;
	}

	const bool bParented = pPlayer->Diag_HasMoveParent();
	const bool bBleed = BotBrain_IsBleedingOut(pPlayer);
	const bool bGoalOn = brain.m_nGoalState != BOTGOAL_NONE;
	const bool bGoalMove = BotBrain_GoalMoving(brain);
	// A "keep walking" goal (follow, help, banner) keeps the legs in a fight only
	// for an unarmed bot: armed, the fight owns them (strafe, cover, peek), or
	// bots fought standing in line behind their leader.
	const bool bKeep = bGoalMove && ((brain.m_nGoalFlags & BOTGOAL_KEEP) != 0) && !BotCombat_IsArmed(pPlayer);

	if (bParented)
	{
		// A bot riding a moving parent is in a vehicle. The driving stack (throttle
		// from the look-ahead speed model, steer from the dead-zoned yaw, the
		// vehicle stuck ladder, bail timers) is not built yet.
		static bool s_bVehicleStub = false;
		if (!s_bVehicleStub)
		{
			s_bVehicleStub = true;
			Warning(eDLL_T::SERVER, "[BOT-STUB] ground-vehicle driving stack: not implemented, riding autoplayers sit still\n");
		}
		BotCombat_Suspend(pPlayer);
		BotNav_ClearPath(nSlot);
		if (!bGoalOn)
			brain.m_bHasDest = false;
		brain.m_bGoTo = false;
		brain.m_bEscaping = false;
		brain.m_bLanded = false;
		brain.m_flMoveSampleTime = 0.0f;
		brain.m_flAirSince = 0.0f;
		BotCmd_DriveStop(pPlayer);
		if (bLog)
			BotBrain_ThinkLog(nSlot, brain, org);
		return;
	}

	// Crypto flying the drone: the body waits where it is.
	if (!bBleed && BotAbilities_HoldsBody(nSlot))
	{
		BotCombat_Suspend(pPlayer);
		BotNav_ClearPath(nSlot);
		brain.m_bEscaping = false;
		BotCmd_DriveStop(pPlayer);
		BotAbilities_Think(pPlayer);
		if (bLog)
			BotBrain_ThinkLog(nSlot, brain, org);
		return;
	}

	if (bBleed)
	{
		BotCombat_Suspend(pPlayer);
		BotAbilities_OnDeath(nSlot);
	}

	const bool bFighting = !bBleed && BotCombat_Think(pPlayer, !bKeep);
	if (!bBleed)
		BotAbilities_Think(pPlayer);
	// True while a handler drives the legs itself (standing at an item tapping
	// use, holding a survey beacon, emptying a bin): no goal, roam or follow may
	// move the bot. The interact actions come first: they own an objective from
	// the task queue, and the loot sweep is the lower priority of the two.
	bool bLootHolds = false;
	bool bInteractHolds = false;
	// A script objective outranks the loot and interact sweeps: it is the primary
	// the script asked for.
	const bool bScriptHolds = !bBleed && !bFighting && BotBrain_ScriptObjectiveThink(pPlayer);
	if (!bScriptHolds)
		bInteractHolds = !bBleed && !bFighting && BotInteract_Think(pPlayer);
	if (!bInteractHolds && !bScriptHolds)
		bLootHolds = !bBleed && !bFighting && BotLoot_Think(pPlayer);
	// Water rules run before the stuck ladder: a bot swimming into its depth limit
	// escapes first, and the ladder is held off while it does.
	BotNav_WaterThink(pPlayer, nSlot);
	BotBrain_WatchStuck(pPlayer, nSlot, brain, org,
		!bFighting && (BotNav_HasPath(nSlot) || BotBrain_GoalMoving(brain) || brain.m_bGoTo));
	if (bFighting && !bKeep)
	{
		brain.m_bEscaping = false;
		if (bLog)
			BotBrain_ThinkLog(nSlot, brain, org);
		return;
	}
	if (bLootHolds || bInteractHolds || bScriptHolds)
	{
		brain.m_bEscaping = false;
		// The handler aims through LookAt; the view is only turned here.
		if (BotBrain_LookAtActive(brain))
			BotBrain_DriveLookPos(pPlayer, brain.m_vecLookAt);
		if (bLog)
			BotBrain_ThinkLog(nSlot, brain, org);
		return;
	}
	if (!bFighting)
		BotBrain_LeaveZone(pPlayer, nSlot, brain, org);

	if (bGoalOn)
	{
		if (bGoalMove && BotBrain_GoalArrived(brain, org))
			BotBrain_FinishGoal(pPlayer, nSlot, brain, BOTGOAL_ARRIVED, "arrived");

		if (BotBrain_GoalMoving(brain))
		{
			if (brain.m_nGoalFlags & BOTGOAL_DIRECT)
			{
				const bool bAir = (pPlayer->GetFlags() & FL_ONGROUND) == 0;
				const bool bSprint = !bAir && ((brain.m_nGoalFlags & BOTGOAL_SPRINT) != 0);
				BotCmd_DriveMoveTo(pPlayer, brain.m_vecGoal, 1.0f, bSprint);
				BotBrain_ApplyLook(pPlayer, brain, brain.m_vecGoal, bFighting);
				BotCmd_DriveDuck(pPlayer, (brain.m_nGoalFlags & BOTGOAL_CROUCH) != 0);
			}
			else
			{
				if (!bFighting)
					BotBrain_UpdateStuck(pPlayer, nSlot, brain, org);
				if (BotBrain_RunEscape(pPlayer, nSlot, brain, org))
				{
					if (bLog)
						BotBrain_ThinkLog(nSlot, brain, org);
					return;
				}

				if (BotBrain_GoalMoving(brain) && brain.m_bGoalRepath)
				{
					if (BotBrain_RequestGoalPath(pPlayer, nSlot, brain, org) != BOTNAV_WAIT)
						brain.m_bGoalRepath = false;
				}
				else if (BotBrain_GoalMoving(brain) && !BotNav_HasPath(nSlot) && !BotNav_Arrived(nSlot))
					BotBrain_RequestGoalPath(pPlayer, nSlot, brain, org);

				if (BotBrain_GoalMoving(brain) && BotNav_HasPath(nSlot))
				{
					// Retail sprints on every move it faces (updateSprint: within 30 deg of
					// the waypoint, 2.5 s cooldown, off for the last metre); a goal never
					// forces it on or off.
					BotNav_Follow(pPlayer, nSlot, BOTNAV_SPRINT_AUTO, !bFighting && !BotBrain_LookAtActive(brain));
				}

				if (BotBrain_GoalMoving(brain) && BotNav_Arrived(nSlot) && !BotBrain_GoalArrived(brain, org))
				{
					BotCmd_DriveMoveTo(pPlayer, brain.m_vecGoal, 1.0f, (brain.m_nGoalFlags & BOTGOAL_SPRINT) != 0);
					BotBrain_ApplyLook(pPlayer, brain, brain.m_vecGoal, bFighting);
				}
				else if (!bFighting && BotBrain_LookAtActive(brain))
					BotBrain_DriveLookPos(pPlayer, brain.m_vecLookAt);

				BotCmd_DriveDuck(pPlayer, BotBrain_GoalMoving(brain) && (brain.m_nGoalFlags & BOTGOAL_CROUCH) != 0);
			}
		}
		else
		{
			BotCmd_DriveStop(pPlayer);
			BotCmd_DriveDuck(pPlayer, false);
			if (!bFighting && BotBrain_LookAtActive(brain))
				BotBrain_DriveLookPos(pPlayer, brain.m_vecLookAt);
		}

		if (bLog)
			BotBrain_ThinkLog(nSlot, brain, org);
		return;
	}

	if (bBleed)
	{
		BotCmd_DriveStop(pPlayer);
		if (BotBrain_LookAtActive(brain))
			BotBrain_DriveLookPos(pPlayer, brain.m_vecLookAt);
		if (bLog)
			BotBrain_ThinkLog(nSlot, brain, org);
		return;
	}

	if (brain.m_flPauseUntil > 0.0f && gpGlobals->curTime < brain.m_flPauseUntil)
	{
		BotCmd_DriveStop(pPlayer);
		if (BotBrain_LookAtActive(brain))
			BotBrain_DriveLookPos(pPlayer, brain.m_vecLookAt);
		if (bLog)
			BotBrain_ThinkLog(nSlot, brain, org);
		return;
	}
	brain.m_flPauseUntil = 0.0f;

	BotBrain_UpdateStuck(pPlayer, nSlot, brain, org);
	if (BotBrain_RunEscape(pPlayer, nSlot, brain, org))
	{
		if (bLog)
			BotBrain_ThinkLog(nSlot, brain, org);
		return;
	}

	if (brain.m_bGoTo)
	{
		if (!BotNav_HasPath(nSlot) && !BotNav_Arrived(nSlot))
		{
			const BotNavPathResult_t e = BotNav_RequestPath(nSlot, org, brain.m_vecGoTo, false);
			if (e == BOTNAV_FAIL)
				brain.m_bGoTo = false;
			else if (e == BOTNAV_WAIT)
			{
				if (bLog)
					BotBrain_ThinkLog(nSlot, brain, org);
				return;
			}
		}

		if (BotNav_HasPath(nSlot))
			BotNav_Follow(pPlayer, nSlot, BOTNAV_SPRINT_AUTO, !BotBrain_LookAtActive(brain));

		if (BotNav_Arrived(nSlot))
		{
			brain.m_bGoTo = false;
			BotNav_ClearPath(nSlot);
			BotBrain_StartPause(brain);
			BotCmd_DriveStop(pPlayer);
		}
		else if (!brain.m_bGoTo)
		{
			BotNav_ClearPath(nSlot);
			BotCmd_DriveStop(pPlayer);
		}

		if (BotBrain_LookAtActive(brain))
			BotBrain_DriveLookPos(pPlayer, brain.m_vecLookAt);

		if (bLog)
			BotBrain_ThinkLog(nSlot, brain, org);
		return;
	}

	if (brain.m_bRoamIdle)
	{
		BotCmd_DriveStop(pPlayer);
		if (BotBrain_LookAtActive(brain))
			BotBrain_DriveLookPos(pPlayer, brain.m_vecLookAt);
		if (bLog)
			BotBrain_ThinkLog(nSlot, brain, org);
		return;
	}

	if (BotNav_Arrived(nSlot))
	{
		BotNav_ClearPath(nSlot);
		BotBrain_StartPause(brain);
		BotCmd_DriveStop(pPlayer);
		if (bLog)
			BotBrain_ThinkLog(nSlot, brain, org);
		return;
	}

	if (!BotNav_HasPath(nSlot))
	{
		if (brain.m_bNoRoam || gpGlobals->curTime < brain.m_flNextRoamTry)
		{
			BotCmd_DriveStop(pPlayer);
			if (bLog)
				BotBrain_ThinkLog(nSlot, brain, org);
			return;
		}
		BotBrain_PickRoam(pPlayer, nSlot, brain, org);
		if (!BotNav_HasPath(nSlot))
		{
			if (bLog)
				BotBrain_ThinkLog(nSlot, brain, org);
			return;
		}
	}

	BotNav_Follow(pPlayer, nSlot, BOTNAV_SPRINT_AUTO, !BotBrain_LookAtActive(brain));
	if (BotNav_Arrived(nSlot))
	{
		BotNav_ClearPath(nSlot);
		BotBrain_StartPause(brain);
		BotCmd_DriveStop(pPlayer);
	}

	if (BotBrain_LookAtActive(brain))
		BotBrain_DriveLookPos(pPlayer, brain.m_vecLookAt);

	if (bLog)
		BotBrain_ThinkLog(nSlot, brain, org);
}
