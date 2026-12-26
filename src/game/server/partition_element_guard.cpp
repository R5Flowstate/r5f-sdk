//=============================================================================//
//
// Purpose: spatial-partition element guard.
//
// Every partition query (four enumerate entry points) hands each element in
// range to the caller's enumerator, and the readers behind them (pusher
// search, trace entity lists, rays, trigger touches) dereference the
// element and its collideable (element +0x10) without a check. An element
// whose entity was freed reaches them. The enumerator is wrapped so such an
// element is skipped, and reported with the class and tick it destroyed its
// partition handle at (a ring of recent handle destroys).
//
//=============================================================================//
#include "core/stdafx.h"
#include "tier0/commandline.h"
#include "game/server/util_server.h"
#include "partition_element_guard.h"

#include <atomic>

typedef int64_t(__fastcall* PFN_PartitionEnumerate)(void* pPartition, uint16_t nMask, void* pShape, uint64_t nArg, void* pEnumerator);
typedef int64_t(__fastcall* PFN_EnumElement)(void* pEnumerator, void* pHandleEntity);
typedef void(__fastcall* PFN_DestroyPartitionHandle)(void* pCollision);
typedef void(__fastcall* PFN_EntitySpawnBase)(void* pEntity);
typedef uint32_t(__fastcall* PFN_PoolAlloc)(void* pPool);
typedef void*(__fastcall* PFN_PoolFree)(void* pPool, uint32_t nHandle);
typedef void(__fastcall* PFN_CollisionChangeEnd)(void* pCollision);
typedef void(__fastcall* PFN_MarkPartitionDirty)(void* pCollision);

static constexpr int PARTITION_ENUMERATES = 4;
static PFN_PartitionEnumerate v_PartitionEnumerate[PARTITION_ENUMERATES] = {};
static PFN_DestroyPartitionHandle v_DestroyPartitionHandle = nullptr;
static PFN_EntitySpawnBase v_EntitySpawnBase = nullptr;
static PFN_PoolAlloc v_PoolAlloc = nullptr;
static PFN_PoolFree v_PoolFree = nullptr;
static PFN_CollisionChangeEnd v_CollisionChangeEnd = nullptr;
static PFN_MarkPartitionDirty v_MarkPartitionDirty = nullptr;
static const uint8_t* s_pPartitionThreadState = nullptr; // per engine thread index: write flag 1, read depth +2
static constexpr ptrdiff_t TLS_OFF_ENGINE_THREAD = 0x8;

static constexpr ptrdiff_t HANDLEENT_OFF_COLLIDEABLE = 0x10;  // what the server collideable lookup returns
static constexpr ptrdiff_t COLLISION_OFF_OUTER = 0x8;         // the IHandleEntity the partition element holds
static constexpr ptrdiff_t COLLISION_OFF_PARTITION = 0x36;    // uint16 partition handle, 0 = none
static constexpr int       ENUMERATOR_SLOT_ELEMENT = 1;

// Partition object: 64-byte records shared by leaves and tree nodes.
static constexpr ptrdiff_t PARTITION_OFF_RECORDS  = 0x20;
static constexpr ptrdiff_t PARTITION_OFF_CAPACITY = 0x38;
static constexpr ptrdiff_t PARTITION_OFF_LOCK     = 0x50;  // held exclusive while the record array grows
static constexpr ptrdiff_t PARTITION_OFF_ROOT     = 0x48;  // uint16 root record
static constexpr ptrdiff_t RECORD_OFF_PARENT      = 0x2E;
static constexpr ptrdiff_t RECORD_OFF_CHILD0      = 0x30;  // both 0 on a leaf
static constexpr ptrdiff_t RECORD_OFF_CHILD1      = 0x32;
static constexpr ptrdiff_t RECORD_OFF_CELL        = 0x36;
static constexpr ptrdiff_t RECORD_OFF_ELEMENT     = 0x38;
static constexpr int       RECORD_SIZE            = 0x40;
static uint8_t* s_pPartition = nullptr;
static constexpr ptrdiff_t ENTITY_OFF_COLLISION = 0x328;

// Who allocated each partition record (leaf or tree node) most recently.
struct RecordOrigin_s
{
	uint32_t m_nCaller; // module offset
	int      m_nTick;
	DWORD    m_nThread;
	uintptr_t m_nSpawnVtbl; // class the entity spawned as, when the record came from a spawn
	uint32_t m_nFreeCaller; // 0 while allocated
	int      m_nFreeTick;
	std::atomic<uintptr_t> m_nIndexedElem; // element this record is listed under in the element index
};
static constexpr uint32_t RECORD_INDEX_MASK = 0x7FFF;
static RecordOrigin_s s_origins[RECORD_INDEX_MASK + 1];

//-----------------------------------------------------------------------------
// Element index: the records each element was inserted under and its last
// handle destroy, so every check costs a few probes instead of a record scan.
//-----------------------------------------------------------------------------
static constexpr int ELEMENT_HANDLES = 4;
struct ElementEntry_s
{
	uintptr_t m_pElem;  // 0 = never used
	uint16_t  m_handles[ELEMENT_HANDLES];
	uintptr_t m_nDestroyVtbl;
	int       m_nDestroyTick;
	DWORD     m_nDestroyThread;
	uint16_t  m_nDestroyHandle;
	bool      m_bDestroyed;
};
static constexpr uint32_t ELEMENT_INDEX_BITS = 16;
static constexpr uint32_t ELEMENT_INDEX_SIZE = 1u << ELEMENT_INDEX_BITS;
static constexpr int ELEMENT_INDEX_PROBES = 16;
static ElementEntry_s s_elements[ELEMENT_INDEX_SIZE];
static SRWLOCK s_elementLock = SRWLOCK_INIT;
static std::atomic<long> s_nIndexFull{ 0 };

static bool Element_Live(const ElementEntry_s& e)
{
	for (const uint16_t h : e.m_handles)
		if (h)
			return true;
	return false;
}

// Caller holds s_elementLock. A slot with no handles is reused (its destroy note goes with it).
static ElementEntry_s* Element_Find(const uintptr_t pElem, const bool bCreate)
{
	const uint32_t nHash = static_cast<uint32_t>(((pElem >> 4) * 0x9E3779B97F4A7C15ull) >> (64 - ELEMENT_INDEX_BITS));
	ElementEntry_s* pFree = nullptr;
	for (int i = 0; i < ELEMENT_INDEX_PROBES; ++i)
	{
		ElementEntry_s& e = s_elements[(nHash + i) & (ELEMENT_INDEX_SIZE - 1)];
		if (e.m_pElem == pElem)
			return &e;
		if (!pFree && (!e.m_pElem || !Element_Live(e)))
			pFree = &e;
		if (!e.m_pElem)
			break;
	}
	if (!bCreate)
		return nullptr;
	if (!pFree)
	{
		const long k = s_nIndexFull.fetch_add(1, std::memory_order_relaxed) + 1;
		if (k <= 8 || (k & 0x3FF) == 0)
			Warning(eDLL_T::SERVER, "[PARTITION-GUARD] element index full #%ld: element %p not tracked\n", k, reinterpret_cast<void*>(pElem));
		return nullptr;
	}
	memset(pFree, 0, sizeof(*pFree));
	pFree->m_pElem = pElem;
	return pFree;
}

static void Element_AddHandle(const uintptr_t pElem, const uint16_t nHandle)
{
	AcquireSRWLockExclusive(&s_elementLock);
	if (ElementEntry_s* const e = Element_Find(pElem, true))
	{
		int nSlot = -1;
		for (int i = 0; i < ELEMENT_HANDLES; ++i)
		{
			if (e->m_handles[i] == nHandle)
			{
				nSlot = -2;
				break;
			}
			if (nSlot == -1 && !e->m_handles[i])
				nSlot = i;
		}
		if (nSlot == -1)
		{
			memmove(e->m_handles, e->m_handles + 1, sizeof(e->m_handles) - sizeof(e->m_handles[0]));
			nSlot = ELEMENT_HANDLES - 1;
		}
		if (nSlot >= 0)
			e->m_handles[nSlot] = nHandle;
	}
	ReleaseSRWLockExclusive(&s_elementLock);
}

static void Element_RemoveHandle(const uintptr_t pElem, const uint16_t nHandle)
{
	AcquireSRWLockExclusive(&s_elementLock);
	if (ElementEntry_s* const e = Element_Find(pElem, false))
		for (uint16_t& h : e->m_handles)
			if (h == nHandle)
				h = 0;
	ReleaseSRWLockExclusive(&s_elementLock);
}

static int Element_Handles(const uintptr_t pElem, uint16_t (&out)[ELEMENT_HANDLES])
{
	int n = 0;
	AcquireSRWLockExclusive(&s_elementLock);
	if (const ElementEntry_s* const e = Element_Find(pElem, false))
		for (const uint16_t h : e->m_handles)
			if (h)
				out[n++] = h;
	ReleaseSRWLockExclusive(&s_elementLock);
	return n;
}

static bool Guard_LinkedLeaf(const uint8_t* pRecords, int nCapacity, uint32_t i);
static int Guard_DescribeRecord(uint32_t nHandle, char* pszOut, size_t nSize);
static const char* Guard_ClassName(uintptr_t nVtbl);
static bool Guard_InModule(uintptr_t p);

// A fixed slice per call, rolling over the whole array: every linked leaf whose
// element is a live entity must be that entity's current handle; a mismatch is a
// record the entity lost track of.
static constexpr int AUDIT_SLICE = 64;
static void Guard_AuditLinkedLeaves(void)
{
	SRWLOCK* const pLock = reinterpret_cast<SRWLOCK*>(s_pPartition + PARTITION_OFF_LOCK);
	if (!TryAcquireSRWLockShared(pLock))
		return;
	static std::atomic<long> s_nLost{ 0 };
	static int s_nCursor = 1;
	const uint8_t* const pRecords = *reinterpret_cast<uint8_t* const*>(s_pPartition + PARTITION_OFF_RECORDS);
	const int nCapacity = *reinterpret_cast<const int*>(s_pPartition + PARTITION_OFF_CAPACITY);
	for (int nStep = 0; pRecords && nCapacity > 1 && nStep < AUDIT_SLICE; ++nStep)
	{
		if (s_nCursor >= nCapacity)
			s_nCursor = 1;
		const int i = s_nCursor++;
		const uintptr_t pEnt = *reinterpret_cast<const uintptr_t*>(pRecords + i * RECORD_SIZE + RECORD_OFF_ELEMENT);
		if (!pEnt || !Guard_LinkedLeaf(pRecords, nCapacity, static_cast<uint32_t>(i)))
			continue;
		const uintptr_t nVtbl = *reinterpret_cast<const uintptr_t*>(pEnt);
		if (!Guard_InModule(nVtbl))
			continue; // freed: the stale-element report covers it
		const uintptr_t pColl = *reinterpret_cast<const uintptr_t*>(pEnt + HANDLEENT_OFF_COLLIDEABLE);
		if (pColl != pEnt + ENTITY_OFF_COLLISION)
			continue; // static props and other non-entity elements
		const uint16_t nCur = *reinterpret_cast<const uint16_t*>(pColl + COLLISION_OFF_PARTITION);
		if (nCur == i)
			continue;
		const long k = s_nLost.fetch_add(1, std::memory_order_relaxed) + 1;
		if (k > 48 && (k & 0xFF) != 0)
			continue;
		char szRec[384];
		Guard_DescribeRecord(static_cast<uint32_t>(i), szRec, sizeof(szRec));
		const char* const pszClass = Guard_ClassName(nVtbl);
		Warning(eDLL_T::SERVER, "[PARTITION-GUARD] lost record #%ld: %s %p holds handle %u, but record %s still links it (tick %d)\n",
			k, pszClass ? pszClass : "?", reinterpret_cast<void*>(pEnt), nCur, szRec, gpGlobals ? gpGlobals->tickCount : -1);
	}
	ReleaseSRWLockShared(pLock);
}

static uint32_t __fastcall Hook_PoolAlloc(void* pPool)
{
	const uint32_t nHandle = v_PoolAlloc(pPool);
	if (pPool == s_pPartition && nHandle != 0xFFFFFFFFu)
	{
		if (ThreadInServerFrameThread())
			Guard_AuditLinkedLeaves();
		RecordOrigin_s& o = s_origins[nHandle & RECORD_INDEX_MASK];
		o.m_nCaller = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(_ReturnAddress()) - g_GameDll.GetModuleBase());
		o.m_nTick = gpGlobals ? gpGlobals->tickCount : -1;
		o.m_nThread = GetCurrentThreadId();
		o.m_nSpawnVtbl = 0;
		o.m_nFreeCaller = 0;
	}
	return nHandle;
}

// An insert into a record the pool already freed restructures the tree around
// that record's stale links. The dirty flush inserts under the handle the entity
// holds at flush time, so an entity whose handle was destroyed after it was queued
// (a grapple hook during its Spawn) arrives here with handle 0.
bool PartitionGuard_CheckInsert(void* const pPartition, const uint32_t nHandle, void* const pRet)
{
	if (pPartition != s_pPartition)
		return true;
	const QWORD nBase = g_GameDll.GetModuleBase();
	if (!nHandle)
	{
		static std::atomic<long> s_nNullInserts{ 0 };
		const long k = s_nNullInserts.fetch_add(1, std::memory_order_relaxed) + 1;
		if (k <= 16 || (k & 0x3FF) == 0)
			Warning(eDLL_T::SERVER, "[PARTITION-GUARD] refused insert with no handle #%ld from r5apex_ds+0x%llX (tick %d)\n",
				k, static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(pRet) - nBase), gpGlobals ? gpGlobals->tickCount : -1);
		return false;
	}
	const RecordOrigin_s& o = s_origins[nHandle & RECORD_INDEX_MASK];
	if (!o.m_nFreeCaller)
		return true;
	static std::atomic<long> s_nFreedInserts{ 0 };
	const long k = s_nFreedInserts.fetch_add(1, std::memory_order_relaxed) + 1;
	if (k > 32 && (k & 0xFF) != 0)
		return true;
	Warning(eDLL_T::SERVER, "[PARTITION-GUARD] insert into freed record #%ld: handle %u from r5apex_ds+0x%llX (tick %d, thread %lu); freed at r5apex_ds+0x%X tick %d\n",
		k, nHandle, static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(pRet) - nBase), gpGlobals ? gpGlobals->tickCount : -1,
		GetCurrentThreadId(), o.m_nFreeCaller, o.m_nFreeTick);
	return true;
}

static void* __fastcall Hook_PoolFree(void* pPool, uint32_t nHandle)
{
	if (pPool == s_pPartition)
	{
		RecordOrigin_s& o = s_origins[nHandle & RECORD_INDEX_MASK];
		o.m_nFreeCaller = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(_ReturnAddress()) - g_GameDll.GetModuleBase());
		o.m_nFreeTick = gpGlobals ? gpGlobals->tickCount : -1;
		const uintptr_t pElem = o.m_nIndexedElem.exchange(0, std::memory_order_acq_rel);
		if (pElem)
			Element_RemoveHandle(pElem, static_cast<uint16_t>(nHandle));
	}
	return v_PoolFree(pPool, nHandle);
}

// After an upsert: list the record under the element it now holds. A record
// re-inserted for the same element (every move) costs one compare.
void PartitionGuard_OnInserted(void* const pPartition, const uint32_t nHandle)
{
	if (pPartition != s_pPartition || !nHandle || nHandle > RECORD_INDEX_MASK)
		return;
	const uint8_t* const pRecords = *reinterpret_cast<uint8_t* const*>(s_pPartition + PARTITION_OFF_RECORDS);
	if (!pRecords)
		return;
	const uintptr_t pElem = *reinterpret_cast<const uintptr_t*>(pRecords + nHandle * RECORD_SIZE + RECORD_OFF_ELEMENT);
	RecordOrigin_s& o = s_origins[nHandle];
	uintptr_t pOld = o.m_nIndexedElem.load(std::memory_order_acquire);
	if (pOld == pElem || !o.m_nIndexedElem.compare_exchange_strong(pOld, pElem, std::memory_order_acq_rel))
		return;
	if (pOld)
		Element_RemoveHandle(pOld, static_cast<uint16_t>(nHandle));
	if (pElem)
		Element_AddHandle(pElem, static_cast<uint16_t>(nHandle));
}

static bool Guard_InModule(const uintptr_t p)
{
	const QWORD nBase = g_GameDll.GetModuleBase();
	return p >= nBase && p < nBase + g_GameDll.GetModuleSize();
}

// A live element (entity or static prop) and its collideable both carry
// vtables in the game module; a freed one holds heap words there.
static bool Guard_LiveElement(const uintptr_t pElem)
{
	if (!pElem || !Guard_InModule(*reinterpret_cast<const uintptr_t*>(pElem)))
		return false;
	const uintptr_t pColl = *reinterpret_cast<const uintptr_t*>(pElem + HANDLEENT_OFF_COLLIDEABLE);
	return pColl && Guard_InModule(*reinterpret_cast<const uintptr_t*>(pColl));
}

// RTTI class name behind a vtable in the game module (".?AVName@@"), or nullptr.
static const char* Guard_ClassName(const uintptr_t nVtbl)
{
	if (!Guard_InModule(nVtbl) || !Guard_InModule(nVtbl - 8))
		return nullptr;
	const uintptr_t nCol = *reinterpret_cast<const uintptr_t*>(nVtbl - 8);
	if (!Guard_InModule(nCol) || !Guard_InModule(nCol + 0x10))
		return nullptr;
	const uintptr_t nTd = g_GameDll.GetModuleBase() + *reinterpret_cast<const uint32_t*>(nCol + 0xC);
	if (!Guard_InModule(nTd + 0x10))
		return nullptr;
	return reinterpret_cast<const char*>(nTd + 0x10);
}

// Last partition-handle destroy of an element.
struct DestroyRecord_s
{
	uintptr_t m_nVtbl;
	int       m_nTick;
	uint16_t  m_nHandle;
	DWORD     m_nThread;
};

static void Element_NoteDestroy(const uintptr_t pElem, const DestroyRecord_s& r)
{
	AcquireSRWLockExclusive(&s_elementLock);
	if (ElementEntry_s* const e = Element_Find(pElem, true))
	{
		e->m_bDestroyed = true;
		e->m_nDestroyVtbl = r.m_nVtbl;
		e->m_nDestroyTick = r.m_nTick;
		e->m_nDestroyHandle = r.m_nHandle;
		e->m_nDestroyThread = r.m_nThread;
	}
	ReleaseSRWLockExclusive(&s_elementLock);
}

static bool Guard_FindDestroy(const uintptr_t pElem, DestroyRecord_s& out)
{
	bool bFound = false;
	AcquireSRWLockExclusive(&s_elementLock);
	if (const ElementEntry_s* const e = Element_Find(pElem, false))
	{
		if (e->m_bDestroyed)
		{
			out = { e->m_nDestroyVtbl, e->m_nDestroyTick, e->m_nDestroyHandle, e->m_nDestroyThread };
			bFound = true;
		}
	}
	ReleaseSRWLockExclusive(&s_elementLock);
	return bFound;
}

// A record is in the tree when it is the root or its parent links back to it;
// freed records and tree nodes keep stale element words.
static bool Guard_LinkedLeaf(const uint8_t* const pRecords, const int nCapacity, const uint32_t i)
{
	const uint8_t* const pRec = pRecords + i * RECORD_SIZE;
	if (*reinterpret_cast<const uint16_t*>(pRec + RECORD_OFF_CHILD0) || *reinterpret_cast<const uint16_t*>(pRec + RECORD_OFF_CHILD1))
		return false;
	// Freed nodes keep their child words, so every link up to the root must hold.
	uint32_t nChild = i;
	for (int nDepth = 0; nDepth < 96; ++nDepth)
	{
		const uint16_t nParent = *reinterpret_cast<const uint16_t*>(pRecords + nChild * RECORD_SIZE + RECORD_OFF_PARENT);
		if (!nParent)
			return *reinterpret_cast<const uint16_t*>(s_pPartition + PARTITION_OFF_ROOT) == nChild;
		if (nParent >= nCapacity)
			return false;
		const uint8_t* const pPar = pRecords + nParent * RECORD_SIZE;
		if (*reinterpret_cast<const uint16_t*>(pPar + RECORD_OFF_CHILD0) != nChild && *reinterpret_cast<const uint16_t*>(pPar + RECORD_OFF_CHILD1) != nChild)
			return false;
		nChild = nParent;
	}
	return false;
}

// Linked leaves other than nSkip that still name pEnt, from the element index.
// The enumerate entry points already hold the partition lock shared, so their
// callers pass bLock false.
static int Guard_FindRecords(const uintptr_t pEnt, const uint32_t nSkip, uint32_t* const pOut, const int nMax, const bool bLock, const bool bLinkedOnly = true)
{
	if (!s_pPartition || !pEnt)
		return 0;
	uint16_t handles[ELEMENT_HANDLES];
	const int nHandles = Element_Handles(pEnt, handles);
	if (!nHandles)
		return 0;
	SRWLOCK* const pLock = reinterpret_cast<SRWLOCK*>(s_pPartition + PARTITION_OFF_LOCK);
	if (bLock && !TryAcquireSRWLockShared(pLock))
		return 0;
	const uint8_t* const pRecords = *reinterpret_cast<uint8_t* const*>(s_pPartition + PARTITION_OFF_RECORDS);
	const int nCapacity = *reinterpret_cast<const int*>(s_pPartition + PARTITION_OFF_CAPACITY);
	int n = 0;
	for (int k = 0; pRecords && k < nHandles && n < nMax; ++k)
	{
		const uint32_t i = handles[k];
		if (i != nSkip && static_cast<int>(i) < nCapacity
			&& *reinterpret_cast<const uintptr_t*>(pRecords + i * RECORD_SIZE + RECORD_OFF_ELEMENT) == pEnt
			&& (!bLinkedOnly || Guard_LinkedLeaf(pRecords, nCapacity, i)))
			pOut[n++] = i;
	}
	if (bLock)
		ReleaseSRWLockShared(pLock);
	return n;
}

static int Guard_DescribeRecord(const uint32_t nHandle, char* const pszOut, const size_t nSize)
{
	const uint8_t* const pRecords = *reinterpret_cast<uint8_t* const*>(s_pPartition + PARTITION_OFF_RECORDS);
	const uint8_t* const pRec = pRecords + nHandle * RECORD_SIZE;
	const RecordOrigin_s& o = s_origins[nHandle & RECORD_INDEX_MASK];
	const char* const pszSpawn = o.m_nSpawnVtbl ? Guard_ClassName(o.m_nSpawnVtbl) : nullptr;
	char szFree[64] = "allocated";
	if (o.m_nFreeCaller)
		snprintf(szFree, sizeof(szFree), "FREED at r5apex_ds+0x%X tick %d", o.m_nFreeCaller, o.m_nFreeTick);
	const uint16_t nCell = *reinterpret_cast<const uint16_t*>(pRec + RECORD_OFF_CELL);
	char szCell[64] = "";
	if (nCell != 0xFFFF)
	{
		const uint8_t* const pCells = *reinterpret_cast<uint8_t* const*>(s_pPartition + 0x28);
		const uint8_t* const pNode = pCells + (nCell >> 2) * 128;
		snprintf(szCell, sizeof(szCell), " slot handle %u bits 0x%X", *reinterpret_cast<const uint32_t*>(pNode + 112 + 4 * (nCell & 3)),
			*reinterpret_cast<const uint32_t*>(pNode + 108));
	}
	return snprintf(pszOut, nSize, "%u (parent %u, children %u/%u, count %u, key %llX, cell %u%s, made at r5apex_ds+0x%X tick %d thread %lu, spawned as %s, %s)", nHandle,
		*reinterpret_cast<const uint16_t*>(pRec + RECORD_OFF_PARENT),
		*reinterpret_cast<const uint16_t*>(pRec + RECORD_OFF_CHILD0), *reinterpret_cast<const uint16_t*>(pRec + RECORD_OFF_CHILD1),
		*reinterpret_cast<const uint16_t*>(pRec + 0x34), static_cast<unsigned long long>(*reinterpret_cast<const uint64_t*>(pRec + 0x20)),
		nCell, szCell, o.m_nCaller, o.m_nTick, o.m_nThread, pszSpawn ? pszSpawn : "-", szFree);
}

// After the engine removes an entity's handle, no other record may name it.
static void Guard_CheckOrphans(const uintptr_t pEnt, const uint16_t nHandle, const uintptr_t nVtbl)
{
	uint32_t orphans[4];
	const int n = Guard_FindRecords(pEnt, nHandle, orphans, 4, true);
	if (!n)
		return;
	static std::atomic<long> s_nOrphans{ 0 };
	const long k = s_nOrphans.fetch_add(1, std::memory_order_relaxed) + 1;
	if (k > 32 && (k & 0xFF) != 0)
		return;
	char szRecs[800];
	int nLen = 0;
	for (int i = 0; i < n && nLen < static_cast<int>(sizeof(szRecs)) - 300; ++i)
	{
		if (i)
			nLen += snprintf(szRecs + nLen, sizeof(szRecs) - nLen, ", ");
		nLen += Guard_DescribeRecord(orphans[i], szRecs + nLen, sizeof(szRecs) - nLen);
	}
	const char* const pszClass = Guard_ClassName(nVtbl);
	Warning(eDLL_T::SERVER, "[PARTITION-GUARD] orphan record #%ld: %s destroyed handle %u (tick %d, thread %lu) but record %s still names element %p\n",
		k, pszClass ? pszClass : "?", nHandle, gpGlobals ? gpGlobals->tickCount : -1, GetCurrentThreadId(), szRecs, reinterpret_cast<void*>(pEnt));
}

static uint32_t Guard_EngineThreadIndex(void)
{
	const uint8_t* const* const pSlots = reinterpret_cast<const uint8_t* const*>(__readgsqword(0x58));
	return (pSlots && pSlots[0]) ? *reinterpret_cast<const uint32_t*>(pSlots[0] + TLS_OFF_ENGINE_THREAD) : 0xFFFFFFFFu;
}

// A create that leaves another linked leaf naming the same element leaks that
// leaf: the entity only remembers its newest handle.
static void Guard_CheckCreate(const char* const pszPath, void* const pCollision, const uint16_t nBefore, const int nWriterBefore, const uint32_t nIndex)
{
	const uintptr_t nColl = reinterpret_cast<uintptr_t>(pCollision);
	const uint16_t nAfter = *reinterpret_cast<const uint16_t*>(nColl + COLLISION_OFF_PARTITION);
	if (nBefore || !nAfter)
		return;
	const uintptr_t pEnt = *reinterpret_cast<const uintptr_t*>(nColl + COLLISION_OFF_OUTER);
	uint32_t others[4];
	const int n = Guard_FindRecords(pEnt, nAfter, others, 4, true);
	if (!n)
		return;
	static std::atomic<long> s_nDoubles{ 0 };
	const long k = s_nDoubles.fetch_add(1, std::memory_order_relaxed) + 1;
	if (k > 32 && (k & 0xFF) != 0)
		return;
	char szRecs[800];
	int nLen = 0;
	for (int i = 0; i < n && nLen < static_cast<int>(sizeof(szRecs)) - 300; ++i)
	{
		if (i)
			nLen += snprintf(szRecs + nLen, sizeof(szRecs) - nLen, ", ");
		nLen += Guard_DescribeRecord(others[i], szRecs + nLen, sizeof(szRecs) - nLen);
	}
	const char* const pszClass = pEnt ? Guard_ClassName(*reinterpret_cast<const uintptr_t*>(pEnt)) : nullptr;
	Warning(eDLL_T::SERVER, "[PARTITION-GUARD] double record #%ld: %s gave %s %p handle %u while record %s already links it (thread %lu, engine index %u, write flag before %d, tick %d)\n",
		k, pszPath, pszClass ? pszClass : "?", reinterpret_cast<void*>(pEnt), nAfter, szRecs, GetCurrentThreadId(), nIndex, nWriterBefore,
		gpGlobals ? gpGlobals->tickCount : -1);
}

static int Guard_WriterState(const uint32_t nIndex)
{
	return (s_pPartitionThreadState && nIndex < 128) ? s_pPartitionThreadState[nIndex] : -1;
}

//-----------------------------------------------------------------------------
// Handle watch: a hardware write watch on a freshly spawned prop's partition
// handle records the code that zeroes it. One watch at a time, on the
// spawning thread, a fixed budget per process.
//-----------------------------------------------------------------------------
struct HandleWatchHit_s
{
	uintptr_t m_frames[10];
	int       m_nFrames;
	uint16_t  m_nValue;
	int       m_nTick;
};
static constexpr int HANDLE_WATCH_BUDGET = 16;
static constexpr int WATCH_SLOTS = 4;
static uintptr_t s_watchAddr[WATCH_SLOTS] = {};
static uint16_t  s_watchRecord[WATCH_SLOTS] = {};
static HandleWatchHit_s s_watchHits[HANDLE_WATCH_BUDGET];
static uint16_t s_watchHitRecord[HANDLE_WATCH_BUDGET];
static std::atomic<int> s_nWatchHits{ 0 };
static int s_nWatchHitsReported = 0;
static PVOID s_pWatchVeh = nullptr;

static LONG CALLBACK Guard_WatchVeh(PEXCEPTION_POINTERS pInfo)
{
	if (pInfo->ExceptionRecord->ExceptionCode != EXCEPTION_SINGLE_STEP || !(pInfo->ContextRecord->Dr6 & 0xF))
		return EXCEPTION_CONTINUE_SEARCH;
	CONTEXT* const pCtx = pInfo->ContextRecord;
	const DWORD64 nHitMask = pCtx->Dr6 & 0xF;
	pCtx->Dr6 = 0;
	for (int slot = 0; slot < WATCH_SLOTS; ++slot)
	{
		if (!(nHitMask & (1ull << slot)) || !s_watchAddr[slot])
			continue;
		if (*reinterpret_cast<const uint16_t*>(s_watchAddr[slot]) != 0)
			continue; // a handle was assigned; keep watching for the zeroing
		const int k = s_nWatchHits.load(std::memory_order_relaxed);
		if (k < HANDLE_WATCH_BUDGET)
		{
			HandleWatchHit_s& hit = s_watchHits[k];
			hit.m_nValue = 0;
			hit.m_nTick = gpGlobals ? gpGlobals->tickCount : -1;
			CONTEXT ctx = *pCtx;
			int n = 0;
			while (n < 10 && ctx.Rip)
			{
				hit.m_frames[n++] = ctx.Rip;
				DWORD64 nImage = 0;
				PRUNTIME_FUNCTION pFn = RtlLookupFunctionEntry(ctx.Rip, &nImage, nullptr);
				if (!pFn)
				{
					ctx.Rip = *reinterpret_cast<DWORD64*>(ctx.Rsp);
					ctx.Rsp += 8;
					continue;
				}
				PVOID pHandler = nullptr;
				DWORD64 nFrame = 0;
				RtlVirtualUnwind(UNW_FLAG_NHANDLER, nImage, ctx.Rip, pFn, &ctx, &pHandler, &nFrame, nullptr);
			}
			hit.m_nFrames = n;
			s_watchHitRecord[k] = s_watchRecord[slot];
			s_nWatchHits.store(k + 1, std::memory_order_release);
		}
		pCtx->Dr7 &= ~((3ull << (slot * 2)) | (0xFull << (16 + slot * 4)));
		s_watchAddr[slot] = 0;
	}
	return EXCEPTION_CONTINUE_EXECUTION;
}

struct WatchArm_s
{
	HANDLE    m_hTarget;
	uintptr_t m_nAddr;
	int       m_nSlot;
};

static DWORD WINAPI Guard_WatchArmThread(LPVOID pParam)
{
	const WatchArm_s* const pArm = static_cast<const WatchArm_s*>(pParam);
	if (SuspendThread(pArm->m_hTarget) == static_cast<DWORD>(-1))
		return 1;
	CONTEXT ctx = {};
	ctx.ContextFlags = CONTEXT_DEBUG_REGISTERS;
	if (GetThreadContext(pArm->m_hTarget, &ctx))
	{
		(&ctx.Dr0)[pArm->m_nSlot] = pArm->m_nAddr;
		const int sh = pArm->m_nSlot;
		ctx.Dr7 = (ctx.Dr7 & ~((3ull << (sh * 2)) | (0xFull << (16 + sh * 4))))
			| (1ull << (sh * 2)) | (1ull << (16 + sh * 4)) | (1ull << (18 + sh * 4)); // local, write, 2 bytes
		SetThreadContext(pArm->m_hTarget, &ctx);
	}
	ResumeThread(pArm->m_hTarget);
	return 0;
}

static void Guard_WatchArm(const uintptr_t nAddr, const uint16_t nRecord, const int nSlot)
{
	if (!s_pWatchVeh)
		s_pWatchVeh = AddVectoredExceptionHandler(1, &Guard_WatchVeh);
	HANDLE hSelf = nullptr;
	if (!DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &hSelf,
			THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_SET_CONTEXT, FALSE, 0))
		return;
	s_watchAddr[nSlot] = nAddr;
	s_watchRecord[nSlot] = nRecord;
	WatchArm_s arm{ hSelf, nAddr, nSlot };
	HANDLE hThread = CreateThread(nullptr, 0, &Guard_WatchArmThread, &arm, 0, nullptr);
	if (hThread)
	{
		WaitForSingleObject(hThread, 1000);
		CloseHandle(hThread);
	}
	CloseHandle(hSelf);
}

static void Guard_WatchReport(void)
{
	const int n = s_nWatchHits.load(std::memory_order_acquire);
	const QWORD nBase = g_GameDll.GetModuleBase();
	for (; s_nWatchHitsReported < n; ++s_nWatchHitsReported)
	{
		const HandleWatchHit_s& hit = s_watchHits[s_nWatchHitsReported];
		char szFrames[400];
		int nLen = 0;
		for (int i = 0; i < hit.m_nFrames && nLen < static_cast<int>(sizeof(szFrames)) - 40; ++i)
		{
			const uintptr_t f = hit.m_frames[i];
			if (Guard_InModule(f))
				nLen += snprintf(szFrames + nLen, sizeof(szFrames) - nLen, " r5apex_ds+0x%llX", static_cast<unsigned long long>(f - nBase));
			else
				nLen += snprintf(szFrames + nLen, sizeof(szFrames) - nLen, " %p", reinterpret_cast<void*>(f));
		}
		Warning(eDLL_T::SERVER, "[PARTITION-GUARD] handle zeroed #%d (record %u) at tick %d by:%s\n", s_nWatchHitsReported + 1,
			s_watchHitRecord[s_nWatchHitsReported], hit.m_nTick, szFrames);
	}
}

static void __fastcall Hook_EntitySpawnBase(void* pEntity)
{
	if (!pEntity || !s_pPartition)
	{
		v_EntitySpawnBase(pEntity);
		return;
	}
	void* const pCollision = reinterpret_cast<uint8_t*>(pEntity) + ENTITY_OFF_COLLISION;
	const uint16_t nBefore = *reinterpret_cast<const uint16_t*>(reinterpret_cast<uintptr_t>(pCollision) + COLLISION_OFF_PARTITION);
	const uint32_t nIndex = Guard_EngineThreadIndex();
	const int nWriter = Guard_WriterState(nIndex);
	v_EntitySpawnBase(pEntity);
	const uint16_t nAfter = *reinterpret_cast<const uint16_t*>(reinterpret_cast<uintptr_t>(pCollision) + COLLISION_OFF_PARTITION);
	if (nAfter && nAfter != nBefore)
	{
		const uintptr_t nVtbl = *reinterpret_cast<const uintptr_t*>(pEntity);
		s_origins[nAfter & RECORD_INDEX_MASK].m_nSpawnVtbl = nVtbl;
		static const int s_nWatchRecord = CommandLine()->ParmValue("-partition_watch", 0);
		if (s_nWatchRecord && nAfter >= s_nWatchRecord && nAfter < s_nWatchRecord + WATCH_SLOTS)
			Guard_WatchArm(reinterpret_cast<uintptr_t>(pCollision) + COLLISION_OFF_PARTITION, nAfter, nAfter - s_nWatchRecord);
	}
	Guard_WatchReport();
	Guard_CheckCreate("spawn", pCollision, nBefore, nWriter, nIndex);
}

static void __fastcall Hook_CollisionChangeEnd(void* pCollision)
{
	if (!pCollision || !s_pPartition)
	{
		v_CollisionChangeEnd(pCollision);
		return;
	}
	const uint16_t nBefore = *reinterpret_cast<const uint16_t*>(reinterpret_cast<uintptr_t>(pCollision) + COLLISION_OFF_PARTITION);
	const uint32_t nIndex = Guard_EngineThreadIndex();
	const int nWriter = Guard_WriterState(nIndex);
	v_CollisionChangeEnd(pCollision);
	Guard_CheckCreate("collision change", pCollision, nBefore, nWriter, nIndex);
}

// The dirty flush inserts every queued entity under the handle it holds; one
// queued with no handle links the null record into the tree.
static void __fastcall Hook_MarkPartitionDirty(void* pCollision)
{
	const uintptr_t nColl = reinterpret_cast<uintptr_t>(pCollision);
	if (pCollision && !*reinterpret_cast<const uint16_t*>(nColl + COLLISION_OFF_PARTITION)
		&& !*reinterpret_cast<const uint8_t*>(nColl + 0x31) && *reinterpret_cast<const uint16_t*>(nColl + 0x38))
	{
		static std::atomic<long> s_nNoHandle{ 0 };
		const long k = s_nNoHandle.fetch_add(1, std::memory_order_relaxed) + 1;
		if (k <= 48 || (k & 0xFFF) == 0)
		{
			const uintptr_t pEnt = *reinterpret_cast<const uintptr_t*>(nColl + COLLISION_OFF_OUTER);
			const char* const pszClass = pEnt ? Guard_ClassName(*reinterpret_cast<const uintptr_t*>(pEnt)) : nullptr;
			void* frames[10] = {};
			const USHORT nFrames = RtlCaptureStackBackTrace(1, 10, frames, nullptr);
			char szFrames[300] = "";
			int nLen = 0;
			for (USHORT f = 0; f < nFrames && nLen < 260; ++f)
			{
				const uintptr_t pc = reinterpret_cast<uintptr_t>(frames[f]);
				if (Guard_InModule(pc))
					nLen += snprintf(szFrames + nLen, sizeof(szFrames) - nLen, " +0x%llX", static_cast<unsigned long long>(pc - g_GameDll.GetModuleBase()));
			}
			Warning(eDLL_T::SERVER, "[PARTITION-GUARD] dirty without a handle #%ld: %s %p from r5apex_ds+0x%llX (tick %d, thread %lu, suspend %u, eflags 0x%X, parent 0x%X, removed %u) stack:%s\n",
				k, pszClass ? pszClass : "?", reinterpret_cast<void*>(pEnt),
				static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(_ReturnAddress()) - g_GameDll.GetModuleBase()),
				gpGlobals ? gpGlobals->tickCount : -1, GetCurrentThreadId(), *reinterpret_cast<const uint8_t*>(nColl + 0x31), pEnt ? *reinterpret_cast<const uint32_t*>(pEnt + 0x230) : 0, pEnt ? *reinterpret_cast<const uint32_t*>(pEnt + 0x310) : 0, pEnt ? *reinterpret_cast<const uint8_t*>(pEnt + 0x638) : 0, szFrames);
		}
	}
	v_MarkPartitionDirty(pCollision);
}

static void __fastcall Hook_DestroyPartitionHandle(void* pCollision)
{
	if (!pCollision)
	{
		v_DestroyPartitionHandle(pCollision);
		return;
	}
	const uintptr_t pEnt = *reinterpret_cast<const uintptr_t*>(reinterpret_cast<uintptr_t>(pCollision) + COLLISION_OFF_OUTER);
	const uint16_t nHandle = *reinterpret_cast<const uint16_t*>(reinterpret_cast<uintptr_t>(pCollision) + COLLISION_OFF_PARTITION);
	const uintptr_t nVtbl = pEnt ? *reinterpret_cast<const uintptr_t*>(pEnt) : 0;
	if (pEnt)
		Element_NoteDestroy(pEnt, { nVtbl, gpGlobals ? gpGlobals->tickCount : -1, nHandle, GetCurrentThreadId() });

	// Remove unlinks only a keyed record; one still parked in a cell is freed in place.
	if (nHandle && s_pPartition)
	{
		const uint8_t* const pRecords = *reinterpret_cast<uint8_t* const*>(s_pPartition + PARTITION_OFF_RECORDS);
		const uint8_t* const pRec = pRecords + nHandle * RECORD_SIZE;
		const uint64_t nKey = *reinterpret_cast<const uint64_t*>(pRec + 0x20);
		const uint16_t nCell = *reinterpret_cast<const uint16_t*>(pRec + RECORD_OFF_CELL);
		if (!nKey && nCell != 0xFFFF)
		{
			static std::atomic<long> s_nUnkeyed{ 0 };
			const long k = s_nUnkeyed.fetch_add(1, std::memory_order_relaxed) + 1;
			if (k <= 48 || (k & 0xFF) == 0)
			{
				const char* const pszClass = Guard_ClassName(nVtbl);
				Warning(eDLL_T::SERVER, "[PARTITION-GUARD] unkeyed remove #%ld: %s handle %u sits in cell %u with no tree key (tick %d)\n",
					k, pszClass ? pszClass : "?", nHandle, nCell, gpGlobals ? gpGlobals->tickCount : -1);
			}
		}
	}

	// Who takes the handle off a live entity whose list mask stays set.
	if (nHandle && *reinterpret_cast<const uint16_t*>(reinterpret_cast<uintptr_t>(pCollision) + 0x38))
	{
		const char* const pszClass = Guard_ClassName(nVtbl);
		if (pszClass && strcmp(pszClass, ".?AVCGrappleHook@@") == 0)
		{
			static std::atomic<long> s_nLiveDestroys{ 0 };
			const long k = s_nLiveDestroys.fetch_add(1, std::memory_order_relaxed) + 1;
			if (k <= 24 || (k & 0x3FF) == 0)
			{
				void* frames[8] = {};
				const USHORT n = RtlCaptureStackBackTrace(1, 8, frames, nullptr);
				char szFrames[256];
				int nLen = 0;
				const QWORD nBase = g_GameDll.GetModuleBase();
				for (USHORT i = 0; i < n && nLen < static_cast<int>(sizeof(szFrames)) - 32; ++i)
				{
					const uintptr_t f = reinterpret_cast<uintptr_t>(frames[i]);
					nLen += Guard_InModule(f) ? snprintf(szFrames + nLen, sizeof(szFrames) - nLen, " +0x%llX", static_cast<unsigned long long>(f - nBase))
						: snprintf(szFrames + nLen, sizeof(szFrames) - nLen, " %p", frames[i]);
				}
				Warning(eDLL_T::SERVER, "[PARTITION-GUARD] live handle destroy #%ld: %s handle %u, mask 0x%X kept (tick %d, thread %lu) by:%s\n",
					k, pszClass, nHandle, *reinterpret_cast<const uint16_t*>(reinterpret_cast<uintptr_t>(pCollision) + 0x38),
					gpGlobals ? gpGlobals->tickCount : -1, GetCurrentThreadId(), szFrames);
			}
		}
	}
	v_DestroyPartitionHandle(pCollision);
	if (pEnt)
		Guard_CheckOrphans(pEnt, nHandle, nVtbl);
}

//-----------------------------------------------------------------------------
// Enumerator wrapper
//-----------------------------------------------------------------------------
static std::atomic<long> s_nStale{ 0 };

static void Guard_ReportStale(const int nEntry, void* const pHandleEntity, void* const pRealEnum)
{
	const long n = s_nStale.fetch_add(1, std::memory_order_relaxed) + 1;
	if (n > 32 && (n & 0xFF) != 0)
		return;

	const uintptr_t pEnt = reinterpret_cast<uintptr_t>(pHandleEntity);
	DestroyRecord_s destroy;
	const char* const pszReader = pRealEnum ? Guard_ClassName(*reinterpret_cast<const uintptr_t*>(pRealEnum)) : nullptr;
	char szDestroy[224];
	if (Guard_FindDestroy(pEnt, destroy))
	{
		const char* const pszClass = Guard_ClassName(destroy.m_nVtbl);
		snprintf(szDestroy, sizeof(szDestroy), "destroyed handle %u at tick %d (now %d, thread %lu) as %s",
			destroy.m_nHandle, destroy.m_nTick, gpGlobals ? gpGlobals->tickCount : -1, destroy.m_nThread,
			pszClass ? pszClass : "?");
	}
	else
		snprintf(szDestroy, sizeof(szDestroy), "no handle destroy on record (freed without one, or evicted from the element index)");

	uint32_t recs[2];
	char szRec[384] = "none found";
	if (Guard_FindRecords(pEnt, 0, recs, 2, false, false))
		Guard_DescribeRecord(recs[0], szRec, sizeof(szRec));
	Warning(eDLL_T::SERVER, "[PARTITION-GUARD] query %d (%s): stale element #%ld skipped: element %p, record %s; %s\n",
		nEntry, pszReader ? pszReader : "?", n, pHandleEntity, szRec, szDestroy);
}

struct PartitionEnumProxy_s
{
	const void* const* m_pVtbl;
	void* m_pReal;
	int   m_nEntry;
};

static void __fastcall Proxy_Destroy(PartitionEnumProxy_s* const pSelf, const int nFlags)
{
	NOTE_UNUSED(pSelf);
	NOTE_UNUSED(nFlags);
}

static int64_t __fastcall Proxy_EnumElement(PartitionEnumProxy_s* const pSelf, void* const pHandleEntity)
{
	if (!Guard_LiveElement(reinterpret_cast<uintptr_t>(pHandleEntity)))
	{
		Guard_ReportStale(pSelf->m_nEntry, pHandleEntity, pSelf->m_pReal);
		return 0; // keep enumerating
	}
	const PFN_EnumElement pfnReal = (*reinterpret_cast<PFN_EnumElement**>(pSelf->m_pReal))[ENUMERATOR_SLOT_ELEMENT];
	return pfnReal(pSelf->m_pReal, pHandleEntity);
}

static const void* const s_proxyVtbl[2] = {
	reinterpret_cast<const void*>(&Proxy_Destroy),
	reinterpret_cast<const void*>(&Proxy_EnumElement),
};

template <int N>
static int64_t __fastcall Hook_PartitionEnumerate(void* pPartition, uint16_t nMask, void* pShape, uint64_t nArg, void* pEnumerator)
{
	if (!pEnumerator)
		return v_PartitionEnumerate[N](pPartition, nMask, pShape, nArg, pEnumerator);
	PartitionEnumProxy_s proxy{ s_proxyVtbl, pEnumerator, N };
	return v_PartitionEnumerate[N](pPartition, nMask, pShape, nArg, &proxy);
}

///////////////////////////////////////////////////////////////////////////////
void VPartitionElementGuard::GetAdr(void) const
{
	LogFunAdr("Partition_Enumerate0", v_PartitionEnumerate[0]);
	LogFunAdr("Partition_Enumerate1", v_PartitionEnumerate[1]);
	LogFunAdr("Partition_Enumerate2", v_PartitionEnumerate[2]);
	LogFunAdr("Partition_Enumerate3", v_PartitionEnumerate[3]);
	LogFunAdr("DestroyPartitionHandle", v_DestroyPartitionHandle);
	LogVarAdr("g_SpatialPartition", s_pPartition);
	LogVarAdr("g_PartitionThreadState", s_pPartitionThreadState);
	LogFunAdr("Entity_SpawnBase", v_EntitySpawnBase);
	LogFunAdr("Collision_ChangeEnd", v_CollisionChangeEnd);
	LogFunAdr("IndexPool_Alloc", v_PoolAlloc);
	LogFunAdr("IndexPool_Free", v_PoolFree);
	LogFunAdr("Collision_MarkPartitionDirty", v_MarkPartitionDirty);
}

void VPartitionElementGuard::GetFun(void) const
{
	// The four enumerate entry points open alike (read lock through the
	// partition's +0x58 callback); the frame size and the first branch
	// distance tell them apart.
	Module_FindPattern(g_GameDll,
		"44 89 4C 24 20 4C 89 44 24 18 53 41 54 41 57 48 81 EC C0 01 00 00 4C 8B F9 49 8B D8 41 8B C9 44 0F B7 E2 "
		"41 FF 57 58 49 8D 4F 50 FF 15 ?? ?? ?? ?? 45 8B 57 40 45 85 D2 0F 84 0D 02 00 00")
		.GetPtr(v_PartitionEnumerate[0]);
	Module_FindPattern(g_GameDll,
		"44 89 4C 24 20 4C 89 44 24 18 53 41 54 41 57 48 81 EC C0 01 00 00 4C 8B F9 49 8B D8 41 8B C9 44 0F B7 E2 "
		"41 FF 57 58 49 8D 4F 50 FF 15 ?? ?? ?? ?? 45 8B 57 40 45 85 D2 0F 84 1E 02 00 00")
		.GetPtr(v_PartitionEnumerate[1]);
	Module_FindPattern(g_GameDll,
		"4C 89 44 24 18 53 41 54 41 57 48 81 EC F0 01 00 00 4C 8B F9 49 8B D8 33 C9 44 0F B7 E2 41 FF 57 58")
		.GetPtr(v_PartitionEnumerate[2]);
	Module_FindPattern(g_GameDll,
		"44 89 4C 24 20 4C 89 44 24 18 53 41 54 41 57 48 81 EC 00 02 00 00 4C 8B F9 49 8B D8 41 8B C9 44 0F B7 E2 "
		"41 FF 57 58 49 8D 4F 50 FF 15 ?? ?? ?? ?? 45 8B 57 40 45 85 D2 0F 84 C6 02 00 00")
		.GetPtr(v_PartitionEnumerate[3]);
	// CCollisionProperty partition-handle destroy: handle at +0x36, write lock, remove.
	Module_FindPattern(g_GameDll,
		"40 57 48 83 EC 20 66 83 79 36 00 48 8B F9 74 ?? 65 48 8B 04 25 58 00 00 00 "
		"48 8D 0D ?? ?? ?? ?? 48 89 5C 24 30 BB 08 00 00 00")
		.GetPtr(v_DestroyPartitionHandle);
	// lea rcx, <partition> ahead of the remove call; lea rsi, <thread state base> at +0x2F,
	// the flag array sits at +0x18648 from it.
	if (v_DestroyPartitionHandle)
	{
		const CMemory lea = CMemory(v_DestroyPartitionHandle).Offset(0x4D);
		if (lea.CheckOpCodes({ 0x48, 0x8D, 0x0D }))
			s_pPartition = lea.ResolveRelativeAddress(3, 7).RCast<uint8_t*>();
		const CMemory leaState = CMemory(v_DestroyPartitionHandle).Offset(0x2F);
		if (leaState.CheckOpCodes({ 0x48, 0x8D, 0x35 }))
			s_pPartitionThreadState = leaState.ResolveRelativeAddress(3, 7).RCast<const uint8_t*>() + 0x18648;
	}
	// Base entity spawn: stamps the spawn tick, then creates the partition record
	// when the collision has no handle (read outside the write lock).
	Module_FindPattern(g_GameDll,
		"40 56 57 48 83 EC 38 48 8B 05 ?? ?? ?? ?? 48 8B F9 8B 50 10 89 91 B8 00 00 00 8B 91 90 05 00 00")
		.GetPtr(v_EntitySpawnBase);
	// Index pool allocator the partition hands out records from (shared with other pools).
	Module_FindPattern(g_GameDll,
		"44 8B 51 0C 4C 8B C1 41 8D 42 FF 0F BD C8 74 04 FF C1 EB 02 33 C9 45 8B 18 FF C1")
		.GetPtr(v_PoolAlloc);
	Module_FindPattern(g_GameDll,
		"48 89 5C 24 08 44 8B 59 0C 4C 8B C1 8B DA 41 8D 43 FF 0F BD C8 74 04 FF C1 EB 02 33 C9")
		.GetPtr(v_PoolFree);
	// Queues the collision for the partition dirty flush.
	Module_FindPattern(g_GameDll,
		"40 53 48 83 EC 20 80 79 31 00 48 8B D9 0F 85 ?? ?? ?? ?? 65 48 8B 04 25 58 00 00 00 48 89 74 24 30 48 8D 35")
		.GetPtr(v_MarkPartitionDirty);
	// End of a collision change: creates the record under the write lock.
	Module_FindPattern(g_GameDll,
		"40 57 48 83 EC 30 80 41 31 FF 48 8B F9 0F 85 ?? ?? ?? ?? 65 48 8B 04 25 58 00 00 00 48 8D 0D")
		.GetPtr(v_CollisionChangeEnd);

	for (int i = 0; i < PARTITION_ENUMERATES; ++i)
	{
		if (!v_PartitionEnumerate[i])
			Warning(eDLL_T::SERVER, "[PARTITION-GUARD] enumerate entry %d unresolved -- its readers still crash on a stale element\n", i);
	}
	if (!v_DestroyPartitionHandle)
		Warning(eDLL_T::SERVER, "[PARTITION-GUARD] DestroyPartitionHandle unresolved -- stale elements are reported without their class\n");
	else if (!s_pPartition)
		Warning(eDLL_T::SERVER, "[PARTITION-GUARD] partition object unresolved -- orphan records are not checked\n");
}

void VPartitionElementGuard::Detour(const bool bAttach) const
{
	if (v_PartitionEnumerate[0])
		DetourSetup(&v_PartitionEnumerate[0], &Hook_PartitionEnumerate<0>, bAttach);
	if (v_PartitionEnumerate[1])
		DetourSetup(&v_PartitionEnumerate[1], &Hook_PartitionEnumerate<1>, bAttach);
	if (v_PartitionEnumerate[2])
		DetourSetup(&v_PartitionEnumerate[2], &Hook_PartitionEnumerate<2>, bAttach);
	if (v_PartitionEnumerate[3])
		DetourSetup(&v_PartitionEnumerate[3], &Hook_PartitionEnumerate<3>, bAttach);
	if (v_DestroyPartitionHandle)
		DetourSetup(&v_DestroyPartitionHandle, &Hook_DestroyPartitionHandle, bAttach);
	if (v_EntitySpawnBase)
		DetourSetup(&v_EntitySpawnBase, &Hook_EntitySpawnBase, bAttach);
	if (v_CollisionChangeEnd)
		DetourSetup(&v_CollisionChangeEnd, &Hook_CollisionChangeEnd, bAttach);
	if (v_PoolAlloc)
		DetourSetup(&v_PoolAlloc, &Hook_PoolAlloc, bAttach);
	if (v_PoolFree)
		DetourSetup(&v_PoolFree, &Hook_PoolFree, bAttach);
	if (v_MarkPartitionDirty)
		DetourSetup(&v_MarkPartitionDirty, &Hook_MarkPartitionDirty, bAttach);
}
