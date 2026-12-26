//=============================================================================//
//
// Purpose: player trigger touch queries of the post pass, run ahead on the job
// workers.
//
// Each player's post body asks the engine which triggers its box touches: a
// walk of the trigger partition with a collision test per candidate, then one
// touch mark per hit. In a crowd inside smoke, gas or fence triggers the walk
// is most of the frame. The walk only reads the partition (shared lock) and
// the player, so at the first post wrapper of a tick every player's walk is
// run on the workers. When the post body then asks, the stored hits are used
// if the query it would build is byte-identical to the stored one, nothing in
// the partition changed since (every write bumps an epoch), and no entity move
// is pending in the partition's dirty list. Otherwise the engine walks as
// usual.
//
//=============================================================================//
#include "core/stdafx.h"
#include "tier0/dbg.h"
#include "tier0/threadtools.h"
#include "tier1/cvar.h"
#include "public/tier0/memaddr.h"
#include "game/server/player.h"
#include "game/server/util_server.h"
#include "game/server/parallel_movement.h"
#include "game/server/game_globals.h"
#include "engine/server/netmode.h"
#include "touch_prefill.h"
#include "partition_element_guard.h"

#include <atomic>
#include <cstring>

static ConVar sv_parallel_touch("sv_parallel_touch", "-1", FCVAR_RELEASE,
	"Player post pass: every player's trigger touch query runs on the engine job workers ahead of the pass and the "
	"pass reuses it when nothing it depends on changed. -1 = auto (on in the 120 Hz netmode, else off); 0 = each post body walks the trigger partition itself; 1 = on.");
static ConVar sv_parallel_touch_verify("sv_parallel_touch_verify", "0", FCVAR_DEVELOPMENTONLY,
	"Also walk the partition at every reuse and count stored hit lists that differ (any is a bug); logs "
	"[TOUCH-PREFILL] every 5 s.");
static ConVar sv_parallel_touch_workers("sv_parallel_touch_workers", "1", FCVAR_DEVELOPMENTONLY,
	"Run the ahead walks on the job workers (1) or one after another on the calling thread (0).");
static ConVar sv_parallel_touch_stats("sv_parallel_touch_stats", "0", FCVAR_DEVELOPMENTONLY,
	"Logs [TOUCH-PREFILL] every 5 s: queries run ahead, reused, and why the rest walked again.");

//-----------------------------------------------------------------------------
// Engine touch query, laid out as the engine's TouchTriggers builds it on
// its stack: the enumerator object, the swept box ray inside it, then the hit
// list it fills.
//-----------------------------------------------------------------------------
static constexpr size_t    QUERY_SIZE        = 0x7700;
static constexpr ptrdiff_t QUERY_OFF_RAY     = 0x1C70;
static constexpr ptrdiff_t QUERY_OFF_SELF    = 0x36BC;  // uint16 edict of the querying entity
static constexpr ptrdiff_t QUERY_OFF_COUNT   = 0x36CC;  // hits
static constexpr ptrdiff_t QUERY_OFF_HITS    = 0x36D0;  // uint16 trigger edicts, at most 0x2000
static constexpr size_t    QUERY_HEADER_SIZE = 0x36D0;  // everything the query builder writes
static constexpr uint32_t  QUERY_MAX_HITS    = 0x2000;
static constexpr uint16_t  PARTITION_TRIGGERS = 2;
static constexpr ptrdiff_t PARTITION_OFF_PREQUERY = 0x58;  // dirty-entity flush the walk runs first
static constexpr ptrdiff_t PLAYER_OFF_TOUCH_FROM = 0x6C6C;  // origin the post body sweeps the touch box from
static constexpr int       GAMEENTS_SLOT_MARK_TOUCHING = 4;

typedef void*   (__fastcall* TouchQueryInit_t)(void* pQuery, int16_t nEdict, const void* pSweepFrom);
typedef int64_t (__fastcall* PartitionEnumerate_t)(void* pPartition, uint16_t nMask, void** ppRay, uint32_t nFlags, void* pEnumerator);
typedef void    (__fastcall* TouchTriggers_t)(int16_t nEdict, void* pCollision, const void* pSweepFrom);
typedef int64_t (__fastcall* PartitionWrite_t)(void* a1, void* a2, void* a3, void* a4);
typedef void    (__fastcall* MarkTouching_t)(void* pGameEnts, uint32_t nTrigger, uint32_t nEntity);

static TouchTriggers_t      v_TouchTriggers = nullptr;
static TouchQueryInit_t     v_TouchQueryInit = nullptr;
static PartitionEnumerate_t v_PartitionEnumerate = nullptr;
static PartitionWrite_t     v_PartitionUpsert = nullptr;
static PartitionWrite_t     v_PartitionRemove = nullptr;
static PartitionWrite_t     v_PartitionSetMask = nullptr;
static PartitionWrite_t     v_PartitionRebuild = nullptr;
static uint8_t*             s_pTriggerPartition = nullptr;
static void**               s_ppGameEnts = nullptr;
static const uint16_t*      s_pDirtyMask = nullptr;  // partition masks with entity moves not yet applied

// Every partition write bumps it; a stored walk is only reused at the epoch it saw.
static std::atomic<uint64_t> s_nPartitionEpoch{ 0 };

// Per engine thread index: partition read depth (+2 per scope) and the writer
// flag (1) share one byte.
static const uint8_t* s_pPartitionThreadState = nullptr;
static constexpr uint32_t PARTITION_THREAD_SLOTS = 128;

static DWORD s_nFrameThread = 0;
static uint32_t TP_EngineThreadIndex(void);

// Partition writes made by a thread other than the frame thread, keyed by the
// engine caller; each new caller is logged once, all are summed every 10 s.
struct OffThreadWriter_s
{
	std::atomic<uintptr_t> m_nCaller;
	std::atomic<uint32_t>  m_nCount;
	const char*            m_pszKind;
};
static constexpr int TP_MAX_OFF_WRITERS = 32;
static OffThreadWriter_s s_offWriters[TP_MAX_OFF_WRITERS];

static void TP_CheckWrite(const char* const pszWhat, void* const pRet)
{
	const DWORD nFrame = s_nFrameThread;
	const DWORD nTid = GetCurrentThreadId();
	if (!nFrame || nTid == nFrame)
		return;
	const uintptr_t nRet = reinterpret_cast<uintptr_t>(pRet);
	for (int i = 0; i < TP_MAX_OFF_WRITERS; ++i)
	{
		uintptr_t nHave = s_offWriters[i].m_nCaller.load(std::memory_order_acquire);
		if (nHave == nRet)
		{
			s_offWriters[i].m_nCount.fetch_add(1, std::memory_order_relaxed);
			return;
		}
		if (nHave != 0)
			continue;
		if (!s_offWriters[i].m_nCaller.compare_exchange_strong(nHave, nRet, std::memory_order_acq_rel))
		{
			if (nHave == nRet)
			{
				s_offWriters[i].m_nCount.fetch_add(1, std::memory_order_relaxed);
				return;
			}
			continue;
		}
		s_offWriters[i].m_pszKind = pszWhat;
		s_offWriters[i].m_nCount.fetch_add(1, std::memory_order_relaxed);
		const uint32_t nIdx = TP_EngineThreadIndex();
		const int nState = (s_pPartitionThreadState && nIdx < PARTITION_THREAD_SLOTS) ? s_pPartitionThreadState[nIdx] : -1;
		const QWORD nBase = g_GameDll.GetModuleBase();
		const bool bIn = nRet >= nBase && nRet < nBase + g_GameDll.GetModuleSize();
		Warning(eDLL_T::SERVER, "[TOUCH-PREFILL] partition %s off the frame thread (new caller): tid %lu engine index %u state %d caller %s0x%llX\n",
			pszWhat, nTid, nIdx, nState, bIn ? "r5apex_ds+" : "", static_cast<unsigned long long>(bIn ? nRet - nBase : nRet));
		return;
	}
}

static void TP_ReportOffWriters(void)
{
	static uint64_t s_nNextMs = 0;
	const uint64_t nNow = GetTickCount64();
	if (nNow < s_nNextMs)
		return;
	s_nNextMs = nNow + 10000;
	char szLine[1024];
	int nLen = snprintf(szLine, sizeof(szLine), "[TOUCH-PREFILL] off-frame partition writes 10 s:");
	int nAny = 0;
	const QWORD nBase = g_GameDll.GetModuleBase();
	for (int i = 0; i < TP_MAX_OFF_WRITERS && nLen < static_cast<int>(sizeof(szLine)) - 48; ++i)
	{
		const uintptr_t nRet = s_offWriters[i].m_nCaller.load(std::memory_order_acquire);
		if (!nRet)
			break;
		const uint32_t n = s_offWriters[i].m_nCount.exchange(0, std::memory_order_relaxed);
		if (!n)
			continue;
		++nAny;
		nLen += snprintf(szLine + nLen, sizeof(szLine) - nLen, " %s@0x%llX x%u", s_offWriters[i].m_pszKind ? s_offWriters[i].m_pszKind : "?",
			static_cast<unsigned long long>(nRet - nBase), n);
	}
	if (nAny)
		Warning(eDLL_T::SERVER, "%s\n", szLine);
}



// Two threads inside the tree writers of one partition at once corrupt it.
struct PartitionWriter_s
{
	std::atomic<void*>       m_pPartition{ nullptr };
	std::atomic<DWORD>       m_nOwner{ 0 };
	std::atomic<const char*> m_pszOwnerFn{ nullptr };
	std::atomic<uintptr_t>   m_nOwnerCaller{ 0 };
};
static PartitionWriter_s s_writers[4];

static PartitionWriter_s* TP_Writer(void* const pPartition)
{
	for (PartitionWriter_s& w : s_writers)
	{
		void* pHave = w.m_pPartition.load(std::memory_order_acquire);
		if (pHave == pPartition)
			return &w;
		if (!pHave && w.m_pPartition.compare_exchange_strong(pHave, pPartition, std::memory_order_acq_rel))
			return &w;
		if (pHave == pPartition)
			return &w;
	}
	return nullptr;
}

struct WriterScope_s
{
	PartitionWriter_s* m_pWriter;
	DWORD              m_nPrev;
	const char*        m_pszPrevFn;
	uintptr_t          m_nPrevCaller;
};

static WriterScope_s TP_WriterEnter(void* const pPartition, const char* const pszFn, void* const pRet)
{
	WriterScope_s scope{ TP_Writer(pPartition), 0, nullptr, 0 };
	if (!scope.m_pWriter)
		return scope;
	PartitionWriter_s& w = *scope.m_pWriter;
	const DWORD nTid = GetCurrentThreadId();
	scope.m_pszPrevFn = w.m_pszOwnerFn.load(std::memory_order_relaxed);
	scope.m_nPrevCaller = w.m_nOwnerCaller.load(std::memory_order_relaxed);
	scope.m_nPrev = w.m_nOwner.exchange(nTid, std::memory_order_acq_rel);
	w.m_pszOwnerFn.store(pszFn, std::memory_order_relaxed);
	w.m_nOwnerCaller.store(reinterpret_cast<uintptr_t>(pRet), std::memory_order_relaxed);
	if (scope.m_nPrev && scope.m_nPrev != nTid)
	{
		static std::atomic<long> s_nOverlaps{ 0 };
		const long k = s_nOverlaps.fetch_add(1, std::memory_order_relaxed) + 1;
		if (k <= 32 || (k & 0x3FF) == 0)
		{
			const QWORD nBase = g_GameDll.GetModuleBase();
			Warning(eDLL_T::SERVER, "[PARTITION-RACE] #%ld partition %p: %s (thread %lu, caller r5apex_ds+0x%llX) entered while %s (thread %lu, caller r5apex_ds+0x%llX) is inside\n",
				k, pPartition, pszFn, nTid, static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(pRet) - nBase),
				scope.m_pszPrevFn ? scope.m_pszPrevFn : "?", scope.m_nPrev, static_cast<unsigned long long>(scope.m_nPrevCaller - nBase));
		}
	}
	return scope;
}

static void TP_WriterLeave(const WriterScope_s& scope)
{
	if (!scope.m_pWriter)
		return;
	scope.m_pWriter->m_pszOwnerFn.store(scope.m_pszPrevFn, std::memory_order_relaxed);
	scope.m_pWriter->m_nOwnerCaller.store(scope.m_nPrevCaller, std::memory_order_relaxed);
	scope.m_pWriter->m_nOwner.store(scope.m_nPrev == GetCurrentThreadId() ? scope.m_nPrev : 0, std::memory_order_release);
}

static int64_t __fastcall Hook_PartitionUpsert(void* a1, void* a2, void* a3, void* a4)
{
	TP_CheckWrite("upsert", _ReturnAddress());
	s_nPartitionEpoch.fetch_add(1, std::memory_order_relaxed);
	if (!PartitionGuard_CheckInsert(a1, static_cast<uint32_t>(reinterpret_cast<uintptr_t>(a2) & 0xFFFF), _ReturnAddress()))
		return 0;
	const WriterScope_s scope = TP_WriterEnter(a1, "upsert", _ReturnAddress());
	const int64_t r = v_PartitionUpsert(a1, a2, a3, a4);
	TP_WriterLeave(scope);
	PartitionGuard_OnInserted(a1, static_cast<uint32_t>(reinterpret_cast<uintptr_t>(a2) & 0xFFFF));
	return r;
}

static int64_t __fastcall Hook_PartitionRemove(void* a1, void* a2, void* a3, void* a4)
{
	TP_CheckWrite("remove", _ReturnAddress());
	s_nPartitionEpoch.fetch_add(1, std::memory_order_relaxed);
	const WriterScope_s scope = TP_WriterEnter(a1, "remove", _ReturnAddress());
	const int64_t r = v_PartitionRemove(a1, a2, a3, a4);
	TP_WriterLeave(scope);
	return r;
}

static int64_t __fastcall Hook_PartitionSetMask(void* a1, void* a2, void* a3, void* a4)
{
	TP_CheckWrite("setmask", _ReturnAddress());
	s_nPartitionEpoch.fetch_add(1, std::memory_order_relaxed);
	const WriterScope_s scope = TP_WriterEnter(a1, "setmask", _ReturnAddress());
	const int64_t r = v_PartitionSetMask(a1, a2, a3, a4);
	TP_WriterLeave(scope);
	return r;
}

static int64_t __fastcall Hook_PartitionRebuild(void* a1, void* a2, void* a3, void* a4)
{
	TP_CheckWrite("rebuild", _ReturnAddress());
	s_nPartitionEpoch.fetch_add(1, std::memory_order_relaxed);
	const WriterScope_s scope = TP_WriterEnter(a1, "rebuild", _ReturnAddress());
	const int64_t r = v_PartitionRebuild(a1, a2, a3, a4);
	TP_WriterLeave(scope);
	return r;
}

//-----------------------------------------------------------------------------
// Stored walks, one per player edict
//-----------------------------------------------------------------------------
struct alignas(16) TouchRecord_s
{
	uint8_t     m_work[QUERY_SIZE];          // walked query; the hits are at QUERY_OFF_HITS
	uint8_t     m_header[QUERY_HEADER_SIZE]; // the query as built, before the walk
	const void* m_pSweepFrom;
	uint64_t    m_nEpoch;
	int         m_nTick;
	bool        m_bValid;
};

static TouchRecord_s s_records[MAX_PLAYERS + 1];
static int           s_items[MAX_PLAYERS];
static int           s_nItems = 0;
static alignas(16) uint8_t s_scratch[QUERY_SIZE];   // frame thread only

enum TouchStat_t
{
	TS_AHEAD = 0,
	TS_REUSED,
	TS_NO_RECORD,
	TS_SWEEP,
	TS_EPOCH,
	TS_DIRTY,
	TS_QUERY,
	TS_VERIFIED,
	TS_MISMATCH,
	TS_COUNT
};
static const char* const s_pszTouchStat[TS_COUNT] = {
	"ahead", "reused", "no record", "sweep differs", "partition changed", "moves pending", "query differs",
	"verified", "MISMATCH"
};
static uint64_t s_nStats[TS_COUNT];

static void TP_Walk(uint8_t* const pQuery, const int nEdict, const void* const pSweepFrom)
{
	memset(pQuery, 0, QUERY_HEADER_SIZE);
	v_TouchQueryInit(pQuery, static_cast<int16_t>(nEdict), pSweepFrom);
}

// The builder stores pointers into the query itself (the ray), so two queries
// built in different buffers match when every differing word is such a
// pointer at the same offset. pBase is the buffer the query was built in.
static bool TP_SameQuery(const uint8_t* const pA, const uint8_t* const pBaseA, const uint8_t* const pB, const uint8_t* const pBaseB)
{
	if (memcmp(pA, pB, QUERY_HEADER_SIZE) == 0)
		return true;
	const uintptr_t nBaseA = reinterpret_cast<uintptr_t>(pBaseA);
	const uintptr_t nBaseB = reinterpret_cast<uintptr_t>(pBaseB);
	for (size_t o = 0; o + 8 <= QUERY_HEADER_SIZE; o += 8)
	{
		uint64_t a, b;
		memcpy(&a, pA + o, 8);
		memcpy(&b, pB + o, 8);
		if (a == b)
			continue;
		if (a < nBaseA || a >= nBaseA + QUERY_SIZE || b < nBaseB || b >= nBaseB + QUERY_SIZE || a - nBaseA != b - nBaseB)
			return false;
	}
	return true;
}

// The partition keys its writer flag and read-lock depth by the engine thread
// index in the exe's TLS block (+8): a walker that shares the frame thread's
// index skips the partition lock the frame thread holds.
static constexpr ptrdiff_t TLS_OFF_ENGINE_THREAD = 0x8;
static constexpr int TP_MAX_WALKERS = 64;
struct TouchWalker_s
{
	std::atomic<DWORD> m_nTid;
	uint32_t m_nIndex;
};
static TouchWalker_s s_walkers[TP_MAX_WALKERS];
static std::atomic<int> s_nWalkers{ 0 };
static int s_nWalkersLogged = 0;

static uint32_t TP_EngineThreadIndex(void)
{
	const uint8_t* const* const pSlots = reinterpret_cast<const uint8_t* const*>(__readgsqword(0x58));
	return (pSlots && pSlots[0]) ? *reinterpret_cast<const uint32_t*>(pSlots[0] + TLS_OFF_ENGINE_THREAD) : 0xFFFFFFFFu;
}

static void TP_NoteWalker(void)
{
	const DWORD nTid = GetCurrentThreadId();
	const int n = Min(s_nWalkers.load(std::memory_order_acquire), TP_MAX_WALKERS);
	for (int i = 0; i < n; ++i)
		if (s_walkers[i].m_nTid.load(std::memory_order_relaxed) == nTid)
			return;
	const int k = s_nWalkers.fetch_add(1, std::memory_order_acq_rel);
	if (k >= TP_MAX_WALKERS)
		return;
	s_walkers[k].m_nIndex = TP_EngineThreadIndex();
	s_walkers[k].m_nTid.store(nTid, std::memory_order_release);
}

static void TP_ReportWalkers(void)
{
	const int n = Min(s_nWalkers.load(std::memory_order_acquire), TP_MAX_WALKERS);
	if (n <= s_nWalkersLogged)
		return;
	s_nWalkersLogged = n;
	const uint32_t nFrame = TP_EngineThreadIndex();
	char szLine[1024];
	int nLen = snprintf(szLine, sizeof(szLine), "[TOUCH-PREFILL] walkers: frame tid %lu index %u |", GetCurrentThreadId(), nFrame);
	int nShared = 0;
	for (int i = 0; i < n && nLen < static_cast<int>(sizeof(szLine)) - 32; ++i)
	{
		const DWORD nTid = s_walkers[i].m_nTid.load(std::memory_order_acquire);
		const uint32_t nIdx = s_walkers[i].m_nIndex;
		const bool bShares = nTid != GetCurrentThreadId() && nIdx == nFrame;
		nShared += bShares ? 1 : 0;
		nLen += snprintf(szLine + nLen, sizeof(szLine) - nLen, " %lu:%u%s", nTid, nIdx, bShares ? "!" : "");
	}
	if (nShared)
		Warning(eDLL_T::SERVER, "%s -- %d walker(s) share the frame thread's engine index\n", szLine, nShared);
	else
		Msg(eDLL_T::SERVER, "%s\n", szLine);
}

static void TP_RunItem(const int k)
{
	TP_NoteWalker();
	const int nEdict = s_items[k];
	TouchRecord_s& r = s_records[nEdict];
	TP_Walk(r.m_work, nEdict, r.m_pSweepFrom);
	memcpy(r.m_header, r.m_work, QUERY_HEADER_SIZE);
	void* pRay = r.m_work + QUERY_OFF_RAY;
	v_PartitionEnumerate(s_pTriggerPartition, PARTITION_TRIGGERS, &pRay, 0, r.m_work);
}

static void TP_ReportStats(void)
{
	static uint64_t s_nNextMs = 0;
	if (!sv_parallel_touch_stats.GetBool() && !sv_parallel_touch_verify.GetBool())
		return;
	const uint64_t nNow = GetTickCount64();
	if (nNow < s_nNextMs)
		return;
	s_nNextMs = nNow + 5000;

	char szLine[512];
	int nLen = snprintf(szLine, sizeof(szLine), "[TOUCH-PREFILL] 5 s:");
	for (int i = 0; i < TS_COUNT; ++i)
		nLen += snprintf(szLine + nLen, sizeof(szLine) - nLen, " %s %llu%s", s_pszTouchStat[i],
			static_cast<unsigned long long>(s_nStats[i]), i + 1 < TS_COUNT ? "," : "");
	Warning(eDLL_T::SERVER, "%s\n", szLine);
	memset(s_nStats, 0, sizeof(s_nStats));
}

void TouchPrefill_RunAhead(const int nFirst, const int nTick)
{
	TP_ReportStats();
	TP_ReportOffWriters();
	if (!v_TouchTriggers || !NetMode_LeverOn(sv_parallel_touch.GetInt()) || !ParallelMove_ForEachReady())
		return;

	s_nItems = 0;
	const int nMax = Min(g_pEngineGlobals->maxClients, static_cast<int>(MAX_PLAYERS));
	for (int i = nFirst; i <= nMax; ++i)
	{
		const uint8_t* const p = reinterpret_cast<const uint8_t*>(ParallelMove_LivePlayerByEdict(i));
		if (!p)
			continue;
		TouchRecord_s& r = s_records[i];
		r.m_pSweepFrom = p + PLAYER_OFF_TOUCH_FROM;
		r.m_nTick = nTick;
		r.m_bValid = false;
		s_items[s_nItems++] = i;
	}
	if (!s_nItems)
		return;

	// The first walk runs here so the partition's own flush of pending entity
	// moves happens on the frame thread; the workers then find nothing pending.
	s_nFrameThread = GetCurrentThreadId();
	TP_RunItem(0);
	const uint64_t nEpoch = s_nPartitionEpoch.load(std::memory_order_acquire);
	if (s_nItems > 1 && sv_parallel_touch_workers.GetBool())
		ParallelMove_ForEach(s_nItems - 1, [](const int k) { TP_RunItem(k + 1); });
	else
		for (int k = 1; k < s_nItems; ++k)
			TP_RunItem(k);

	for (int k = 0; k < s_nItems; ++k)
	{
		TouchRecord_s& r = s_records[s_items[k]];
		r.m_nEpoch = nEpoch;
		r.m_bValid = true;
	}
	TP_ReportWalkers();
	s_nStats[TS_AHEAD] += static_cast<uint64_t>(s_nItems);
}

static void TP_MarkHits(const uint8_t* const pQuery)
{
	void* const pGameEnts = *s_ppGameEnts;
	const MarkTouching_t pfnMark = (*reinterpret_cast<MarkTouching_t**>(pGameEnts))[GAMEENTS_SLOT_MARK_TOUCHING];
	const uint32_t nSelf = *reinterpret_cast<const uint16_t*>(pQuery + QUERY_OFF_SELF);
	const uint32_t nHits = *reinterpret_cast<const uint32_t*>(pQuery + QUERY_OFF_COUNT);
	const uint16_t* const pHits = reinterpret_cast<const uint16_t*>(pQuery + QUERY_OFF_HITS);
	for (uint32_t i = 0; i < nHits && i < QUERY_MAX_HITS; ++i)
		pfnMark(pGameEnts, pHits[i], nSelf);
}

static void __fastcall Hook_TouchTriggers(const int16_t nEdict, void* const pCollision, const void* const pSweepFrom)
{
	if (nEdict < 1 || nEdict > MAX_PLAYERS || GetCurrentThreadId() != s_nFrameThread)
		return v_TouchTriggers(nEdict, pCollision, pSweepFrom);

	TouchRecord_s& r = s_records[nEdict];
	if (!r.m_bValid || r.m_nTick != g_pEngineGlobals->tickCount)
	{
		r.m_bValid = false;
		if (NetMode_LeverOn(sv_parallel_touch.GetInt()))
			++s_nStats[TS_NO_RECORD];
		return v_TouchTriggers(nEdict, pCollision, pSweepFrom);
	}
	r.m_bValid = false;

	TouchStat_t eWhy = TS_COUNT;
	if (r.m_pSweepFrom != pSweepFrom)
		eWhy = TS_SWEEP;
	else if (r.m_nEpoch != s_nPartitionEpoch.load(std::memory_order_acquire))
		eWhy = TS_EPOCH;
	else if (*s_pDirtyMask & PARTITION_TRIGGERS)
		eWhy = TS_DIRTY;
	else
	{
		TP_Walk(s_scratch, nEdict, pSweepFrom);
		if (!TP_SameQuery(s_scratch, s_scratch, r.m_header, r.m_work))
		{
			eWhy = TS_QUERY;
			static int s_nDiffLogs = 0;
			if (sv_parallel_touch_verify.GetBool() && s_nDiffLogs++ < 6)
			{
				char szLine[512];
				int nLen = snprintf(szLine, sizeof(szLine), "[TOUCH-PREFILL] query differs edict %d at", nEdict);
				int nShown = 0;
				for (size_t o = 0; o + 8 <= QUERY_HEADER_SIZE && nShown < 10; o += 8)
				{
					uint64_t a, b;
					memcpy(&a, s_scratch + o, 8);
					memcpy(&b, r.m_header + o, 8);
					if (a != b)
					{
						nLen += snprintf(szLine + nLen, sizeof(szLine) - nLen, " +0x%zX(%llX/%llX)", o,
							static_cast<unsigned long long>(a), static_cast<unsigned long long>(b));
						++nShown;
					}
				}
				Warning(eDLL_T::SERVER, "%s\n", szLine);
			}
		}
	}
	if (eWhy != TS_COUNT)
	{
		++s_nStats[eWhy];
		return v_TouchTriggers(nEdict, pCollision, pSweepFrom);
	}

	if (sv_parallel_touch_verify.GetBool())
	{
		void* pRay = s_scratch + QUERY_OFF_RAY;
		v_PartitionEnumerate(s_pTriggerPartition, PARTITION_TRIGGERS, &pRay, 0, s_scratch);
		const uint32_t nLive = *reinterpret_cast<const uint32_t*>(s_scratch + QUERY_OFF_COUNT);
		const uint32_t nStored = *reinterpret_cast<const uint32_t*>(r.m_work + QUERY_OFF_COUNT);
		const bool bSame = nLive == nStored && nLive <= QUERY_MAX_HITS
			&& memcmp(s_scratch + QUERY_OFF_HITS, r.m_work + QUERY_OFF_HITS, nLive * sizeof(uint16_t)) == 0;
		++s_nStats[bSame ? TS_VERIFIED : TS_MISMATCH];
		if (!bSame)
		{
			static int s_nLogged = 0;
			if (s_nLogged++ < 16)
				Warning(eDLL_T::SERVER, "[TOUCH-PREFILL] MISMATCH edict %d: stored %u hits, live walk %u\n",
					nEdict, nStored, nLive);
			TP_MarkHits(s_scratch);
			return;
		}
	}

	++s_nStats[TS_REUSED];
	TP_MarkHits(r.m_work);
}

//-----------------------------------------------------------------------------
void VTouchPrefill::GetAdr(void) const
{
	LogFunAdr("TouchTriggers", v_TouchTriggers);
	LogFunAdr("TouchQuery_Init", v_TouchQueryInit);
	LogFunAdr("Partition_Enumerate", v_PartitionEnumerate);
	LogFunAdr("Partition_Upsert", v_PartitionUpsert);
	LogFunAdr("Partition_Remove", v_PartitionRemove);
	LogFunAdr("Partition_SetMask", v_PartitionSetMask);
	LogFunAdr("Partition_Rebuild", v_PartitionRebuild);
	LogVarAdr("g_TriggerPartition", s_pTriggerPartition);
	LogVarAdr("g_pServerGameEnts", s_ppGameEnts);
	LogVarAdr("g_PartitionDirtyMask", s_pDirtyMask);
	LogVarAdr("g_PartitionThreadState", s_pPartitionThreadState);
}

void VTouchPrefill::GetFun(void) const
{
	// TouchTriggers: 0x7700-byte query on the stack, built from the edict, then the trigger walk.
	Module_FindPattern(g_GameDll,
		"48 89 54 24 10 53 B8 00 77 00 00 E8 ?? ?? ?? ?? 48 2B E0 0F B7 D1 48 8D 4C 24 30 E8")
		.GetPtr(v_TouchTriggers);
	Module_FindPattern(g_GameDll,
		"4C 8B DC 49 89 5B 20 55 56 57 48 81 EC A0 00 00 00 48 8B 79 20 4D 8B D0 41 0F 10 10")
		.GetPtr(v_PartitionUpsert);
	Module_FindPattern(g_GameDll,
		"48 89 5C 24 08 57 48 83 EC 20 0F B7 FA 48 8B D9 44 8B D7 49 C1 E2 06 4C 03 51 20 49 83 7A 20 00")
		.GetPtr(v_PartitionRemove);
	Module_FindPattern(g_GameDll,
		"48 89 5C 24 08 48 89 6C 24 10 48 89 74 24 18 48 89 7C 24 20 41 56 48 83 EC 20 48 8B E9 0F B7 F2 48 83 C1 50 41 0F B7 F8")
		.GetPtr(v_PartitionSetMask);
	Module_FindPattern(g_GameDll,
		"40 55 57 41 54 41 55 48 83 EC 58 48 8B 05 ?? ?? ?? ?? 48 8B F9 83 78 6C 00 74 ?? 8B 49 38")
		.GetPtr(v_PartitionRebuild);
}

void VTouchPrefill::GetVar(void) const
{
	if (!v_TouchTriggers)
		return;

	const CMemory fn(reinterpret_cast<uintptr_t>(v_TouchTriggers));
	const CMemory init = fn.Offset(0x1B);
	const CMemory part = fn.Offset(0x45);
	const CMemory walk = fn.Offset(0x51);
	const CMemory ents = fn.Offset(0x70);
	if (!init.CheckOpCodes({ 0xE8 }) || !part.CheckOpCodes({ 0x48, 0x8D, 0x0D }) || !walk.CheckOpCodes({ 0xE8 })
		|| !ents.CheckOpCodes({ 0x48, 0x8B, 0x0D }))
	{
		Warning(eDLL_T::SERVER, "[TOUCH-PREFILL] TouchTriggers shape mismatch at %p -- off\n", fn.RCast<void*>());
		v_TouchTriggers = nullptr;
		return;
	}
	init.FollowNearCall().GetPtr(v_TouchQueryInit);
	walk.FollowNearCall().GetPtr(v_PartitionEnumerate);
	s_pTriggerPartition = part.ResolveRelativeAddress(3, 7).RCast<uint8_t*>();
	s_ppGameEnts = ents.ResolveRelativeAddress(3, 7).RCast<void**>();

	// The partition's pre-walk flush opens with 'test cs:<dirty mask>, dx'.
	const CMemory flush = Module_FindPattern(g_GameDll,
		"66 89 54 24 10 53 55 56 57 41 54 48 81 EC 80 00 00 00 65 48 8B 04 25 58 00 00 00 0F B7 F2 4C 8D 25");
	const CMemory test = flush ? flush.Offset(0x3C) : CMemory();
	if (test && test.CheckOpCodes({ 0x66, 0x85, 0x15 }))
		s_pDirtyMask = test.ResolveRelativeAddress(3, 7).RCast<const uint16_t*>();

	// Partition read-lock entry for non-frame threads: lea rbx, <per-thread state> at +8.
	const CMemory readEnter = Module_FindPattern(g_GameDll,
		"40 53 48 83 EC 20 8B C1 48 8D 1D ?? ?? ?? ?? 48 03 D8 0F B6 03 84 C0 75 ?? 48 8D 0D ?? ?? ?? ?? FF 15");
	if (readEnter)
		s_pPartitionThreadState = readEnter.Offset(0x8).ResolveRelativeAddress(3, 7).RCast<const uint8_t*>();
}

void VTouchPrefill::Detour(const bool bAttach) const
{
	if (!v_TouchTriggers || !v_TouchQueryInit || !v_PartitionEnumerate || !s_pTriggerPartition || !s_ppGameEnts
		|| !s_pDirtyMask || !v_PartitionUpsert || !v_PartitionRemove || !v_PartitionSetMask || !v_PartitionRebuild)
	{
		if (bAttach)
			Warning(eDLL_T::SERVER, "[TOUCH-PREFILL] anchors not found -- player touch queries stay in the post pass\n");
		return;
	}
	DetourSetup(&v_TouchTriggers, &Hook_TouchTriggers, bAttach);
	DetourSetup(&v_PartitionUpsert, &Hook_PartitionUpsert, bAttach);
	DetourSetup(&v_PartitionRemove, &Hook_PartitionRemove, bAttach);
	DetourSetup(&v_PartitionSetMask, &Hook_PartitionSetMask, bAttach);
	DetourSetup(&v_PartitionRebuild, &Hook_PartitionRebuild, bAttach);
}
