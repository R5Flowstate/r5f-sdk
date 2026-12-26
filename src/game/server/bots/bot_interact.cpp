//=============================================================================//
//
// Purpose: Map interactables for server-driven bots.
//
// One action per kind, each with the query cadence, the arming delay and the
// search radius the engine used for it. An action that decides to run pushes an
// objective into the task queue and drives the bot only while that objective is
// the one running, so a revive or a banner always wins the bot back.
//
// Success is observed, never timed: the entity going away, the script dropping
// it from the refreshed pool, the script vetoing the kind, or an action-specific
// state (a seat taken) is what completes the objective. A use that shows no
// result inside its window fails and burns the entity for this bot.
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
#include "game/server/hover_vehicle.h"
#include "game/shared/sdk_entity_state.h"
#include "bot_tunable.h"
#include "bot_brain.h"
#include "bot_nav.h"
#include "bot_combat.h"
#include "bot_tasks.h"
#include "bot_interact.h"

static ConVar bot_interact_enable("bot_interact_enable", "1", FCVAR_RELEASE,
	"Bots use map interactables (beacons, pylons, stations, harvesters, vaults, Marvins, drones, pads, cars).");
static ConVar bot_interact_beacon("bot_interact_beacon", "1", FCVAR_RELEASE,
	"Bots whose legend may scan a survey beacon use one.");
static ConVar bot_interact_vault("bot_interact_vault", "1", FCVAR_RELEASE,
	"Bots holding a vault key open loot vaults.");
static ConVar bot_interact_vehicle("bot_interact_vehicle", "0", FCVAR_RELEASE,
	"Bots board hover vehicles.");
static ConVar bot_interact_marvin("bot_interact_marvin", "1", FCVAR_RELEASE,
	"Bots take from Marvins.");
static ConVar bot_interact_harvester("bot_interact_harvester", "1", FCVAR_RELEASE,
	"Bots fill up at crafting harvesters.");
static ConVar bot_interact_replicator("bot_interact_replicator", "1", FCVAR_RELEASE,
	"Bots craft at replicators.");
static ConVar bot_interact_xp_station("bot_interact_xp_station", "1", FCVAR_RELEASE,
	"Bots use XP stations.");
static ConVar bot_interact_pylon("bot_interact_pylon", "1", FCVAR_RELEASE,
	"Bots use charge pylons.");
static ConVar bot_interact_drone("bot_interact_drone", "1", FCVAR_RELEASE,
	"Bots shoot down loot drones.");
static ConVar bot_interact_jumppad("bot_interact_jumppad", "1", FCVAR_RELEASE,
	"Bots use jump pads that shorten the way to the objective.");
static ConVar bot_interact_search_dist("bot_interact_search_dist", "15500046", FCVAR_RELEASE,
	"Most an interactable may be from its anchor to be picked, squared (100 m).", true, 0.f, true, 1.0e9f);
static ConVar bot_interact_vault_dist("bot_interact_vault_dist", "62000590", FCVAR_RELEASE,
	"Most a loot vault may be from the bot to be picked, squared (200 m).", true, 0.f, true, 1.0e9f);
static ConVar bot_interact_xp_dist("bot_interact_xp_dist", "3875011.5", FCVAR_RELEASE,
	"Most an XP station may be from the team leader to be picked, squared (50 m).", true, 0.f, true, 1.0e9f);
static ConVar bot_interact_arming_dist("bot_interact_arming_dist", "100", FCVAR_RELEASE,
	"Seconds charge pylons and XP stations stay ignored after the match starts.", true, 0.f, true, 600.f);
static ConVar bot_interact_log("bot_interact_log", "0", FCVAR_DEVELOPMENTONLY,
	"Log every interact action step as [BOT-INT].");

static BotTunable s_tun_enable(bot_interact_enable, "ap_interact_enable");
// The engine's two interactable switches, under the names the playlist carries.
static BotTunable s_tun_beacon(bot_interact_beacon, "ap_use_interact");
static BotTunable s_tun_vault(bot_interact_vault, "ap_opens_vaults");
static BotTunable s_tun_vehicle(bot_interact_vehicle, "ap_allow_enter_vehicle");
static BotTunable s_tun_marvin(bot_interact_marvin, "ap_interact_marvin");
static BotTunable s_tun_harvester(bot_interact_harvester, "ap_interact_harvester");
static BotTunable s_tun_replicator(bot_interact_replicator, "ap_interact_replicator");
static BotTunable s_tun_xp(bot_interact_xp_station, "ap_interact_xp_station");
static BotTunable s_tun_pylon(bot_interact_pylon, "ap_interact_pylon");
static BotTunable s_tun_drone(bot_interact_drone, "ap_interact_drone");
static BotTunable s_tun_jumppad(bot_interact_jumppad, "ap_interact_jumppad");
static BotTunable s_tun_search_dist(bot_interact_search_dist, "ap_interact_search_dist");
static BotTunable s_tun_vault_dist(bot_interact_vault_dist, "ap_interact_vault_dist");
static BotTunable s_tun_xp_dist(bot_interact_xp_dist, "ap_interact_xp_dist");
static BotTunable s_tun_arming(bot_interact_arming_dist, "ap_interact_arming_dist");

static constexpr int BOTINT_POOL_MAX = 256;     // per kind; the densest map lists tens
static constexpr int BOTINT_VISITED_MAX = 16;   // per bot per kind, ring buffer

static constexpr float BOTINT_NAV_TOL_2D = 9.842525f;    // 0.25 m, the path tolerance
static constexpr float BOTINT_NAV_TOL_3D = 196.850494f;  // 5 m, a 3D objective's radius
static constexpr float BOTINT_CONFIRM_GRACE = 2.0f;
static constexpr float BOTINT_CONFIRM_MIN = 2.0f;
static constexpr float BOTINT_HOLD_REARM = 0.25f;
static constexpr float BOTINT_PRESS_EVERY = 0.3f;
static constexpr float BOTINT_STALL = 12.0f;              // no path progress
static constexpr float BOTINT_TRAVEL_MAX = 90.0f;         // a vault can be 200 m away
static constexpr float BOTINT_DIRECT_FOR = 3.0f;          // path done, the spot still out of reach
static constexpr float BOTINT_PAUSED = 0.5f;              // a gap this long: the bot was busy
static constexpr float BOTINT_DRONE_HUNT = 7.0f;
static constexpr float BOTINT_DRONE_RECOVERY = 75.0f;
static constexpr float BOTINT_DRONE_LEAD_SPEED = 23622.0f; // 600 m/s, a rifle round
static constexpr float BOTINT_DRONE_FIRE_ANGLE = 2.0f;
static constexpr float BOTINT_JUMPPAD_REUSE = 1.0f;
static constexpr float BOTINT_JUMPPAD_SEARCH = 3.0f;
static constexpr float BOTINT_JUMPPAD_TRIP = 1968.5049f;  // 50 m, the saving that pays for the detour
static constexpr float BOTINT_VEHICLE_WATCH = 5.0f;
static constexpr float BOTINT_VEHICLE_STALL = 0.5f;
static constexpr int BOTINT_DRONE_PICK_MAX = 8;          // candidates whose line of sight is tested

enum BotInteractInput_t
{
	BOTINT_INPUT_HOLD = 0,   // hold the use input down
	BOTINT_INPUT_PRESS,      // tap it
	BOTINT_INPUT_MOVE,       // standing on the spot is the whole objective
	BOTINT_INPUT_COMBAT      // aim at a flying target and fire
};

enum BotInteractPhase_t
{
	BOTINT_PHASE_GOTO = 0,
	BOTINT_PHASE_USE
};

// Which convar squares the search.
enum BotInteractDistSource_t
{
	BOTINT_DIST_SEARCH = 0,
	BOTINT_DIST_VAULT,
	BOTINT_DIST_XP
};

// Conditions the whole action is gated on, besides its timer.
static constexpr unsigned char BOTINT_GATE_GROUND = 1 << 0;      // standing, on foot
static constexpr unsigned char BOTINT_GATE_NO_VEHICLE = 1 << 1;
static constexpr unsigned char BOTINT_GATE_NO_COMBAT = 1 << 2;
static constexpr unsigned char BOTINT_GATE_LEADER = 1 << 3;      // search around the team leader
static constexpr unsigned char BOTINT_GATE_NEXT_RING = 1 << 4;
static constexpr unsigned char BOTINT_GATE_THIS_RING = 1 << 5;

struct BotInteractKindDef_s
{
	const char*   m_pszKind;       // task queue kind
	const char*   m_pszDebug;      // objective name
	int           m_nType;         // BotObjectiveType_t
	int           m_nPriority;
	float         m_flQueryMin;
	float         m_flQueryMax;
	float         m_flQueryGate;   // first check of the match
	float         m_flArmSeconds;
	float         m_flSearchDistSq;
	float         m_flStartRadius;
	float         m_flHoldTime;
	float         m_flObjectiveRadius;
	int           m_nInput;
	int           m_nDistSource;
	bool          m_b3D;
	unsigned char m_nGates;
};

// Values are the engine's, read off each action's constructor and update.
static const BotInteractKindDef_s s_kindDefs[BOTINT_KIND_COUNT] =
{
	// survey beacon, enemy scan
	{ "survey", "Use Survey Beacon", BOTOBJ_USE_SURVEY_BEACON, 1,
		5.0f, 10.0f, 10.0f, 0.0f, 15500046.0f, 78.740196f, 8.0f, 0.0f,
		BOTINT_INPUT_HOLD, BOTINT_DIST_SEARCH, true,
		BOTINT_GATE_GROUND | BOTINT_GATE_THIS_RING },
	// survey beacon, next zone scan
	{ "survey", "Use Survey Beacon", BOTOBJ_USE_SURVEY_BEACON, 1,
		5.0f, 10.0f, 10.0f, 0.0f, 15500046.0f, 78.740196f, 8.0f, 0.0f,
		BOTINT_INPUT_HOLD, BOTINT_DIST_SEARCH, true,
		BOTINT_GATE_GROUND | BOTINT_GATE_THIS_RING },
	{ "pylon", "Use Charge Station", BOTOBJ_USE_CHARGE_STATION, 2,
		3.0f, 10.0f, 10.0f, 100.0f, 15500046.0f, 78.740196f, 8.0f, 0.0f,
		BOTINT_INPUT_HOLD, BOTINT_DIST_SEARCH, true,
		BOTINT_GATE_GROUND | BOTINT_GATE_LEADER | BOTINT_GATE_NEXT_RING },
	{ "xp", "Use XP Station", BOTOBJ_USE_XP_STATION, 2,
		3.0f, 10.0f, 10.0f, 100.0f, 3875011.5f, 78.740196f, 2.0f, 0.0f,
		BOTINT_INPUT_PRESS, BOTINT_DIST_XP, true,
		BOTINT_GATE_GROUND | BOTINT_GATE_LEADER | BOTINT_GATE_NEXT_RING },
	{ "harvest", "Use Harvester", BOTOBJ_USE_HARVESTER, 2,
		5.0f, 10.0f, 10.0f, 0.0f, 15500046.0f, 78.740196f, 2.0f, 0.0f,
		BOTINT_INPUT_PRESS, BOTINT_DIST_SEARCH, false,
		BOTINT_GATE_GROUND | BOTINT_GATE_NO_VEHICLE | BOTINT_GATE_NEXT_RING },
	// Its own objective shape: a hold, not the harvester's spam-press.
	{ "craft", "Use Replicator", BOTOBJ_USE_REPLICATOR, 1,
		5.0f, 10.0f, 10.0f, 0.0f, 15500046.0f, 78.740196f, 4.0f, 0.0f,
		BOTINT_INPUT_HOLD, BOTINT_DIST_SEARCH, true,
		BOTINT_GATE_GROUND | BOTINT_GATE_NO_VEHICLE | BOTINT_GATE_NEXT_RING },
	{ "vault", "Open Loot Vault", BOTOBJ_OPEN_LOOT_VAULT, 2,
		5.0f, 10.0f, 10.0f, 0.0f, 62000590.0f, 59.055145f, 5.0f, 0.0f,
		BOTINT_INPUT_HOLD, BOTINT_DIST_VAULT, false,
		BOTINT_GATE_GROUND | BOTINT_GATE_NEXT_RING },
	// No timer: checked on every think.
	{ "marvin", "Use Loot Marvin", BOTOBJ_USE_LOOT_MARVIN, 2,
		0.0f, 0.0f, 0.0f, 0.0f, 15500046.0f, 78.740196f, 4.0f, 0.0f,
		BOTINT_INPUT_HOLD, BOTINT_DIST_SEARCH, true,
		BOTINT_GATE_GROUND | BOTINT_GATE_NEXT_RING },
	{ "drone", "Take Down Flying Target", BOTOBJ_FLYING_TARGET, 2,
		5.0f, 10.0f, 10.0f, 0.0f, 15500046.0f, 0.0f, 0.0f, 0.0f,
		BOTINT_INPUT_COMBAT, BOTINT_DIST_SEARCH, false,
		BOTINT_GATE_GROUND | BOTINT_GATE_NO_COMBAT },
	{ "jumppad", "Move", BOTOBJ_USE_JUMP_PAD, 1,
		0.0f, 0.0f, 0.0f, 0.0f, 15500046.0f, BOTINT_NAV_TOL_3D, 0.0f, BOTINT_NAV_TOL_3D,
		BOTINT_INPUT_MOVE, BOTINT_DIST_SEARCH, false,
		BOTINT_GATE_GROUND },
	// The hold stays unset; the window below is how long an embark may take.
	{ "vehicle", "Hop On Vehicle", BOTOBJ_USE_VEHICLE, 1,
		5.0f, 10.0f, 10.0f, 0.0f, 15500046.0f, 118.11029f, 0.0f, 0.0f,
		BOTINT_INPUT_PRESS, BOTINT_DIST_SEARCH, false,
		BOTINT_GATE_GROUND | BOTINT_GATE_NEXT_RING }
};

struct BotInteractCandidate_s
{
	SDKEntityHandle m_hEnt;
	Vector3D        m_vecNav;
	Vector3D        m_vecAim;
};

struct BotInteractPool_s
{
	BotInteractCandidate_s m_ents[BOTINT_POOL_MAX];
	int  m_nCount;
	int  m_nGeneration;
	bool m_bFilled;
};

struct BotInteractKindState_s
{
	SDKEntityHandle m_hVisited[BOTINT_VISITED_MAX];
	int   m_nVisitedNext;
	float m_flNextQuery;
	float m_flNextSearch;      // jump pad: its own search cooldown
	float m_flLastStarted;     // jump pad: reuse cooldown
	float m_flInVehicleStart;
};

struct BotInteract_s
{
	int   m_nKind;
	int   m_nPhase;
	int   m_nStatus;
	float m_flStatusUntil;
	BotInteractCandidate_s m_target;
	int   m_nType;
	int   m_nPoolGeneration;
	float m_flStart;
	float m_flUseStart;
	float m_flLastTap;
	float m_flLastThink;
	float m_flRecovery;
	float m_flDirectSince;
	bool  m_bGoalSet;
	bool  m_bUsing;
	bool  m_bTrigger;
	bool  m_bEligible[BOTINT_KIND_COUNT];
	BotInteractKindState_s m_kinds[BOTINT_KIND_COUNT];
};

static BotInteractPool_s s_pools[BOTINT_KIND_COUNT];
static BotInteract_s s_state[MAX_PLAYERS];
static float s_flArmStart = 0.0f;
static Vector3D s_vecNextRing(0.0f, 0.0f, 0.0f);
static float s_flNextRingRadius = 0.0f;
static bool s_bEjectStubLogged = false;

static int BotInteract_SlotOf(const CPlayer* pPlayer)
{
	if (!pPlayer)
		return -1;
	const int nSlot = static_cast<int>(pPlayer->GetEdict()) - 1;
	return (nSlot >= 0 && nSlot < MAX_PLAYERS) ? nSlot : -1;
}

static float BotInteract_Roll(const float flMin, const float flMax)
{
	if (flMax <= flMin)
		return flMin;
	return flMin + (flMax - flMin) * (static_cast<float>(rand() % 1000) / 1000.0f);
}

static void BotInteract_Log(const char* pszKind, const char* pszEvent)
{
	if (!bot_interact_log.GetBool())
		return;
	Msg(eDLL_T::SERVER, "[BOT-INT] %s %s\n", pszKind, pszEvent);
}

//-----------------------------------------------------------------------------
// Purpose: the convar each kind answers to
//-----------------------------------------------------------------------------
static bool BotInteract_KindEnabled(const int nKind)
{
	if (!s_tun_enable.GetBool())
		return false;

	switch (nKind)
	{
	case BOTINT_SURVEY_ENEMY:
	case BOTINT_SURVEY_NEXTZONE:
		return s_tun_beacon.GetBool();
	case BOTINT_CHARGE_PYLON:
		return s_tun_pylon.GetBool();
	case BOTINT_XP_STATION:
		return s_tun_xp.GetBool();
	case BOTINT_HARVESTER:
		return s_tun_harvester.GetBool();
	case BOTINT_REPLICATOR:
		return s_tun_replicator.GetBool();
	case BOTINT_LOOT_VAULT:
		return s_tun_vault.GetBool();
	case BOTINT_MARVIN:
		return s_tun_marvin.GetBool();
	case BOTINT_LOOT_DRONE:
		return s_tun_drone.GetBool();
	case BOTINT_JUMP_PAD:
		return s_tun_jumppad.GetBool();
	case BOTINT_VEHICLE:
		return s_tun_vehicle.GetBool();
	default:
		return false;
	}
}

static float BotInteract_SearchDistSq(const BotInteractKindDef_s& def)
{
	switch (def.m_nDistSource)
	{
	case BOTINT_DIST_VAULT:
		return s_tun_vault_dist.GetFloat();
	case BOTINT_DIST_XP:
		return s_tun_xp_dist.GetFloat();
	default:
		return s_tun_search_dist.GetFloat();
	}
}

static int BotInteract_KindFromName(const char* pszKind)
{
	if (!pszKind || !pszKind[0])
		return -1;
	for (int i = 0; i < BOTINT_KIND_COUNT; ++i)
	{
		if (strcmp(pszKind, s_kindDefs[i].m_pszKind) == 0)
			return i;
	}
	return -1;
}

//-----------------------------------------------------------------------------
// Purpose: resets
//-----------------------------------------------------------------------------
static void BotInteract_ClearSlot(BotInteract_s& st)
{
	st = BotInteract_s();
	st.m_nKind = -1;
	st.m_nType = -1;
	for (int i = 0; i < BOTINT_KIND_COUNT; ++i)
		st.m_bEligible[i] = true;
}

void BotInteract_Reset(const int nSlot)
{
	if (nSlot < 0 || nSlot >= MAX_PLAYERS)
		return;
	BotInteract_ClearSlot(s_state[nSlot]);
}

void BotInteract_ResetAll(void)
{
	for (int i = 0; i < MAX_PLAYERS; ++i)
		BotInteract_ClearSlot(s_state[i]);
	for (int k = 0; k < BOTINT_KIND_COUNT; ++k)
	{
		s_pools[k].m_nCount = 0;
		s_pools[k].m_nGeneration = 0;
		s_pools[k].m_bFilled = false;
	}
	s_flArmStart = 0.0f;
	s_vecNextRing.Init(0.0f, 0.0f, 0.0f);
	s_flNextRingRadius = 0.0f;
	s_bEjectStubLogged = false;
}

//-----------------------------------------------------------------------------
// Purpose: the script's candidate pool
//-----------------------------------------------------------------------------
void BotInteract_ClearPool(const int nKind)
{
	if (nKind < 0 || nKind >= BOTINT_KIND_COUNT)
		return;
	BotInteractPool_s& pool = s_pools[nKind];
	pool.m_nCount = 0;
	++pool.m_nGeneration;
}

void BotInteract_AddCandidate(const int nKind, CBaseEntity* pEnt, const Vector3D& vecNav, const Vector3D& vecAim)
{
	if (nKind < 0 || nKind >= BOTINT_KIND_COUNT || !pEnt)
		return;
	if (!IsFinite(vecNav.x) || !IsFinite(vecNav.y) || !IsFinite(vecNav.z)
		|| !IsFinite(vecAim.x) || !IsFinite(vecAim.y) || !IsFinite(vecAim.z))
	{
		return;
	}

	BotInteractPool_s& pool = s_pools[nKind];
	if (pool.m_nCount >= BOTINT_POOL_MAX)
	{
		static bool s_bWarned[BOTINT_KIND_COUNT] = {};
		if (!s_bWarned[nKind])
		{
			s_bWarned[nKind] = true;
			Warning(eDLL_T::SERVER, "[BOT-INT] %s pool full (%d), later candidates dropped\n",
				s_kindDefs[nKind].m_pszKind, BOTINT_POOL_MAX);
		}
		return;
	}

	const SDKEntityHandle h = SDKEntityState_GetHandle(pEnt);
	if (!h.IsValid())
		return;

	BotInteractCandidate_s& c = pool.m_ents[pool.m_nCount];
	c.m_hEnt = h;
	c.m_vecNav = vecNav;
	c.m_vecAim = vecAim;
	++pool.m_nCount;
	pool.m_bFilled = true;
}

int BotInteract_GetPoolCount(const int nKind)
{
	if (nKind < 0 || nKind >= BOTINT_KIND_COUNT)
		return 0;
	return s_pools[nKind].m_nCount;
}

static bool BotInteract_InPool(const int nKind, const SDKEntityHandle h)
{
	const BotInteractPool_s& pool = s_pools[nKind];
	for (int i = 0; i < pool.m_nCount; ++i)
	{
		if (pool.m_ents[i].m_hEnt == h)
			return true;
	}
	return false;
}

void BotInteract_SetNextRing(const Vector3D& vecCenter, const float flRadius)
{
	if (!IsFinite(vecCenter.x) || !IsFinite(vecCenter.y) || !IsFinite(vecCenter.z) || !IsFinite(flRadius))
		return;
	s_vecNextRing = vecCenter;
	s_flNextRingRadius = Max(flRadius, 0.0f);
}

//-----------------------------------------------------------------------------
// Purpose: gates
//-----------------------------------------------------------------------------
static bool BotInteract_OnGround(const CPlayer* pPlayer)
{
	// A move parent is a zipline, a vehicle seat or a climb: not a spot to stop.
	return (pPlayer->GetFlags() & FL_ONGROUND) != 0 && !pPlayer->Diag_HasMoveParent();
}

static bool BotInteract_InRing(const Vector3D& pos, const Vector3D& vecCenter, const float flRadius)
{
	if (flRadius <= 0.0f)
		return true;
	const float dx = pos.x - vecCenter.x;
	const float dy = pos.y - vecCenter.y;
	return (dx * dx + dy * dy) <= flRadius * flRadius;
}

// The moving kinds are gated on the ring the map closes toward; the two beacon
// kinds on the ring the bot stands in now.
static bool BotInteract_RingOk(const int nKind, const Vector3D& pos)
{
	const BotInteractKindDef_s& def = s_kindDefs[nKind];
	if ((def.m_nGates & BOTINT_GATE_NEXT_RING) != 0)
		return BotInteract_InRing(pos, s_vecNextRing, s_flNextRingRadius);
	if ((def.m_nGates & BOTINT_GATE_THIS_RING) != 0)
	{
		Vector3D vecCenter;
		float flRadius = 0.0f;
		if (!BotBrain_GetRing(vecCenter, flRadius))
			return true;
		return BotInteract_InRing(pos, vecCenter, flRadius);
	}
	return true;
}

static bool BotInteract_GatesOk(CPlayer* pPlayer, const int nKind, const bool bTravelling = false)
{
	const BotInteractKindDef_s& def = s_kindDefs[nKind];
	if (!bTravelling && (def.m_nGates & BOTINT_GATE_GROUND) != 0 && !BotInteract_OnGround(pPlayer))
		return false;
	if ((def.m_nGates & BOTINT_GATE_NO_VEHICLE) != 0 && HoverVehicle_PlayerVehicleHandle(pPlayer) >= 0)
		return false;
	if ((def.m_nGates & BOTINT_GATE_NO_COMBAT) != 0 && BotCombat_IsInCombat(pPlayer))
		return false;
	return true;
}

//-----------------------------------------------------------------------------
// Purpose: the visited list, one per bot per kind
//-----------------------------------------------------------------------------
static bool BotInteract_IsVisited(const BotInteractKindState_s& ks, const SDKEntityHandle h)
{
	for (int i = 0; i < BOTINT_VISITED_MAX; ++i)
	{
		if (ks.m_hVisited[i] == h)
			return true;
	}
	return false;
}

static void BotInteract_MarkVisited(BotInteractKindState_s& ks, const SDKEntityHandle h)
{
	if (!h.IsValid() || BotInteract_IsVisited(ks, h))
		return;
	ks.m_hVisited[ks.m_nVisitedNext] = h;
	ks.m_nVisitedNext = (ks.m_nVisitedNext + 1) % BOTINT_VISITED_MAX;
}

//-----------------------------------------------------------------------------
// Purpose: picking a candidate
//-----------------------------------------------------------------------------
// Pylons and XP stations are searched around the team leader: a squad goes to
// them together, not one bot at a time from wherever it happens to stand.
static Vector3D BotInteract_SearchAnchor(CPlayer* pPlayer, const int nKind)
{
	if ((s_kindDefs[nKind].m_nGates & BOTINT_GATE_LEADER) != 0)
	{
		Vector3D vecLeader(0.0f, 0.0f, 0.0f);
		if (BotTasks_GetLeaderPos(pPlayer, vecLeader))
			return vecLeader;
	}
	return pPlayer->Diag_AbsOrigin();
}

// Another bot's action already holds this candidate: two bots walking to the
// same pylon is a wasted trip for one of them. The claim lives with the running
// actions, so it is exact and costs nothing per tick.
static bool BotInteract_ClaimedByOther(const int nSlot, const int nKind, const SDKEntityHandle h)
{
	for (int i = 0; i < MAX_PLAYERS; ++i)
	{
		if (i == nSlot)
			continue;
		const BotInteract_s& other = s_state[i];
		if (other.m_nKind != nKind)
			continue;
		if (other.m_target.m_hEnt == h)
			return true;
	}
	return false;
}

static bool BotInteract_Pick(CPlayer* pPlayer, const int nKind, BotInteractCandidate_s& out, Vector3D& vecPush)
{
	const BotInteractKindDef_s& def = s_kindDefs[nKind];
	const BotInteractPool_s& pool = s_pools[nKind];
	const int nSlot = BotInteract_SlotOf(pPlayer);
	if (nSlot < 0)
		return false;
	const BotInteractKindState_s& ks = s_state[nSlot].m_kinds[nKind];

	const Vector3D anchor = BotInteract_SearchAnchor(pPlayer, nKind);
	float flBest = BotInteract_SearchDistSq(def);
	bool bFound = false;

	for (int i = 0; i < pool.m_nCount; ++i)
	{
		const BotInteractCandidate_s& c = pool.m_ents[i];
		if (BotInteract_IsVisited(ks, c.m_hEnt))
			continue;
		CBaseEntity* const pEnt = reinterpret_cast<CBaseEntity*>(SDKEntityState_Resolve(c.m_hEnt, ESide::Server));
		if (!pEnt)
			continue;
		const float d = (c.m_vecNav - anchor).LengthSqr();
		if (!IsFinite(d) || d > flBest)
			continue;
		if (!BotInteract_RingOk(nKind, c.m_vecNav))
			continue;
		if (BotInteract_ClaimedByOther(nSlot, nKind, c.m_hEnt))
			continue;
		flBest = d;
		out = c;
		vecPush = c.m_vecAim;
		bFound = true;
	}
	return bFound;
}

// A drone moves, so its position comes from the entity, and only a drone the
// bot can see from its eye is worth an objective. A drone behind cover is
// marked so it is not tested again and again.
static bool BotInteract_PickDrone(CPlayer* pPlayer, BotInteractCandidate_s& out, Vector3D& vecPush)
{
	const BotInteractPool_s& pool = s_pools[BOTINT_LOOT_DRONE];
	const int nSlot = BotInteract_SlotOf(pPlayer);
	if (nSlot < 0)
		return false;
	BotInteractKindState_s& ks = s_state[nSlot].m_kinds[BOTINT_LOOT_DRONE];

	Vector3D eye;
	if (!pPlayer->EyePosition(&eye))
		return false;

	const Vector3D& org = pPlayer->Diag_AbsOrigin();
	float flBest = BotInteract_SearchDistSq(s_kindDefs[BOTINT_LOOT_DRONE]);
	int nTested = 0;
	bool bFound = false;

	for (int i = 0; i < pool.m_nCount; ++i)
	{
		const BotInteractCandidate_s& c = pool.m_ents[i];
		if (BotInteract_IsVisited(ks, c.m_hEnt))
			continue;
		CBaseEntity* const pEnt = reinterpret_cast<CBaseEntity*>(SDKEntityState_Resolve(c.m_hEnt, ESide::Server));
		if (!pEnt)
			continue;
		const Vector3D pos = pEnt->Diag_AbsOrigin();
		const float d = (pos - org).LengthSqr();
		if (!IsFinite(d) || d > flBest)
			continue;
		if (nTested >= BOTINT_DRONE_PICK_MAX)
			break;
		++nTested;
		if (BotInteract_ClaimedByOther(nSlot, BOTINT_LOOT_DRONE, c.m_hEnt))
			continue;
		if (!BotCombat_SightLineClear(eye, pos))
		{
			BotInteract_MarkVisited(ks, c.m_hEnt);
			continue;
		}
		flBest = d;
		out = c;
		vecPush = pos;
		bFound = true;
	}
	return bFound;
}

//-----------------------------------------------------------------------------
// Purpose: objective lifecycle
//-----------------------------------------------------------------------------
static bool BotInteract_IsCurrentKind(CPlayer* pPlayer, const int nKind, const int nType)
{
	if (nKind < 0 || BotTasks_GetCurrentType(pPlayer) != nType)
		return false;
	return strcmp(BotTasks_GetObjectiveKind(pPlayer), s_kindDefs[nKind].m_pszKind) == 0;
}

static void BotInteract_Finish(CPlayer* pPlayer, const int nSlot, BotInteract_s& st, const bool bSuccess,
	const bool bBurn, const char* pszEvent)
{
	const int nKind = st.m_nKind;
	if (nKind >= 0 && bBurn)
		BotInteract_MarkVisited(st.m_kinds[nKind], st.m_target.m_hEnt);

	if (st.m_bTrigger)
		BotCmd_DriveTrigger(pPlayer, false);
	BotBrain_ClearGoal(pPlayer);
	BotCmd_DriveStop(pPlayer);
	// Only the objective this action owns may be completed: a preempted one is
	// someone else's slot by now.
	if (nKind >= 0 && BotInteract_IsCurrentKind(pPlayer, nKind, st.m_nType))
		BotTasks_SetDone(pPlayer, bSuccess);

	if (nKind >= 0 && bot_interact_log.GetBool())
		Msg(eDLL_T::SERVER, "[BOT-INT] slot=%d %s %s\n", nSlot, s_kindDefs[nKind].m_pszKind, pszEvent);

	st.m_nStatus = bSuccess ? 3 : 4;
	st.m_flStatusUntil = gpGlobals ? gpGlobals->curTime + 2.0f : 0.0f;
	st.m_nKind = -1;
	st.m_nType = -1;
	st.m_bGoalSet = false;
	st.m_bUsing = false;
	st.m_bTrigger = false;
	st.m_flDirectSince = 0.0f;
}

static void BotInteract_Begin(BotInteract_s& st, const int nKind, const BotInteractCandidate_s& cand,
	const float flNow)
{
	st.m_nKind = nKind;
	st.m_nType = s_kindDefs[nKind].m_nType;
	st.m_target = cand;
	st.m_nPhase = BOTINT_PHASE_GOTO;
	st.m_nPoolGeneration = s_pools[nKind].m_nGeneration;
	st.m_flStart = flNow;
	st.m_flLastThink = flNow;
	st.m_flUseStart = 0.0f;
	st.m_flLastTap = 0.0f;
	st.m_flRecovery = 0.0f;
	st.m_flDirectSince = 0.0f;
	st.m_bGoalSet = false;
	st.m_bUsing = false;
	st.m_bTrigger = false;
	st.m_nStatus = 1;
}

// Takes over an objective of ours that is already running: the queue admitted
// one that had been parked, or the script pushed it.
static bool BotInteract_Adopt(CPlayer* pPlayer, const int nSlot, BotInteract_s& st, const float flNow)
{
	const int nType = BotTasks_GetCurrentType(pPlayer);
	if (nType < 0)
		return false;

	const int nKind = BotInteract_KindFromName(BotTasks_GetObjectiveKind(pPlayer));
	if (nKind < 0 || s_kindDefs[nKind].m_nType != nType)
		return false;
	if (!BotInteract_KindEnabled(nKind) || !st.m_bEligible[nKind])
		return false;

	Vector3D vecPos(0.0f, 0.0f, 0.0f);
	if (!BotTasks_GetObjectivePos(pPlayer, vecPos))
		return false;

	const BotInteractPool_s& pool = s_pools[nKind];
	float flBest = 200.0f * 200.0f;
	int nBest = -1;
	for (int i = 0; i < pool.m_nCount; ++i)
	{
		const float d = (pool.m_ents[i].m_vecAim - vecPos).LengthSqr();
		if (!IsFinite(d) || d > flBest)
			continue;
		flBest = d;
		nBest = i;
	}
	if (nBest < 0)
		return false;

	BotInteract_Begin(st, nKind, pool.m_ents[nBest], flNow);
	if (bot_interact_log.GetBool())
		Msg(eDLL_T::SERVER, "[BOT-INT] slot=%d %s adopted\n", nSlot, s_kindDefs[nKind].m_pszKind);
	return true;
}

//-----------------------------------------------------------------------------
// Purpose: one action's turn: timer, gates, candidate, objective
//-----------------------------------------------------------------------------
static bool BotInteract_TryStart(CPlayer* pPlayer, const int nSlot, BotInteract_s& st, const int nKind,
	const float flNow)
{
	const BotInteractKindDef_s& def = s_kindDefs[nKind];
	BotInteractKindState_s& ks = st.m_kinds[nKind];

	if (!BotInteract_KindEnabled(nKind))
		return false;

	// Charge pylons and XP stations are ignored for the first 100 s of a match.
	if (def.m_flArmSeconds > 0.0f && (flNow - s_flArmStart) < s_tun_arming.GetFloat())
		return false;

	if (def.m_nInput == BOTINT_INPUT_MOVE)
	{
		// A pad is looked for on its own cooldown, and never twice inside a second.
		if (flNow < ks.m_flNextSearch || (flNow - ks.m_flLastStarted) < BOTINT_JUMPPAD_REUSE)
			return false;
	}
	else
	{
		if (ks.m_flNextQuery <= 0.0f)
			ks.m_flNextQuery = flNow + def.m_flQueryGate;
		if (flNow < ks.m_flNextQuery)
			return false;
		ks.m_flNextQuery = flNow + BotInteract_Roll(def.m_flQueryMin, def.m_flQueryMax);
	}

	if (!st.m_bEligible[nKind] || !BotInteract_GatesOk(pPlayer, nKind))
		return false;
	if (BotTasks_InFlight(pPlayer, def.m_nType))
		return false;

	BotInteractCandidate_s cand;
	Vector3D vecPush(0.0f, 0.0f, 0.0f);
	if (def.m_nInput == BOTINT_INPUT_COMBAT)
	{
		if (!BotInteract_PickDrone(pPlayer, cand, vecPush))
			return false;
	}
	else if (!BotInteract_Pick(pPlayer, nKind, cand, vecPush))
	{
		return false;
	}

	// A pad is a pathing aid: it only pays when both ends of the trip are far
	// apart and walking to it saves the margin.
	if (def.m_nInput == BOTINT_INPUT_MOVE)
	{
		if (BotTasks_GetCurrentType(pPlayer) >= 0)
			return false;
		Vector3D vecObjective(0.0f, 0.0f, 0.0f);
		if (!BotTasks_GetObjectivePos(pPlayer, vecObjective))
			return false;
		const Vector3D& org = pPlayer->Diag_AbsOrigin();
		const float flToObjective = (vecObjective - org).Length();
		const float flToPad = (cand.m_vecNav - org).Length();
		if (flToObjective < BOTINT_JUMPPAD_TRIP)
			return false;
		if ((cand.m_vecNav - vecObjective).Length() < BOTINT_JUMPPAD_TRIP)
			return false;
		if ((flToPad + BOTINT_JUMPPAD_TRIP) > flToObjective)
			return false;
		ks.m_flNextSearch = flNow + BOTINT_JUMPPAD_SEARCH;
	}

	if (!BotTasks_PushInteract(pPlayer, def.m_pszKind, def.m_nPriority, def.m_nType, vecPush,
			def.m_flObjectiveRadius))
	{
		return false;
	}

	// The queue decided: the objective may be parked behind something better, in
	// which case the action waits for the objective to become the running one.
	if (!BotInteract_IsCurrentKind(pPlayer, nKind, def.m_nType))
	{
		BotInteract_Log(def.m_pszKind, "queued");
		return false;
	}

	if (def.m_nInput == BOTINT_INPUT_MOVE)
		ks.m_flLastStarted = flNow;
	BotInteract_Begin(st, nKind, cand, flNow);
	if (bot_interact_log.GetBool())
	{
		Msg(eDLL_T::SERVER, "[BOT-INT] slot=%d %s objective '%s'\n",
			nSlot, def.m_pszKind, def.m_pszDebug);
	}
	return true;
}

//-----------------------------------------------------------------------------
// Purpose: the flying target
//-----------------------------------------------------------------------------
static float BotInteract_AimError(CPlayer* pPlayer, const Vector3D& vecAim)
{
	Vector3D eye;
	QAngle ang;
	if (!pPlayer->EyePosition(&eye) || !pPlayer->EyeAngles(&ang))
		return 180.0f;
	Vector3D fwd;
	AngleVectors(ang, &fwd);
	Vector3D d = vecAim - eye;
	const float flDist = d.Length();
	if (flDist < 1.0f)
		return 0.0f;
	d *= 1.0f / flDist;
	return RAD2DEG(acosf(Clamp(d.Dot(fwd), -1.0f, 1.0f)));
}

static bool BotInteract_DriveCombat(CPlayer* pPlayer, const int nSlot, BotInteract_s& st, const float flNow)
{
	CBaseEntity* const pTarget = reinterpret_cast<CBaseEntity*>(
		SDKEntityState_Resolve(st.m_target.m_hEnt, ESide::Server));
	if (!pTarget)
	{
		BotInteract_Finish(pPlayer, nSlot, st, true, false, "target down");
		return false;
	}

	Vector3D eye;
	if (!pPlayer->EyePosition(&eye))
	{
		BotInteract_Finish(pPlayer, nSlot, st, false, false, "no eye");
		return false;
	}

	const Vector3D org = pTarget->Diag_AbsOrigin();
	const bool bLos = BotCombat_SightLineClear(eye, org);
	if (bLos)
		st.m_flRecovery = 0.0f;
	else if (st.m_flRecovery <= 0.0f)
	{
		// Out of sight: keep the objective and look for it again, on the longer
		// budget the engine allows a target that flew off.
		st.m_flRecovery = flNow;
	}

	const float flSince = (st.m_flRecovery > 0.0f) ? st.m_flRecovery : st.m_flStart;
	const float flBudget = (st.m_flRecovery > 0.0f) ? BOTINT_DRONE_RECOVERY : BOTINT_DRONE_HUNT;
	if ((flNow - flSince) > flBudget)
	{
		BotInteract_Finish(pPlayer, nSlot, st, false, true, "drone out of reach");
		return false;
	}

	BotCmd_DriveStop(pPlayer);
	if (!bLos)
	{
		if (st.m_bTrigger)
		{
			st.m_bTrigger = false;
			BotCmd_DriveTrigger(pPlayer, false);
		}
		BotBrain_LookAt(pPlayer, org, 0.5f);
		return true;
	}

	// Lead the shot from its velocity.
	Vector3D vecAim = org;
	const float flDist = (org - eye).Length();
	if (flDist > 1.0f)
	{
		const Vector3D vel = pTarget->Diag_AbsVelocity();
		const float flLead = flDist / BOTINT_DRONE_LEAD_SPEED;
		vecAim.x += vel.x * flLead;
		vecAim.y += vel.y * flLead;
		vecAim.z += vel.z * flLead;
	}

	BotCmd_DriveFacePoint(pPlayer, vecAim);
	const bool bFire = BotInteract_AimError(pPlayer, vecAim) <= BOTINT_DRONE_FIRE_ANGLE;
	if (bFire != st.m_bTrigger)
	{
		st.m_bTrigger = bFire;
		BotCmd_DriveTrigger(pPlayer, bFire);
		if (bFire)
			BotInteract_Log("drone", "firing");
	}
	return true;
}

//-----------------------------------------------------------------------------
// Purpose: the approach and the use
//-----------------------------------------------------------------------------
static bool BotInteract_Drive(CPlayer* pPlayer, const int nSlot, BotInteract_s& st, const float flNow)
{
	const int nKind = st.m_nKind;
	const BotInteractKindDef_s& def = s_kindDefs[nKind];

	// Time the bot spent doing something else does not count against the trip.
	if (st.m_flLastThink > 0.0f && flNow - st.m_flLastThink > BOTINT_PAUSED)
	{
		st.m_flStart += flNow - st.m_flLastThink;
		st.m_bGoalSet = false;
	}
	st.m_flLastThink = flNow;

	CBaseEntity* const pEnt = reinterpret_cast<CBaseEntity*>(
		SDKEntityState_Resolve(st.m_target.m_hEnt, ESide::Server));

	// The entity going away is the use landing, for the kinds that consume it.
	if (!pEnt)
	{
		BotInteract_Finish(pPlayer, nSlot, st, true, false, "gone");
		return false;
	}

	if (def.m_nInput == BOTINT_INPUT_COMBAT)
		return BotInteract_DriveCombat(pPlayer, nSlot, st, flNow);

	if (st.m_nPhase == BOTINT_PHASE_USE)
	{
		// A refreshed pool that no longer lists the entity says the script sees
		// it used up; so does a veto that arrives while the bot is pressing.
		const BotInteractPool_s& pool = s_pools[nKind];
		if (pool.m_nGeneration != st.m_nPoolGeneration)
		{
			if (!BotInteract_InPool(nKind, st.m_target.m_hEnt))
			{
				BotInteract_Finish(pPlayer, nSlot, st, true, false, "used");
				return false;
			}
			st.m_nPoolGeneration = pool.m_nGeneration;
		}
		if (!st.m_bEligible[nKind])
		{
			BotInteract_Finish(pPlayer, nSlot, st, true, false, "used");
			return false;
		}
		if (nKind == BOTINT_VEHICLE && HoverVehicle_PlayerVehicleHandle(pPlayer) >= 0)
		{
			BotInteract_Finish(pPlayer, nSlot, st, true, false, "seated");
			return false;
		}
	}
	else
	{
		if (!BotInteract_GatesOk(pPlayer, nKind, true))
		{
			BotInteract_Finish(pPlayer, nSlot, st, false, false, "gate lost");
			return false;
		}
		if (!BotInteract_RingOk(nKind, st.m_target.m_vecNav))
		{
			BotInteract_Finish(pPlayer, nSlot, st, false, false, "ring left");
			return false;
		}
		if ((flNow - st.m_flStart) > BOTINT_TRAVEL_MAX
			|| BotNav_SecondsWithoutProgress(nSlot) > BOTINT_STALL)
		{
			BotInteract_Finish(pPlayer, nSlot, st, false, true, "could not reach");
			return false;
		}
	}

	// Arrived: the stand point is inside the start radius of the objective.
	const Vector3D& org = pPlayer->Diag_AbsOrigin();
	const float dx = org.x - st.m_target.m_vecNav.x;
	const float dy = org.y - st.m_target.m_vecNav.y;
	const float dz = org.z - st.m_target.m_vecNav.z;
	const float flDist = def.m_b3D ? sqrtf(dx * dx + dy * dy + dz * dz) : sqrtf(dx * dx + dy * dy);
	const float flStartRadius = def.m_flStartRadius + BOTINT_NAV_TOL_2D;

	if (st.m_nPhase == BOTINT_PHASE_GOTO)
	{
		if (flDist > flStartRadius)
		{
			// Walk to the spot the use prompt lands at, not the entity's origin.
			if (!st.m_bGoalSet)
			{
				if (!BotBrain_SetGoal(pPlayer, st.m_target.m_vecNav, Max(def.m_flStartRadius, 1.0f), 0))
				{
					BotInteract_Finish(pPlayer, nSlot, st, false, true, "no path");
					return false;
				}
				st.m_bGoalSet = true;
				if (bot_interact_log.GetBool())
				{
					Msg(eDLL_T::SERVER, "[BOT-INT] slot=%d %s going dist=%.0f\n",
						nSlot, def.m_pszKind, flDist);
				}
			}
			if (BotBrain_GetGoalState(pPlayer) == 3)
			{
				BotInteract_Finish(pPlayer, nSlot, st, false, true, "goal failed");
				return false;
			}
			// The path ends where the mesh does, which can be short of the spot
			// the use prompt needs: walk the last stretch straight in.
			if (BotBrain_GetGoalState(pPlayer) == 2)
			{
				if (st.m_flDirectSince <= 0.0f)
					st.m_flDirectSince = flNow;
				if ((flNow - st.m_flDirectSince) > BOTINT_DIRECT_FOR)
				{
					BotInteract_Finish(pPlayer, nSlot, st, false, true, "out of reach");
					return false;
				}
				BotCmd_DriveMoveTo(pPlayer, st.m_target.m_vecNav, 1.0f, false);
				return true;
			}
			return false;
		}

		// A jump pad is walked onto, and that is the whole objective.
		if (def.m_nInput == BOTINT_INPUT_MOVE)
		{
			BotInteract_Finish(pPlayer, nSlot, st, true, false, "reached");
			return false;
		}

		// Arrived mid-hop: land before the use.
		if ((def.m_nGates & BOTINT_GATE_GROUND) != 0 && !BotInteract_OnGround(pPlayer))
		{
			BotCmd_DriveStop(pPlayer);
			return true;
		}

		st.m_nPhase = BOTINT_PHASE_USE;
		st.m_flUseStart = flNow;
		st.m_flLastTap = 0.0f;
		st.m_flDirectSince = 0.0f;
		st.m_bUsing = true;
		st.m_nStatus = 2;
		BotBrain_ClearGoal(pPlayer);
		BotCmd_DriveStop(pPlayer);
		st.m_bGoalSet = false;
		if (bot_interact_log.GetBool())
			Msg(eDLL_T::SERVER, "[BOT-INT] slot=%d %s using dist=%.0f\n", nSlot, def.m_pszKind, flDist);
	}

	BotCmd_DriveStop(pPlayer);
	BotBrain_LookAt(pPlayer, st.m_target.m_vecAim, 0.5f);

	if (def.m_nInput == BOTINT_INPUT_PRESS)
	{
		if ((flNow - st.m_flLastTap) >= BOTINT_PRESS_EVERY)
		{
			st.m_flLastTap = flNow;
			BotCmd_DrivePressButtons(pPlayer, IN_USE);
		}
	}
	else
	{
		// Held, not tapped: an extended use prompt counts the time input is down.
		BotCmd_DriveHoldButtons(pPlayer, IN_USE, BOTINT_HOLD_REARM);
	}

	const float flWindow = Max(def.m_flHoldTime, BOTINT_CONFIRM_MIN) + BOTINT_CONFIRM_GRACE;
	if ((flNow - st.m_flUseStart) > flWindow)
	{
		BotInteract_Finish(pPlayer, nSlot, st, false, true, "use did nothing");
		return false;
	}
	return true;
}

//-----------------------------------------------------------------------------
// Purpose: a bot riding a vehicle
//-----------------------------------------------------------------------------
static void BotInteract_VehicleWatch(CPlayer* pPlayer, const int nSlot, BotInteract_s& st, const float flNow)
{
	BotInteractKindState_s& ks = st.m_kinds[BOTINT_VEHICLE];
	if (HoverVehicle_PlayerVehicleHandle(pPlayer) < 0)
	{
		ks.m_flInVehicleStart = 0.0f;
		return;
	}
	if (ks.m_flInVehicleStart <= 0.0f)
	{
		ks.m_flInVehicleStart = flNow;
		return;
	}
	if ((flNow - ks.m_flInVehicleStart) < BOTINT_VEHICLE_WATCH || s_bEjectStubLogged)
		return;
	if (!BotNav_HasPath(nSlot) || BotNav_SecondsWithoutProgress(nSlot) < BOTINT_VEHICLE_STALL)
		return;
	s_bEjectStubLogged = true;
	Warning(eDLL_T::SERVER, "[BOT-STUB] nothing drives a hover vehicle yet, the stall eject is not wired\n");
}

//-----------------------------------------------------------------------------
// Purpose: the per-tick action set
//-----------------------------------------------------------------------------
bool BotInteract_Think(CPlayer* pPlayer)
{
	const int nSlot = BotInteract_SlotOf(pPlayer);
	if (nSlot < 0 || !gpGlobals)
		return false;

	const float flNow = gpGlobals->curTime;
	if (s_flArmStart <= 0.0f)
		s_flArmStart = flNow;

	BotInteract_s& st = s_state[nSlot];

	if (st.m_nKind >= 0)
	{
		if (!BotInteract_IsCurrentKind(pPlayer, st.m_nKind, st.m_nType))
		{
			// Preempted: the objective goes back to the queue and resumes here.
			if (!BotTasks_InFlight(pPlayer, st.m_nType))
			{
				BotInteract_Log(s_kindDefs[st.m_nKind].m_pszKind, "dropped");
				st.m_nKind = -1;
				st.m_nType = -1;
				st.m_nStatus = 0;
				st.m_bGoalSet = false;
				st.m_bUsing = false;
			}
			return false;
		}
		return BotInteract_Drive(pPlayer, nSlot, st, flNow);
	}

	if (st.m_nStatus != 0 && flNow >= st.m_flStatusUntil)
		st.m_nStatus = 0;

	if (!s_tun_enable.GetBool())
		return false;

	BotInteract_VehicleWatch(pPlayer, nSlot, st, flNow);

	if (BotInteract_Adopt(pPlayer, nSlot, st, flNow))
		return BotInteract_Drive(pPlayer, nSlot, st, flNow);

	// A secondary objective is running: the queue already picked what the bot
	// does, and every action would only be parked behind it.
	if (BotTasks_GetCurrentType(pPlayer) >= 0)
		return false;

	for (int k = 0; k < BOTINT_KIND_COUNT; ++k)
	{
		if (BotInteract_TryStart(pPlayer, nSlot, st, k, flNow))
			return BotInteract_Drive(pPlayer, nSlot, st, flNow);
	}
	return false;
}

//-----------------------------------------------------------------------------
// Purpose: script accessors
//-----------------------------------------------------------------------------
void BotInteract_SetEligible(CPlayer* pPlayer, const int nKind, const bool bEligible)
{
	const int nSlot = BotInteract_SlotOf(pPlayer);
	if (nSlot < 0 || nKind < 0 || nKind >= BOTINT_KIND_COUNT)
		return;
	s_state[nSlot].m_bEligible[nKind] = bEligible;
}

int BotInteract_GetStatus(CPlayer* pPlayer)
{
	const int nSlot = BotInteract_SlotOf(pPlayer);
	if (nSlot < 0)
		return -1;
	return s_state[nSlot].m_nStatus;
}

int BotInteract_GetKind(CPlayer* pPlayer)
{
	const int nSlot = BotInteract_SlotOf(pPlayer);
	if (nSlot < 0 || s_state[nSlot].m_nStatus == 0)
		return -1;
	return s_state[nSlot].m_nKind;
}

CBaseEntity* BotInteract_GetTarget(CPlayer* pPlayer)
{
	const int nSlot = BotInteract_SlotOf(pPlayer);
	if (nSlot < 0 || s_state[nSlot].m_nKind < 0)
		return nullptr;
	return reinterpret_cast<CBaseEntity*>(
		SDKEntityState_Resolve(s_state[nSlot].m_target.m_hEnt, ESide::Server));
}

// The script watched the game's own state for this entity and saw the use land.
void BotInteract_Confirm(CPlayer* pPlayer)
{
	const int nSlot = BotInteract_SlotOf(pPlayer);
	if (nSlot < 0 || !gpGlobals)
		return;
	BotInteract_s& st = s_state[nSlot];
	if (st.m_nKind < 0 || st.m_nPhase != BOTINT_PHASE_USE)
		return;
	BotInteract_Finish(pPlayer, nSlot, st, true, false, "used");
}

bool BotInteract_SetTarget(CPlayer* pPlayer, const int nKind, CBaseEntity* pEnt)
{
	const int nSlot = BotInteract_SlotOf(pPlayer);
	if (nSlot < 0 || nKind < 0 || nKind >= BOTINT_KIND_COUNT || !pEnt || !gpGlobals)
		return false;
	if (!BotInteract_KindEnabled(nKind) || !BotInteract_GatesOk(pPlayer, nKind))
		return false;

	const SDKEntityHandle h = SDKEntityState_GetHandle(pEnt);
	const BotInteractPool_s& pool = s_pools[nKind];
	const BotInteractCandidate_s* pCand = nullptr;
	for (int i = 0; i < pool.m_nCount; ++i)
	{
		if (pool.m_ents[i].m_hEnt == h)
		{
			pCand = &pool.m_ents[i];
			break;
		}
	}
	if (!pCand || !BotInteract_RingOk(nKind, pCand->m_vecNav))
		return false;

	BotInteract_s& st = s_state[nSlot];
	if (st.m_nKind >= 0)
		return st.m_target.m_hEnt == h;

	const BotInteractKindDef_s& def = s_kindDefs[nKind];
	const Vector3D vecPush = (def.m_nInput == BOTINT_INPUT_COMBAT) ? pEnt->Diag_AbsOrigin() : pCand->m_vecAim;
	if (!BotTasks_PushInteract(pPlayer, def.m_pszKind, def.m_nPriority, def.m_nType, vecPush,
			def.m_flObjectiveRadius))
	{
		return false;
	}

	BotInteract_Begin(st, nKind, *pCand, gpGlobals->curTime);
	BotInteract_Log(def.m_pszKind, "forced");
	return true;
}

void BotInteract_ClearTarget(CPlayer* pPlayer)
{
	const int nSlot = BotInteract_SlotOf(pPlayer);
	if (nSlot < 0)
		return;
	BotInteract_s& st = s_state[nSlot];
	if (st.m_nKind < 0)
		return;
	if (st.m_bTrigger)
		BotCmd_DriveTrigger(pPlayer, false);
	BotBrain_ClearGoal(pPlayer);
	BotCmd_DriveStop(pPlayer);
	BotTasks_Delete(pPlayer, st.m_nType);
	BotInteract_Log(s_kindDefs[st.m_nKind].m_pszKind, "cancelled");
	st.m_nKind = -1;
	st.m_nType = -1;
	st.m_nStatus = 0;
	st.m_bGoalSet = false;
	st.m_bUsing = false;
	st.m_bTrigger = false;
	st.m_flDirectSince = 0.0f;
}

float BotInteract_GetStartRadius(CPlayer* pPlayer)
{
	const int nSlot = BotInteract_SlotOf(pPlayer);
	if (nSlot < 0 || s_state[nSlot].m_nKind < 0)
		return 0.0f;
	return s_kindDefs[s_state[nSlot].m_nKind].m_flStartRadius;
}

float BotInteract_GetHoldTime(CPlayer* pPlayer)
{
	const int nSlot = BotInteract_SlotOf(pPlayer);
	if (nSlot < 0 || s_state[nSlot].m_nKind < 0)
		return 0.0f;
	return s_kindDefs[s_state[nSlot].m_nKind].m_flHoldTime;
}
