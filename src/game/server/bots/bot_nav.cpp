//=============================================================================//
//
// Purpose: Navmesh paths and path following for server-driven bots.
//
//=============================================================================//
#include "core/stdafx.h"
#include "tier0/dbg.h"
#include "tier1/cvar.h"
#include "mathlib/mathlib.h"
#include "common/protocol.h"
#include "public/game/shared/in_buttons.h"
#include "public/bspflags.h"
#include "public/engine/IEngineTrace.h"
#include "engine/enginetrace.h"
#include "game/server/ai_hull.h"
#include "game/server/detour_impl.h"
#include "game/server/player.h"
#include "game/server/bot_cmd.h"
#include "game/server/headglitch_detect.h"
#include "bot_tunable.h"
#include "bot_nav.h"
#include "bot_doors.h"
#include "bot_combat.h"
#include "bot_tasks.h"
#include "bot_brain.h"

static ConVar bot_path_requests_per_frame("bot_path_requests_per_frame", "4", FCVAR_RELEASE,
	"Most navmesh path queries the bot system issues in one server frame.", true, 1.f, true, 16.f);
static ConVar bot_nav_log("bot_nav_log", "0", FCVAR_DEVELOPMENTONLY,
	"Log [BOT-NAV] path fail, partial path, safe path and stuck steps (at most one line per bot per second).");
static ConVar bot_path_noise("bot_path_noise", "1", FCVAR_RELEASE,
	"Autoplayers bend long straight legs of 80% of their paths so they do not all walk the same line.");
static ConVar bot_pathfinding_make_safe_paths_probability("bot_pathfinding_make_safe_paths_probability", "0.05", FCVAR_RELEASE,
	"Chance an autoplayer routes a path around the enemies it knows about.", true, 0.f, true, 1.f);
static ConVar bot_random_path_spread("bot_random_path_spread", "0", FCVAR_RELEASE,
	"Long trips start toward a random point near the path, so a squad does not walk in single file.");
static ConVar bot_unstuck_action_trigger("bot_unstuck_action_trigger", "0.3", FCVAR_RELEASE,
	"Seconds without progress toward the waypoint before an autoplayer crouches or steps sideways to get free.", true, 0.05f, true, 10.f);
static ConVar bot_jump_if_stuck("bot_jump_if_stuck", "0.5", FCVAR_RELEASE,
	"Seconds without progress toward the waypoint before an autoplayer jumps to get free.", true, 0.05f, true, 10.f);
static BotTunable s_tun_bot_path_requests_per_frame(bot_path_requests_per_frame);
static BotTunable s_tun_bot_path_noise(bot_path_noise);
static ConVar bot_slide_hop("bot_slide_hop", "1", FCVAR_RELEASE,
	"On long straight sprints autoplayers slide (crouch 0.3 s) then jump out of it, like players do to move faster.");
static BotTunable s_tun_bot_slide_hop(bot_slide_hop);

static constexpr float BOTNAV_HOP_SPRINT_FOR = 1.0f;       // sprinting this long first
static constexpr float BOTNAV_HOP_SLIDE = 0.3f;            // crouch, then jump
static constexpr float BOTNAV_HOP_COOLDOWN = 2.5f;
static constexpr float BOTNAV_HOP_MIN_SPEED = 250.0f;
static constexpr float BOTNAV_HOP_STRAIGHT = 236.22058f;   // 6 m of straight path ahead
static constexpr float BOTNAV_HOP_TURN_DEG = 25.0f;
static constexpr float BOTNAV_HOP_CLIMB = 24.0f;           // not uphill
static constexpr float BOTNAV_HOP_FLOOR_AHEAD = 196.85049f; // 5 m

struct BotNavHop_s
{
	float    m_flSprintSince;
	float    m_flJumpAt;
	float    m_flNextHop;
	float    m_flSampleTime;   // ground speed from our own displacement:
	Vector3D m_vecSample;      // the entity's abs velocity is not kept for players
	float    m_flSpeed;
};
static BotNavHop_s s_hop[MAX_PLAYERS];

// Why slide hops did not happen (bot_slide_hop_stats).
enum BotHopReject_t
{
	BOTHOP_CALLS = 0, BOTHOP_NOT_SPRINT, BOTHOP_SPRINT_SHORT, BOTHOP_COOLDOWN, BOTHOP_SLOW,
	BOTHOP_UPHILL, BOTHOP_NOT_STRAIGHT, BOTHOP_NO_FLOOR, BOTHOP_DONE, BOTHOP_COUNT
};
static unsigned s_nHopStat[BOTHOP_COUNT];
static const char* const s_pszHopStat[BOTHOP_COUNT] = {
	"calls", "not sprinting/ground", "sprint < 1 s", "cooldown", "slow", "uphill", "not straight", "no floor", "hops" };

static void CC_BotSlideHopStats(const CCommand& args)
{
	NOTE_UNUSED(args);
	for (int i = 0; i < BOTHOP_COUNT; ++i)
		Msg(eDLL_T::SERVER, "[BOT-NAV] slide hop %-22s %u\n", s_pszHopStat[i], s_nHopStat[i]);
	memset(s_nHopStat, 0, sizeof(s_nHopStat));
}
static ConCommand bot_slide_hop_stats("bot_slide_hop_stats", CC_BotSlideHopStats, "Print and reset why autoplayer slide hops did or did not happen.", FCVAR_RELEASE);
static BotTunable s_tun_bot_pathfinding_make_safe_paths_probability(bot_pathfinding_make_safe_paths_probability);
static BotTunable s_tun_bot_random_path_spread(bot_random_path_spread);
static BotTunable s_tun_bot_unstuck_action_trigger(bot_unstuck_action_trigger);
static BotTunable s_tun_bot_jump_if_stuck(bot_jump_if_stuck);


static constexpr int BOTNAV_MAX_WAYPOINTS = 64;
static constexpr int BOTNAV_QUERY_NODES = 2048;
static constexpr float BOTNAV_ARRIVE_DIST = 19.685049f;     // 0.5 m
static constexpr float BOTNAV_REPATH_COOLDOWN = 1.5f;
static constexpr float BOTNAV_DRIFT_SLACK = 787.40198f;     // 20 m
static constexpr float BOTNAV_DRIFT_ABS = 3937.0098f;       // 100 m
static constexpr float BOTNAV_LOOKAHEAD = 98.425247f;       // 2.5 m corridor shortcuts
static constexpr float BOTNAV_VIEW_AHEAD = 787.40198f;      // 20 m along the path
static constexpr float BOTNAV_VIEW_HEIGHT = 56.0f;
static constexpr float BOTNAV_PROGRESS = 7.8740196f;        // 0.2 m
static constexpr float BOTNAV_SPRINT_ANGLE = 30.0f;
static constexpr float BOTNAV_SPRINT_REMAIN = 39.370098f;   // 1 m
static constexpr float BOTNAV_SPRINT_COOLDOWN = 2.5f;
static constexpr float BOTNAV_UNSTUCK_COOLDOWN = 3.0f;
static constexpr float BOTNAV_SPREAD_MIN_PATH = 1968.5049f; // 50 m
static constexpr float BOTNAV_SPREAD_RADIUS = 787.40198f;   // 20 m
static constexpr float BOTNAV_SPREAD_PROB = 0.5f;
static constexpr float BOTNAV_CROUCH_Z = 30.0f;
static constexpr float BOTNAV_LOG_INTERVAL = 1.0f;
static constexpr float BOTNAV_SNAP_XY = 256.0f;   // goals and starts off the mesh (props, ledges, loot spots)
static constexpr float BOTNAV_SNAP_Z = 512.0f;
static constexpr float BOTNAV_MESH_CHECK_XY = 32.0f;
static constexpr float BOTNAV_MESH_CHECK_Z = 64.0f;
static constexpr float BOTNAV_MESH_CHECK_OFF = 8.0f;
static constexpr float BOTNAV_NOISE_SKIP = 0.2f;
static constexpr float BOTNAV_NOISE_SCALE = 590.55145f;     // 15 m
static constexpr float BOTNAV_NOISE_MIN_SEG = 393.70099f;   // 10 m
static constexpr int   BOTNAV_NOISE_MAX_POINTS = 4;
static constexpr float BOTNAV_NOISE_SNAP_Z = 48.0f;
static constexpr float BOTNAV_KNEE_Z = 24.0f;
static constexpr float BOTNAV_SAFE_RANGE = 7874.0195f;      // 200 m
static constexpr float BOTNAV_SAFE_PASS = 1181.1029f;       // 30 m
static constexpr float BOTNAV_SAFE_OFFSET = 1574.8039f;     // 40 m
static constexpr int   BOTNAV_SAFE_THREATS = 8;
static constexpr int   BOTNAV_MAX_ZONES = 32;
static constexpr float BOTNAV_ZONE_MARGIN = 196.85049f;     // 5 m
static constexpr float BOTNAV_VIA_SNAP_DIST = 393.70099f;   // 10 m
static constexpr float BOTNAV_LINK_RETRY = 1.0f;
static constexpr float BOTNAV_LINK_UNSTUCK_OFF = 1.0f;
static constexpr float BOTNAV_LINK_MANTLE_Z = 24.0f;
static constexpr float BOTNAV_LINK_MANTLE_HOLD = 0.4f;

struct BotNavPath_s
{
	Vector3D      m_vecWay[BOTNAV_MAX_WAYPOINTS];
	unsigned char m_nJump[BOTNAV_MAX_WAYPOINTS];
	int           m_nCount;
	int           m_nIndex;
	Vector3D      m_vecDest;
	float         m_flSegStartDist;
	float         m_flNextRepath;
	float         m_flNextLog;
	bool          m_bArrived;
	bool          m_bPendingJump;
	bool          m_bHasFinal;     // walking to a spread point first
	bool          m_bCrouchSeg;
	bool          m_bSprinting;
	int           m_nUnstuckStep;
	Vector3D      m_vecFinal;
	float         m_flBestDist;
	float         m_flLastProgress;
	float         m_flNextUnstuck;
	float         m_flSprintStart;
	float         m_flUnstuckDelay;
	float         m_flLinkStart;   // entered a traverse link
	float         m_flNextLinkJump;
};

struct BotNavZone_s
{
	Vector3D m_vecCenter;
	float    m_flRadius;
	bool     m_bUsed;
};

static BotNavPath_s s_paths[MAX_PLAYERS];
static BotNavZone_s s_zones[BOTNAV_MAX_ZONES];
static dtNavMeshQuery* s_pQuery = nullptr;
static const dtNavMesh* s_pQueryMesh = nullptr;
static int s_nBudgetTick = -1;
static int s_nBudgetUsed = 0;

static float BotNav_Dist2D(const Vector3D& a, const Vector3D& b)
{
	const float dx = a.x - b.x;
	const float dy = a.y - b.y;
	return sqrtf(dx * dx + dy * dy);
}

static float BotNav_Frand(void)
{
	return static_cast<float>(rand()) / (static_cast<float>(RAND_MAX) + 1.0f);
}

static float BotNav_PointSegDist2D(const Vector3D& p, const Vector3D& a, const Vector3D& b, float* pT);

static const dtNavMesh* BotNav_HumanMesh(void)
{
	return Detour_GetNavMeshByType(NAI_Hull::NavMeshType(HULL_HUMAN));
}

static void BotNav_MakeFilter(dtQueryFilter& filter)
{
	filter.setIncludeFlags(DT_POLYFLAGS_ALL);
	filter.setExcludeFlags(DT_POLYFLAGS_DISABLED);
}

static dtNavMeshQuery* BotNav_Query(void)
{
	const dtNavMesh* const nav = BotNav_HumanMesh();
	if (!nav)
		return nullptr;

	if (!s_pQuery)
	{
		s_pQuery = dtAllocNavMeshQuery();
		if (!s_pQuery)
			return nullptr;
		if (dtStatusFailed(s_pQuery->init(nav, BOTNAV_QUERY_NODES)))
		{
			dtFreeNavMeshQuery(s_pQuery);
			s_pQuery = nullptr;
			s_pQueryMesh = nullptr;
			return nullptr;
		}
		s_pQueryMesh = nav;
		return s_pQuery;
	}

	if (s_pQueryMesh != nav)
	{
		s_pQuery->attachNavMeshUnsafe(nav);
		s_pQueryMesh = nav;
	}
	return s_pQuery;
}

// Plain corridor vertices carry DT_NULL_TRAVERSE_TYPE; only real link types need a jump.
static bool BotNav_IsTraverse(const unsigned char nJump)
{
	return nJump < DT_MAX_TRAVERSE_TYPES;
}

static bool BotNav_SlotOk(const int nSlot)
{
	return nSlot >= 0 && nSlot < MAX_PLAYERS;
}

static void BotNav_BudgetTick(void)
{
	if (!gpGlobals)
		return;
	if (s_nBudgetTick != gpGlobals->tickCount)
	{
		s_nBudgetTick = gpGlobals->tickCount;
		s_nBudgetUsed = 0;
	}
}

static bool BotNav_TakeBudget(void)
{
	BotNav_BudgetTick();
	const int nMax = Clamp(s_tun_bot_path_requests_per_frame.GetInt(), 1, 16);
	if (s_nBudgetUsed >= nMax)
		return false;
	++s_nBudgetUsed;
	return true;
}

void BotNav_Log(const int nSlot, const char* const pszEvent)
{
	if (!bot_nav_log.GetBool() || !pszEvent || !BotNav_SlotOk(nSlot) || !gpGlobals)
		return;

	BotNavPath_s& path = s_paths[nSlot];
	if (path.m_flNextLog > 0.0f && gpGlobals->curTime < path.m_flNextLog)
		return;
	path.m_flNextLog = gpGlobals->curTime + BOTNAV_LOG_INTERVAL;
	Msg(eDLL_T::SERVER, "[BOT-NAV] slot=%d %s\n", nSlot, pszEvent);
}

void BotNav_Reset(const int nSlot)
{
	if (!BotNav_SlotOk(nSlot))
		return;
	memset(&s_paths[nSlot], 0, sizeof(s_paths[nSlot]));
	memset(&s_hop[nSlot], 0, sizeof(s_hop[nSlot]));
	BotNav_WaterReset(nSlot);
}

void BotNav_ResetAll(void)
{
	memset(s_paths, 0, sizeof(s_paths));
	memset(s_hop, 0, sizeof(s_hop));
	BotNav_WaterResetAll();
	s_nBudgetTick = -1;
	s_nBudgetUsed = 0;
}

void BotNav_LevelShutdown(void)
{
	if (s_pQuery)
	{
		dtFreeNavMeshQuery(s_pQuery);
		s_pQuery = nullptr;
		s_pQueryMesh = nullptr;
	}
	memset(s_zones, 0, sizeof(s_zones));
	BotNav_ResetAll();
}

int BotNav_FindPath(const Vector3D& start, const Vector3D& goal, Vector3D* pOut, unsigned char* pJumpOut, int nMaxOut, bool* pbReachedGoal)
{
	if (pbReachedGoal)
		*pbReachedGoal = false;
	if (!pOut || nMaxOut <= 0)
		return 0;
	if (!IsFinite(start.x) || !IsFinite(start.y) || !IsFinite(start.z)
		|| !IsFinite(goal.x) || !IsFinite(goal.y) || !IsFinite(goal.z))
		return 0;

	const dtNavMesh* const nav = BotNav_HumanMesh();
	if (!nav)
	{
		DevWarning(eDLL_T::SERVER, "[NAVMESH] NavMesh_FindUnboundPath: no mesh loaded for hull \"%s\"\n",
			g_aiHullNames[HULL_HUMAN]);
		return 0;
	}

	dtNavMeshQuery* const query = BotNav_Query();
	if (!query)
		return 0;

	dtQueryFilter filter;
	BotNav_MakeFilter(filter);

	const Vector3D& maxs = NAI_Hull::Maxs(HULL_HUMAN);
	const rdVec3D halfExtents(maxs.x, maxs.y, maxs.z);
	const rdVec3D startPos(start.x, start.y, start.z);
	const rdVec3D endPos(goal.x, goal.y, goal.z);

	dtPolyRef startRef = 0;
	dtPolyRef endRef = 0;
	rdVec3D startPt;
	rdVec3D endPt;

	const rdVec3D wideExtents(BOTNAV_SNAP_XY, BOTNAV_SNAP_XY, BOTNAV_SNAP_Z);
	if ((dtStatusFailed(query->findNearestPoly(&startPos, &halfExtents, &filter, &startRef, &startPt)) || !startRef)
		&& (dtStatusFailed(query->findNearestPoly(&startPos, &wideExtents, &filter, &startRef, &startPt)) || !startRef))
		return 0;
	if ((dtStatusFailed(query->findNearestPoly(&endPos, &halfExtents, &filter, &endRef, &endPt)) || !endRef)
		&& (dtStatusFailed(query->findNearestPoly(&endPos, &wideExtents, &filter, &endRef, &endPt)) || !endRef))
		return 0;

	constexpr int kMaxPolys = 256;
	dtPolyRef polys[kMaxPolys];
	unsigned char jumpTypes[kMaxPolys];
	int polyCount = 0;

	if (dtStatusFailed(query->findPath(startRef, endRef, &startPt, &endPt, &filter,
		polys, jumpTypes, &polyCount, kMaxPolys)) || polyCount <= 0)
		return 0;

	rdVec3D targetPt = endPt;
	if (polys[polyCount - 1] != endRef)
		query->closestPointOnPoly(polys[polyCount - 1], &endPt, &targetPt, nullptr);

	constexpr int kMaxWaypoints = 128;
	rdVec3D straightPath[kMaxWaypoints];
	unsigned char straightFlags[kMaxWaypoints];
	dtPolyRef straightRefs[kMaxWaypoints];
	unsigned char straightJumps[kMaxWaypoints];
	int waypointCount = 0;

	if (dtStatusFailed(query->findStraightPath(&startPt, &targetPt, polys, jumpTypes, polyCount,
		straightPath, straightFlags, straightRefs, straightJumps, &waypointCount,
		kMaxWaypoints, 0xffffffff)) || waypointCount <= 0)
		return 0;

	if (waypointCount > kMaxWaypoints)
		waypointCount = kMaxWaypoints;

	const bool bReached = (polys[polyCount - 1] == endRef);
	int nOut = 0;
	for (int i = 1; i < waypointCount && nOut < nMaxOut; ++i)
	{
		pOut[nOut].Init(straightPath[i].x, straightPath[i].y, straightPath[i].z);
		if (pJumpOut)
			pJumpOut[nOut] = straightJumps[i];
		++nOut;
	}

	if (pbReachedGoal)
		*pbReachedGoal = bReached && ((waypointCount - 1) <= nMaxOut);
	return nOut;
}

bool BotNav_SnapToMesh(const Vector3D& pos, Vector3D& out)
{
	if (!IsFinite(pos.x) || !IsFinite(pos.y) || !IsFinite(pos.z))
		return false;
	dtNavMeshQuery* const query = BotNav_Query();
	if (!query)
		return false;

	dtQueryFilter filter;
	BotNav_MakeFilter(filter);
	const rdVec3D extents(BOTNAV_SNAP_XY, BOTNAV_SNAP_XY, BOTNAV_SNAP_Z);
	const rdVec3D at(pos.x, pos.y, pos.z);
	dtPolyRef ref = 0;
	rdVec3D pt;
	if (dtStatusFailed(query->findNearestPoly(&at, &extents, &filter, &ref, &pt)) || !ref)
		return false;
	out.Init(pt.x, pt.y, pt.z);
	return IsFinite(out.x) && IsFinite(out.y) && IsFinite(out.z);
}

// The mesh lies right under pos: the point is walkable, not over a gap.
static bool BotNav_OnMesh(const Vector3D& pos)
{
	dtNavMeshQuery* const query = BotNav_Query();
	if (!query)
		return false;

	dtQueryFilter filter;
	BotNav_MakeFilter(filter);
	const rdVec3D extents(BOTNAV_MESH_CHECK_XY, BOTNAV_MESH_CHECK_XY, BOTNAV_MESH_CHECK_Z);
	const rdVec3D at(pos.x, pos.y, pos.z);
	dtPolyRef ref = 0;
	rdVec3D pt;
	if (dtStatusFailed(query->findNearestPoly(&at, &extents, &filter, &ref, &pt)) || !ref)
		return false;
	const float dx = pt.x - pos.x, dy = pt.y - pos.y;
	return (dx * dx + dy * dy) <= BOTNAV_MESH_CHECK_OFF * BOTNAV_MESH_CHECK_OFF;
}

// A straight leg the bot can walk: nothing in the way at knee height and mesh
// under it all along.
static bool BotNav_LegWalkable(const Vector3D& a, const Vector3D& b)
{
	const Vector3D kneeA(a.x, a.y, a.z + BOTNAV_KNEE_Z);
	const Vector3D kneeB(b.x, b.y, b.z + BOTNAV_KNEE_Z);
	if (!BotBrain_MoveLineClear(kneeA, kneeB))
		return false;
	for (int i = 1; i <= 3; ++i)
	{
		const float t = static_cast<float>(i) * 0.25f;
		const Vector3D p(a.x + (b.x - a.x) * t, a.y + (b.y - a.y) * t, a.z + (b.z - a.z) * t);
		if (!BotNav_OnMesh(p))
			return false;
	}
	return true;
}

// Mesh point near a wanted via point, close enough to still steer the path.
static bool BotNav_ViaOnMesh(const Vector3D& want, Vector3D& out)
{
	Vector3D snapped;
	if (!BotNav_SnapToMesh(want, snapped) || BotNav_Dist2D(snapped, want) > BOTNAV_VIA_SNAP_DIST)
		return false;
	out = snapped;
	return true;
}

// Point at flRadius from center on the side of segment a-b that the segment
// passes on, so a path through it bends around center.
static Vector3D BotNav_AroundPoint(const Vector3D& center, const float flRadius, const Vector3D& a, const Vector3D& b, const float t)
{
	const Vector3D closest(a.x + (b.x - a.x) * t, a.y + (b.y - a.y) * t, a.z + (b.z - a.z) * t);
	float sx = closest.x - center.x;
	float sy = closest.y - center.y;
	float sl = sqrtf(sx * sx + sy * sy);
	if (sl < 1.0f)
	{
		const float flLen = Max(BotNav_Dist2D(a, b), 1.0f);
		sx = -(b.y - a.y) / flLen;
		sy = (b.x - a.x) / flLen;
		sl = 1.0f;
	}
	return Vector3D(center.x + sx / sl * flRadius, center.y + sy / sl * flRadius, closest.z);
}

void BotNav_AddExclusionZone(const Vector3D& center, const float radius)
{
	if (!IsFinite(center.x) || !IsFinite(center.y) || !IsFinite(center.z) || !IsFinite(radius) || radius <= 0.0f)
		return;
	for (int i = 0; i < BOTNAV_MAX_ZONES; ++i)
	{
		if (s_zones[i].m_bUsed)
			continue;
		s_zones[i].m_vecCenter = center;
		s_zones[i].m_flRadius = Min(radius, 20000.0f);
		s_zones[i].m_bUsed = true;
		return;
	}
	Warning(eDLL_T::SERVER, "[BOT-NAV] exclusion zone table full, zone at %.0f %.0f ignored\n", center.x, center.y);
}

void BotNav_RemoveExclusionZone(const Vector3D& center, const float radius)
{
	for (int i = 0; i < BOTNAV_MAX_ZONES; ++i)
	{
		BotNavZone_s& z = s_zones[i];
		if (z.m_bUsed && (z.m_vecCenter - center).Length() < 1.0f && fabsf(z.m_flRadius - Min(radius, 20000.0f)) < 1.0f)
		{
			z.m_bUsed = false;
			return;
		}
	}
}

bool BotNav_ExclusionEscape(const Vector3D& pos, Vector3D& out)
{
	for (int i = 0; i < BOTNAV_MAX_ZONES; ++i)
	{
		const BotNavZone_s& z = s_zones[i];
		if (!z.m_bUsed)
			continue;
		const float flDist = BotNav_Dist2D(pos, z.m_vecCenter);
		if (flDist > z.m_flRadius)
			continue;
		float dx = 1.0f, dy = 0.0f;
		if (flDist >= 1.0f)
		{
			dx = (pos.x - z.m_vecCenter.x) / flDist;
			dy = (pos.y - z.m_vecCenter.y) / flDist;
		}
		const float flOut = z.m_flRadius + BOTNAV_ZONE_MARGIN;
		const Vector3D want(z.m_vecCenter.x + dx * flOut, z.m_vecCenter.y + dy * flOut, pos.z);
		return BotNav_ViaOnMesh(want, out);
	}
	return false;
}

bool BotNav_RandomPointAround(const Vector3D& center, float radius, Vector3D& out)
{
	if (!IsFinite(center.x) || !IsFinite(center.y) || !IsFinite(center.z) || !IsFinite(radius) || radius <= 0.0f)
		return false;

	dtNavMeshQuery* const query = BotNav_Query();
	if (!query)
		return false;

	dtQueryFilter filter;
	BotNav_MakeFilter(filter);

	const Vector3D& maxs = NAI_Hull::Maxs(HULL_HUMAN);
	const rdVec3D halfExtents(maxs.x, maxs.y, maxs.z);
	const rdVec3D search(center.x, center.y, center.z);

	dtPolyRef startRef = 0;
	rdVec3D startPt;
	if (dtStatusFailed(query->findNearestPoly(&search, &halfExtents, &filter, &startRef, &startPt)) || !startRef)
		return false;

	dtPolyRef rndRef = 0;
	rdVec3D rndPt;
	if (dtStatusFailed(query->findRandomPointAroundCircle(startRef, &startPt, radius, &filter,
		BotNav_Frand, &rndRef, &rndPt)) || !rndRef)
		return false;

	out.Init(rndPt.x, rndPt.y, rndPt.z);
	return IsFinite(out.x) && IsFinite(out.y) && IsFinite(out.z);
}

// A point beside the middle of a long leg, on the mesh and walkable from both ends.
static bool BotNav_NoisePoint(const Vector3D& from, const Vector3D& to, const float flLen, Vector3D& out)
{
	const float t = 0.35f + 0.3f * BotNav_Frand();
	const Vector3D base(from.x + (to.x - from.x) * t, from.y + (to.y - from.y) * t, from.z + (to.z - from.z) * t);
	const float px = -(to.y - from.y) / flLen;
	const float py = (to.x - from.x) / flLen;
	const float flMax = Min(BOTNAV_NOISE_SCALE, flLen * 0.25f) * 0.5f;
	const float flOff = (BotNav_Frand() * 2.0f - 1.0f) * flMax;
	const Vector3D want(base.x + px * flOff, base.y + py * flOff, base.z);

	Vector3D snapped;
	if (!BotNav_SnapToMesh(want, snapped))
		return false;
	if (BotNav_Dist2D(snapped, want) > BOTNAV_MESH_CHECK_OFF * 2.0f || fabsf(snapped.z - base.z) > BOTNAV_NOISE_SNAP_Z)
		return false;
	if (!BotNav_LegWalkable(from, snapped) || !BotNav_LegWalkable(snapped, to))
		return false;
	out = snapped;
	return true;
}

// Most paths get a few bends on their long straight legs, like a player who
// does not walk the exact string-pulled line. Traverse links are left alone.
static void BotNav_AddPathNoise(BotNavPath_s& path, const Vector3D& start)
{
	if (!s_tun_bot_path_noise.GetBool() || BotNav_Frand() < BOTNAV_NOISE_SKIP)
		return;

	int nAdded = 0;
	Vector3D from = start;
	for (int i = 0; i < path.m_nCount; ++i)
	{
		if (nAdded >= BOTNAV_NOISE_MAX_POINTS || path.m_nCount >= BOTNAV_MAX_WAYPOINTS)
			break;
		const Vector3D to = path.m_vecWay[i];
		const float flLen = BotNav_Dist2D(from, to);
		Vector3D mid;
		if (!BotNav_IsTraverse(path.m_nJump[i]) && flLen >= BOTNAV_NOISE_MIN_SEG && BotNav_NoisePoint(from, to, flLen, mid))
		{
			for (int k = path.m_nCount; k > i; --k)
			{
				path.m_vecWay[k] = path.m_vecWay[k - 1];
				path.m_nJump[k] = path.m_nJump[k - 1];
			}
			path.m_vecWay[i] = mid;
			path.m_nJump[i] = DT_NULL_TRAVERSE_TYPE;
			++path.m_nCount;
			++nAdded;
			++i;
		}
		from = path.m_vecWay[i];
	}
}

//-----------------------------------------------------------------------------
// Water. Everything here is off by default: both depth limits ship negative,
// which turns the segment clamp and the escape procedure off.
//
// The dedi exposes no water query, so the depth of a column is measured with two
// traces: the water surface from above, then the floor under it. A column the
// bot is already standing in reports the full probe height, which errs toward
// escaping.
//-----------------------------------------------------------------------------
static constexpr float BOTNAV_WATER_PROBE_UP = 236.22058f;     // 6 m above the spot
static constexpr float BOTNAV_WATER_PROBE_DOWN = 393.70099f;   // 10 m below it
static constexpr float BOTNAV_WATER_STEP = 1.0f;               // segment march step
static constexpr float BOTNAV_WATER_BACKOFF = 5.0f;            // stop this far before the wet sample
static constexpr float BOTNAV_WATER_INTERMEDIATE_MAX = 78.740196f; // 2 m, hard coded
static constexpr float BOTNAV_WATER_CHECK = 2.0f;
static constexpr float BOTNAV_WATER_ESCAPE_PROBES[4] = { 20.0f, 40.0f, 60.0f, 80.0f };
static constexpr float BOTNAV_WATER_ESCAPE_SIDE = 45.0f;

static ConVar bot_max_water_depth_final("bot_max_water_depth_final", "-1", FCVAR_RELEASE,
	"Deepest water an autoplayer accepts at a final position, in inches; negative turns the test off.",
	true, -1.f, true, 10000.f);
static ConVar bot_max_water_depth_intermediate("bot_max_water_depth_intermediate", "-1", FCVAR_RELEASE,
	"Deepest water a path segment may cross, in inches; negative turns the clamp and the water escape off.",
	true, -1.f, true, 10000.f);
static ConVar bot_check_water_depth_intermediate("bot_check_water_depth_intermediate", "0", FCVAR_RELEASE,
	"Reject an intermediate nav position more than 2 m under the water surface.");
static ConVar bot_swimming_suicide_timeout("bot_swimming_suicide_timeout", "-1", FCVAR_RELEASE,
	"Seconds an autoplayer may keep swimming before it gives up; negative turns it off.", true, -1.f, true, 600.f);
static ConVar bot_allow_stuck_escape("bot_allow_stuck_escape", "1", FCVAR_RELEASE,
	"Autoplayers may run the escape procedures, the water escape included.");
static ConVar bot_water_log("bot_water_log", "0", FCVAR_DEVELOPMENTONLY,
	"Log [BOT-WATER] depth, escape and size decisions, at most one line per autoplayer per second.");

static BotTunable s_tun_bot_max_water_depth_final(bot_max_water_depth_final);
static BotTunable s_tun_bot_max_water_depth_intermediate(bot_max_water_depth_intermediate);
static BotTunable s_tun_bot_check_water_depth_intermediate(bot_check_water_depth_intermediate);
static BotTunable s_tun_bot_swimming_suicide_timeout(bot_swimming_suicide_timeout);
static BotTunable s_tun_bot_allow_stuck_escape(bot_allow_stuck_escape);

struct BotNavWater_s
{
	float m_flNextCheck;
	float m_flSwimSince;
	float m_flNextLog;
	bool  m_bActive;
	bool  m_bSuicideStubbed;
};

static BotNavWater_s s_water[MAX_PLAYERS];

// Water and floor are world brushes; nothing an entity could add matters here.
class CBotNavWorldFilter : public CTraceFilter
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

static CBotNavWorldFilter s_waterFilter;

static void BotNav_WaterLog(const int nSlot, const char* const pszEvent, const float flDepth)
{
	if (!bot_water_log.GetBool() || !gpGlobals || nSlot < 0 || nSlot >= MAX_PLAYERS)
		return;
	BotNavWater_s& w = s_water[nSlot];
	if (gpGlobals->curTime < w.m_flNextLog)
		return;
	w.m_flNextLog = gpGlobals->curTime + BOTNAV_LOG_INTERVAL;
	Msg(eDLL_T::SERVER, "[BOT-WATER] slot=%d depth=%.1f %s\n", nSlot, flDepth, pszEvent);
}

static float BotNav_WaterDepthAt(const Vector3D& pos)
{
	const Vector3D top(pos.x, pos.y, pos.z + BOTNAV_WATER_PROBE_UP);
	const Vector3D bottom(pos.x, pos.y, pos.z - BOTNAV_WATER_PROBE_DOWN);

	Ray_t rayTop(top, bottom);
	trace_t tr;
	memset(&tr, 0, sizeof(tr));
	tr.fraction = 1.0f;
	tr.endpos = bottom;
	BotTrace_Run(BOTTRACE_MOVE, rayTop, TRACE_MASK_WATER, &s_waterFilter, &tr);
	if (tr.fraction >= 1.0f && !tr.startsolid)
		return 0.0f;

	// Starts inside the water brush: the surface is above the probe, so the whole
	// probed column counts as wet.
	const float flSurface = tr.startsolid ? bottom.z : tr.endpos.z;
	Ray_t rayFloor(Vector3D(pos.x, pos.y, flSurface), bottom);
	trace_t floorTr;
	memset(&floorTr, 0, sizeof(floorTr));
	floorTr.fraction = 1.0f;
	floorTr.endpos = bottom;
	BotTrace_Run(BOTTRACE_MOVE, rayFloor, BOT_MOVE_MASK, &s_waterFilter, &floorTr);
	const float flFloor = floorTr.endpos.z;

	return Max(flSurface - flFloor, 0.0f);
}

float BotNav_WaterDepth(const Vector3D& pos)
{
	if (!IsFinite(pos.x) || !IsFinite(pos.y) || !IsFinite(pos.z))
		return 0.0f;
	return BotNav_WaterDepthAt(pos);
}

// Deepest of the first non-negative limit: a negative one hands the decision to
// the other.
static float BotNav_WaterThreshold(void)
{
	const float flFinal = s_tun_bot_max_water_depth_final.GetFloat();
	const float flIntermediate = s_tun_bot_max_water_depth_intermediate.GetFloat();
	if (flFinal < 0.0f)
		return flIntermediate;
	if (flIntermediate < 0.0f)
		return flFinal;
	return Min(flFinal, flIntermediate);
}

// Intermediate nav position under more than 2 m of water: the hard limit, not a
// setting, and only while the check is on.
bool BotNav_IsTooDeep(const Vector3D& pos)
{
	if (!s_tun_bot_check_water_depth_intermediate.GetBool())
		return false;
	return BotNav_WaterDepthAt(pos) > BOTNAV_WATER_INTERMEDIATE_MAX;
}

// March a segment and stop it just before the first sample deeper than the
// limit. Returns true when the segment was shortened.
static bool BotNav_ClampSegmentForWater(const Vector3D& start, Vector3D& end)
{
	const float flLimit = s_tun_bot_max_water_depth_intermediate.GetFloat();
	if (flLimit < 0.0f)
		return false;

	const Vector3D span = end - start;
	const float flLength = span.Length();
	if (flLength <= BOTNAV_WATER_STEP)
		return false;

	const int nSteps = Min(static_cast<int>(flLength / BOTNAV_WATER_STEP), 4096);
	for (int i = 1; i <= nSteps; ++i)
	{
		const float flAlong = static_cast<float>(i) * BOTNAV_WATER_STEP;
		const Vector3D sample(start.x + span.x * (flAlong / flLength),
			start.y + span.y * (flAlong / flLength), start.z + span.z * (flAlong / flLength));
		if (BotNav_WaterDepthAt(sample) <= flLimit)
			continue;

		const float flSafe = Max(flAlong - BOTNAV_WATER_BACKOFF, 0.0f);
		if (flSafe <= BOTNAV_WATER_BACKOFF)
		{
			end = start;
			return true;
		}
		end = Vector3D(start.x + span.x * (flSafe / flLength),
			start.y + span.y * (flSafe / flLength), start.z + span.z * (flSafe / flLength));
		return true;
	}
	return false;
}

// Clamp every segment of a fresh path; a shortened segment ends the path there,
// because the waypoints behind it are past the water.
static void BotNav_ClampPathForWater(Vector3D* pWay, int& nCount)
{
	if (s_tun_bot_max_water_depth_intermediate.GetFloat() < 0.0f || !pWay || nCount <= 1)
		return;
	for (int i = 1; i < nCount; ++i)
	{
		if (!BotNav_ClampSegmentForWater(pWay[i - 1], pWay[i]))
			continue;
		if ((pWay[i] - pWay[i - 1]).Length() <= BOTNAV_WATER_BACKOFF)
			--i;
		nCount = i + 1;
		return;
	}
}

// The four probes of the escape search: the spot itself and the same distance
// turned 45, 90 and 135 degrees about up. The driest wins, and only when the
// four differ, i.e. a drier direction exists.
static bool BotNav_WaterEscapePoint(const Vector3D& pos, const float flForwardRad, const float flDistance, Vector3D& out)
{
	float flDepths[4];
	Vector3D points[4];
	const float flBase = flForwardRad;
	for (int i = 0; i < 4; ++i)
	{
		const float flRad = flBase + DEG2RAD(BOTNAV_WATER_ESCAPE_SIDE * static_cast<float>(i));
		points[i] = Vector3D(pos.x + cosf(flRad) * flDistance, pos.y + sinf(flRad) * flDistance, pos.z);
		flDepths[i] = BotNav_WaterDepthAt(points[i]);
	}

	int nBest = 0;
	float flLow = flDepths[0];
	float flHigh = flDepths[0];
	for (int i = 1; i < 4; ++i)
	{
		if (flDepths[i] < flLow)
		{
			flLow = flDepths[i];
			nBest = i;
		}
		flHigh = Max(flHigh, flDepths[i]);
	}
	if (flLow >= flHigh)
		return false;
	out = points[nBest];
	return true;
}

// Runs every think, checks at most every 2 s. Raises the unstuck delay while an
// escape is under way, the way a detected blocker does.
void BotNav_WaterThink(CPlayer* pPlayer, const int nSlot)
{
	if (!pPlayer || !gpGlobals || nSlot < 0 || nSlot >= MAX_PLAYERS)
		return;
	BotNavWater_s& w = s_water[nSlot];
	const float flNow = gpGlobals->curTime;
	if (flNow < w.m_flNextCheck)
	{
		if (w.m_bActive)
			BotNav_SetUnstuckDelay(nSlot, BOTNAV_WATER_CHECK * 2.0f);
		return;
	}
	w.m_flNextCheck = flNow + BOTNAV_WATER_CHECK;

	const float flSuicide = s_tun_bot_swimming_suicide_timeout.GetFloat();
	const float flThreshold = BotNav_WaterThreshold();
	if (flThreshold < 0.0f && flSuicide <= 0.0f)
	{
		w.m_bActive = false;
		return;
	}

	const Vector3D& org = pPlayer->Diag_AbsOrigin();
	if (!IsFinite(org.x) || !IsFinite(org.y) || !IsFinite(org.z))
		return;
	const float flDepth = BotNav_WaterDepthAt(org);

	// Swimming suicide: a bot still swimming when the timeout runs out gives up.
	if (flSuicide > 0.0f)
	{
		if (flDepth <= 0.0f)
			w.m_flSwimSince = 0.0f;
		else if (w.m_flSwimSince <= 0.0f)
			w.m_flSwimSince = flNow;
		else if ((flNow - w.m_flSwimSince) > flSuicide && !w.m_bSuicideStubbed)
		{
			w.m_bSuicideStubbed = true;
			Warning(eDLL_T::SERVER, "[BOT-STUB] swimming suicide: this build has no kill path for an autoplayer\n");
		}
	}

	if (flThreshold < 0.0f)
	{
		w.m_bActive = false;
		return;
	}
	if (flDepth <= flThreshold)
	{
		w.m_bActive = false;
		return;
	}

	if (w.m_bActive)
	{
		// Stay in the procedure while the path still wants to move.
		if (BotNav_HasPath(nSlot) && !BotNav_Arrived(nSlot))
		{
			BotNav_SetUnstuckDelay(nSlot, BOTNAV_WATER_CHECK * 2.0f);
			return;
		}
		w.m_bActive = false;
		return;
	}

	if (!s_tun_bot_allow_stuck_escape.GetBool())
		return;
	// A passive objective never runs an escape procedure.
	if (BotTasks_GetMoveMode(pPlayer) == BOTMOVE_PASSIVE)
		return;

	QAngle eye;
	float flForward = 0.0f;
	if (pPlayer->EyeAngles(&eye))
		flForward = DEG2RAD(eye.y);

	for (int i = 0; i < 4; ++i)
	{
		Vector3D escape;
		if (!BotNav_WaterEscapePoint(org, flForward, BOTNAV_WATER_ESCAPE_PROBES[i], escape))
			continue;
		Vector3D snapped;
		if (!BotNav_SnapToMesh(escape, snapped))
			continue;
		if ((snapped - escape).Length() > BOTNAV_SNAP_XY)
			continue;
		w.m_bActive = true;
		BotNav_ClearPath(nSlot);
		BotNav_SetUnstuckDelay(nSlot, BOTNAV_WATER_CHECK * 2.0f);
		BotBrain_SetGoal(pPlayer, snapped, BOTNAV_ARRIVE_DIST, 4); // 4 = walk straight at it
		BotNav_WaterLog(nSlot, "escape", flDepth);
		return;
	}
	BotNav_WaterLog(nSlot, "no escape point", flDepth);
}

void BotNav_WaterReset(const int nSlot)
{
	if (nSlot < 0 || nSlot >= MAX_PLAYERS)
		return;
	s_water[nSlot] = BotNavWater_s();
}

void BotNav_WaterResetAll(void)
{
	memset(s_water, 0, sizeof(s_water));
}

static BotNavPathResult_t BotNav_FillPath(const int nSlot, const Vector3D& start, const Vector3D& goal)
{
	const Vector3D dest = goal;
	Vector3D pts[BOTNAV_MAX_WAYPOINTS];
	unsigned char jumps[BOTNAV_MAX_WAYPOINTS];
	bool bReached = false;
	const int n = BotNav_FindPath(start, dest, pts, jumps, BOTNAV_MAX_WAYPOINTS, &bReached);
	if (n <= 0)
		return BOTNAV_FAIL;

	BotNavPath_s& path = s_paths[nSlot];
	const float flNextLog = path.m_flNextLog;
	const float flSprintStart = path.m_flSprintStart;
	const float flNextUnstuck = path.m_flNextUnstuck;
	const float flUnstuckDelay = path.m_flUnstuckDelay;
	const int nUnstuckStep = path.m_nUnstuckStep;
	memset(&path, 0, sizeof(path));
	path.m_flNextLog = flNextLog;
	path.m_flSprintStart = flSprintStart;
	path.m_flNextUnstuck = flNextUnstuck;
	path.m_flUnstuckDelay = flUnstuckDelay;
	path.m_nUnstuckStep = nUnstuckStep;
	path.m_flBestDist = 1.0e12f;
	path.m_flLastProgress = gpGlobals ? gpGlobals->curTime : 0.0f;
	memcpy(path.m_vecWay, pts, static_cast<size_t>(n) * sizeof(Vector3D));
	memcpy(path.m_nJump, jumps, static_cast<size_t>(n));
	path.m_nCount = n;
	path.m_nIndex = 0;
	path.m_vecDest = dest;
	BotNav_AddPathNoise(path, start);
	BotNav_ClampPathForWater(path.m_vecWay, path.m_nCount);
	path.m_flSegStartDist = BotNav_Dist2D(start, path.m_vecWay[0]);
	path.m_bPendingJump = BotNav_IsTraverse(path.m_nJump[0]);
	if (gpGlobals)
		path.m_flNextRepath = gpGlobals->curTime + BOTNAV_REPATH_COOLDOWN;
	return bReached ? BOTNAV_OK : BOTNAV_PARTIAL;
}

// Long trips first walk to a random point near the path's first 50 m, so a
// squad does not move in single file.
static bool BotNav_PickSpread(const Vector3D& start, const Vector3D& goal, Vector3D& out)
{
	const float flDist = BotNav_Dist2D(start, goal);
	if (flDist < BOTNAV_SPREAD_MIN_PATH * 2.0f || BotNav_Frand() >= BOTNAV_SPREAD_PROB)
		return false;
	const float t = BOTNAV_SPREAD_MIN_PATH / flDist;
	const Vector3D center(start.x + (goal.x - start.x) * t, start.y + (goal.y - start.y) * t, start.z + (goal.z - start.z) * t);
	return BotNav_RandomPointAround(center, BOTNAV_SPREAD_RADIUS, out);
}

// A trip whose straight line crosses an exclusion zone first walks to a point
// beside the zone.
static bool BotNav_ZoneVia(const Vector3D& start, const Vector3D& goal, Vector3D& out)
{
	for (int i = 0; i < BOTNAV_MAX_ZONES; ++i)
	{
		const BotNavZone_s& z = s_zones[i];
		if (!z.m_bUsed)
			continue;
		const float flAround = z.m_flRadius + BOTNAV_ZONE_MARGIN;
		if (BotNav_Dist2D(start, z.m_vecCenter) <= z.m_flRadius || BotNav_Dist2D(goal, z.m_vecCenter) <= z.m_flRadius)
			continue;
		float t = 0.0f;
		if (BotNav_PointSegDist2D(z.m_vecCenter, start, goal, &t) >= flAround)
			continue;
		if (BotNav_ViaOnMesh(BotNav_AroundPoint(z.m_vecCenter, flAround, start, goal, t), out))
			return true;
	}
	return false;
}

// Now and then a trip that passes close to a known enemy bends around it.
static bool BotNav_SafeVia(const int nSlot, const Vector3D& start, const Vector3D& goal, Vector3D& out)
{
	if (BotNav_Dist2D(start, goal) < BOTNAV_SAFE_OFFSET)
		return false;
	const float flProb = Clamp(s_tun_bot_pathfinding_make_safe_paths_probability.GetFloat(), 0.0f, 1.0f);
	if (flProb <= 0.0f || BotNav_Frand() >= flProb)
		return false;

	Vector3D threats[BOTNAV_SAFE_THREATS];
	const int n = BotCombat_GetThreats(nSlot, threats, BOTNAV_SAFE_THREATS, BOTNAV_SAFE_RANGE);
	int nPick = -1;
	float flPickT = 0.0f;
	float flBest = BOTNAV_SAFE_PASS;
	for (int i = 0; i < n; ++i)
	{
		if (BotNav_Dist2D(goal, threats[i]) < BOTNAV_SAFE_OFFSET)
			continue;
		float t = 0.0f;
		const float d = BotNav_PointSegDist2D(threats[i], start, goal, &t);
		if (d < flBest)
		{
			flBest = d;
			flPickT = t;
			nPick = i;
		}
	}
	if (nPick < 0)
		return false;
	if (!BotNav_ViaOnMesh(BotNav_AroundPoint(threats[nPick], BOTNAV_SAFE_OFFSET, start, goal, flPickT), out))
		return false;
	BotNav_Log(nSlot, "safe_path");
	return true;
}

static BotNavPathResult_t BotNav_FinishRequest(const int nSlot, const Vector3D& start, const Vector3D& goal)
{
	Vector3D spread;
	bool bVia = BotNav_ZoneVia(start, goal, spread) || BotNav_SafeVia(nSlot, start, goal, spread);
	if (!bVia && s_tun_bot_random_path_spread.GetBool())
		bVia = BotNav_PickSpread(start, goal, spread);
	if (bVia && BotNav_FillPath(nSlot, start, spread) != BOTNAV_FAIL)
	{
		BotNavPath_s& path = s_paths[nSlot];
		path.m_bHasFinal = true;
		path.m_vecFinal = goal;
		path.m_vecDest = goal;
		return BOTNAV_OK;
	}
	const BotNavPathResult_t e = BotNav_FillPath(nSlot, start, goal);
	if (e == BOTNAV_FAIL)
		BotNav_Log(nSlot, "path_fail");
	else if (e == BOTNAV_PARTIAL)
		BotNav_Log(nSlot, "partial_path");
	return e;
}

// A destination standing in water deeper than the final limit is refused: the
// sampled point is what the bot would walk into.
static bool BotNav_FinalPositionTooDeep(const int nSlot, const Vector3D& goal)
{
	const float flLimit = s_tun_bot_max_water_depth_final.GetFloat();
	if (flLimit < 0.0f)
		return false;
	const float flDepth = BotNav_WaterDepth(goal);
	if (flDepth <= flLimit)
		return false;
	BotNav_WaterLog(nSlot, "destination too deep, refused", flDepth);
	return true;
}

BotNavPathResult_t BotNav_RequestPath(const int nSlot, const Vector3D& start, const Vector3D& goal, const bool bForce)
{
	if (!BotNav_SlotOk(nSlot) || !gpGlobals)
		return BOTNAV_FAIL;
	if (!bForce && s_paths[nSlot].m_flNextRepath > 0.0f && gpGlobals->curTime < s_paths[nSlot].m_flNextRepath)
		return BOTNAV_WAIT;
	if (BotNav_FinalPositionTooDeep(nSlot, goal))
		return BOTNAV_FAIL;
	if (!BotNav_TakeBudget())
		return BOTNAV_WAIT;
	return BotNav_FinishRequest(nSlot, start, goal);
}

BotNavPathResult_t BotNav_InstallPath(const int nSlot, const Vector3D& start, const Vector3D& goal)
{
	if (!BotNav_SlotOk(nSlot))
		return BOTNAV_FAIL;
	return BotNav_FinishRequest(nSlot, start, goal);
}

void BotNav_ClearPath(const int nSlot)
{
	if (!BotNav_SlotOk(nSlot))
		return;
	const float flNextLog = s_paths[nSlot].m_flNextLog;
	const float flNextRepath = s_paths[nSlot].m_flNextRepath;
	memset(&s_paths[nSlot], 0, sizeof(s_paths[nSlot]));
	s_paths[nSlot].m_flNextLog = flNextLog;
	s_paths[nSlot].m_flNextRepath = flNextRepath;
}

bool BotNav_HasPath(const int nSlot)
{
	if (!BotNav_SlotOk(nSlot))
		return false;
	const BotNavPath_s& path = s_paths[nSlot];
	return path.m_nCount > 0 && path.m_nIndex < path.m_nCount && !path.m_bArrived;
}

bool BotNav_Arrived(const int nSlot)
{
	return BotNav_SlotOk(nSlot) && s_paths[nSlot].m_bArrived;
}

int BotNav_WaypointIndex(const int nSlot)
{
	return BotNav_SlotOk(nSlot) ? s_paths[nSlot].m_nIndex : 0;
}

int BotNav_WaypointCount(const int nSlot)
{
	return BotNav_SlotOk(nSlot) ? s_paths[nSlot].m_nCount : 0;
}

bool BotNav_GetDest(const int nSlot, Vector3D& out)
{
	if (!BotNav_SlotOk(nSlot) || s_paths[nSlot].m_nCount <= 0)
		return false;
	out = s_paths[nSlot].m_vecDest;
	return true;
}

bool BotNav_GetCurrentWaypoint(const int nSlot, Vector3D& out)
{
	if (!BotNav_HasPath(nSlot))
		return false;
	out = s_paths[nSlot].m_vecWay[s_paths[nSlot].m_nIndex];
	return IsFinite(out.x) && IsFinite(out.y) && IsFinite(out.z);
}

static float BotNav_PointSegDist2D(const Vector3D& p, const Vector3D& a, const Vector3D& b, float* pT)
{
	const float abx = b.x - a.x, aby = b.y - a.y;
	const float len2 = abx * abx + aby * aby;
	float t = 0.0f;
	if (len2 > 0.0001f)
		t = Clamp(((p.x - a.x) * abx + (p.y - a.y) * aby) / len2, 0.0f, 1.0f);
	if (pT)
		*pT = t;
	const float dx = p.x - (a.x + abx * t), dy = p.y - (a.y + aby * t);
	return sqrtf(dx * dx + dy * dy);
}

// Crouch through a segment the standing view cannot see along but a crouched one can.
static bool BotNav_NeedsCrouch(const Vector3D& from, const Vector3D& to)
{
	const Vector3D standA(from.x, from.y, from.z + BOTNAV_VIEW_HEIGHT);
	const Vector3D standB(to.x, to.y, to.z + BOTNAV_VIEW_HEIGHT);
	if (BotBrain_MoveLineClear(standA, standB))
		return false;
	const Vector3D duckA(from.x, from.y, from.z + BOTNAV_CROUCH_Z);
	const Vector3D duckB(to.x, to.y, to.z + BOTNAV_CROUCH_Z);
	return BotBrain_MoveLineClear(duckA, duckB);
}

static void BotNav_EnterWaypoint(CPlayer* pPlayer, BotNavPath_s& path, const Vector3D& org)
{
	path.m_flSegStartDist = BotNav_Dist2D(org, path.m_vecWay[path.m_nIndex]);
	path.m_flBestDist = 1.0e12f;
	path.m_flLastProgress = gpGlobals->curTime;
	if (BotNav_IsTraverse(path.m_nJump[path.m_nIndex]))
	{
		BotCmd_DrivePressButtons(pPlayer, IN_JUMP);
		path.m_flLinkStart = gpGlobals->curTime;
		path.m_flNextLinkJump = gpGlobals->curTime + BOTNAV_LINK_RETRY;
	}
	path.m_bCrouchSeg = BotNav_NeedsCrouch(org, path.m_vecWay[path.m_nIndex]);
}

// A traverse link the first jump did not clear: jump again every second
// without progress, holding the jump to mantle when the far end is higher.
static void BotNav_FollowLink(CPlayer* pPlayer, BotNavPath_s& path, const Vector3D& org, const Vector3D& way)
{
	const float flNow = gpGlobals->curTime;
	if (flNow < path.m_flNextLinkJump || (flNow - path.m_flLastProgress) < BOTNAV_LINK_RETRY)
		return;
	if ((pPlayer->GetFlags() & FL_ONGROUND) == 0)
		return;
	path.m_flNextLinkJump = flNow + BOTNAV_LINK_RETRY;
	if (way.z - org.z > BOTNAV_LINK_MANTLE_Z)
		BotCmd_DriveHoldButtons(pPlayer, IN_JUMP, BOTNAV_LINK_MANTLE_HOLD);
	else
		BotCmd_DrivePressButtons(pPlayer, IN_JUMP);
}

// Advance past every waypoint already reached or passed, then take the
// furthest corridor shortcut inside the look-ahead.
static void BotNav_AdvanceIndex(CPlayer* pPlayer, BotNavPath_s& path, const Vector3D& org)
{
	const int nStart = path.m_nIndex;
	while (path.m_nIndex < path.m_nCount)
	{
		const Vector3D& way = path.m_vecWay[path.m_nIndex];
		if (BotNav_Dist2D(org, way) <= BOTNAV_ARRIVE_DIST)
		{
			++path.m_nIndex;
			continue;
		}
		const int nNext = path.m_nIndex + 1;
		if (nNext < path.m_nCount && !BotNav_IsTraverse(path.m_nJump[nNext]))
		{
			float t = 0.0f;
			const float flSide = BotNav_PointSegDist2D(org, way, path.m_vecWay[nNext], &t);
			if (t > 0.0f && flSide <= BOTNAV_ARRIVE_DIST * 2.0f)
			{
				++path.m_nIndex;
				continue;
			}
		}
		break;
	}

	if (path.m_nIndex < path.m_nCount)
	{
		float flLeft = BOTNAV_LOOKAHEAD - BotNav_Dist2D(org, path.m_vecWay[path.m_nIndex]);
		for (int j = path.m_nIndex + 1; j < path.m_nCount && flLeft > 0.0f; ++j)
		{
			if (BotNav_IsTraverse(path.m_nJump[j]))
				break;
			const Vector3D& a = path.m_vecWay[j - 1];
			const Vector3D& b = path.m_vecWay[j];
			if (BotNav_PointSegDist2D(org, a, b, nullptr) <= BOTNAV_ARRIVE_DIST)
				path.m_nIndex = j;
			flLeft -= BotNav_Dist2D(a, b);
		}
	}

	if (path.m_nIndex != nStart && path.m_nIndex < path.m_nCount)
		BotNav_EnterWaypoint(pPlayer, path, org);
}

static Vector3D BotNav_ViewPoint(const BotNavPath_s& path, const Vector3D& org)
{
	float flLeft = BOTNAV_VIEW_AHEAD;
	Vector3D from = org;
	Vector3D at = path.m_vecWay[path.m_nIndex];
	for (int j = path.m_nIndex; j < path.m_nCount; ++j)
	{
		const Vector3D& to = path.m_vecWay[j];
		const float flSeg = BotNav_Dist2D(from, to);
		if (flSeg >= flLeft && flSeg > 0.001f)
		{
			const float t = flLeft / flSeg;
			at.Init(from.x + (to.x - from.x) * t, from.y + (to.y - from.y) * t, from.z + (to.z - from.z) * t);
			break;
		}
		flLeft -= flSeg;
		from = to;
		at = to;
	}
	at.z += BOTNAV_VIEW_HEIGHT;
	return at;
}

// No progress toward the waypoint for a moment: jump, then crouch-jump or a
// side step, with a cooldown between tries.
static void BotNav_UnstuckInputs(CPlayer* pPlayer, BotNavPath_s& path, const QAngle& eye)
{
	const float flNow = gpGlobals->curTime;
	const float flAction = Clamp(s_tun_bot_unstuck_action_trigger.GetFloat(), 0.05f, 10.0f);
	const float flTrigger = path.m_flUnstuckDelay > 0.0f ? path.m_flUnstuckDelay : flAction;
	// The jump leg waits for its own longer timer; the legs after it use the
	// action trigger.
	const float flWait = (path.m_nUnstuckStep == 0) ? Max(flTrigger, Clamp(s_tun_bot_jump_if_stuck.GetFloat(), 0.05f, 10.0f)) : flTrigger;
	if ((flNow - path.m_flLastProgress) <= flWait || flNow < path.m_flNextUnstuck)
		return;
	// Right after a link the bot may still be landing; the link retry covers it.
	if (path.m_flLinkStart > 0.0f && (flNow - path.m_flLinkStart) < BOTNAV_LINK_UNSTUCK_OFF)
		return;
	path.m_flNextUnstuck = flNow + BOTNAV_UNSTUCK_COOLDOWN;

	if (path.m_nUnstuckStep == 0)
	{
		BotCmd_DrivePressButtons(pPlayer, IN_JUMP);
		path.m_nUnstuckStep = 1;
		return;
	}
	path.m_nUnstuckStep = 0;
	if (BotNav_Frand() < 0.5f)
	{
		BotCmd_DrivePressButtons(pPlayer, IN_JUMP);
		BotCmd_DriveHoldButtons(pPlayer, IN_DUCK, 0.4f);
		return;
	}
	const float yaw = DEG2RAD(eye.y);
	const float side = BotNav_Frand() < 0.5f ? 1.0f : -1.0f;
	const Vector3D& org = pPlayer->Diag_AbsOrigin();
	const Vector3D step(org.x + sinf(yaw) * side * 80.0f, org.y - cosf(yaw) * side * 80.0f, org.z);
	if (!BotBrain_HasFloor(pPlayer, step))
	{
		BotCmd_DrivePressButtons(pPlayer, IN_JUMP);
		return;
	}
	BotCmd_DriveMoveTo(pPlayer, step, 1.0f, false);
}

void BotNav_SetUnstuckDelay(const int nSlot, const float flSeconds)
{
	if (BotNav_SlotOk(nSlot) && IsFinite(flSeconds))
		s_paths[nSlot].m_flUnstuckDelay = Clamp(flSeconds, 0.0f, 30.0f);
}

void BotNav_ResetProgress(const int nSlot)
{
	if (!BotNav_SlotOk(nSlot) || !gpGlobals)
		return;
	s_paths[nSlot].m_flBestDist = 1.0e12f;
	s_paths[nSlot].m_flLastProgress = gpGlobals->curTime;
}

float BotNav_SecondsWithoutProgress(const int nSlot)
{
	if (!BotNav_HasPath(nSlot) || !gpGlobals)
		return 0.0f;
	return gpGlobals->curTime - s_paths[nSlot].m_flLastProgress;
}

void BotNav_SetCurrentWaypoint(const int nSlot, const Vector3D& pos)
{
	if (!BotNav_HasPath(nSlot) || !IsFinite(pos.x) || !IsFinite(pos.y) || !IsFinite(pos.z))
		return;
	BotNavPath_s& path = s_paths[nSlot];
	path.m_vecWay[path.m_nIndex] = pos;
	BotNav_ResetProgress(nSlot);
}

void BotNav_InsertWaypoint(const int nSlot, const Vector3D& pos)
{
	if (!BotNav_HasPath(nSlot) || !IsFinite(pos.x) || !IsFinite(pos.y) || !IsFinite(pos.z))
		return;
	BotNavPath_s& path = s_paths[nSlot];
	if (path.m_nCount >= BOTNAV_MAX_WAYPOINTS)
	{
		path.m_vecWay[path.m_nIndex] = pos;
		BotNav_ResetProgress(nSlot);
		return;
	}
	for (int i = path.m_nCount; i > path.m_nIndex; --i)
	{
		path.m_vecWay[i] = path.m_vecWay[i - 1];
		path.m_nJump[i] = path.m_nJump[i - 1];
	}
	path.m_vecWay[path.m_nIndex] = pos;
	path.m_nJump[path.m_nIndex] = DT_NULL_TRAVERSE_TYPE;
	++path.m_nCount;
	BotNav_ResetProgress(nSlot);
}

// Slide hop: sprint, crouch 0.3 s (slide), jump out of the slide, on a long
// straight level stretch with floor ahead.
static void BotNav_SlideHop(CPlayer* pPlayer, const int nSlot, const BotNavPath_s& cur, const Vector3D& org,
	const Vector3D& way, const bool bSprint)
{
	BotNavHop_s& hop = s_hop[nSlot];
	const float flNow = gpGlobals->curTime;
	if (hop.m_flJumpAt > 0.0f && flNow >= hop.m_flJumpAt)
	{
		hop.m_flJumpAt = 0.0f;
		BotCmd_DrivePressButtons(pPlayer, IN_JUMP);
		return;
	}
	if (hop.m_flJumpAt > 0.0f)
		return;

	const float flDt = flNow - hop.m_flSampleTime;
	if (hop.m_flSampleTime <= 0.0f || flDt > 1.0f)
	{
		hop.m_flSampleTime = flNow;
		hop.m_vecSample = org;
		hop.m_flSpeed = 0.0f;
	}
	else if (flDt >= 0.09f)
	{
		const float sx = org.x - hop.m_vecSample.x, sy = org.y - hop.m_vecSample.y;
		hop.m_flSpeed = sqrtf(sx * sx + sy * sy) / flDt;
		hop.m_flSampleTime = flNow;
		hop.m_vecSample = org;
	}

	++s_nHopStat[BOTHOP_CALLS];
	const bool bGround = (pPlayer->GetFlags() & FL_ONGROUND) != 0;
	if (!s_tun_bot_slide_hop.GetBool() || !bSprint || !bGround || cur.m_bCrouchSeg)
	{
		++s_nHopStat[BOTHOP_NOT_SPRINT];
		hop.m_flSprintSince = 0.0f;
		return;
	}
	if (hop.m_flSprintSince <= 0.0f)
		hop.m_flSprintSince = flNow;
	if (flNow < hop.m_flNextHop)
	{
		++s_nHopStat[BOTHOP_COOLDOWN];
		return;
	}
	if (flNow - hop.m_flSprintSince < BOTNAV_HOP_SPRINT_FOR)
	{
		++s_nHopStat[BOTHOP_SPRINT_SHORT];
		return;
	}

	if (hop.m_flSpeed < BOTNAV_HOP_MIN_SPEED)
	{
		++s_nHopStat[BOTHOP_SLOW];
		return;
	}

	const float dx = way.x - org.x, dy = way.y - org.y;
	const float flToWay = sqrtf(dx * dx + dy * dy);
	if (flToWay < 1.0f || way.z - org.z > BOTNAV_HOP_CLIMB)
	{
		++s_nHopStat[BOTHOP_UPHILL];
		return;
	}
	// Path ahead that stays within the turn limit of the current heading: the
	// mesh bends every few metres in towns, so look past the next waypoint.
	float flStraight = flToWay;
	const float flTurnCos = cosf(DEG2RAD(BOTNAV_HOP_TURN_DEG));
	Vector3D prev = way;
	for (int i = cur.m_nIndex + 1; i < cur.m_nCount && flStraight < BOTNAV_HOP_STRAIGHT; ++i)
	{
		const Vector3D& next = cur.m_vecWay[i];
		const float nx = next.x - prev.x, ny = next.y - prev.y;
		const float flSeg = sqrtf(nx * nx + ny * ny);
		if (flSeg < 1.0f)
			continue;
		if ((dx * nx + dy * ny) / (flToWay * flSeg) < flTurnCos || next.z - prev.z > BOTNAV_HOP_CLIMB)
			break;
		flStraight += flSeg;
		prev = next;
	}
	if (flStraight < BOTNAV_HOP_STRAIGHT)
	{
		++s_nHopStat[BOTHOP_NOT_STRAIGHT];
		return;
	}
	const Vector3D ahead(org.x + dx / flToWay * BOTNAV_HOP_FLOOR_AHEAD, org.y + dy / flToWay * BOTNAV_HOP_FLOOR_AHEAD, org.z);
	if (!BotBrain_HasFloor(pPlayer, ahead))
	{
		++s_nHopStat[BOTHOP_NO_FLOOR];
		return;
	}

	++s_nHopStat[BOTHOP_DONE];
	BotCmd_DriveHoldButtons(pPlayer, IN_DUCK, BOTNAV_HOP_SLIDE);
	BotNav_Log(nSlot, "slide hop");
	hop.m_flJumpAt = flNow + BOTNAV_HOP_SLIDE;
	hop.m_flNextHop = flNow + BOTNAV_HOP_COOLDOWN;
	hop.m_flSprintSince = 0.0f;
}

void BotNav_Follow(CPlayer* pPlayer, const int nSlot, const BotNavSprint_t eSprint, const bool bLook)
{
	if (!pPlayer || !BotNav_HasPath(nSlot) || !gpGlobals)
		return;

	BotNavPath_s& path = s_paths[nSlot];
	const Vector3D& org = pPlayer->Diag_AbsOrigin();
	if (!IsFinite(org.x) || !IsFinite(org.y) || !IsFinite(org.z))
		return;

	const float flDrift = BotNav_Dist2D(org, path.m_vecWay[path.m_nIndex]);
	if (flDrift > path.m_flSegStartDist + BOTNAV_DRIFT_SLACK || flDrift > BOTNAV_DRIFT_ABS)
	{
		const BotNavPathResult_t e = BotNav_RequestPath(nSlot, org, path.m_vecDest, false);
		if (e == BOTNAV_FAIL)
		{
			BotNav_ClearPath(nSlot);
			BotCmd_DriveStop(pPlayer);
			return;
		}
		if (!BotNav_HasPath(nSlot))
			return;
	}

	BotNavPath_s& live = s_paths[nSlot];
	if (live.m_bPendingJump)
	{
		BotCmd_DrivePressButtons(pPlayer, IN_JUMP);
		live.m_bPendingJump = false;
		live.m_flLinkStart = gpGlobals->curTime;
		live.m_flNextLinkJump = gpGlobals->curTime + BOTNAV_LINK_RETRY;
	}

	BotNav_AdvanceIndex(pPlayer, live, org);
	if (live.m_nIndex >= live.m_nCount)
	{
		if (live.m_bHasFinal)
		{
			const Vector3D vecFinal = live.m_vecFinal;
			if (BotNav_FillPath(nSlot, org, vecFinal) == BOTNAV_FAIL)
			{
				BotNav_ClearPath(nSlot);
				BotCmd_DriveStop(pPlayer);
				return;
			}
			if (!BotNav_HasPath(nSlot))
				return;
		}
		else
		{
			live.m_bArrived = true;
			live.m_bCrouchSeg = false;
			BotCmd_DriveStop(pPlayer);
			return;
		}
	}

	BotNavPath_s& cur = s_paths[nSlot];
	const Vector3D& way = cur.m_vecWay[cur.m_nIndex];
	const float flWayDist3 = (way - org).Length();
	if (cur.m_flBestDist - flWayDist3 > BOTNAV_PROGRESS)
	{
		cur.m_flBestDist = flWayDist3;
		cur.m_flLastProgress = gpGlobals->curTime;
	}

	QAngle eye;
	pPlayer->EyeAngles(&eye);
	const bool bLastWay = cur.m_nIndex == cur.m_nCount - 1 && !cur.m_bHasFinal;
	const float flRemain = BotNav_Dist2D(org, cur.m_vecWay[cur.m_nCount - 1]);

	bool bSprint = eSprint == BOTNAV_SPRINT_YES;
	if (eSprint == BOTNAV_SPRINT_AUTO)
	{
		const float dx = way.x - org.x, dy = way.y - org.y;
		const bool bFacing = (dx * dx + dy * dy) > 0.001f
			&& fabsf(AngleDiff(RAD2DEG(atan2f(dy, dx)), eye.y)) < BOTNAV_SPRINT_ANGLE;
		const bool bNearEnd = bLastWay && flRemain < BOTNAV_SPRINT_REMAIN;
		const bool bWant = bFacing && !bNearEnd;
		if (bWant && !cur.m_bSprinting)
		{
			if (cur.m_flSprintStart <= 0.0f || (gpGlobals->curTime - cur.m_flSprintStart) >= BOTNAV_SPRINT_COOLDOWN)
			{
				cur.m_bSprinting = true;
				cur.m_flSprintStart = gpGlobals->curTime;
			}
		}
		else if (!bWant)
			cur.m_bSprinting = false;
		bSprint = cur.m_bSprinting;
	}

	if (BotNav_IsTraverse(cur.m_nJump[cur.m_nIndex]))
	{
		bSprint = false;
		BotNav_FollowLink(pPlayer, cur, org, way);
	}

	if (bLook)
	{
		const Vector3D view = BotNav_ViewPoint(cur, org);
		Vector3D eyePos;
		if (pPlayer->EyePosition(&eyePos))
		{
			const float vx = view.x - eyePos.x, vy = view.y - eyePos.y, vz = view.z - eyePos.z;
			const float flFlat = sqrtf(vx * vx + vy * vy);
			if (flFlat > 1.0f)
				BotCmd_DriveLook(pPlayer, QAngle(-RAD2DEG(atan2f(vz, flFlat)), RAD2DEG(atan2f(vy, vx)), 0.0f));
		}
	}

	BotCmd_DriveMoveTo(pPlayer, way, 1.0f, bSprint);
	BotCmd_DriveDuck(pPlayer, cur.m_bCrouchSeg);
	BotNav_SlideHop(pPlayer, nSlot, cur, org, way, bSprint && !BotNav_IsTraverse(cur.m_nJump[cur.m_nIndex]));
	BotNav_UnstuckInputs(pPlayer, cur, eye);
	BotDoors_Think(pPlayer, nSlot);
}
