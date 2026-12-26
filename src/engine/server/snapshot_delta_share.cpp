//=============================================================================//
//
// Purpose: per-entity snapshot delta shared across clients.
//
//=============================================================================//
#include "core/stdafx.h"
#include "tier0/dbg.h"
#include "tier1/cvar.h"
#include "public/tier0/memaddr.h"
#include "engine/server/netmode.h"
#include "snapshot_delta_share.h"

#include <atomic>
#include <cstring>

static ConVar sv_snapshot_delta_share("sv_snapshot_delta_share", "-1", FCVAR_RELEASE,
	"Snapshot sends: -1 = auto (on in the 120 Hz netmode, else off); 1 = a changed entity's delta against a baseline is computed once per tick and copied to "
	"every client that sees the same props of it. 0 = every client computes its own.");

static ConVar sv_snapshot_delta_share_verify("sv_snapshot_delta_share_verify", "0", FCVAR_DEVELOPMENTONLY,
	"While sv_snapshot_delta_share is 1, compute every shared delta anyway and compare it with the stored one.");

static ConVar sv_snapshot_delta_share_report("sv_snapshot_delta_share_report", "0", FCVAR_DEVELOPMENTONLY,
	"Log shared-delta hits and misses every N ticks (0 = off).", true, 0.f, true, 100000.f);

// Per-client delta writer: counts, then the arrays the fields are appended to.
static constexpr ptrdiff_t WRITER_OFF_NFIELDS = 52;
static constexpr ptrdiff_t WRITER_OFF_NCELLS  = 56;
static constexpr ptrdiff_t WRITER_OFF_NOLD    = 68;     // read as 16 bits by the appender
static constexpr ptrdiff_t WRITER_OFF_FIELDS  = 114816; // uint16_t field index per appended field
static constexpr ptrdiff_t WRITER_OFF_CELLS   = 114824; // uint32_t cells, back to back
static constexpr ptrdiff_t WRITER_OFF_OLD     = 114832; // old cells of a field at 16 * map
static constexpr ptrdiff_t WRITER_OFF_MAP     = 114840; // uint16_t old-cell index per field, 0xFFFF = none

// Snapshot frame: +16 field-run object (uint64 run per entity: count 11 bits, start above;
// the records start at +0x20000). A record is { meta, value }: field index 11 bits,
// cell count at bit 13 (8 bits), send class at bit 21 (9 bits).
static constexpr ptrdiff_t FRAME_OFF_RUNS   = 16;
static constexpr ptrdiff_t RUNS_OFF_RECORDS = 0x20000;

// A client's view row: one byte per send class at ctx + 48 + 257 * view (class 0 =
// everyone, 1 + i = everyone but player i, 129 + i = player i only). The delta reads
// the row only at the classes of the entity's records, so two clients whose rows
// agree there get the same delta.
static constexpr ptrdiff_t CTX_OFF_VIEW_ROWS = 48;
static constexpr size_t    VIEW_ROW_STRIDE   = 257;
static constexpr int       VIEW_MAX          = 127;

static constexpr int      SHARE_ENTITIES   = 0x4000;
static constexpr int      SHARE_WAYS       = 16;
static constexpr int      SHARE_CLASSES    = 8;
static constexpr uint32_t SHARE_MAX_FIELDS = 2047;
static constexpr uint32_t SHARE_MAX_CELLS  = 0x10000;
static constexpr size_t   SHARE_ARENA      = 32ull << 20;

enum ShareState_t : uint64_t
{
	SHARE_EMPTY = 0,
	SHARE_BUSY  = 1,
	SHARE_READY = 2,
};

struct ShareView_s
{
	uint8_t  m_nCount;
	uint16_t m_classes[SHARE_CLASSES];
	uint8_t  m_bytes[SHARE_CLASSES];
};

struct DeltaShareEntry_s
{
	std::atomic<uint64_t> m_nTag;  // generation << 2 | state
	const void* m_pTo;
	const void* m_pFrom;
	int         m_nEnt;
	int         m_nEntFrom;
	ShareView_s m_viewTo;
	ShareView_s m_viewFrom;
	int64_t     m_nResult;
	uint32_t    m_nFields;
	uint32_t    m_nCells;
	uint32_t    m_nOld;
	uint32_t    m_nOffset; // into this generation's arena
};

typedef int64_t (*PFN_DeltaEntity)(uint8_t* pWriter, int nEnt, int nEntFrom, uint8_t* pTo, uint8_t* pFrom,
	int nViewTo, int nViewFrom, int a8, int a9, void* pCtx);
static PFN_DeltaEntity v_SnapDelta_Entity = nullptr;

static DeltaShareEntry_s     s_entries[SHARE_ENTITIES][SHARE_WAYS];
static uint8_t*              s_pArena[2] = { nullptr, nullptr };
static std::atomic<uint32_t> s_nArenaUsed[2];
static std::atomic<uint64_t> s_nGen{ 1 };

static std::atomic<uint64_t> s_nHits{ 0 }, s_nMisses{ 0 }, s_nUncached{ 0 }, s_nVerifyFails{ 0 };
static std::atomic<uint64_t> s_nClassWalks{ 0 }, s_nClassCached{ 0 };
static uint32_t s_nTicks = 0;

template<typename T>
static inline T& Writer_Field(uint8_t* const pWriter, const ptrdiff_t nOffset)
{
	return *reinterpret_cast<T*>(pWriter + nOffset);
}

template<typename T>
static inline T* Writer_Array(uint8_t* const pWriter, const ptrdiff_t nOffset)
{
	return *reinterpret_cast<T**>(pWriter + nOffset);
}

static inline const uint8_t* Share_ViewRow(const void* const pCtx, const int nView)
{
	return static_cast<const uint8_t*>(pCtx) + CTX_OFF_VIEW_ROWS + VIEW_ROW_STRIDE * static_cast<uint32_t>(nView);
}

// The entity's field records in a frame, as { meta, value } pairs.
static const uint32_t* Share_Records(const uint8_t* const pFrame, const int nEnt, uint32_t* const pnCount)
{
	const uint8_t* const pRuns = *reinterpret_cast<uint8_t* const*>(pFrame + FRAME_OFF_RUNS);
	const uint32_t nRun = *reinterpret_cast<const uint32_t*>(pRuns + 8ull * nEnt);
	*pnCount = nRun & 0x7FF;
	return reinterpret_cast<const uint32_t*>(*reinterpret_cast<uint8_t* const*>(pRuns + RUNS_OFF_RECORDS) + 8ull * (nRun >> 11));
}

// An entity's distinct send classes in one frame are the same for every client;
// cached per frame and entity for the tick, so each miss reads only its row.
static constexpr int     SHARE_CLASS_WAYS     = 16;
static constexpr uint8_t SHARE_CLASS_OVERFLOW = 0xFF;

struct ShareClassList_s
{
	std::atomic<uint64_t> m_nTag; // generation << 2 | state
	const void* m_pFrame;
	uint8_t     m_nCount;
	uint16_t    m_classes[SHARE_CLASSES];
};

static ShareClassList_s s_classLists[SHARE_ENTITIES][SHARE_CLASS_WAYS];

static uint8_t Share_WalkClasses(const uint8_t* const pFrame, const int nEnt, uint16_t* const pClasses)
{
	uint32_t nCount = 0;
	const uint32_t* const pRec = Share_Records(pFrame, nEnt, &nCount);
	uint8_t nClasses = 0;
	for (uint32_t i = 0; i < nCount; ++i)
	{
		const uint16_t nClass = static_cast<uint16_t>((pRec[2 * i] >> 21) & 0x1FF);
		bool bSeen = false;
		for (int c = 0; c < nClasses && !bSeen; ++c)
			bSeen = pClasses[c] == nClass;
		if (bSeen)
			continue;
		if (nClasses == SHARE_CLASSES)
			return SHARE_CLASS_OVERFLOW;
		pClasses[nClasses++] = nClass;
	}
	return nClasses;
}

static uint8_t Share_FrameClasses(const uint8_t* const pFrame, const int nEnt, uint16_t* const pClasses)
{
	const uint64_t nGen = s_nGen.load(std::memory_order_acquire);
	const uint64_t nReady = (nGen << 2) | SHARE_READY;
	ShareClassList_s* const pWays = s_classLists[nEnt];

	for (int w = 0; w < SHARE_CLASS_WAYS; ++w)
	{
		ShareClassList_s& e = pWays[w];
		if (e.m_nTag.load(std::memory_order_acquire) != nReady || e.m_pFrame != pFrame)
			continue;
		const uint8_t nCount = e.m_nCount;
		if (nCount != SHARE_CLASS_OVERFLOW)
			memcpy(pClasses, e.m_classes, sizeof(uint16_t) * nCount);
		if (e.m_nTag.load(std::memory_order_acquire) == nReady)
		{
			s_nClassCached.fetch_add(1, std::memory_order_relaxed);
			return nCount;
		}
		break;
	}

	const uint8_t nCount = Share_WalkClasses(pFrame, nEnt, pClasses);
	s_nClassWalks.fetch_add(1, std::memory_order_relaxed);
	for (int w = 0; w < SHARE_CLASS_WAYS; ++w)
	{
		ShareClassList_s& e = pWays[w];
		uint64_t nTag = e.m_nTag.load(std::memory_order_relaxed);
		if ((nTag & 3) == SHARE_BUSY)
			continue;
		if ((nTag >> 2) >= nGen && (nTag & 3) != SHARE_EMPTY)
			continue;
		if (!e.m_nTag.compare_exchange_strong(nTag, (nGen << 2) | SHARE_BUSY, std::memory_order_acq_rel))
			continue;
		e.m_pFrame = pFrame;
		e.m_nCount = nCount;
		if (nCount != SHARE_CLASS_OVERFLOW)
			memcpy(e.m_classes, pClasses, sizeof(uint16_t) * nCount);
		e.m_nTag.store(nReady, std::memory_order_release);
		break;
	}
	return nCount;
}

// The distinct send classes of the entity's records and this client's row bytes at them.
static bool Share_CollectView(const uint8_t* const pFrame, const int nEnt, const uint8_t* const pRow, ShareView_s& view)
{
	const uint8_t nCount = Share_FrameClasses(pFrame, nEnt, view.m_classes);
	if (nCount == SHARE_CLASS_OVERFLOW)
	{
		view.m_nCount = 0;
		return false;
	}
	for (uint8_t c = 0; c < nCount; ++c)
		view.m_bytes[c] = pRow[view.m_classes[c]];
	view.m_nCount = nCount;
	return true;
}

static bool Share_ViewMatches(const ShareView_s& view, const uint8_t* const pRow)
{
	for (int c = 0; c < view.m_nCount; ++c)
		if (pRow[view.m_classes[c]] != view.m_bytes[c])
			return false;
	return true;
}

// Stored slice layout: fields u16[n], map u16[n] (relative to the first old
// index, 0xFFFF = none), cells per field u8[n], pad to 4, cells u32[nCells],
// old cells u32[sum of cells for fields with a map].
static size_t Share_SliceBytes(const uint32_t nFields, const uint32_t nCells)
{
	const size_t nHead = (5ull * nFields + 3) & ~3ull;
	return nHead + 8ull * nCells;
}

static bool Share_Record(uint8_t* const pWriter, const uint8_t* const pTo, const int nEnt,
	const uint32_t nBaseFields, const uint32_t nBaseCells, const uint32_t nBaseOld,
	DeltaShareEntry_s& entry, const uint64_t nGen)
{
	const uint32_t nFields = Writer_Field<uint32_t>(pWriter, WRITER_OFF_NFIELDS) - nBaseFields;
	const uint32_t nCells = Writer_Field<uint32_t>(pWriter, WRITER_OFF_NCELLS) - nBaseCells;
	const uint32_t nOld = Writer_Field<uint32_t>(pWriter, WRITER_OFF_NOLD) - nBaseOld;
	if (nFields > SHARE_MAX_FIELDS || nCells > SHARE_MAX_CELLS || nOld > nCells)
		return false;

	uint8_t* const pArena = s_pArena[nGen & 1];
	const size_t nBytes = Share_SliceBytes(nFields, nCells);
	const uint32_t nOffset = s_nArenaUsed[nGen & 1].fetch_add(static_cast<uint32_t>(nBytes), std::memory_order_relaxed);
	if (!pArena || nOffset + nBytes > SHARE_ARENA)
		return false;

	uint8_t* const pSlice = pArena + nOffset;
	uint16_t* const pOutFields = reinterpret_cast<uint16_t*>(pSlice);
	uint16_t* const pOutMap = pOutFields + nFields;
	uint8_t* const pOutCount = reinterpret_cast<uint8_t*>(pOutMap + nFields);
	uint32_t* const pOutCells = reinterpret_cast<uint32_t*>(pSlice + ((5ull * nFields + 3) & ~3ull));
	uint32_t* pOutOld = pOutCells + nCells;

	const uint16_t* const pFields = Writer_Array<uint16_t>(pWriter, WRITER_OFF_FIELDS) + nBaseFields;
	const uint16_t* const pMap = Writer_Array<uint16_t>(pWriter, WRITER_OFF_MAP) + nBaseFields;
	const uint8_t* const pOld = Writer_Array<uint8_t>(pWriter, WRITER_OFF_OLD);

	// Appended fields follow the entity's field records in order; the record gives each one's cell count.
	uint32_t nRecords = 0;
	const uint32_t* pRec = Share_Records(pTo, nEnt, &nRecords);
	const uint32_t* const pRecEnd = pRec + 2ull * nRecords;

	const uint16_t nOldBase = static_cast<uint16_t>(nBaseOld);
	uint32_t nCellSum = 0;
	for (uint32_t i = 0; i < nFields; ++i)
	{
		const uint16_t nField = pFields[i];
		while (pRec < pRecEnd && (pRec[0] & 0x7FF) != nField)
			pRec += 2;
		if (pRec >= pRecEnd)
			return false;

		const uint32_t nFieldCells = (pRec[0] >> 13) & 0xFF;
		pRec += 2;
		nCellSum += nFieldCells;

		pOutFields[i] = nField;
		pOutCount[i] = static_cast<uint8_t>(nFieldCells);
		if (pMap[i] == 0xFFFF)
		{
			pOutMap[i] = 0xFFFF;
			continue;
		}
		pOutMap[i] = static_cast<uint16_t>(pMap[i] - nOldBase);
		memcpy(pOutOld, pOld + 16ull * pMap[i], 4ull * nFieldCells);
		pOutOld += nFieldCells;
	}
	if (nCellSum != nCells)
		return false;

	memcpy(pOutCells, Writer_Array<uint32_t>(pWriter, WRITER_OFF_CELLS) + nBaseCells, 4ull * nCells);

	entry.m_nFields = nFields;
	entry.m_nCells = nCells;
	entry.m_nOld = nOld;
	entry.m_nOffset = nOffset;
	return true;
}

static void Share_Replay(uint8_t* const pWriter, const DeltaShareEntry_s& entry, const uint8_t* const pSlice)
{
	const uint32_t nFields = entry.m_nFields;
	const uint32_t nCells = entry.m_nCells;
	const uint16_t* const pInFields = reinterpret_cast<const uint16_t*>(pSlice);
	const uint16_t* const pInMap = pInFields + nFields;
	const uint8_t* const pInCount = reinterpret_cast<const uint8_t*>(pInMap + nFields);
	const uint32_t* const pInCells = reinterpret_cast<const uint32_t*>(pSlice + ((5ull * nFields + 3) & ~3ull));
	const uint32_t* pInOld = pInCells + nCells;

	uint32_t& nOutFields = Writer_Field<uint32_t>(pWriter, WRITER_OFF_NFIELDS);
	uint32_t& nOutCells = Writer_Field<uint32_t>(pWriter, WRITER_OFF_NCELLS);
	uint32_t& nOutOld = Writer_Field<uint32_t>(pWriter, WRITER_OFF_NOLD);
	uint16_t* const pFields = Writer_Array<uint16_t>(pWriter, WRITER_OFF_FIELDS) + nOutFields;
	uint16_t* const pMap = Writer_Array<uint16_t>(pWriter, WRITER_OFF_MAP) + nOutFields;
	uint8_t* const pOld = Writer_Array<uint8_t>(pWriter, WRITER_OFF_OLD);

	const uint16_t nOldBase = static_cast<uint16_t>(nOutOld);
	memcpy(pFields, pInFields, 2ull * nFields);
	for (uint32_t i = 0; i < nFields; ++i)
	{
		if (pInMap[i] == 0xFFFF)
		{
			pMap[i] = 0xFFFF;
			continue;
		}
		const uint16_t nIndex = static_cast<uint16_t>(nOldBase + pInMap[i]);
		pMap[i] = nIndex;
		memcpy(pOld + 16ull * nIndex, pInOld, 4ull * pInCount[i]);
		pInOld += pInCount[i];
	}
	memcpy(Writer_Array<uint32_t>(pWriter, WRITER_OFF_CELLS) + nOutCells, pInCells, 4ull * nCells);

	nOutFields += nFields;
	nOutCells += nCells;
	nOutOld += entry.m_nOld;
}

// Runs the engine body and compares what it appended with a stored slice.
static int64_t Share_Verify(uint8_t* const pWriter, const DeltaShareEntry_s& entry, const uint8_t* const pSlice,
	const int64_t nResult)
{
	const uint32_t nFields = entry.m_nFields;
	const uint32_t nCells = entry.m_nCells;
	const uint32_t nNowFields = Writer_Field<uint32_t>(pWriter, WRITER_OFF_NFIELDS);
	const uint32_t nNowCells = Writer_Field<uint32_t>(pWriter, WRITER_OFF_NCELLS);
	const uint32_t* const pInCells = reinterpret_cast<const uint32_t*>(pSlice + ((5ull * nFields + 3) & ~3ull));
	const bool bOk = nResult == entry.m_nResult && nNowFields >= nFields && nNowCells >= nCells
		&& memcmp(Writer_Array<uint16_t>(pWriter, WRITER_OFF_FIELDS) + (nNowFields - nFields), pSlice, 2ull * nFields) == 0
		&& memcmp(Writer_Array<uint32_t>(pWriter, WRITER_OFF_CELLS) + (nNowCells - nCells), pInCells, 4ull * nCells) == 0;
	if (!bOk && s_nVerifyFails.fetch_add(1, std::memory_order_relaxed) < 16)
		Warning(eDLL_T::SERVER, "[DELTA-SHARE] verify: entity %d stored %lld fields vs computed %lld -- MISMATCH\n",
			entry.m_nEnt, static_cast<long long>(entry.m_nResult), static_cast<long long>(nResult));
	return nResult;
}

static int64_t Hook_SnapDelta_Entity(uint8_t* pWriter, int nEnt, int nEntFrom, uint8_t* pTo, uint8_t* pFrom,
	int nViewTo, int nViewFrom, int a8, int a9, void* pCtx)
{
	if (!NetMode_LeverOn(sv_snapshot_delta_share.GetInt()) || !pWriter || !pCtx || !pTo || !pFrom || nEnt < 0 || nEnt >= SHARE_ENTITIES
		|| nViewTo < 0 || nViewFrom < 0 || nViewTo > VIEW_MAX || nViewFrom > VIEW_MAX)
		return v_SnapDelta_Entity(pWriter, nEnt, nEntFrom, pTo, pFrom, nViewTo, nViewFrom, a8, a9, pCtx);

	const uint64_t nGen = s_nGen.load(std::memory_order_acquire);
	DeltaShareEntry_s* const pWays = s_entries[nEnt];
	const uint8_t* const pRowTo = Share_ViewRow(pCtx, nViewTo);
	const uint8_t* const pRowFrom = Share_ViewRow(pCtx, nViewFrom);

	for (int w = 0; w < SHARE_WAYS; ++w)
	{
		DeltaShareEntry_s& e = pWays[w];
		const uint64_t nTag = e.m_nTag.load(std::memory_order_acquire);
		if (nTag != ((nGen << 2) | SHARE_READY))
			continue;
		if (e.m_pTo != pTo || e.m_pFrom != pFrom || e.m_nEnt != nEnt || e.m_nEntFrom != nEntFrom
			|| !Share_ViewMatches(e.m_viewTo, pRowTo) || !Share_ViewMatches(e.m_viewFrom, pRowFrom))
			continue;
		const DeltaShareEntry_s copy = { {}, e.m_pTo, e.m_pFrom, e.m_nEnt, e.m_nEntFrom, e.m_viewTo, e.m_viewFrom,
			e.m_nResult, e.m_nFields, e.m_nCells, e.m_nOld, e.m_nOffset };
		if (e.m_nTag.load(std::memory_order_acquire) != nTag)
			break;

		const uint8_t* const pSlice = s_pArena[nGen & 1] + copy.m_nOffset;
		s_nHits.fetch_add(1, std::memory_order_relaxed);
		if (sv_snapshot_delta_share_verify.GetBool())
			return Share_Verify(pWriter, copy, pSlice,
				v_SnapDelta_Entity(pWriter, nEnt, nEntFrom, pTo, pFrom, nViewTo, nViewFrom, a8, a9, pCtx));
		Share_Replay(pWriter, copy, pSlice);
		return copy.m_nResult;
	}

	// Claim an empty or stale way and record this computation into it.
	DeltaShareEntry_s* pClaim = nullptr;
	for (int w = 0; w < SHARE_WAYS && !pClaim; ++w)
	{
		DeltaShareEntry_s& e = pWays[w];
		uint64_t nTag = e.m_nTag.load(std::memory_order_relaxed);
		if ((nTag & 3) == SHARE_BUSY)
			continue;
		if ((nTag >> 2) >= nGen && (nTag & 3) != SHARE_EMPTY)
			continue;
		if (e.m_nTag.compare_exchange_strong(nTag, (nGen << 2) | SHARE_BUSY, std::memory_order_acq_rel))
			pClaim = &e;
	}

	const uint32_t nBaseFields = Writer_Field<uint32_t>(pWriter, WRITER_OFF_NFIELDS);
	const uint32_t nBaseCells = Writer_Field<uint32_t>(pWriter, WRITER_OFF_NCELLS);
	const uint32_t nBaseOld = Writer_Field<uint32_t>(pWriter, WRITER_OFF_NOLD);
	const int64_t nResult = v_SnapDelta_Entity(pWriter, nEnt, nEntFrom, pTo, pFrom, nViewTo, nViewFrom, a8, a9, pCtx);

	if (!pClaim)
	{
		s_nUncached.fetch_add(1, std::memory_order_relaxed);
		return nResult;
	}

	pClaim->m_pTo = pTo;
	pClaim->m_pFrom = pFrom;
	pClaim->m_nEnt = nEnt;
	pClaim->m_nEntFrom = nEntFrom;
	pClaim->m_nResult = nResult;
	const bool bStored = Share_CollectView(pTo, nEnt, pRowTo, pClaim->m_viewTo)
		&& Share_CollectView(pFrom, nEntFrom, pRowFrom, pClaim->m_viewFrom)
		&& Share_Record(pWriter, pTo, nEnt, nBaseFields, nBaseCells, nBaseOld, *pClaim, nGen);
	pClaim->m_nTag.store((nGen << 2) | (bStored ? SHARE_READY : SHARE_EMPTY), std::memory_order_release);
	s_nMisses.fetch_add(1, std::memory_order_relaxed);
	return nResult;
}

void SnapshotDeltaShare_NewTick(void)
{
	if (!v_SnapDelta_Entity)
		return;

	const uint64_t nGen = s_nGen.load(std::memory_order_relaxed) + 1;
	if (NetMode_LeverOn(sv_snapshot_delta_share.GetInt()) && !s_pArena[0])
	{
		for (uint8_t*& pArena : s_pArena)
			pArena = static_cast<uint8_t*>(VirtualAlloc(nullptr, SHARE_ARENA, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
		if (!s_pArena[0] || !s_pArena[1])
			Warning(eDLL_T::SERVER, "[DELTA-SHARE] arena allocation failed -- deltas are not shared\n");
	}
	s_nArenaUsed[nGen & 1].store(0, std::memory_order_relaxed);
	s_nGen.store(nGen, std::memory_order_release);

	const int nReport = sv_snapshot_delta_share_report.GetInt();
	if (nReport > 0 && ++s_nTicks % static_cast<uint32_t>(nReport) == 0)
	{
		const uint64_t nHits = s_nHits.exchange(0), nMisses = s_nMisses.exchange(0), nUncached = s_nUncached.exchange(0);
		const uint64_t nAll = nHits + nMisses + nUncached;
		DevMsg(eDLL_T::SERVER, "[DELTA-SHARE] %u ticks: %llu shared, %llu computed, %llu uncached (%.1f%% shared), "
			"verify failures %llu, arena %u KB, class lists walked %llu, cached %llu\n", static_cast<uint32_t>(nReport),
			static_cast<unsigned long long>(nHits), static_cast<unsigned long long>(nMisses),
			static_cast<unsigned long long>(nUncached), nAll ? 100.0 * nHits / nAll : 0.0,
			static_cast<unsigned long long>(s_nVerifyFails.load()),
			s_nArenaUsed[(nGen - 1) & 1].load(std::memory_order_relaxed) / 1024,
			static_cast<unsigned long long>(s_nClassWalks.exchange(0)), static_cast<unsigned long long>(s_nClassCached.exchange(0)));
	}
}

///////////////////////////////////////////////////////////////////////////////
void VSnapshotDeltaShare::GetAdr(void) const
{
	LogFunAdr("SnapDelta_Entity", v_SnapDelta_Entity);
}

void VSnapshotDeltaShare::GetFun(void) const
{
	// Entity delta against a baseline: mov dword [rax-38h], 0FFEEFFEEh (unset old-cell pattern) in the prologue.
	Module_FindPattern(g_GameDll,
		"48 8B C4 48 89 58 08 48 89 68 10 48 89 70 18 57 41 54 41 55 41 56 41 57 48 83 EC 50 C7 40 C8 EE FF EE FF 48 8B F1")
		.GetPtr(v_SnapDelta_Entity);
	if (!v_SnapDelta_Entity)
		Warning(eDLL_T::SERVER, "[DELTA-SHARE] entity delta pattern unresolved -- sv_snapshot_delta_share has no effect\n");
}

void VSnapshotDeltaShare::Detour(const bool bAttach) const
{
	if (v_SnapDelta_Entity)
		DetourSetup(&v_SnapDelta_Entity, &Hook_SnapDelta_Entity, bAttach);
}
