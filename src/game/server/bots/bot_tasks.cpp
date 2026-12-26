//=============================================================================//
//
// Purpose: The autoplayer task queue and its per-tick resolver.
//
// One queue per bot slot. An objective lives in a slot: it is either the
// primary, the current secondary, or waiting in the priority queue. Slots are
// fixed so a push never allocates, and the queue is a binary heap over slot
// indexes ordered by priority, the same ordering rule the engine's priority
// queue uses (strictly higher priority wins the head, ties keep the incumbent).
//
//=============================================================================//
#include "core/stdafx.h"
#include "tier0/dbg.h"
#include "tier1/cvar.h"
#include "tier1/strtools.h"
#include "mathlib/mathlib.h"
#include "common/global.h"
#include "common/protocol.h"
#include "game/server/player.h"
#include "game/shared/sdk_entity_state.h"
#include "bot_tunable.h"
#include "bot_nav.h"
#include "bot_combat.h"
#include "bot_brain.h"
#include "bot_tasks.h"

static ConVar bot_task_leader_radius("bot_task_leader_radius", "1968.504883", FCVAR_RELEASE,
	"Objectives farther than this from the bot (times bot_task_drop_multiplier) are dropped when they reach the "
	"head of the queue; the types that rescue a teammate are exempt.", true, 0.f, true, 100000.f);
static ConVar bot_task_drop_multiplier("bot_task_drop_multiplier", "1.5", FCVAR_RELEASE,
	"Multiplier on bot_task_leader_radius that gives the objective drop radius.", true, 0.f, true, 10.f);
static ConVar bot_task_secondary_timeout("bot_task_secondary_timeout", "120", FCVAR_RELEASE,
	"Seconds a secondary objective may run before it is failed.", true, 1.f, true, 3600.f);
static ConVar bot_task_generate_min("bot_task_generate_min", "2", FCVAR_RELEASE,
	"Shortest wait before a bot re-arms its generic objective, in seconds.", true, 0.f, true, 600.f);
static ConVar bot_task_generate_max("bot_task_generate_max", "5", FCVAR_RELEASE,
	"Longest wait before a bot re-arms its generic objective, in seconds.", true, 0.f, true, 600.f);
static ConVar bot_task_move_mode("bot_task_move_mode", "-1", FCVAR_RELEASE,
	"Force one move mode on every objective: 0 aggressive, 1 defensive, 2 passive, 3 survival, -1 off.", true, -1.f, true, 3.f);
static ConVar bot_task_force_secondary_mode("bot_task_force_secondary_mode", "-1", FCVAR_RELEASE,
	"Force one move mode on secondary objectives when bot_task_move_mode is off: 0 to 3, -1 off.", true, -1.f, true, 3.f);
static ConVar bot_task_move_when_ring_moves("bot_task_move_when_ring_moves", "0", FCVAR_RELEASE,
	"While the bot has to move to the safe zone, refuse objectives that would stop it.");
static ConVar bot_task_refuse_secondaries("bot_task_refuse_secondaries", "0", FCVAR_RELEASE,
	"Refuse every objective below the urgent band, as a primary that allows no secondaries does.");
static ConVar bot_task_debug("bot_task_debug", "0", FCVAR_DEVELOPMENTONLY,
	"Log every task push, pop and drop as [AP-TASK].");
// Read by the script's revive producer: the range cap is ours, the engine gates
// on reachability alone.
static ConVar bot_revive_range("bot_revive_range", "-1", FCVAR_RELEASE,
	"Most a downed teammate may be away to be revived, in units; -1 = no cap beyond reachability.",
	true, -1.f, true, 100000.f);
static ConVar bot_revive_closest_only("bot_revive_closest_only", "1", FCVAR_RELEASE,
	"Only the closest free autoplayer goes to revive a downed teammate.");

static BotTunable s_tun_leader_radius(bot_task_leader_radius, "ap_leader_max_objective_radius");
// Set once the match has a winner: no further objectives are generated.
static bool s_bWinnerDetermined = false;

void BotTasks_SetWinnerDetermined(const bool bDone)
{
	s_bWinnerDetermined = bDone;
}

bool BotTasks_WinnerDetermined(void)
{
	return s_bWinnerDetermined;
}static BotTunable s_tun_drop_multiplier(bot_task_drop_multiplier);
static BotTunable s_tun_secondary_timeout(bot_task_secondary_timeout);
static BotTunable s_tun_generate_min(bot_task_generate_min);
static BotTunable s_tun_generate_max(bot_task_generate_max);
static BotTunable s_tun_move_mode(bot_task_move_mode);
static BotTunable s_tun_force_secondary_mode(bot_task_force_secondary_mode);
static BotTunable s_tun_move_when_ring_moves(bot_task_move_when_ring_moves, "ap_move_when_ring_moves");

// Objectives one bot can hold at once: the primary, the current secondary and
// the queue behind it.
static constexpr int BOTTASK_SLOTS = 20;
static constexpr int BOTTASK_QUEUE_MAX = BOTTASK_SLOTS - 3;
static constexpr int BOTTASK_KIND_MAX = 24;
static constexpr int BOTTASK_KIND_LEN = 20;
static constexpr int BOTTASK_BEACON_MAX = 16;

// The only priority a primary that refuses secondaries cannot park.
static constexpr int BOTTASK_PRIORITY_URGENT = 255;
static constexpr unsigned char BOTTASK_RUNTIME_PRIMARY = 0;
static constexpr unsigned char BOTTASK_RUNTIME_SECONDARY = 1;
static constexpr int BOTTASK_NAV_VALID = 0;

// Same kind at the same spot is the same objective: a push that repeats it while
// it is in the queue or current changes nothing.
static constexpr float BOTTASK_IDENTITY_DIST = 1.0f;
// A respawn beacon stands still; this is the same beacon, not a second one.
static constexpr float BOTTASK_BEACON_DIST = 78.740196f;   // 2 m

struct BotTasks_s
{
	BotObjective   m_slots[BOTTASK_SLOTS];
	bool           m_bLive[BOTTASK_SLOTS];
	unsigned char  m_heap[BOTTASK_QUEUE_MAX];
	int            m_nQueued;
	int            m_nTypeCount[BOTOBJ_TYPE_COUNT];
	short          m_nCurrent;            // current secondary, -1 when none
	short          m_nPrimary;            // primary, -1 when none
	short          m_nCurrentObjective;   // primary or secondary: what runs now
	unsigned int   m_nObjectiveIds;
	int            m_nPendingEvent;       // BotObjectiveEvent_t, -1 when none
	int            m_nPendingEventKind;
	SDKEntityHandle m_hLeader;
	Vector3D       m_vecBeacons[BOTTASK_BEACON_MAX];
	int            m_nBeacons;
	float          m_flGenerateNext;
};

static BotTasks_s s_tasks[MAX_PLAYERS];
static char s_szKinds[BOTTASK_KIND_MAX][BOTTASK_KIND_LEN];
static int  s_nKinds = 0;

static int BotTasks_SlotOf(const CPlayer* pPlayer)
{
	if (!pPlayer)
		return -1;
	const int nSlot = static_cast<int>(pPlayer->GetEdict()) - 1;
	return (nSlot >= 0 && nSlot < MAX_PLAYERS) ? nSlot : -1;
}

static float BotTasks_Now(void)
{
	return gpGlobals ? gpGlobals->curTime : 0.0f;
}

static bool BotTasks_IsZero(const Vector3D& v)
{
	return fabsf(v.x) < 1.0f && fabsf(v.y) < 1.0f && fabsf(v.z) < 1.0f;
}

static bool BotTasks_SamePos(const Vector3D& a, const Vector3D& b)
{
	const float dx = a.x - b.x, dy = a.y - b.y, dz = a.z - b.z;
	return (dx * dx + dy * dy + dz * dz) <= BOTTASK_IDENTITY_DIST * BOTTASK_IDENTITY_DIST;
}

static float BotTasks_Dist2D(const Vector3D& a, const Vector3D& b)
{
	const float dx = a.x - b.x;
	const float dy = a.y - b.y;
	return sqrtf(dx * dx + dy * dy);
}

//-----------------------------------------------------------------------------
// Purpose: interns a kind name, so an objective and its dedupe compare integers
//-----------------------------------------------------------------------------
static int BotTasks_KindId(const char* pszKind, const bool bCreate)
{
	if (!pszKind || !pszKind[0])
		return -1;

	for (int i = 0; i < s_nKinds; ++i)
	{
		if (V_strcmp(s_szKinds[i], pszKind) == 0)
			return i;
	}
	if (!bCreate || s_nKinds >= BOTTASK_KIND_MAX)
		return -1;

	V_strncpy(s_szKinds[s_nKinds], pszKind, BOTTASK_KIND_LEN);
	return s_nKinds++;
}

static const char* BotTasks_KindName(const int nKind)
{
	if (nKind < 0 || nKind >= s_nKinds)
		return "";
	return s_szKinds[nKind];
}

static void BotTasks_Log(const CPlayer* pPlayer, const char* pszKind, const int nPriority,
	const int nType, const char* pszResult)
{
	if (!bot_task_debug.GetBool())
		return;
	Msg(eDLL_T::SERVER, "[AP-TASK] %s prio=%d type=%d kind=%s result=%s\n",
		pPlayer ? pPlayer->GetNetName() : "?", nPriority, nType,
		pszKind && pszKind[0] ? pszKind : "-", pszResult);
}

//-----------------------------------------------------------------------------
// Purpose: slot and queue plumbing
//-----------------------------------------------------------------------------
static void BotTasks_InitObjective(BotObjective& obj)
{
	memset(&obj, 0, sizeof(obj));
	obj.m_Kind = 0xFF;
	obj.m_nMoveMode = BOTMOVE_AGGRESSIVE;
	obj.m_nNavStatus = BOTTASK_NAV_VALID;
	obj.m_flTimeThreshold = -1.0f;
}

static void BotTasks_DestroySlot(BotTasks_s& st, const int nSlot)
{
	if (nSlot < 0 || nSlot >= BOTTASK_SLOTS || !st.m_bLive[nSlot])
		return;
	BotTasks_InitObjective(st.m_slots[nSlot]);
	st.m_bLive[nSlot] = false;
}

static int BotTasks_FreeSlot(const BotTasks_s& st)
{
	for (int i = 0; i < BOTTASK_SLOTS; ++i)
	{
		if (!st.m_bLive[i])
			return i;
	}
	return -1;
}

static bool BotTasks_HigherPriority(const BotTasks_s& st, const int nA, const int nB)
{
	return st.m_slots[nA].m_Priority > st.m_slots[nB].m_Priority;
}

static void BotTasks_HeapInsert(BotTasks_s& st, const int nSlot)
{
	if (st.m_nQueued >= BOTTASK_QUEUE_MAX)
		return;

	int n = st.m_nQueued;
	st.m_heap[n] = static_cast<unsigned char>(nSlot);
	while (n > 0)
	{
		const int nParent = (n - 1) / 2;
		if (!BotTasks_HigherPriority(st, st.m_heap[n], st.m_heap[nParent]))
			break;
		const unsigned char nSwap = st.m_heap[n];
		st.m_heap[n] = st.m_heap[nParent];
		st.m_heap[nParent] = nSwap;
		n = nParent;
	}
	++st.m_nQueued;
}

static void BotTasks_HeapRemoveHead(BotTasks_s& st)
{
	if (st.m_nQueued <= 0)
		return;

	--st.m_nQueued;
	if (st.m_nQueued == 0)
		return;

	st.m_heap[0] = st.m_heap[st.m_nQueued];
	int n = 0;
	for (;;)
	{
		const int nLeft = n * 2 + 1;
		const int nRight = nLeft + 1;
		int nBest = n;
		if (nLeft < st.m_nQueued && BotTasks_HigherPriority(st, st.m_heap[nLeft], st.m_heap[nBest]))
			nBest = nLeft;
		if (nRight < st.m_nQueued && BotTasks_HigherPriority(st, st.m_heap[nRight], st.m_heap[nBest]))
			nBest = nRight;
		if (nBest == n)
			break;
		const unsigned char nSwap = st.m_heap[n];
		st.m_heap[n] = st.m_heap[nBest];
		st.m_heap[nBest] = nSwap;
		n = nBest;
	}
}

// The same kind at the same spot already in the queue, or -1.
static int BotTasks_FindQueued(const BotTasks_s& st, const int nKind, const Vector3D& vecPos)
{
	for (int i = 0; i < st.m_nQueued; ++i)
	{
		const BotObjective& obj = st.m_slots[st.m_heap[i]];
		if (obj.m_Kind == nKind && BotTasks_SamePos(obj.m_vecObjectivePos, vecPos))
			return st.m_heap[i];
	}
	return -1;
}

static bool BotTasks_HasQueuedKind(const BotTasks_s& st, const int nKind)
{
	for (int i = 0; i < st.m_nQueued; ++i)
	{
		if (st.m_slots[st.m_heap[i]].m_Kind == nKind)
			return true;
	}
	return false;
}

static void BotTasks_RestartGenerate(BotTasks_s& st)
{
	const float flMin = Max(s_tun_generate_min.GetFloat(), 0.0f);
	const float flMax = Max(s_tun_generate_max.GetFloat(), flMin);
	const float flRoll = flMin + (flMax - flMin) * (static_cast<float>(rand() % 10000) / 10000.0f);
	st.m_flGenerateNext = BotTasks_Now() + flRoll;
}

//-----------------------------------------------------------------------------
// Purpose: objective lifecycle
//-----------------------------------------------------------------------------
static void BotTasks_StartObjective(BotObjective& obj)
{
	if (obj.m_bLifeRunning)
	{
		// Resumed after a preemption: the elapsed time keeps counting.
		++obj.m_nResumeCount;
		return;
	}
	obj.m_bLifeRunning = true;
	obj.m_bStarted = true;
	obj.m_flLifeStart = BotTasks_Now();
}

static void BotTasks_FireEvent(BotTasks_s& st, const BotObjective& obj, const int nEvent)
{
	st.m_nPendingEvent = nEvent;
	st.m_nPendingEventKind = obj.m_Kind;
}

static void BotTasks_ApplyMoveOverrides(BotObjective& obj)
{
	const int nGlobal = s_tun_move_mode.GetInt();
	if (nGlobal >= BOTMOVE_AGGRESSIVE && nGlobal <= BOTMOVE_SURVIVAL)
	{
		obj.m_nMoveMode = nGlobal;
		return;
	}
	if (obj.m_RuntimePriority != BOTTASK_RUNTIME_SECONDARY)
		return;

	const int nSecondary = s_tun_force_secondary_mode.GetInt();
	if (nSecondary >= BOTMOVE_AGGRESSIVE && nSecondary <= BOTMOVE_SURVIVAL)
		obj.m_nMoveMode = nSecondary;
}

//-----------------------------------------------------------------------------
// Purpose: drop rules
//-----------------------------------------------------------------------------
// A spot the bot can stand on: inside the ring it last reported. An unknown ring
// accepts everything.
static bool BotTasks_PositionSafeish(const Vector3D& pos)
{
	Vector3D vecCenter;
	float flRadius = 0.0f;
	if (!BotBrain_GetRing(vecCenter, flRadius) || flRadius <= 0.0f)
		return true;

	const float dx = pos.x - vecCenter.x;
	const float dy = pos.y - vecCenter.y;
	return (dx * dx + dy * dy) <= flRadius * flRadius;
}

// Types that reach a teammate: the drop radius never applies to them.
static bool BotTasks_RadiusExempt(const int nType)
{
	switch (nType)
	{
	case BOTOBJ_RESPAWN_BEACON:
	case BOTOBJ_REVIVE_FRIENDLY:
	case BOTOBJ_RECOVER_BANNER:
	case BOTOBJ_ASSIST_TEAMMATE:
	case BOTOBJ_FOLLOW_LEADER_SAFEZONE:
	case BOTOBJ_PING_COMMAND:
		return true;
	default:
		return false;
	}
}

// Types that skip both the radius and the safe-spot test when dequeued.
static bool BotTasks_DequeueExempt(const int nType)
{
	switch (nType)
	{
	case BOTOBJ_REVIVE_FRIENDLY:
	case BOTOBJ_RECOVER_BANNER:
	case BOTOBJ_ASSIST_TEAMMATE:
	case BOTOBJ_FOLLOW_LEADER_SAFEZONE:
		return true;
	default:
		return false;
	}
}

static CPlayer* BotTasks_Leader(const BotTasks_s& st, CPlayer* pPlayer)
{
	if (!st.m_hLeader.IsValid())
		return nullptr;
	void* const pEnt = SDKEntityState_Resolve(st.m_hLeader, ESide::Server);
	if (!pEnt || pEnt == pPlayer)
		return nullptr;
	return reinterpret_cast<CPlayer*>(pEnt);
}

static bool BotTasks_InLeaderRadius(CPlayer* pPlayer, const BotTasks_s& st, const int nSlot)
{
	const BotObjective& obj = st.m_slots[nSlot];
	if (!BotTasks_Leader(st, pPlayer))
		return true;
	if (obj.m_Type <= BOTOBJ_PING_COMMAND && BotTasks_RadiusExempt(obj.m_Type))
		return true;
	if (BotTasks_IsZero(obj.m_vecObjectivePos))
		return true;

	const float flRadius = s_tun_leader_radius.GetFloat() * s_tun_drop_multiplier.GetFloat();
	if (flRadius <= 0.0f)
		return true;

	const float flDist = BotTasks_Dist2D(obj.m_vecObjectivePos, pPlayer->Diag_AbsOrigin());
	return flRadius * flRadius >= flDist * flDist;
}

static const Vector3D& BotTasks_TestPos(const BotObjective& obj)
{
	if (obj.m_nNavStatus == BOTTASK_NAV_VALID && !BotTasks_IsZero(obj.m_vecNavPos))
		return obj.m_vecNavPos;
	return obj.m_vecObjectivePos;
}

// True when the primary refuses secondaries right now.
static bool BotTasks_PrimaryAllowsSecondaries(CPlayer* pPlayer, const BotTasks_s& st)
{
	if (st.m_nPrimary < 0)
		return true;

	const BotObjective& primary = st.m_slots[st.m_nPrimary];
	if (!primary.m_bAllowSecondaries)
		return false;
	if (bot_task_refuse_secondaries.GetBool())
		return false;

	// The ring objective holds the bot to the safe zone while the ring moves: a
	// bot that has to move, is armed, stands in the open and has nothing to shoot
	// keeps walking instead of picking something up.
	if (!s_tun_move_when_ring_moves.GetBool())
		return true;
	if (!BotTasks_Leader(st, pPlayer))
		return true;
	if (!BotCombat_IsArmed(pPlayer))
		return true;
	if (BotTasks_PositionSafeish(pPlayer->Diag_AbsOrigin()))
		return true;
	if (BotCombat_GetTarget(pPlayer))
		return true;
	return false;
}

//-----------------------------------------------------------------------------
// Purpose: takes the objective in the slot as the current secondary
//-----------------------------------------------------------------------------
static void BotTasks_Take(BotTasks_s& st, const int nSlot)
{
	BotObjective& obj = st.m_slots[nSlot];
	BotTasks_StartObjective(obj);
	st.m_nCurrent = static_cast<short>(nSlot);
}

// The identity of what runs changed: the path is dropped and the objective starts.
static void BotTasks_Commit(CPlayer* pPlayer, BotTasks_s& st, const int nPrevObjective)
{
	const int nObjective = (st.m_nCurrent >= 0) ? st.m_nCurrent : st.m_nPrimary;
	if (nObjective == nPrevObjective)
	{
		st.m_nCurrentObjective = static_cast<short>(nObjective);
		return;
	}

	st.m_nCurrentObjective = static_cast<short>(nObjective);
	// A new objective starts the generic-objective window again.
	BotTasks_RestartGenerate(st);

	if (nObjective < 0)
		return;

	BotNav_ClearPath(BotTasks_SlotOf(pPlayer));
	BotTasks_StartObjective(st.m_slots[nObjective]);
}

static void BotTasks_DestroyCurrent(BotTasks_s& st)
{
	if (st.m_nCurrent < 0)
		return;
	const int nSlot = st.m_nCurrent;
	st.m_nCurrent = -1;
	BotTasks_DestroySlot(st, nSlot);
	st.m_nCurrentObjective = st.m_nPrimary;
}

//-----------------------------------------------------------------------------
// Purpose: addTask
//-----------------------------------------------------------------------------
bool BotTasks_Push(CPlayer* pPlayer, const char* pszKind, const int nPriority, const int nType,
	const Vector3D& vecPos, const float flRadius, const float flTimeThreshold)
{
	const int nSlot = BotTasks_SlotOf(pPlayer);
	if (nSlot < 0 || !pszKind || !pszKind[0])
		return false;
	// The match has a winner: nothing new is generated for the rest of it.
	if (s_bWinnerDetermined)
		return false;
	if (!IsFinite(vecPos.x) || !IsFinite(vecPos.y) || !IsFinite(vecPos.z)
		|| !IsFinite(flRadius) || !IsFinite(flTimeThreshold))
	{
		return false;
	}
	if (nType < 0 || nType >= BOTOBJ_TYPE_COUNT)
	{
		Warning(eDLL_T::SERVER, "[AP-TASK] %s unknown objective type %d\n",
			pPlayer->GetNetName(), nType);
		return false;
	}

	BotTasks_s& st = s_tasks[nSlot];
	const int nKind = BotTasks_KindId(pszKind, true);
	if (nKind < 0)
	{
		Warning(eDLL_T::SERVER, "[AP-TASK] %s kind table full, '%s' refused\n",
			pPlayer->GetNetName(), pszKind);
		return false;
	}

	// The same objective is never enqueued twice.
	if ((st.m_nCurrent >= 0 && st.m_slots[st.m_nCurrent].m_Kind == nKind
			&& BotTasks_SamePos(st.m_slots[st.m_nCurrent].m_vecObjectivePos, vecPos))
		|| BotTasks_FindQueued(st, nKind, vecPos) >= 0)
	{
		BotTasks_Log(pPlayer, pszKind, nPriority, nType, "DUPLICATE");
		return true;
	}

	const int nFree = BotTasks_FreeSlot(st);
	if (nFree < 0 || st.m_nQueued >= BOTTASK_QUEUE_MAX)
	{
		BotTasks_Log(pPlayer, pszKind, nPriority, nType, "REFUSED-FULL");
		return false;
	}

	BotObjective& obj = st.m_slots[nFree];
	BotTasks_InitObjective(obj);
	st.m_bLive[nFree] = true;
	obj.m_Type = static_cast<unsigned char>(nType);
	obj.m_Priority = static_cast<unsigned char>(nPriority & 0xFF);
	obj.m_RuntimePriority = BOTTASK_RUNTIME_SECONDARY;
	obj.m_Kind = static_cast<unsigned char>(nKind);
	obj.m_vecObjectivePos = vecPos;
	obj.m_vecNavPos = vecPos;
	obj.m_flRadius = Max(flRadius, 0.0f);
	obj.m_flTimeThreshold = flTimeThreshold;
	obj.m_nMoveMode = BOTMOVE_AGGRESSIVE;
	BotTasks_ApplyMoveOverrides(obj);
	obj.m_nRuntimeId = ++st.m_nObjectiveIds;

	// A primary that refuses secondaries parks everything below the urgent band.
	if (nPriority != BOTTASK_PRIORITY_URGENT && !BotTasks_PrimaryAllowsSecondaries(pPlayer, st))
	{
		BotTasks_HeapInsert(st, nFree);
		++st.m_nTypeCount[nType];
		BotTasks_Log(pPlayer, pszKind, nPriority, nType, "PARKED");
		return true;
	}

	if (st.m_nCurrent >= 0)
	{
		const BotObjective& cur = st.m_slots[st.m_nCurrent];
		if (cur.m_Priority >= obj.m_Priority)
		{
			// The incumbent keeps the slot; no priority preempts on a tie.
			BotTasks_HeapInsert(st, nFree);
			++st.m_nTypeCount[nType];
			BotTasks_Log(pPlayer, pszKind, nPriority, nType, "QUEUED");
			return true;
		}

		// Higher: the current objective goes back to the queue with its life timer
		// still running, so it resumes where it left off.
		const int nCur = st.m_nCurrent;
		BotTasks_HeapInsert(st, nCur);
		++st.m_nTypeCount[st.m_slots[nCur].m_Type];
		st.m_nCurrent = -1;
	}

	const int nPrevObjective = st.m_nCurrentObjective;
	BotTasks_Take(st, nFree);
	BotTasks_Commit(pPlayer, st, nPrevObjective);
	BotTasks_Log(pPlayer, pszKind, nPriority, nType, "ACCEPT");
	return true;
}

//-----------------------------------------------------------------------------
// Purpose: clearSecondaryObjective
//-----------------------------------------------------------------------------
void BotTasks_Clear(CPlayer* pPlayer, const bool bTriggerDone)
{
	const int nSlot = BotTasks_SlotOf(pPlayer);
	if (nSlot < 0)
		return;

	BotTasks_s& st = s_tasks[nSlot];
	int nPrevObjective = st.m_nCurrentObjective;

	if (st.m_nCurrent >= 0)
	{
		if (bTriggerDone)
			BotTasks_FireEvent(st, st.m_slots[st.m_nCurrent], BOTEV_SUCCESS);
		BotTasks_DestroyCurrent(st);
	}

	while (st.m_nQueued > 0)
	{
		const int nHead = st.m_heap[0];
		BotTasks_HeapRemoveHead(st);
		if (st.m_slots[nHead].m_Type < BOTOBJ_TYPE_COUNT)
			--st.m_nTypeCount[st.m_slots[nHead].m_Type];
		if (bTriggerDone)
			BotTasks_FireEvent(st, st.m_slots[nHead], BOTEV_SUCCESS);
		BotTasks_DestroySlot(st, nHead);
	}

	st.m_nCurrentObjective = st.m_nPrimary;
	BotTasks_Commit(pPlayer, st, nPrevObjective);
}

//-----------------------------------------------------------------------------
// Purpose: setPrimaryObjective, with the veto that clears the secondaries
//-----------------------------------------------------------------------------
void BotTasks_SetPrimary(CPlayer* pPlayer, const char* pszKind, const Vector3D& vecPos,
	const float flTimeThreshold, const bool bAllowSecondaries)
{
	const int nSlot = BotTasks_SlotOf(pPlayer);
	if (nSlot < 0 || !IsFinite(vecPos.x) || !IsFinite(vecPos.y) || !IsFinite(vecPos.z)
		|| !IsFinite(flTimeThreshold))
	{
		return;
	}

	BotTasks_s& st = s_tasks[nSlot];

	if (!pszKind || !pszKind[0])
	{
		if (st.m_nPrimary < 0)
			return;
		const int nPrev = st.m_nCurrentObjective;
		BotTasks_DestroySlot(st, st.m_nPrimary);
		st.m_nPrimary = -1;
		st.m_nCurrentObjective = st.m_nCurrent;
		BotTasks_Commit(pPlayer, st, nPrev);
		return;
	}

	const int nKind = BotTasks_KindId(pszKind, true);
	if (nKind < 0)
		return;

	if (st.m_nPrimary >= 0)
	{
		const BotObjective& cur = st.m_slots[st.m_nPrimary];
		if (cur.m_Kind == nKind && BotTasks_SamePos(cur.m_vecObjectivePos, vecPos)
			&& cur.m_bAllowSecondaries == bAllowSecondaries)
		{
			// The same primary again: keep it, and its life timer.
			return;
		}
	}

	const int nFree = BotTasks_FreeSlot(st);
	if (nFree < 0)
	{
		BotTasks_Log(pPlayer, pszKind, 0, BOTOBJ_MOVE, "REFUSED-FULL");
		return;
	}

	const int nPrev = st.m_nCurrentObjective;
	if (st.m_nPrimary >= 0)
		BotTasks_DestroySlot(st, st.m_nPrimary);

	BotObjective& obj = st.m_slots[nFree];
	BotTasks_InitObjective(obj);
	st.m_bLive[nFree] = true;
	obj.m_Type = static_cast<unsigned char>(BOTOBJ_MOVE);
	obj.m_Priority = 0;
	obj.m_RuntimePriority = BOTTASK_RUNTIME_PRIMARY;
	obj.m_Kind = static_cast<unsigned char>(nKind);
	obj.m_vecObjectivePos = vecPos;
	obj.m_vecNavPos = vecPos;
	obj.m_flTimeThreshold = flTimeThreshold;
	obj.m_bAllowSecondaries = bAllowSecondaries;
	obj.m_nMoveMode = BOTMOVE_AGGRESSIVE;
	BotTasks_ApplyMoveOverrides(obj);
	obj.m_nRuntimeId = ++st.m_nObjectiveIds;
	st.m_nPrimary = static_cast<short>(nFree);

	if (!bAllowSecondaries)
		BotTasks_Clear(pPlayer, true);

	BotTasks_Log(pPlayer, pszKind, 0, BOTOBJ_MOVE, "PRIMARY");
	BotTasks_Commit(pPlayer, st, nPrev);
}

//-----------------------------------------------------------------------------
// Purpose: setObjectiveDone
//-----------------------------------------------------------------------------
void BotTasks_SetDone(CPlayer* pPlayer, const bool bSuccess)
{
	const int nSlot = BotTasks_SlotOf(pPlayer);
	if (nSlot < 0)
		return;

	BotTasks_s& st = s_tasks[nSlot];
	const short nObjective = (st.m_nCurrent >= 0) ? st.m_nCurrent : st.m_nPrimary;
	if (nObjective < 0)
		return;

	BotObjective& obj = st.m_slots[nObjective];
	if (obj.m_bDoneRunning)
		return;

	obj.m_bDone = true;
	obj.m_bDoneOk = bSuccess;
	obj.m_bDoneRunning = true;
	obj.m_bTimeThresholdFired = true;
	obj.m_flDoneStart = BotTasks_Now();
	BotTasks_FireEvent(st, obj, bSuccess ? BOTEV_SUCCESS : BOTEV_FAILURE);

	BotTasks_Log(pPlayer, BotTasks_KindName(obj.m_Kind), obj.m_Priority, obj.m_Type,
		bSuccess ? "DONE" : "FAILED");
}

//-----------------------------------------------------------------------------
// Purpose: the per-tick resolver
//-----------------------------------------------------------------------------
void BotTasks_Think(CPlayer* pPlayer)
{
	const int nSlot = BotTasks_SlotOf(pPlayer);
	if (nSlot < 0 || !gpGlobals)
		return;

	BotTasks_s& st = s_tasks[nSlot];
	const int nPrevObjective = st.m_nCurrentObjective;
	const float flNow = gpGlobals->curTime;

	// A primary that finished is gone: nothing else can replace it.
	if (st.m_nPrimary >= 0 && st.m_slots[st.m_nPrimary].m_bDoneRunning)
	{
		BotTasks_DestroySlot(st, st.m_nPrimary);
		st.m_nPrimary = -1;
	}

	// A primary that refuses secondaries parks everything below the urgent band,
	// and nothing else runs this tick. An urgent task keeps its slot.
	if (st.m_nPrimary >= 0 && !BotTasks_PrimaryAllowsSecondaries(pPlayer, st)
		&& (st.m_nCurrent < 0 || st.m_slots[st.m_nCurrent].m_Priority != BOTTASK_PRIORITY_URGENT))
	{
		if (st.m_nCurrent >= 0)
		{
			const int nCur = st.m_nCurrent;
			BotTasks_HeapInsert(st, nCur);
			++st.m_nTypeCount[st.m_slots[nCur].m_Type];
			st.m_nCurrent = -1;
		}
		st.m_nCurrentObjective = st.m_nPrimary;
		BotTasks_Commit(pPlayer, st, nPrevObjective);
		return;
	}

	if (st.m_nCurrent >= 0)
	{
		BotObjective& obj = st.m_slots[st.m_nCurrent];
		const bool bSecondary = obj.m_RuntimePriority == BOTTASK_RUNTIME_SECONDARY;

		if (bSecondary && (!obj.m_bLifeRunning || obj.m_bDoneRunning))
		{
			// Finished or no longer running: the slot goes, silently. The event
			// already fired when it was completed.
			BotTasks_Log(pPlayer, BotTasks_KindName(obj.m_Kind), obj.m_Priority, obj.m_Type, "DROPPED-EXPIRED");
			BotTasks_DestroyCurrent(st);
		}
		else if (bSecondary && (flNow - obj.m_flLifeStart) > s_tun_secondary_timeout.GetFloat())
		{
			// A secondary that never completed is failed here, once.
			BotTasks_SetDone(pPlayer, false);
			BotTasks_Log(pPlayer, BotTasks_KindName(obj.m_Kind), obj.m_Priority, obj.m_Type, "DROPPED-TIMEOUT");
			BotTasks_DestroyCurrent(st);
		}
		else if (st.m_nCurrentObjective != st.m_nCurrent)
		{
			const bool bVault = (st.m_nPrimary >= 0
				&& st.m_slots[st.m_nPrimary].m_Type == BOTOBJ_OPEN_LOOT_VAULT);
			if (!bVault && !BotTasks_InLeaderRadius(pPlayer, st, st.m_nCurrent))
			{
				// Out of reach the moment it became current: gone for good.
				BotTasks_Log(pPlayer, BotTasks_KindName(obj.m_Kind), obj.m_Priority, obj.m_Type, "DROPPED-RADIUS");
				BotTasks_DestroyCurrent(st);
			}
			else
				st.m_nCurrentObjective = st.m_nCurrent;
		}

		// The time threshold fires once, and the objective keeps running.
		if (st.m_nCurrent >= 0)
		{
			BotObjective& cur = st.m_slots[st.m_nCurrent];
			if (cur.m_flTimeThreshold >= 0.0f && !cur.m_bTimeThresholdFired
				&& cur.m_bLifeRunning && (flNow - cur.m_flLifeStart) > cur.m_flTimeThreshold)
			{
				cur.m_bTimeThresholdFired = true;
				BotTasks_FireEvent(st, cur, BOTEV_TIME_THRESHOLD);
				BotTasks_Log(pPlayer, BotTasks_KindName(cur.m_Kind), cur.m_Priority, cur.m_Type, "TIME-THRESHOLD");
			}
		}
	}

	if (st.m_nCurrent < 0)
	{
		while (st.m_nQueued > 0)
		{
			const int nHead = st.m_heap[0];
			BotTasks_HeapRemoveHead(st);
			BotObjective& head = st.m_slots[nHead];
			if (head.m_Type < BOTOBJ_TYPE_COUNT)
				--st.m_nTypeCount[head.m_Type];

			const char* pszDrop = nullptr;
			if (!(head.m_Type <= BOTOBJ_FOLLOW_LEADER_SAFEZONE && BotTasks_DequeueExempt(head.m_Type)))
			{
				if (!BotTasks_InLeaderRadius(pPlayer, st, nHead))
					pszDrop = "DROPPED-RADIUS";
				else
				{
					const Vector3D& vecTest = BotTasks_TestPos(head);
					if (!BotTasks_IsZero(vecTest) && !BotTasks_PositionSafeish(vecTest))
						pszDrop = "DROPPED-UNSAFE";
				}
			}

			if (!pszDrop)
			{
				BotTasks_Log(pPlayer, BotTasks_KindName(head.m_Kind), head.m_Priority, head.m_Type, "ACCEPT");
				BotTasks_Take(st, nHead);
				break;
			}

			BotTasks_Log(pPlayer, BotTasks_KindName(head.m_Kind), head.m_Priority, head.m_Type, pszDrop);
			BotTasks_DestroySlot(st, nHead);
		}
	}

	BotTasks_Commit(pPlayer, st, nPrevObjective);
}

//-----------------------------------------------------------------------------
// Purpose: accessors
//-----------------------------------------------------------------------------
void BotTasks_SetMoveMode(CPlayer* pPlayer, const int nMode)
{
	const int nSlot = BotTasks_SlotOf(pPlayer);
	if (nSlot < 0)
		return;

	BotTasks_s& st = s_tasks[nSlot];
	const short nObjective = (st.m_nCurrent >= 0) ? st.m_nCurrent : st.m_nPrimary;
	if (nObjective < 0)
		return;

	BotObjective& obj = st.m_slots[nObjective];
	obj.m_nMoveMode = Clamp(nMode, static_cast<int>(BOTMOVE_AGGRESSIVE), static_cast<int>(BOTMOVE_SURVIVAL));
	BotTasks_ApplyMoveOverrides(obj);
}

int BotTasks_GetMoveMode(CPlayer* pPlayer)
{
	const int nSlot = BotTasks_SlotOf(pPlayer);
	if (nSlot < 0)
		return -1;

	const BotTasks_s& st = s_tasks[nSlot];
	const short nObjective = (st.m_nCurrent >= 0) ? st.m_nCurrent : st.m_nPrimary;
	return nObjective >= 0 ? st.m_slots[nObjective].m_nMoveMode : -1;
}

int BotTasks_GetTypeCount(CPlayer* pPlayer, const int nType)
{
	const int nSlot = BotTasks_SlotOf(pPlayer);
	if (nSlot < 0 || nType < 0 || nType >= BOTOBJ_TYPE_COUNT)
		return 0;
	return s_tasks[nSlot].m_nTypeCount[nType];
}

int BotTasks_GetObjectiveType(CPlayer* pPlayer)
{
	const int nSlot = BotTasks_SlotOf(pPlayer);
	if (nSlot < 0)
		return -1;

	const BotTasks_s& st = s_tasks[nSlot];
	const short nObjective = (st.m_nCurrent >= 0) ? st.m_nCurrent : st.m_nPrimary;
	return nObjective >= 0 ? st.m_slots[nObjective].m_Type : -1;
}

int BotTasks_GetCurrentType(CPlayer* pPlayer)
{
	const int nSlot = BotTasks_SlotOf(pPlayer);
	if (nSlot < 0)
		return -1;

	const BotTasks_s& st = s_tasks[nSlot];
	return st.m_nCurrent >= 0 ? st.m_slots[st.m_nCurrent].m_Type : -1;
}

const char* BotTasks_GetObjectiveKind(CPlayer* pPlayer)
{
	const int nSlot = BotTasks_SlotOf(pPlayer);
	if (nSlot < 0)
		return "";

	const BotTasks_s& st = s_tasks[nSlot];
	const short nObjective = (st.m_nCurrent >= 0) ? st.m_nCurrent : st.m_nPrimary;
	return nObjective >= 0 ? BotTasks_KindName(st.m_slots[nObjective].m_Kind) : "";
}

unsigned int BotTasks_GetObjectiveId(CPlayer* pPlayer)
{
	const int nSlot = BotTasks_SlotOf(pPlayer);
	if (nSlot < 0)
		return 0;

	const BotTasks_s& st = s_tasks[nSlot];
	const short nObjective = (st.m_nCurrent >= 0) ? st.m_nCurrent : st.m_nPrimary;
	return nObjective >= 0 ? st.m_slots[nObjective].m_nRuntimeId : 0;
}

bool BotTasks_GetObjectivePos(CPlayer* pPlayer, Vector3D& vecOut)
{
	const int nSlot = BotTasks_SlotOf(pPlayer);
	if (nSlot < 0)
		return false;

	const BotTasks_s& st = s_tasks[nSlot];
	const short nObjective = (st.m_nCurrent >= 0) ? st.m_nCurrent : st.m_nPrimary;
	if (nObjective < 0)
		return false;

	vecOut = st.m_slots[nObjective].m_vecObjectivePos;
	return true;
}

bool BotTasks_InFlight(CPlayer* pPlayer, const int nType)
{
	const int nSlot = BotTasks_SlotOf(pPlayer);
	if (nSlot < 0 || nType < 0 || nType >= BOTOBJ_TYPE_COUNT)
		return false;

	const BotTasks_s& st = s_tasks[nSlot];
	if (st.m_nCurrent >= 0 && st.m_slots[st.m_nCurrent].m_Type == nType)
		return true;
	return st.m_nTypeCount[nType] > 0;
}

bool BotTasks_KindInFlight(CPlayer* pPlayer, const char* pszKind)
{
	const int nSlot = BotTasks_SlotOf(pPlayer);
	const int nKind = BotTasks_KindId(pszKind, false);
	if (nSlot < 0 || nKind < 0)
		return false;

	const BotTasks_s& st = s_tasks[nSlot];
	if (st.m_nCurrent >= 0 && st.m_slots[st.m_nCurrent].m_Kind == nKind)
		return true;
	return BotTasks_HasQueuedKind(st, nKind);
}

void BotTasks_Delete(CPlayer* pPlayer, const int nType)
{
	const int nSlot = BotTasks_SlotOf(pPlayer);
	if (nSlot < 0)
		return;

	BotTasks_s& st = s_tasks[nSlot];
	if (st.m_nCurrent < 0 || st.m_slots[st.m_nCurrent].m_Type != nType)
		return;

	BotTasks_Log(pPlayer, BotTasks_KindName(st.m_slots[st.m_nCurrent].m_Kind),
		st.m_slots[st.m_nCurrent].m_Priority, nType, "DELETED");
	BotTasks_DestroyCurrent(st);
}

// Producers end their own objective by kind: SetDone acts on whatever runs now,
// which is often a different objective that preempted this one.
void BotTasks_FinishKind(CPlayer* pPlayer, const char* pszKind, const bool bSuccess)
{
	const int nSlot = BotTasks_SlotOf(pPlayer);
	const int nKind = BotTasks_KindId(pszKind, false);
	if (nSlot < 0 || nKind < 0)
		return;

	BotTasks_s& st = s_tasks[nSlot];
	if (st.m_nCurrent >= 0 && st.m_slots[st.m_nCurrent].m_Kind == nKind)
	{
		BotTasks_SetDone(pPlayer, bSuccess);
		return;
	}
	if (!BotTasks_HasQueuedKind(st, nKind))
		return;

	unsigned char keep[BOTTASK_QUEUE_MAX];
	int nKeep = 0;
	for (int i = 0; i < st.m_nQueued; ++i)
	{
		const int n = st.m_heap[i];
		BotObjective& obj = st.m_slots[n];
		if (obj.m_Kind != nKind)
		{
			keep[nKeep++] = static_cast<unsigned char>(n);
			continue;
		}
		if (obj.m_Type < BOTOBJ_TYPE_COUNT)
			--st.m_nTypeCount[obj.m_Type];
		BotTasks_Log(pPlayer, BotTasks_KindName(obj.m_Kind), obj.m_Priority, obj.m_Type,
			bSuccess ? "CANCELLED-DONE" : "CANCELLED");
		BotTasks_DestroySlot(st, n);
	}
	st.m_nQueued = 0;
	for (int i = 0; i < nKeep; ++i)
		BotTasks_HeapInsert(st, keep[i]);
}

void BotTasks_SetLeader(CPlayer* pPlayer, CPlayer* pLeader)
{
	const int nSlot = BotTasks_SlotOf(pPlayer);
	if (nSlot < 0)
		return;

	if (!pLeader || pLeader == pPlayer)
		s_tasks[nSlot].m_hLeader = SDKEntityHandle();
	else
		s_tasks[nSlot].m_hLeader = SDKEntityState_GetHandle(pLeader);
}

bool BotTasks_GetLeaderPos(CPlayer* pPlayer, Vector3D& vecOut)
{
	const int nSlot = BotTasks_SlotOf(pPlayer);
	if (nSlot < 0)
		return false;

	CPlayer* const pLeader = BotTasks_Leader(s_tasks[nSlot], pPlayer);
	if (!pLeader)
		return false;

	vecOut = pLeader->Diag_AbsOrigin();
	return true;
}

int BotTasks_TakeEvent(CPlayer* pPlayer)
{
	const int nSlot = BotTasks_SlotOf(pPlayer);
	if (nSlot < 0)
		return -1;

	const int nEvent = s_tasks[nSlot].m_nPendingEvent;
	s_tasks[nSlot].m_nPendingEvent = -1;
	return nEvent;
}

const char* BotTasks_GetEventKind(CPlayer* pPlayer)
{
	const int nSlot = BotTasks_SlotOf(pPlayer);
	if (nSlot < 0)
		return "";
	return BotTasks_KindName(s_tasks[nSlot].m_nPendingEventKind);
}

bool BotTasks_BeaconTried(CPlayer* pPlayer, const Vector3D& vecPos)
{
	const int nSlot = BotTasks_SlotOf(pPlayer);
	if (nSlot < 0 || !IsFinite(vecPos.x) || !IsFinite(vecPos.y) || !IsFinite(vecPos.z))
		return false;

	const BotTasks_s& st = s_tasks[nSlot];
	for (int i = 0; i < st.m_nBeacons; ++i)
	{
		if (BotTasks_Dist2D(st.m_vecBeacons[i], vecPos) <= BOTTASK_BEACON_DIST)
			return true;
	}
	return false;
}

void BotTasks_MarkBeacon(CPlayer* pPlayer, const Vector3D& vecPos)
{
	const int nSlot = BotTasks_SlotOf(pPlayer);
	if (nSlot < 0 || !IsFinite(vecPos.x) || !IsFinite(vecPos.y) || !IsFinite(vecPos.z))
		return;

	BotTasks_s& st = s_tasks[nSlot];
	if (BotTasks_BeaconTried(pPlayer, vecPos))
		return;

	// Full: the oldest one is forgotten, so a long match never stops trying.
	if (st.m_nBeacons >= BOTTASK_BEACON_MAX)
	{
		for (int i = 1; i < BOTTASK_BEACON_MAX; ++i)
			st.m_vecBeacons[i - 1] = st.m_vecBeacons[i];
		--st.m_nBeacons;
	}
	st.m_vecBeacons[st.m_nBeacons++] = vecPos;
}

bool BotTasks_GenerateReady(CPlayer* pPlayer)
{
	const int nSlot = BotTasks_SlotOf(pPlayer);
	if (nSlot < 0 || !gpGlobals)
		return false;

	BotTasks_s& st = s_tasks[nSlot];
	if (gpGlobals->curTime < st.m_flGenerateNext)
		return false;

	BotTasks_RestartGenerate(st);
	return true;
}

//-----------------------------------------------------------------------------
// Purpose: addTask for the interact actions
//-----------------------------------------------------------------------------
// An interactable carries no time limit of its own: the engine left the
// objective's threshold at -1, and what ends it is the use landing or the
// failure the action reports.
bool BotTasks_PushInteract(CPlayer* pPlayer, const char* pszKind, const int nPriority, const int nType,
	const Vector3D& vecPos, const float flRadius)
{
	return BotTasks_Push(pPlayer, pszKind, nPriority, nType, vecPos, flRadius, -1.0f);
}

//-----------------------------------------------------------------------------
// Purpose: reset
//-----------------------------------------------------------------------------
void BotTasks_Reset(const int nSlot)
{
	if (nSlot < 0 || nSlot >= MAX_PLAYERS)
		return;

	BotTasks_s& st = s_tasks[nSlot];
	memset(&st, 0, sizeof(st));

	for (int i = 0; i < BOTTASK_SLOTS; ++i)
	{
		BotTasks_InitObjective(st.m_slots[i]);
		st.m_bLive[i] = false;
	}
	for (int i = 0; i < BOTOBJ_TYPE_COUNT; ++i)
		st.m_nTypeCount[i] = 0;

	st.m_nCurrent = -1;
	st.m_nPrimary = -1;
	st.m_nCurrentObjective = -1;
	st.m_nPendingEvent = -1;
	st.m_nPendingEventKind = -1;
	st.m_hLeader = SDKEntityHandle();
	BotTasks_RestartGenerate(st);
}

void BotTasks_ResetAll(void)
{
	for (int i = 0; i < MAX_PLAYERS; ++i)
		BotTasks_Reset(i);
	s_bWinnerDetermined = false;
}
