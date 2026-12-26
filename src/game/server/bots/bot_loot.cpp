//=============================================================================//
//
// Purpose: Loot pickup for server-driven bots: walk up, look at it, use it.
//
// The bot walks to the navmesh next to the item and, once its eye is within
// use range (3 m; measured in game, items went at 80..140 units eye distance),
// looks at the item and taps use every 0.3 s without stopping first, the way a
// player does. A tap that works removes the item; one the server refuses
// (full inventory) ends the attempt after a few taps. Every server pickup rule
// applies because the pickup goes through the normal use input.
//
// A bin opened by the bot is then emptied here: the items that spill out are
// new entities the script's loot list does not know yet, so this handler finds
// them itself and takes them one by one before handing back.
//
//=============================================================================//
#include "core/stdafx.h"
#include "tier0/dbg.h"
#include "tier1/cvar.h"
#include "mathlib/mathlib.h"
#include "common/protocol.h"
#include "public/game/shared/in_buttons.h"
#include "game/server/baseentity.h"
#include "game/server/player.h"
#include "game/server/bot_cmd.h"
#include "game/shared/sdk_entity_state.h"
#include "game/server/entitylist.h"
#include "public/const.h"
#include "bot_tunable.h"
#include "bot_brain.h"
#include "bot_nav.h"
#include "bot_loot.h"

static ConVar bot_loot_log("bot_loot_log", "0", FCVAR_DEVELOPMENTONLY,
	"Log [BOT-LOOT] pickup steps, at most one line per autoplayer per second.");
static ConVar bot_loot_objective_radius("bot_loot_objective_radius", "70.866173", FCVAR_RELEASE,
	"Distance from a loot item at which the loot objective counts as reached (1.8 m).", true, 1.f, true, 512.f);
static ConVar bot_unvisited_poi_priority_queue_max_size("bot_unvisited_poi_priority_queue_max_size", "50", FCVAR_RELEASE,
	"Points of interest one autoplayer keeps track of; beyond this it keeps the closest.", true, 1.f, true, 64.f);
static ConVar bot_unvisited_priority_queue_max_distance("bot_unvisited_priority_queue_max_distance", "500.0", FCVAR_RELEASE,
	"Distance in meters a point of interest may be from an autoplayer to enter its queue.", true, 1.f, true, 5000.f);
static ConVar bot_unvisited_priority_queue_validate("bot_unvisited_priority_queue_validate", "1", FCVAR_RELEASE,
	"Drop points of interest that no longer resolve before answering a query.");
static ConVar bot_use_unvisited_poi_priority_queue("bot_use_unvisited_poi_priority_queue", "1", FCVAR_RELEASE,
	"Autoplayers answer the point-of-interest query from the priority queue.");
static BotTunable s_tun_bot_loot_objective_radius(bot_loot_objective_radius);
static BotTunable s_tun_bot_unvisited_poi_max_size(bot_unvisited_poi_priority_queue_max_size);
static BotTunable s_tun_bot_unvisited_priority_max_distance(bot_unvisited_priority_queue_max_distance);
static BotTunable s_tun_bot_unvisited_priority_validate(bot_unvisited_priority_queue_validate);
static BotTunable s_tun_bot_use_unvisited_poi_queue(bot_use_unvisited_poi_priority_queue);

static constexpr int   BOTLOOT_POOL_MAX = 16384;             // Olympus lists ~4000 items + 700 bins
static constexpr int   BOTLOOT_VISITED_MAX = 128;
static constexpr int   BOTLOOT_SORT_MAX = 128;              // most entries one query returns
static constexpr int   BOTLOOT_POI_SLOTS = 64;              // queue capacity a setting may ask for
static constexpr int   BOTLOOT_POI_POOL_MAX = 1024;
static constexpr float BOTLOOT_POI_UPDATE = 1.0f;
static constexpr float BOTLOOT_METERS = 39.370098f;
static constexpr float BOTLOOT_UNVISITED_RANGE = 19685.049f;   // 500 m
static constexpr float BOTLOOT_ITEM_AIM_UP = 6.0f;           // item origin is its base
static constexpr float BOTLOOT_BIN_AIM_UP = 32.0f;            // a bin's lid
static constexpr float BOTLOOT_NAV_SNAP = 59.055147f;         // 1.5 m: mesh next to the item
static constexpr float BOTLOOT_USE_RANGE = 118.11029f;        // 3 m eye to item
static constexpr float BOTLOOT_USE_ANGLE = 12.0f;             // crosshair within this of the item
static constexpr float BOTLOOT_TAP = 0.15f;                   // a press, not a hold (long use)
static constexpr float BOTLOOT_TAP_EVERY = 0.3f;
static constexpr int   BOTLOOT_TAPS = 8;                      // the server keeps refusing: move on
static constexpr float BOTLOOT_GIVE_UP = 12.0f;               // approach, fighting time excluded
static constexpr float BOTLOOT_STALL = 5.0f;                  // no path progress
static constexpr float BOTLOOT_DIRECT_FOR = 3.0f;             // path done, item still out of reach
static constexpr float BOTLOOT_PAUSED = 0.5f;                 // a gap this long between thinks: the bot was fighting
static constexpr float BOTLOOT_LOG_INTERVAL = 1.0f;
static constexpr float BOTLOOT_BIN_OPEN_WAIT = 0.6f;          // after the tap: lid up, items out
static constexpr float BOTLOOT_BIN_EMPTY_FOR = 8.0f;          // at most this long emptying a bin
static constexpr float BOTLOOT_BIN_ITEM_RADIUS = 110.0f;      // items lying in or right by the bin
static constexpr float BOTLOOT_BIN_SCAN_EVERY = 0.3f;
static constexpr float BOTLOOT_BIN_NOTHING_AFTER = 2.0f;      // no item this long after opening: done
static constexpr int   BOTLOOT_BIN_ITEM_TAPS = 5;             // refused (not wanted / no room): next item
static constexpr float BOTLOOT_BIN_REACH = 157.48039f;        // 4 m: a use tap from here can open the bin

enum BotLootStatus_t
{
	BOTLOOT_IDLE = 0,
	BOTLOOT_GOTO,
	BOTLOOT_USE
};

struct BotLootCandidate_s
{
	SDKEntityHandle m_hEnt;
	bool            m_bBin;
};

struct BotLoot_s
{
	SDKEntityHandle m_hTarget;
	SDKEntityHandle m_visited[BOTLOOT_VISITED_MAX];
	int             m_nVisitedNext;
	int             m_nStatus;
	bool            m_bBin;
	bool            m_bStopped;
	float           m_flDirectSince;  // walking straight at an item off the mesh, 0 = not
	Vector3D        m_vecNav;
	Vector3D        m_vecAim;
	float           m_flStart;
	float           m_flLastTap;
	float           m_flLastThink;  // the handler pauses while the bot fights
	int             m_nTaps;
	float           m_flNextLog;
	// Emptying a bin this bot opened.
	SDKEntityHandle m_hBin;
	Vector3D        m_vecBinPos;
	float           m_flBinOpened;
	float           m_flBinUntil;
	float           m_flNextBinScan;
	bool            m_bBinItem;       // the current target came out of that bin
};

class CBotLootClassnameAccess : public CBaseEntity
{
public:
	using CBaseEntity::m_iClassname;
};

static bool BotLoot_IsLootProp(CBaseEntity* pEnt)
{
	const CBotLootClassnameAccess* const pAccess = static_cast<CBotLootClassnameAccess*>(pEnt);
	const char* const pszClass = STRING(pAccess->m_iClassname);
	return pszClass && strcmp(pszClass, "prop_survival") == 0;
}

static BotLootCandidate_s s_pool[BOTLOOT_POOL_MAX];
static int s_nPool = 0;
static BotLoot_s s_loot[MAX_PLAYERS];

// One autoplayer's point-of-interest queue, kept ascending by squared distance.
struct BotPoiQueue_s
{
	SDKEntityHandle m_hEnt[BOTLOOT_POI_SLOTS];
	float           m_flDistSq[BOTLOOT_POI_SLOTS];
	int             m_nCount;
	float           m_flNextUpdate;
};

static BotLootCandidate_s s_poiPool[BOTLOOT_POI_POOL_MAX];
static int s_nPoiPool = 0;
static BotPoiQueue_s s_poi[MAX_PLAYERS];

static int BotLoot_SlotOf(const CPlayer* pPlayer)
{
	if (!pPlayer)
		return -1;
	const int nSlot = static_cast<int>(pPlayer->GetEdict()) - 1;
	return (nSlot >= 0 && nSlot < MAX_PLAYERS) ? nSlot : -1;
}

static float BotLoot_ObjectiveRadius(void)
{
	return Clamp(s_tun_bot_loot_objective_radius.GetFloat(), 1.0f, 512.0f);
}

static void BotLoot_ClearSlot(BotLoot_s& st)
{
	st = BotLoot_s();
	st.m_nStatus = BOTLOOT_IDLE;
}

void BotLoot_Reset(const int nSlot)
{
	if (nSlot < 0 || nSlot >= MAX_PLAYERS)
		return;
	BotLoot_ClearSlot(s_loot[nSlot]);
	s_poi[nSlot].m_nCount = 0;
	s_poi[nSlot].m_flNextUpdate = 0.0f;
}

void BotLoot_ResetAll(void)
{
	for (int i = 0; i < MAX_PLAYERS; ++i)
	{
		BotLoot_ClearSlot(s_loot[i]);
		s_poi[i].m_nCount = 0;
		s_poi[i].m_flNextUpdate = 0.0f;
	}
	BotLoot_ClearPool();
	BotLoot_ClearPoiPool();
}

void BotLoot_ClearPool(void)
{
	for (int i = 0; i < s_nPool; ++i)
		s_pool[i] = BotLootCandidate_s();
	s_nPool = 0;
}

void BotLoot_AddCandidate(CBaseEntity* pEnt, const bool bBin)
{
	if (!pEnt)
		return;
	// The script lists items before bins: a full pool dropped the bins, which
	// were then taken for items (opened, never emptied).
	if (s_nPool >= BOTLOOT_POOL_MAX)
	{
		static bool s_bWarned = false;
		if (!s_bWarned)
		{
			s_bWarned = true;
			Warning(eDLL_T::SERVER, "[BOT-LOOT] candidate pool full (%d), later candidates dropped\n", BOTLOOT_POOL_MAX);
		}
		return;
	}
	const SDKEntityHandle h = SDKEntityState_GetHandle(pEnt);
	if (!h.IsValid())
		return;
	s_pool[s_nPool].m_hEnt = h;
	s_pool[s_nPool].m_bBin = bBin;
	++s_nPool;
}

static bool BotLoot_IsVisited(const BotLoot_s& st, const SDKEntityHandle h)
{
	for (int i = 0; i < BOTLOOT_VISITED_MAX; ++i)
	{
		if (st.m_visited[i] == h)
			return true;
	}
	return false;
}

static void BotLoot_MarkVisited(BotLoot_s& st, const SDKEntityHandle h)
{
	if (!h.IsValid() || BotLoot_IsVisited(st, h))
		return;
	st.m_visited[st.m_nVisitedNext] = h;
	st.m_nVisitedNext = (st.m_nVisitedNext + 1) % BOTLOOT_VISITED_MAX;
}

static bool BotLoot_IsBin(const SDKEntityHandle h)
{
	for (int i = 0; i < s_nPool; ++i)
	{
		if (s_pool[i].m_hEnt == h)
			return s_pool[i].m_bBin;
	}
	return false;
}

// Nearest nMax of one kind, ascending by distance. A visited list skips what this
// bot already tried; a null one lists the whole pool.
static int BotLoot_SortPool(const Vector3D& org, const bool bBins, const BotLoot_s* pVisited,
	SDKEntityHandle* pOut, const int nMax)
{
	float flDistSq[BOTLOOT_SORT_MAX];
	const int nCap = Min(nMax, BOTLOOT_SORT_MAX);
	const float flRangeSq = BOTLOOT_UNVISITED_RANGE * BOTLOOT_UNVISITED_RANGE;
	int nOut = 0;
	for (int i = 0; i < s_nPool; ++i)
	{
		if (s_pool[i].m_bBin != bBins || (pVisited && BotLoot_IsVisited(*pVisited, s_pool[i].m_hEnt)))
			continue;
		CBaseEntity* const pEnt = reinterpret_cast<CBaseEntity*>(SDKEntityState_Resolve(s_pool[i].m_hEnt, ESide::Server));
		if (!pEnt)
			continue;
		const float d = (pEnt->Diag_AbsOrigin() - org).LengthSqr();
		if (!IsFinite(d) || d > flRangeSq)
			continue;
		if (nOut == nCap && d >= flDistSq[nOut - 1])
			continue;

		int j = (nOut < nCap) ? nOut++ : nOut - 1;
		while (j > 0 && flDistSq[j - 1] > d)
		{
			flDistSq[j] = flDistSq[j - 1];
			pOut[j] = pOut[j - 1];
			--j;
		}
		flDistSq[j] = d;
		pOut[j] = s_pool[i].m_hEnt;
	}
	return nOut;
}

int BotLoot_GetUnvisited(CPlayer* pPlayer, const bool bBins, SDKEntityHandle* pOut, const int nMax)
{
	const int nSlot = BotLoot_SlotOf(pPlayer);
	if (nSlot < 0 || !pOut || nMax <= 0)
		return 0;
	return BotLoot_SortPool(pPlayer->Diag_AbsOrigin(), bBins, &s_loot[nSlot], pOut, nMax);
}

int BotLoot_GetAll(CPlayer* pPlayer, const bool bBins, SDKEntityHandle* pOut, const int nMax)
{
	if (!pPlayer || !pOut || nMax <= 0)
		return 0;
	return BotLoot_SortPool(pPlayer->Diag_AbsOrigin(), bBins, nullptr, pOut, nMax);
}

//-----------------------------------------------------------------------------
// Points of interest: workbenches, harvesters, loot rollers, survey beacons and
// respawn chambers. Each autoplayer keeps the closest N of them, and a queue that
// is full never takes a farther one.
//-----------------------------------------------------------------------------
void BotLoot_ClearPoiPool(void)
{
	for (int i = 0; i < s_nPoiPool; ++i)
		s_poiPool[i] = BotLootCandidate_s();
	s_nPoiPool = 0;
	for (int i = 0; i < MAX_PLAYERS; ++i)
	{
		s_poi[i].m_nCount = 0;
		s_poi[i].m_flNextUpdate = 0.0f;
	}
}

void BotLoot_AddPoiCandidate(CBaseEntity* pEnt)
{
	if (!pEnt)
		return;
	if (s_nPoiPool >= BOTLOOT_POI_POOL_MAX)
	{
		static bool s_bWarned = false;
		if (!s_bWarned)
		{
			s_bWarned = true;
			Warning(eDLL_T::SERVER, "[BOT-LOOT] point-of-interest pool full (%d), later candidates dropped\n",
				BOTLOOT_POI_POOL_MAX);
		}
		return;
	}
	const SDKEntityHandle h = SDKEntityState_GetHandle(pEnt);
	if (!h.IsValid())
		return;
	s_poiPool[s_nPoiPool].m_hEnt = h;
	s_poiPool[s_nPoiPool].m_bBin = false;
	++s_nPoiPool;
}

// Rebuild the bot's queue nearest-first. That is the set a heap which only ever
// replaces its worst entry settles on, and it drops entries that no longer
// resolve on the way, so validation and the update are one pass.
static void BotLoot_PoiUpdate(CPlayer* pPlayer, BotPoiQueue_s& q)
{
	if (!gpGlobals)
		return;
	const int nMax = Clamp(s_tun_bot_unvisited_poi_max_size.GetInt(), 1, BOTLOOT_POI_SLOTS);
	const float flRange = Clamp(s_tun_bot_unvisited_priority_max_distance.GetFloat(), 1.0f, 5000.0f) * BOTLOOT_METERS;
	const float flRangeSq = flRange * flRange;
	const bool bValidate = s_tun_bot_unvisited_priority_validate.GetBool();
	const Vector3D& org = pPlayer->Diag_AbsOrigin();

	q.m_nCount = 0;
	if (!IsFinite(org.x) || !IsFinite(org.y) || !IsFinite(org.z))
		return;

	for (int i = 0; i < s_nPoiPool; ++i)
	{
		CBaseEntity* const pEnt = reinterpret_cast<CBaseEntity*>(SDKEntityState_Resolve(s_poiPool[i].m_hEnt, ESide::Server));
		if (!pEnt)
			continue;
		const float d = (pEnt->Diag_AbsOrigin() - org).LengthSqr();
		if (!IsFinite(d) || d > flRangeSq)
			continue;
		if (bValidate && !SDKEntityState_GetHandle(pEnt).IsValid())
			continue;
		if (q.m_nCount == nMax && d >= q.m_flDistSq[q.m_nCount - 1])
			continue;

		int j = (q.m_nCount < nMax) ? q.m_nCount++ : q.m_nCount - 1;
		while (j > 0 && q.m_flDistSq[j - 1] > d)
		{
			q.m_flDistSq[j] = q.m_flDistSq[j - 1];
			q.m_hEnt[j] = q.m_hEnt[j - 1];
			--j;
		}
		q.m_flDistSq[j] = d;
		q.m_hEnt[j] = s_poiPool[i].m_hEnt;
	}
}

int BotLoot_GetUnvisitedPoi(CPlayer* pPlayer, SDKEntityHandle* pOut, const int nMax)
{
	const int nSlot = BotLoot_SlotOf(pPlayer);
	if (nSlot < 0 || !pOut || nMax <= 0 || !gpGlobals)
		return 0;
	if (!s_tun_bot_use_unvisited_poi_queue.GetBool())
		return 0;

	BotPoiQueue_s& q = s_poi[nSlot];
	if (q.m_flNextUpdate <= 0.0f || gpGlobals->curTime >= q.m_flNextUpdate)
	{
		q.m_flNextUpdate = gpGlobals->curTime + BOTLOOT_POI_UPDATE;
		BotLoot_PoiUpdate(pPlayer, q);
	}

	const int n = Min(q.m_nCount, Min(nMax, BOTLOOT_POI_SLOTS));
	for (int i = 0; i < n; ++i)
		pOut[i] = q.m_hEnt[i];
	return n;
}

// The script hooks: the level's entities exist now, so the pools can be filled
// once from the entity list instead of item by item from script.
static bool BotLoot_IsPoiClass(const char* const pszClass)
{
	return strcmp(pszClass, "crafting_workbench") == 0
		|| strcmp(pszClass, "crafting_harvester") == 0
		|| strcmp(pszClass, "LootRoller") == 0
		|| strcmp(pszClass, "enemy_survey_beacon") == 0
		|| strcmp(pszClass, "next_zone_survey_beacon") == 0
		|| strcmp(pszClass, "respawn_chamber") == 0;
}

void BotLoot_CacheEntities(void)
{
	BotLoot_ClearPoiPool();
	if (!g_serverEntityList)
		return;

	int nLoot = 0;
	int nPoi = 0;
	for (int i = 1; i < MAX_EDICTS; ++i)
	{
		CBaseEntity* const pEnt = reinterpret_cast<CBaseEntity*>(g_serverEntityList->LookupEntityByNetworkIndex(i));
		if (!pEnt)
			continue;
		const CBotLootClassnameAccess* const pAccess = static_cast<CBotLootClassnameAccess*>(pEnt);
		const char* const pszClass = STRING(pAccess->m_iClassname);
		if (!pszClass || !pszClass[0])
			continue;

		if (strcmp(pszClass, "prop_survival") == 0)
		{
			BotLoot_AddCandidate(pEnt, false);
			++nLoot;
			continue;
		}
		if (BotLoot_IsPoiClass(pszClass))
		{
			BotLoot_AddPoiCandidate(pEnt);
			++nPoi;
		}
	}
	Msg(eDLL_T::SERVER, "[BOT-LOOT] entity cache: %d ground items, %d points of interest\n", nLoot, nPoi);
}

static void BotLoot_Log(const int nSlot, BotLoot_s& st, const char* const pszEvent)
{
	if (!bot_loot_log.GetBool() || !gpGlobals || gpGlobals->curTime < st.m_flNextLog)
		return;
	st.m_flNextLog = gpGlobals->curTime + BOTLOOT_LOG_INTERVAL;
	Msg(eDLL_T::SERVER, "[BOT-LOOT] slot=%d %s\n", nSlot, pszEvent);
}

static Vector3D BotLoot_AimPoint(const CBaseEntity* pLoot, const bool bBin)
{
	Vector3D aim = pLoot->Diag_AbsOrigin();
	aim.z += bBin ? BOTLOOT_BIN_AIM_UP : BOTLOOT_ITEM_AIM_UP;
	return aim;
}

// Emptying a bin this bot opened: the bin's items come before anything else.
static bool BotLoot_EmptyingBin(const BotLoot_s& st)
{
	return st.m_hBin.IsValid() && gpGlobals && gpGlobals->curTime < st.m_flBinUntil;
}

static bool BotLoot_Start(CPlayer* pPlayer, const int nSlot, CBaseEntity* pLoot);
static void BotLoot_Finish(CPlayer* pPlayer, const int nSlot, BotLoot_s& st, const char* const pszEvent);

// The bin this bot just tapped is open (or about to be): empty it.
static void BotLoot_BeginEmptying(CPlayer* pPlayer, const int nSlot, BotLoot_s& st, const CBaseEntity* pBin)
{
	st.m_hBin = st.m_hTarget;
	st.m_vecBinPos = pBin->Diag_AbsOrigin();
	st.m_flBinOpened = gpGlobals->curTime;
	st.m_flBinUntil = gpGlobals->curTime + BOTLOOT_BIN_EMPTY_FOR;
	st.m_flNextBinScan = gpGlobals->curTime;
	BotLoot_Finish(pPlayer, nSlot, st, "bin opened, emptying");
}

// The listed bin nearest pos within flRadius.
static CBaseEntity* BotLoot_BinNear(const Vector3D& pos, const float flRadius, SDKEntityHandle& hOut)
{
	CBaseEntity* pBest = nullptr;
	float flBest = flRadius;
	for (int i = 0; i < s_nPool; ++i)
	{
		if (!s_pool[i].m_bBin)
			continue;
		CBaseEntity* const pBin = reinterpret_cast<CBaseEntity*>(SDKEntityState_Resolve(s_pool[i].m_hEnt, ESide::Server));
		if (!pBin)
			continue;
		const float flDist = (pBin->Diag_AbsOrigin() - pos).Length();
		if (!IsFinite(flDist) || flDist > flBest)
			continue;
		flBest = flDist;
		pBest = pBin;
		hOut = s_pool[i].m_hEnt;
	}
	return pBest;
}

// A use tap at an item lying by a closed bin lands on the bin and opens it
// (its items only spawn then): the bin's items come next, the same as a bin
// opened on purpose.
static void BotLoot_EmptyBinInReach(CPlayer* pPlayer, const int nSlot, BotLoot_s& st)
{
	if (st.m_bBinItem || BotLoot_EmptyingBin(st))
		return;
	SDKEntityHandle hBin;
	const CBaseEntity* const pBin = BotLoot_BinNear(pPlayer->Diag_AbsOrigin(), BOTLOOT_BIN_REACH, hBin);
	if (!pBin || BotLoot_IsVisited(st, hBin))
		return;
	BotLoot_MarkVisited(st, hBin);
	st.m_hBin = hBin;
	st.m_vecBinPos = pBin->Diag_AbsOrigin();
	st.m_flBinOpened = gpGlobals->curTime;
	st.m_flBinUntil = gpGlobals->curTime + BOTLOOT_BIN_EMPTY_FOR;
	st.m_flNextBinScan = gpGlobals->curTime;
	if (bot_loot_log.GetBool())
		Msg(eDLL_T::SERVER, "[BOT-LOOT] slot=%d bin in reach of the use, emptying\n", nSlot);
}

bool BotLoot_SetTarget(CPlayer* pPlayer, CBaseEntity* pLoot)
{
	const int nSlot = BotLoot_SlotOf(pPlayer);
	if (nSlot < 0 || !pLoot || !gpGlobals)
		return false;
	// The script's next pick waits until the bin it just opened is emptied.
	if (BotLoot_EmptyingBin(s_loot[nSlot]))
		return true;
	s_loot[nSlot].m_bBinItem = false;
	return BotLoot_Start(pPlayer, nSlot, pLoot);
}

static bool BotLoot_Start(CPlayer* pPlayer, const int nSlot, CBaseEntity* pLoot)
{
	const SDKEntityHandle h = SDKEntityState_GetHandle(pLoot);
	if (!h.IsValid())
		return false;

	const Vector3D& org = pLoot->Diag_AbsOrigin();
	if (!IsFinite(org.x) || !IsFinite(org.y) || !IsFinite(org.z))
		return false;

	BotLoot_s& st = s_loot[nSlot];
	st.m_hTarget = h;
	st.m_bBin = BotLoot_IsBin(h);
	st.m_vecAim = BotLoot_AimPoint(pLoot, st.m_bBin);
	// Walk to the mesh right next to the item; an item off the mesh (a shelf,
	// a crate top) is reached by getting close and looking up at it.
	Vector3D snapped;
	if (BotNav_SnapToMesh(org, snapped) && (snapped - org).Length() <= BOTLOOT_NAV_SNAP * 2.0f)
		st.m_vecNav = snapped;
	else
		st.m_vecNav = org;
	st.m_nStatus = BOTLOOT_GOTO;
	st.m_bStopped = false;
	st.m_flDirectSince = 0.0f;
	st.m_nTaps = 0;
	st.m_flLastTap = 0.0f;
	st.m_flStart = gpGlobals->curTime;
	st.m_flLastThink = gpGlobals->curTime;

	// An item lying in the bin we stand at: no path (the inside of a bin is off
	// the mesh and the nearest mesh can be anywhere), just step in and take it.
	if (st.m_bBinItem)
	{
		BotBrain_ClearGoal(pPlayer);
		st.m_flDirectSince = gpGlobals->curTime;
		BotLoot_Log(nSlot, st, "take from bin");
		return true;
	}

	if (!BotBrain_SetGoal(pPlayer, st.m_vecNav, BotLoot_ObjectiveRadius(), 0))
	{
		st.m_nStatus = BOTLOOT_IDLE;
		BotLoot_MarkVisited(st, h);
		return false;
	}
	BotLoot_Log(nSlot, st, st.m_bBin ? "go to bin" : "go to item");
	return true;
}

void BotLoot_ClearTarget(CPlayer* pPlayer)
{
	const int nSlot = BotLoot_SlotOf(pPlayer);
	if (nSlot < 0)
		return;
	BotLoot_s& st = s_loot[nSlot];
	// The script stops a bin pickup once it sees the bin open; the items that
	// came out of it are this handler's to take.
	if (BotLoot_EmptyingBin(st))
		return;
	// The script stops a bin pickup as soon as it sees the lid open, which is
	// right after our tap: that is the moment to empty it, not to walk off.
	if (st.m_nStatus != BOTLOOT_IDLE && st.m_bBin && st.m_nTaps >= 1)
	{
		const CBaseEntity* const pBin = reinterpret_cast<CBaseEntity*>(SDKEntityState_Resolve(st.m_hTarget, ESide::Server));
		if (pBin)
		{
			BotLoot_BeginEmptying(pPlayer, nSlot, st, pBin);
			return;
		}
	}
	const bool bTapped = st.m_nStatus != BOTLOOT_IDLE && st.m_nTaps > 0 && !st.m_bBin;
	if (st.m_nStatus != BOTLOOT_IDLE)
		BotBrain_ClearGoal(pPlayer);
	st.m_nStatus = BOTLOOT_IDLE;
	st.m_hTarget = SDKEntityHandle();
	// The script drops an item the moment our tap opened a bin beside it.
	if (bTapped)
		BotLoot_EmptyBinInReach(pPlayer, nSlot, st);
}

int BotLoot_GetStatus(CPlayer* pPlayer)
{
	const int nSlot = BotLoot_SlotOf(pPlayer);
	if (nSlot < 0)
		return -1;
	const BotLoot_s& st = s_loot[nSlot];
	// Between two of a bin's items there is no target, but the bot is still
	// busy at the bin: an idle status here made the script give up and walk off.
	if (st.m_nStatus == BOTLOOT_IDLE && BotLoot_EmptyingBin(st))
		return BOTLOOT_USE;
	return st.m_nStatus;
}

bool BotLoot_GetNavPos(CPlayer* pPlayer, Vector3D& out)
{
	const int nSlot = BotLoot_SlotOf(pPlayer);
	if (nSlot < 0 || s_loot[nSlot].m_nStatus == BOTLOOT_IDLE)
		return false;
	out = s_loot[nSlot].m_vecNav;
	return true;
}

bool BotLoot_GetAimPos(CPlayer* pPlayer, Vector3D& out)
{
	const int nSlot = BotLoot_SlotOf(pPlayer);
	if (nSlot < 0 || s_loot[nSlot].m_nStatus == BOTLOOT_IDLE)
		return false;
	out = s_loot[nSlot].m_vecAim;
	return true;
}

static void BotLoot_Finish(CPlayer* pPlayer, const int nSlot, BotLoot_s& st, const char* const pszEvent)
{
	const bool bTapped = st.m_nTaps > 0 && !st.m_bBin;
	BotLoot_MarkVisited(st, st.m_hTarget);
	st.m_nStatus = BOTLOOT_IDLE;
	st.m_hTarget = SDKEntityHandle();
	BotBrain_ClearGoal(pPlayer);
	if (bot_loot_log.GetBool())
		Msg(eDLL_T::SERVER, "[BOT-LOOT] slot=%d %s\n", nSlot, pszEvent);
	if (bTapped)
		BotLoot_EmptyBinInReach(pPlayer, nSlot, st);
}

// Degrees between the bot's view and the item, and eye distance to it.
static bool BotLoot_ViewToItem(CPlayer* pPlayer, const Vector3D& aim, float& flAngle, float& flDist)
{
	Vector3D eye;
	QAngle ang;
	if (!pPlayer->EyePosition(&eye) || !pPlayer->EyeAngles(&ang))
		return false;
	Vector3D fwd;
	AngleVectors(ang, &fwd);
	Vector3D d = aim - eye;
	flDist = d.Length();
	if (flDist < 1.0f)
	{
		flAngle = 0.0f;
		return true;
	}
	d *= 1.0f / flDist;
	flAngle = RAD2DEG(acosf(Clamp(d.Dot(fwd), -1.0f, 1.0f)));
	return true;
}

// Next item lying in the bin this bot opened, nearest first; the bin's own
// contents are new entities nobody has listed yet, so they are looked up here.
static bool BotLoot_NextBinItem(CPlayer* pPlayer, const int nSlot, BotLoot_s& st)
{
	const float flNow = gpGlobals->curTime;
	if (flNow < st.m_flNextBinScan)
		return false;
	st.m_flNextBinScan = flNow + BOTLOOT_BIN_SCAN_EVERY;
	if (!g_serverEntityList)
	{
		st.m_hBin = SDKEntityHandle();
		return false;
	}

	CBaseEntity* pBest = nullptr;
	float flBest = BOTLOOT_BIN_ITEM_RADIUS;
	for (int i = 1; i < MAX_EDICTS; ++i)
	{
		CBaseEntity* const pEnt = reinterpret_cast<CBaseEntity*>(g_serverEntityList->LookupEntityByNetworkIndex(i));
		if (!pEnt || !BotLoot_IsLootProp(pEnt))
			continue;
		const float flDist = (pEnt->Diag_AbsOrigin() - st.m_vecBinPos).Length();
		if (!IsFinite(flDist) || flDist > flBest)
			continue;
		const SDKEntityHandle h = SDKEntityState_GetHandle(pEnt);
		if (!h.IsValid() || BotLoot_IsVisited(st, h))
			continue;
		flBest = flDist;
		pBest = pEnt;
	}
	if (!pBest)
	{
		if (flNow - st.m_flBinOpened > BOTLOOT_BIN_NOTHING_AFTER)
		{
			st.m_hBin = SDKEntityHandle();
			if (bot_loot_log.GetBool())
				Msg(eDLL_T::SERVER, "[BOT-LOOT] slot=%d bin emptied\n", nSlot);
		}
		return false;
	}
	st.m_bBinItem = true;
	return BotLoot_Start(pPlayer, nSlot, pBest);
}

bool BotLoot_Think(CPlayer* pPlayer)
{
	const int nSlot = BotLoot_SlotOf(pPlayer);
	if (nSlot < 0 || !gpGlobals)
		return false;

	BotLoot_s& st = s_loot[nSlot];
	if (st.m_nStatus == BOTLOOT_IDLE)
	{
		if (!BotLoot_EmptyingBin(st))
			return false;
		if (!BotLoot_NextBinItem(pPlayer, nSlot, st))
		{
			// Waiting for the items to come out: stay at the bin, facing it.
			if (!BotLoot_EmptyingBin(st))
				return false;
			BotCmd_DriveStop(pPlayer);
			Vector3D look = st.m_vecBinPos;
			look.z += BOTLOOT_BIN_AIM_UP;
			BotBrain_LookAt(pPlayer, look, 0.5f);
			return true;
		}
	}

	const float flNow = gpGlobals->curTime;
	// Time spent fighting (this handler does not run then) does not count
	// toward giving up.
	if (st.m_flLastThink > 0.0f && flNow - st.m_flLastThink > BOTLOOT_PAUSED)
	{
		st.m_flStart += flNow - st.m_flLastThink;
		BotNav_ResetProgress(nSlot);
	}
	st.m_flLastThink = flNow;

	CBaseEntity* const pLoot = reinterpret_cast<CBaseEntity*>(SDKEntityState_Resolve(st.m_hTarget, ESide::Server));
	if (!pLoot)
	{
		// Gone: our tap took it, or somebody else did.
		BotLoot_Finish(pPlayer, nSlot, st, st.m_nTaps > 0 ? "picked" : "loot gone");
		return BotLoot_EmptyingBin(st);
	}
	st.m_vecAim = BotLoot_AimPoint(pLoot, st.m_bBin);

	float flAngle = 180.0f, flDist = 1.0e6f;
	BotLoot_ViewToItem(pPlayer, st.m_vecAim, flAngle, flDist);

	if (flDist > BOTLOOT_USE_RANGE)
	{
		if ((flNow - st.m_flStart) > BOTLOOT_GIVE_UP || BotBrain_GetGoalState(pPlayer) == 3
			|| (!st.m_bBinItem && BotNav_SecondsWithoutProgress(nSlot) > BOTLOOT_STALL))
		{
			BotLoot_Finish(pPlayer, nSlot, st, "could not reach, give up");
			return false;
		}
		// The path ends where the mesh does, which can be out of reach of an item
		// on a crate or against a wall: walk straight at it for a moment.
		if (BotBrain_GetGoalState(pPlayer) == 2 || st.m_flDirectSince > 0.0f)
		{
			if (st.m_flDirectSince <= 0.0f)
				st.m_flDirectSince = flNow;
			else if (flNow - st.m_flDirectSince > BOTLOOT_DIRECT_FOR)
			{
				BotLoot_Finish(pPlayer, nSlot, st, "out of reach, give up");
				return false;
			}
			BotCmd_DriveMoveTo(pPlayer, st.m_vecAim, 1.0f, false);
		}
		// Look at it on the last stretch so the turn is done on arrival.
		if (flDist <= BOTLOOT_USE_RANGE * 2.0f)
			BotBrain_LookAt(pPlayer, st.m_vecAim, 0.5f);
		// A bin item has no path: these legs are driven here, not by the brain.
		return st.m_bBinItem;
	}

	st.m_nStatus = BOTLOOT_USE;
	BotBrain_LookAt(pPlayer, st.m_vecAim, 0.5f);

	// Close enough to stand: stop walking in.
	const Vector3D& org = pPlayer->Diag_AbsOrigin();
	const float dx = org.x - st.m_vecAim.x, dy = org.y - st.m_vecAim.y;
	if (!st.m_bStopped && sqrtf(dx * dx + dy * dy) <= BotLoot_ObjectiveRadius())
	{
		st.m_bStopped = true;
		BotBrain_ClearGoal(pPlayer);
		BotCmd_DriveStop(pPlayer);
	}

	// A bin: one tap, wait for the lid and the items, then empty it.
	if (st.m_bBin && st.m_nTaps >= 1)
	{
		if (flNow - st.m_flLastTap < BOTLOOT_BIN_OPEN_WAIT)
			return true;
		BotLoot_BeginEmptying(pPlayer, nSlot, st, pLoot);
		BotLoot_NextBinItem(pPlayer, nSlot, st);
		return true;
	}

	if (flAngle <= BOTLOOT_USE_ANGLE && (flNow - st.m_flLastTap) >= BOTLOOT_TAP_EVERY)
	{
		if (st.m_nTaps >= (st.m_bBinItem ? BOTLOOT_BIN_ITEM_TAPS : BOTLOOT_TAPS))
		{
			BotLoot_Finish(pPlayer, nSlot, st, "use refused, give up");
			return false;
		}
		++st.m_nTaps;
		st.m_flLastTap = flNow;
		BotCmd_DriveHoldButtons(pPlayer, IN_USE, BOTLOOT_TAP);
		if (st.m_nTaps == 1)
			BotLoot_Log(nSlot, st, "aimed, use");
	}
	else if ((flNow - st.m_flStart) > BOTLOOT_GIVE_UP + 3.0f)
	{
		BotLoot_Finish(pPlayer, nSlot, st, "aim timeout, give up");
		return false;
	}
	// A listed item still walked in by its goal until the bot stops.
	return st.m_bBinItem || st.m_bStopped || BotLoot_EmptyingBin(st);
}
