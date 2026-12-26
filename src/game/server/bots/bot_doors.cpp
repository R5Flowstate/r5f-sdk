//=============================================================================//
//
// Purpose: Door handling for server-driven bots following a path.
//
// Three short probes from the eyes, toward the waypoint the bot walks to and 30
// degrees to each side (the view looks 20 m ahead along the path and misses a
// door the path turns through). Any probe can find a door; script says what it
// hit. A closed door is faced, then opened with use (use acts on what the view
// points at) and kicked if it still blocks; an open door swung across the path
// is walked around; a side probe that stayed clear gives a detour point when
// something that is not a door blocks the way.
//
//=============================================================================//
#include "core/stdafx.h"
#include "tier0/dbg.h"
#include "tier1/cvar.h"
#include "mathlib/mathlib.h"
#include "public/cmodel.h"
#include "public/bspflags.h"
#include "public/engine/IEngineTrace.h"
#include "common/global.h"
#include "common/protocol.h"
#include "engine/enginetrace.h"
#include "engine/host_state.h"
#include "game/server/script_error_guard.h"
#include "public/vscript/ivscript.h"
#include "vscript/languages/squirrel_re/vsquirrel.h"
#include "public/game/shared/in_buttons.h"
#include "game/server/player.h"
#include "game/server/bot_cmd.h"
#include "game/server/bot_buttons.h"
#include "bot_tunable.h"
#include "bot_nav.h"
#include "bot_doors.h"
#include "bot_brain.h"
#include "bot_combat.h"

static ConVar bot_doors("bot_doors", "1", FCVAR_RELEASE,
	"Autoplayers open, kick and walk around doors on their path.");
static ConVar bot_use_stuck_open_door("bot_use_stuck_open_door", "1", FCVAR_RELEASE,
	"Autoplayers probe for a door in front and open it instead of treating it as a blocker.");
static ConVar bot_stuck_escape_procedure_update_interval("bot_stuck_escape_procedure_update_interval", "1.3", FCVAR_RELEASE,
	"Seconds between two runs of the escape procedures; the door probe runs at half of it.", true, 0.1f, true, 10.f);
static ConVar bot_obstacle_avoidance_sensor_length("bot_obstacle_avoidance_sensor_length", "78.740196", FCVAR_RELEASE,
	"Length of the door sensor rays in inches (2 m).", true, 1.f, true, 1024.f);
static ConVar bot_obstacle_avoidance_cooldown("bot_obstacle_avoidance_cooldown", "0.5", FCVAR_RELEASE,
	"Cooldown after a door probe; the probe itself paces on half the escape update interval.", true, 0.f, true, 10.f);
static ConVar bot_door_unstuck_trigger_time_modifier("bot_door_unstuck_trigger_time_modifier", "10.0", FCVAR_RELEASE,
	"Multiplier on the unstuck trigger time before a blocking door is kicked open.", true, 1.f, true, 100.f);
static ConVar bot_unstuck_actions_trigger_time("bot_unstuck_actions_trigger_time", "0.3", FCVAR_RELEASE,
	"Seconds without progress toward the waypoint before an unstuck action starts.", true, 0.05f, true, 10.f);
static ConVar bot_door_log("bot_door_log", "0", FCVAR_DEVELOPMENTONLY,
	"Log [BOT-DOOR] door events, at most one line per autoplayer per second.");
static BotTunable s_tun_bot_doors(bot_doors);
static BotTunable s_tun_bot_use_stuck_open_door(bot_use_stuck_open_door);
static BotTunable s_tun_bot_stuck_escape_update(bot_stuck_escape_procedure_update_interval);
static BotTunable s_tun_bot_sensor_length(bot_obstacle_avoidance_sensor_length);
static BotTunable s_tun_bot_door_kick_modifier(bot_door_unstuck_trigger_time_modifier);
static BotTunable s_tun_bot_unstuck_actions_trigger(bot_unstuck_actions_trigger_time);


static constexpr float BOTDOOR_ACTION_LOCKOUT = 3.0f;
static constexpr float BOTDOOR_SIDE_ANGLE = 30.0f;
static constexpr float BOTDOOR_DETOUR_RANGE = 157.48039f;    // 4 m
static constexpr float BOTDOOR_MOVED = 0.1f;
static constexpr float BOTDOOR_LOG_INTERVAL = 1.0f;
static constexpr float BOTDOOR_FACE_TIME = 0.8f;             // look at the door this long
static constexpr float BOTDOOR_USE_DELAY = 0.35f;            // press use once the turn is done
static constexpr float BOTDOOR_USE_HOLD = 0.25f;
static constexpr unsigned int BOTDOOR_MASK = BOT_MOVE_MASK;

// Half the escape update interval, and its own floor so a zero setting cannot
// make the sensor run every think.
static float BotDoors_ScanInterval(void)
{
	return Max(s_tun_bot_stuck_escape_update.GetFloat() * 0.5f, 0.05f);
}

static float BotDoors_KickAfter(void)
{
	return Max(s_tun_bot_door_kick_modifier.GetFloat() * s_tun_bot_unstuck_actions_trigger.GetFloat(), 0.1f);
}

enum BotDoorState_t
{
	BOTDOOR_NONE = 0,
	BOTDOOR_CLOSED,
	BOTDOOR_OPEN_BLOCKING
};

struct BotDoorSlot_s
{
	bool     m_bDoorAhead;
	bool     m_bClearSide[2];
	int      m_nState;
	float    m_flNextScan;
	float    m_flLockoutUntil;
	float    m_flNextKick;
	float    m_flNextLog;
	float    m_flUseAt;           // pending use press on a closed door, 0 = none
	Vector3D m_vecHit;            // where the probe touched the door
	Vector3D m_vecPoint;          // closed: waypoint at the door, open: point past its free edge
	Vector3D m_vecLastDoorWay;
	Vector3D m_vecClearSide[2];
};

static BotDoorSlot_s s_doors[MAX_PLAYERS];
static HSQUIRRELVM s_hDoorVM = nullptr;
static HSCRIPT s_hDoorState = nullptr;
static HSCRIPT s_hDoorPoint = nullptr;
static bool s_bDoorScriptFailed = false;

class CTraceFilterSkipSelf : public CTraceFilter
{
public:
	explicit CTraceFilterSkipSelf(const void* pSelf) : m_pSelf(pSelf) {}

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

void BotDoors_Reset(const int nSlot)
{
	if (nSlot < 0 || nSlot >= MAX_PLAYERS)
		return;
	memset(&s_doors[nSlot], 0, sizeof(s_doors[nSlot]));
}

void BotDoors_ResetAll(void)
{
	memset(s_doors, 0, sizeof(s_doors));
	s_hDoorVM = nullptr;
	s_hDoorState = nullptr;
	s_hDoorPoint = nullptr;
	s_bDoorScriptFailed = false;
}

static void BotDoors_Log(const int nSlot, BotDoorSlot_s& st, const char* const pszEvent)
{
	if (!bot_door_log.GetBool() || !gpGlobals || gpGlobals->curTime < st.m_flNextLog)
		return;
	st.m_flNextLog = gpGlobals->curTime + BOTDOOR_LOG_INTERVAL;
	Msg(eDLL_T::SERVER, "[BOT-DOOR] slot=%d %s\n", nSlot, pszEvent);
}

static bool BotDoors_ResolveScript(void)
{
	if (!g_pServerScript)
		return false;
	const HSQUIRRELVM hVM = g_pServerScript->GetVM();
	if (!hVM)
		return false;
	if (s_hDoorVM != hVM)
	{
		s_hDoorVM = hVM;
		s_bDoorScriptFailed = false;
		s_hDoorState = g_pServerScript->FindFunction("AutoPlayer_DoorState", nullptr, nullptr);
		s_hDoorPoint = g_pServerScript->FindFunction("AutoPlayer_DoorPoint", nullptr, nullptr);
		if (!s_hDoorState || !s_hDoorPoint)
			Warning(eDLL_T::SERVER, "[BOT-DOOR] AutoPlayer_DoorState / AutoPlayer_DoorPoint missing in the server VM -- doors off\n");
	}
	return s_hDoorState && s_hDoorPoint && !s_bDoorScriptFailed;
}

// A script error inside a door callback schedules a host shutdown; undo it and
// stop calling the callbacks for this VM.
static void BotDoors_Execute(const HSCRIPT hFunc, ScriptVariant_t* pArgs, const int nArgs, ScriptVariant_t* pRet)
{
	const HostStates_t iStateBefore = g_pHostState ? g_pHostState->m_iCurrentState : HostStates_t::HS_RUN;
	const HostStates_t iNextBefore = g_pHostState ? g_pHostState->m_iNextState : HostStates_t::HS_RUN;
	ScriptErrorGuard_s guard;
	ScriptErrorGuard_Begin(guard);
	const bool bStatusError = g_pServerScript->ExecuteFunction(hFunc, pArgs, nArgs, pRet, nullptr) == SCRIPT_ERROR;
	const bool bError = ScriptErrorGuard_End(guard) || bStatusError;

	bool bShutdown = false;
	if (g_pHostState && iStateBefore != HostStates_t::HS_GAME_SHUTDOWN && iNextBefore != HostStates_t::HS_GAME_SHUTDOWN
		&& (g_pHostState->m_iCurrentState == HostStates_t::HS_GAME_SHUTDOWN || g_pHostState->m_iNextState == HostStates_t::HS_GAME_SHUTDOWN))
	{
		g_pHostState->m_iCurrentState = iStateBefore;
		g_pHostState->m_iNextState = iNextBefore;
		bShutdown = true;
	}
	if (bError || bShutdown)
	{
		s_bDoorScriptFailed = true;
		Warning(eDLL_T::SERVER, "[BOT-DOOR] door script callback failed%s -- doors off for this level\n",
			bShutdown ? " (cancelled host shutdown)" : "");
	}
}

static int BotDoors_CallState(const HSCRIPT hBot, const HSCRIPT hHit)
{
	ScriptVariant_t args[2] = { ScriptVariant_t(hBot), ScriptVariant_t(hHit) };
	ScriptVariant_t ret;
	ret.m_int = 0;
	ret.m_flags = 0;
	ret.m_type = FIELD_INTEGER;
	BotDoors_Execute(s_hDoorState, args, 2, &ret);
	const int nState = (ret.m_type == FIELD_INTEGER) ? ret.m_int : BOTDOOR_NONE;
	ret.m_flags = 0;
	return Clamp(nState, static_cast<int>(BOTDOOR_NONE), static_cast<int>(BOTDOOR_OPEN_BLOCKING));
}

static Vector3D BotDoors_CallPoint(const HSCRIPT hBot, const HSCRIPT hHit)
{
	ScriptVariant_t args[2] = { ScriptVariant_t(hBot), ScriptVariant_t(hHit) };
	ScriptVariant_t ret;
	ret.m_Vec3D.Init();
	ret.m_flags = 0;
	ret.m_type = FIELD_VECTOR;
	BotDoors_Execute(s_hDoorPoint, args, 2, &ret);
	Vector3D out(0.0f, 0.0f, 0.0f);
	if (ret.m_type == FIELD_VECTOR && IsFinite(ret.m_Vec3D.x) && IsFinite(ret.m_Vec3D.y) && IsFinite(ret.m_Vec3D.z))
		out = ret.m_Vec3D;
	ret.m_flags = 0;
	return out;
}

static bool BotDoors_IsZero(const Vector3D& v)
{
	return fabsf(v.x) <= 0.01f && fabsf(v.y) <= 0.01f && fabsf(v.z) <= 0.01f;
}

// Returns what the probe hit (null when clear); outEnd is the full-length end
// when clear, the hit point otherwise.
static CBaseEntity* BotDoors_Probe(CPlayer* pPlayer, const Vector3D& eye, const float flYaw, Vector3D& outEnd)
{
	const float flRad = DEG2RAD(flYaw);
	const float flLength = Max(s_tun_bot_sensor_length.GetFloat(), 1.0f);
	const Vector3D end(eye.x + cosf(flRad) * flLength, eye.y + sinf(flRad) * flLength, eye.z);
	outEnd = end;

	Ray_t ray(eye, end);
	CTraceFilterSkipSelf filter(pPlayer);
	trace_t tr;
	memset(&tr, 0, sizeof(tr));
	tr.fraction = 1.0f;
	tr.endpos = end;
	BotTrace_Run(BOTTRACE_DOOR, ray, BOTDOOR_MASK, &filter, &tr);

	if (tr.fraction >= 1.0f && !tr.startsolid && !tr.allsolid)
		return nullptr;
	outEnd = tr.endpos;
	return tr.hit_entity;
}

static void BotDoors_Scan(CPlayer* pPlayer, const int nSlot, BotDoorSlot_s& st)
{
	Vector3D eye;
	QAngle ang;
	if (!pPlayer->EyePosition(&eye) || !pPlayer->EyeAngles(&ang))
		return;
	if (!IsFinite(eye.x) || !IsFinite(eye.y) || !IsFinite(eye.z) || !IsFinite(ang.y))
		return;

	float flBase = ang.y;
	Vector3D way;
	if (BotNav_GetCurrentWaypoint(nSlot, way))
	{
		const float dx = way.x - eye.x;
		const float dy = way.y - eye.y;
		if (dx * dx + dy * dy > 1.0f)
			flBase = RAD2DEG(atan2f(dy, dx));
	}

	const float yaws[3] = { flBase, flBase + BOTDOOR_SIDE_ANGLE, flBase - BOTDOOR_SIDE_ANGLE };
	CBaseEntity* hits[3];
	Vector3D ends[3];
	for (int i = 0; i < 3; ++i)
		hits[i] = BotDoors_Probe(pPlayer, eye, yaws[i], ends[i]);
	for (int i = 0; i < 2; ++i)
	{
		st.m_bClearSide[i] = hits[i + 1] == nullptr;
		if (st.m_bClearSide[i])
			st.m_vecClearSide[i] = ends[i + 1];
	}

	st.m_bDoorAhead = false;
	st.m_nState = BOTDOOR_NONE;
	st.m_vecPoint.Init();
	if (!BotDoors_ResolveScript())
		return;

	const HSCRIPT hBot = reinterpret_cast<CBaseEntity*>(pPlayer)->GetScriptInstance();
	if (!hBot)
		return;

	// The straight probe first, then the sides: a door just off the walk line
	// still stops the bot.
	for (int i = 0; i < 3; ++i)
	{
		if (!hits[i])
			continue;
		const HSCRIPT hHit = hits[i]->GetScriptInstance();
		if (!hHit)
			continue;
		const int nState = BotDoors_CallState(hBot, hHit);
		if (s_bDoorScriptFailed)
			return;
		if (nState == BOTDOOR_NONE)
			continue;
		st.m_nState = nState;
		st.m_bDoorAhead = true;
		st.m_vecHit = ends[i];
		st.m_vecPoint = BotDoors_CallPoint(hBot, hHit);
		return;
	}
}

// Turn the view onto the door so the use press lands on it.
static void BotDoors_FaceDoor(CPlayer* pPlayer, const BotDoorSlot_s& st)
{
	Vector3D eye;
	if (!pPlayer->EyePosition(&eye))
		return;
	const Vector3D d = st.m_vecHit - eye;
	const float flFlat = sqrtf(d.x * d.x + d.y * d.y);
	if (flFlat < 1.0f && fabsf(d.z) < 1.0f)
		return;
	const QAngle look(-RAD2DEG(atan2f(d.z, Max(flFlat, 1.0f))), RAD2DEG(atan2f(d.y, d.x)), 0.0f);
	BotCmd_DriveLookOverride(pPlayer, look, BOTDOOR_FACE_TIME);
}

void BotDoors_Think(CPlayer* pPlayer, const int nSlot)
{
	if (!pPlayer || !gpGlobals || nSlot < 0 || nSlot >= MAX_PLAYERS || !s_tun_bot_doors.GetBool())
		return;
	if (!s_tun_bot_use_stuck_open_door.GetBool())
		return;
	if ((pPlayer->GetFlags() & FL_ONGROUND) == 0 || pPlayer->Diag_HasMoveParent())
		return;
	if (!BotNav_HasPath(nSlot))
		return;

	BotDoorSlot_s& st = s_doors[nSlot];
	const float flNow = gpGlobals->curTime;

	if (flNow >= st.m_flLockoutUntil && flNow >= st.m_flNextScan)
	{
		st.m_flNextScan = flNow + BotDoors_ScanInterval();
		const bool bWasAhead = st.m_bDoorAhead;
		BotDoors_Scan(pPlayer, nSlot, st);

		if (st.m_bDoorAhead)
		{
			if (st.m_nState == BOTDOOR_CLOSED)
			{
				BotDoors_FaceDoor(pPlayer, st);
				st.m_flUseAt = flNow + BOTDOOR_USE_DELAY;
				BotDoors_Log(nSlot, st, bWasAhead ? "door still closed, face and use" : "door ahead, face and use");
			}
			st.m_flLockoutUntil = flNow + BOTDOOR_ACTION_LOCKOUT;
			if (!bWasAhead)
			{
				BotNav_ResetProgress(nSlot);
				st.m_flNextKick = flNow + BotDoors_KickAfter();
			}

			// A closed door's waypoint moves to the door itself so the bot walks
			// through the opening instead of hugging the frame.
			if (st.m_nState == BOTDOOR_CLOSED && !BotDoors_IsZero(st.m_vecPoint)
				&& (st.m_vecPoint - st.m_vecLastDoorWay).Length() > BOTDOOR_MOVED)
			{
				st.m_vecLastDoorWay = st.m_vecPoint;
				BotNav_SetCurrentWaypoint(nSlot, st.m_vecPoint);
			}
		}
	}

	if (st.m_flUseAt > 0.0f && flNow >= st.m_flUseAt)
	{
		st.m_flUseAt = 0.0f;
		BotCmd_DriveHoldButtons(pPlayer, IN_USE, BOTDOOR_USE_HOLD);
	}

	BotNav_SetUnstuckDelay(nSlot, st.m_bDoorAhead ? BotDoors_KickAfter() : 0.0f);

	const float flStill = BotNav_SecondsWithoutProgress(nSlot);
	if (st.m_bDoorAhead && st.m_nState == BOTDOOR_CLOSED && flStill >= BotDoors_KickAfter() && flNow >= st.m_flNextKick)
	{
		st.m_flNextKick = flNow + BotDoors_KickAfter();
		BotDoors_FaceDoor(pPlayer, st);
		BotCmd_DrivePressButtons(pPlayer, BOTBTN_MELEE);
		BotDoors_Log(nSlot, st, "door will not open, kick");
	}

	if (flStill <= s_tun_bot_unstuck_actions_trigger.GetFloat())
		return;

	if (st.m_bDoorAhead)
	{
		if (st.m_nState == BOTDOOR_OPEN_BLOCKING && !BotDoors_IsZero(st.m_vecPoint)
			&& (st.m_vecPoint - st.m_vecLastDoorWay).Length() > BOTDOOR_MOVED)
		{
			st.m_vecLastDoorWay = st.m_vecPoint;
			BotNav_SetCurrentWaypoint(nSlot, st.m_vecPoint);
			BotDoors_Log(nSlot, st, "open door in the way, go around");
		}
		return;
	}

	const Vector3D& org = pPlayer->Diag_AbsOrigin();
	const float flLeft = st.m_bClearSide[0] ? (st.m_vecClearSide[0] - org).Length() : 1.0e12f;
	const float flRight = st.m_bClearSide[1] ? (st.m_vecClearSide[1] - org).Length() : 1.0e12f;
	if (flLeft >= BOTDOOR_DETOUR_RANGE && flRight >= BOTDOOR_DETOUR_RANGE)
		return;

	const Vector3D& side = (flRight > flLeft) ? st.m_vecClearSide[0] : st.m_vecClearSide[1];
	const Vector3D detour(side.x, side.y, org.z);
	if ((detour - st.m_vecLastDoorWay).Length() <= BOTDOOR_MOVED)
		return;
	// The clear side of a ledge is the drop.
	if (!BotBrain_HasFloor(pPlayer, detour))
		return;
	st.m_vecLastDoorWay = detour;
	BotNav_InsertWaypoint(nSlot, detour);
	BotDoors_Log(nSlot, st, "blocked, detour to the clear side");
}
