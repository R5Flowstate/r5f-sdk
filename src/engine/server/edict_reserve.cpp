//=============================================================================//
//
// Purpose: Relocate the forced global_non_rewinding edict to the S21 slot.
//
// Level init forces CGlobalNonRewinding onto edict 129, below the allocator's
// dynamic floor of 137. The S21 client reads that entity off a fixed slot,
// MAX_PLAYERS * 2 + 1 = 257, so the game timescale, observer state and
// respawn data all resolve to whatever dynamic entity happens to sit at 257.
//
// num_edicts is a process-lifetime high-water mark and the dynamic floor is
// 137, so by the time the global entity is created 257 already belongs to a
// map entity. The hook raises the dynamic floor to 258 (patching ED_Alloc's
// immediate) and keeps num_edicts at or above it, so slots 129..257 are never
// handed out dynamically and the forced index is always free. A forced index
// never raises num_edicts and the append path ignores the in-use table, so the
// high-water mark is also bumped past every forced allocation.
//
//=============================================================================//
#include "core/stdafx.h"
#include "tier0/dbg.h"
#include "tier0/module.h"
#include "tier0/memory_patch.h"
#include "tier1/convar.h"
#include "public/tier0/memaddr.h"
#include "thirdparty/detours/include/detours.h"
#include "edict_reserve.h"

#include <atomic>
#include <climits>
#include <cstdint>
#include <cstring>

#include "public/edict.h"
#include "game/server/game_globals.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

static constexpr int16_t EDICT_GNR_ENGINE   = 129;
static constexpr int16_t EDICT_GNR_S21      = 257;
static constexpr int     EDICT_FORCED_LIMIT = 0x4000;

typedef int64_t (__fastcall *PFN_ED_Alloc)(int16_t forcedIndex);
static PFN_ED_Alloc v_ED_Alloc = nullptr;
static int*         g_pNumEdicts = nullptr;
static int32_t*     g_pDynamicFloorImm = nullptr;
static int32_t      s_nDynamicFloor = 137;
static const uint16_t* g_pEdictFlags = nullptr; // per-edict state words, 0 = free

static std::atomic<int> s_nFreeTick{ -1 };
static std::atomic<int> s_nFreeCount{ INT_MAX };

static ConVar sv_edict_fx_reserve("sv_edict_fx_reserve", "256", FCVAR_RELEASE,
	"Free edicts kept for gameplay entities. Below this, long sounds emit without their "
	"tracker entity and script-fired grenades and missiles are not created. 0 = off.",
	true, 0.f, true, 4096.f);

static ConVar sv_edict_bolt_reserve("sv_edict_bolt_reserve", "32", FCVAR_RELEASE,
	"Free edicts below which a weapon bolt is not created. A bolt create that finds the table full "
	"ends the server with a fatal AttachEdict error. 0 = off.",
	true, 0.f, true, 1024.f);

static ConVar bridge_gnr_edict("bridge_gnr_edict", "257", FCVAR_RELEASE,
	"Edict index for the forced global_non_rewinding entity. The S21 client "
	"reads it from slot 257; 0 keeps the engine default of 129.",
	true, 0.f, true, 16383.f);

// The engine's observer writers load global_non_rewinding from edict 129's
// fixed entity-pointer slot (edict table + 0x3C040 + 8 * 129 = +0x3C448) with a
// 7-byte mov reg, [base+disp32] mid-function. Each site jumps to a near-module
// trampoline that runs the same mov against the slot of the edict GNR actually
// landed on, then jumps back.
static constexpr int EDICT_TABLE_PTR_SLOT_BASE = 0x3C040;
static constexpr int GNR_WRITER_COUNT          = 3;
static constexpr int GNR_SITE_LOAD_OFFSET      = 4; // the mov follows the 4-byte table load in the pattern
static constexpr int GNR_LOAD_LEN              = 7;
static constexpr int GNR_TRAMP_LEN             = 12; // 7-byte mov + 5-byte jmp back
static constexpr int GNR_TRAMP_STRIDE          = 16;

struct GnrWriter_t
{
	uint8_t* pSite;
	uint8_t* pTramp;
	uint8_t orig[GNR_LOAD_LEN];
	bool bPatched;
};
static GnrWriter_t s_gnrWriters[GNR_WRITER_COUNT];
static uint8_t* s_pGnrTrampBuf = nullptr;
static std::atomic<int> s_nGnrEdict{ EDICT_GNR_ENGINE };

// Keep the three trampolines reading the slot of the edict GNR was allocated on.
static void GnrWriters_SetEdict(const int nEdict)
{
	if (nEdict < 0 || nEdict >= EDICT_FORCED_LIMIT)
		return;
	if (s_nGnrEdict.exchange(nEdict, std::memory_order_acq_rel) == nEdict)
		return;

	const int32_t disp = EDICT_TABLE_PTR_SLOT_BASE + 8 * nEdict;
	for (int i = 0; i < GNR_WRITER_COUNT; ++i)
	{
		GnrWriter_t& w = s_gnrWriters[i];
		if (!w.bPatched || !w.pTramp)
			continue;
		memcpy(w.pTramp + 3, &disp, sizeof(disp));
		FlushInstructionCache(GetCurrentProcess(), w.pTramp, GNR_TRAMP_LEN);
	}
}

static void GnrWriters_Restore(void)
{
	for (int i = 0; i < GNR_WRITER_COUNT; ++i)
	{
		GnrWriter_t& w = s_gnrWriters[i];
		if (!w.bPatched || !w.pSite)
			continue;
		Mem_PatchCode(w.pSite, w.orig, sizeof(w.orig));
		w.bPatched = false;
	}
}

static void GnrWriters_Attach(void)
{
	if (!s_pGnrTrampBuf)
	{
		s_pGnrTrampBuf = Mem_AllocNearModule(g_GameDll, GNR_WRITER_COUNT * GNR_TRAMP_STRIDE);
		if (!s_pGnrTrampBuf)
		{
			Warning(eDLL_T::SERVER, "[GNR-EDICT] no near-module trampoline memory -- observer writers stay on edict 129\n");
			return;
		}
		DWORD oldProt = 0;
		VirtualProtect(s_pGnrTrampBuf, GNR_WRITER_COUNT * GNR_TRAMP_STRIDE, PAGE_EXECUTE_READWRITE, &oldProt);
	}

	const int relocate = bridge_gnr_edict.GetInt();
	const int nEdict = (relocate > 0 && relocate < EDICT_FORCED_LIMIT) ? relocate : EDICT_GNR_ENGINE;
	s_nGnrEdict.store(nEdict, std::memory_order_release);
	const int32_t disp = EDICT_TABLE_PTR_SLOT_BASE + 8 * nEdict;

	int nAttached = 0;
	for (int i = 0; i < GNR_WRITER_COUNT; ++i)
	{
		GnrWriter_t& w = s_gnrWriters[i];
		if (!w.pSite || w.bPatched)
			continue;

		uint8_t* const pTramp = s_pGnrTrampBuf + i * GNR_TRAMP_STRIDE;
		memcpy(w.orig, w.pSite, GNR_LOAD_LEN);
		memcpy(pTramp, w.orig, GNR_LOAD_LEN);
		memcpy(pTramp + 3, &disp, sizeof(disp));
		pTramp[7] = 0xE9;
		const int32_t nBack = static_cast<int32_t>((w.pSite + GNR_LOAD_LEN) - (pTramp + GNR_TRAMP_LEN));
		memcpy(pTramp + 8, &nBack, sizeof(nBack));
		FlushInstructionCache(GetCurrentProcess(), pTramp, GNR_TRAMP_LEN);

		uint8_t patch[GNR_LOAD_LEN] = { 0xE9, 0, 0, 0, 0, 0x90, 0x90 };
		const int32_t nToTramp = static_cast<int32_t>(pTramp - (w.pSite + 5));
		memcpy(patch + 1, &nToTramp, sizeof(nToTramp));
		if (!Mem_PatchCode(w.pSite, patch, sizeof(patch)))
		{
			Warning(eDLL_T::SERVER, "[GNR-EDICT] observer writer patch failed at %p -- stays on edict 129\n", w.pSite);
			continue;
		}
		w.pTramp = pTramp;
		w.bPatched = true;
		++nAttached;
	}

	if (nAttached)
		Msg(eDLL_T::SERVER, "[GNR-EDICT] %d observer writer(s) follow global_non_rewinding to edict %d\n", nAttached, nEdict);
}

// The dynamic branch scans [floor, num_edicts) for a zero state word, then appends
// while num_edicts is below 0x3FFF. Counted at most once per tick.
int EdictReserve_FreeCount(void)
{
	if (!g_pEdictFlags || !g_pNumEdicts || !gpGlobals)
		return INT_MAX;

	const int nTick = gpGlobals->tickCount;
	if (s_nFreeTick.load(std::memory_order_acquire) == nTick)
		return s_nFreeCount.load(std::memory_order_relaxed);

	const int nNum = *g_pNumEdicts;
	int nFree = nNum < 0x3FFF ? 0x3FFF - nNum : 0;
	for (int i = s_nDynamicFloor; i < nNum && i < EDICT_FORCED_LIMIT; ++i)
	{
		if (g_pEdictFlags[i] == 0)
			++nFree;
	}
	s_nFreeCount.store(nFree, std::memory_order_relaxed);
	s_nFreeTick.store(nTick, std::memory_order_release);
	return nFree;
}

bool EdictReserve_Low(void)
{
	const int nReserve = sv_edict_fx_reserve.GetInt();
	if (nReserve <= 0 || EdictReserve_FreeCount() >= nReserve)
		return false;

	static std::atomic<int> s_nLoggedTick{ INT_MIN / 2 };
	const int nTick = gpGlobals ? gpGlobals->tickCount : 0;
	int nLast = s_nLoggedTick.load(std::memory_order_relaxed);
	if (nTick - nLast >= 3600 && s_nLoggedTick.compare_exchange_strong(nLast, nTick))
		Warning(eDLL_T::SERVER, "[EDICT-RESERVE] %d edicts free (reserve %d): refusing optional creates\n",
			s_nFreeCount.load(std::memory_order_relaxed), nReserve);
	return true;
}

// The dynamic branch fails when the table is at 0x3FFF and nothing is free from
// the search cursor (num_edicts[1]) up; it then walks every edict through a
// linear stricmp class census before returning -1, tens to hundreds of ms per
// call. A script that keeps creating into a full table holds the frame for minutes.
static bool EdictReserve_DynamicAllocFails(void)
{
	const int nNum = g_pNumEdicts[0];
	if (nNum < 0x3FFF)
		return false;
	int i = g_pNumEdicts[1];
	if (i < s_nDynamicFloor)
		i = s_nDynamicFloor;
	for (; i < nNum && i < EDICT_FORCED_LIMIT; ++i)
	{
		if (g_pEdictFlags[i] == 0)
			return false;
	}
	return true;
}

// Entity dissolve creates its env_entity_dissolver and writes through the
// returned pointer unchecked, so at a full table the dissolve is skipped.
typedef void (__fastcall* EntityDissolve_t)(void* pEntity, float flStartTime, int nType, const float* pOrigin,
	int nMagnitude, bool bRagdoll);
static EntityDissolve_t v_EntityDissolve = nullptr;

static void __fastcall Hook_EntityDissolve(void* const pEntity, const float flStartTime, const int nType,
	const float* const pOrigin, const int nMagnitude, const bool bRagdoll)
{
	if (g_pNumEdicts && g_pEdictFlags && EdictReserve_DynamicAllocFails())
	{
		static int s_nLogged = 0;
		if (s_nLogged++ < 8)
			Warning(eDLL_T::SERVER, "[EDICT-FULL] dissolve of %p skipped: no edict for its dissolver\n", pEntity);
		return;
	}
	v_EntityDissolve(pEntity, flStartTime, nType, pOrigin, nMagnitude, bRagdoll);
}

bool EdictReserve_RefuseBolt(void)
{
	const int nReserve = sv_edict_bolt_reserve.GetInt();
	if (nReserve <= 0 || EdictReserve_FreeCount() >= nReserve)
		return false;

	static std::atomic<int> s_nLoggedTick{ INT_MIN / 2 };
	const int nTick = gpGlobals ? gpGlobals->tickCount : 0;
	int nLast = s_nLoggedTick.load(std::memory_order_relaxed);
	if (nTick - nLast >= 3600 && s_nLoggedTick.compare_exchange_strong(nLast, nTick))
		Warning(eDLL_T::SERVER, "[EDICT-RESERVE] %d edicts free (bolt reserve %d): weapon bolts are not created\n",
			s_nFreeCount.load(std::memory_order_relaxed), nReserve);
	return true;
}

static int64_t __fastcall Hook_ED_Alloc(int16_t forcedIndex)
{
	if (forcedIndex == -1 && g_pNumEdicts && g_pEdictFlags && EdictReserve_DynamicAllocFails())
	{
		static std::atomic<uint64_t> s_nNextLogMs{ 0 };
		static std::atomic<int> s_nRefused{ 0 };
		s_nRefused.fetch_add(1, std::memory_order_relaxed);
		const uint64_t nNowMs = GetTickCount64();
		uint64_t nDue = s_nNextLogMs.load(std::memory_order_relaxed);
		if (nNowMs >= nDue && s_nNextLogMs.compare_exchange_strong(nDue, nNowMs + 30000))
			Warning(eDLL_T::SERVER, "[EDICT-FULL] edict table full: %d create(s) refused (sv_entity_census_net lists the classes)\n",
				s_nRefused.exchange(0, std::memory_order_relaxed));
		g_pNumEdicts[1] = g_pNumEdicts[0]; // where the engine leaves the cursor on this path
		return -1;
	}

	int16_t wantIndex = forcedIndex;
	const int relocate = bridge_gnr_edict.GetInt();

	if (forcedIndex == EDICT_GNR_ENGINE && relocate > 0 && relocate < EDICT_FORCED_LIMIT)
		wantIndex = static_cast<int16_t>(relocate);

	// Below the floor the dynamic branch appends at num_edicts, which would
	// hand out the reserved band.
	if (forcedIndex == -1 && g_pNumEdicts && *g_pNumEdicts < s_nDynamicFloor)
	{
		Msg(eDLL_T::SERVER, "[GNR-EDICT] num_edicts %d -> %d (dynamic floor)\n",
			*g_pNumEdicts, s_nDynamicFloor);
		*g_pNumEdicts = s_nDynamicFloor;
	}

	int64_t result = v_ED_Alloc(wantIndex);

	if (wantIndex != forcedIndex && static_cast<int>(result) == -1)
	{
		Warning(eDLL_T::SERVER,
			"[GNR-EDICT] edict %d is in use, falling back to engine edict %d\n",
			wantIndex, forcedIndex);
		wantIndex = forcedIndex;
		result = v_ED_Alloc(wantIndex);
	}

	if (forcedIndex != -1 && static_cast<int>(result) != -1 && g_pNumEdicts
		&& static_cast<int>(result) >= *g_pNumEdicts)
	{
		const int prev = *g_pNumEdicts;
		*g_pNumEdicts = static_cast<int>(result) + 1;
		Msg(eDLL_T::SERVER,
			"[GNR-EDICT] forced edict %d raised num_edicts %d -> %d\n",
			static_cast<int>(result), prev, *g_pNumEdicts);
	}

	if (static_cast<int>(result) != -1)
		s_nFreeCount.fetch_sub(1, std::memory_order_relaxed);

	if (wantIndex != forcedIndex && static_cast<int>(result) != -1)
		Msg(eDLL_T::SERVER,
			"[GNR-EDICT] global_non_rewinding on edict %d (engine default %d)\n",
			static_cast<int>(result), forcedIndex);

	if (forcedIndex == EDICT_GNR_ENGINE && static_cast<int>(result) != -1)
		GnrWriters_SetEdict(static_cast<int>(result));

	return result;
}

void VEdictReserve::GetAdr(void) const
{
	LogFunAdr("ED_Alloc", v_ED_Alloc);
	LogVarAdr("sv.num_edicts", g_pNumEdicts);
	LogVarAdr("sv.edictFlags", g_pEdictFlags);
}

void VEdictReserve::GetFun(void) const
{
	// ED_Alloc(int16 forcedIndex): the forced branch compares against 0x4000.
	Module_FindPattern(g_GameDll,
		"48 89 5C 24 20 41 56 48 83 EC 60 0F B7 D9 66 83 F9 FF 74 ?? "
		"B8 00 40 00 00 66 3B C8")
		.GetPtr(v_ED_Alloc);

	if (!v_ED_Alloc)
		Warning(eDLL_T::SERVER, "[GNR-EDICT] ED_Alloc pattern unresolved -- "
			"global_non_rewinding stays on edict 129\n");

	Module_FindPattern(g_GameDll,
		"40 56 57 41 56 48 83 EC 40 F6 81 37 02 00 00 01 49 8B F1 0F 29 74 24 30 48 8B F9 0F 28 F1")
		.GetPtr(v_EntityDissolve);

	// Observer mode setter, observer target setter and the per-tick resync.
	// Each pattern ends at the 7-byte mov reg, [table + 0x3C448] loading GNR.
	// Module_FindPattern needs a literal pattern, so the three sites are unrolled.
	auto findSite = [](const int nIndex) -> uint8_t*
	{
		switch (nIndex)
		{
		case 0: return Module_FindPattern(g_GameDll, "4C 8B 40 78 49 8B 88 48 C4 03 00 48 85 C9 74").Offset(GNR_SITE_LOAD_OFFSET).RCast<uint8_t*>();
		case 1: return Module_FindPattern(g_GameDll, "4C 8B 40 78 49 8B 80 48 C4 03 00 48 85 C0 74").Offset(GNR_SITE_LOAD_OFFSET).RCast<uint8_t*>();
		case 2: return Module_FindPattern(g_GameDll, "4C 8B 48 78 49 8B B1 48 C4 03 00 48 85 F6 0F 84").Offset(GNR_SITE_LOAD_OFFSET).RCast<uint8_t*>();
		default: return nullptr;
		}
	};
	static const uint8_t s_gnrWriterOpcode[GNR_WRITER_COUNT][3] = {
		{ 0x49, 0x8B, 0x88 }, // mov rcx, [r8+disp32]
		{ 0x49, 0x8B, 0x80 }, // mov rax, [r8+disp32]
		{ 0x49, 0x8B, 0xB1 }, // mov rsi, [r9+disp32]
	};
	for (int i = 0; i < GNR_WRITER_COUNT; ++i)
	{
		uint8_t* const pSite = findSite(i);
		const int32_t disp = pSite ? *reinterpret_cast<const int32_t*>(pSite + 3) : 0;
		if (!pSite || memcmp(pSite, s_gnrWriterOpcode[i], 3) != 0
			|| disp != EDICT_TABLE_PTR_SLOT_BASE + 8 * EDICT_GNR_ENGINE)
		{
			Warning(eDLL_T::SERVER, "[GNR-EDICT] observer writer %d pattern unresolved or shape mismatch -- left on edict 129\n", i);
			continue;
		}
		s_gnrWriters[i].pSite = pSite;
	}
}

void VEdictReserve::GetVar(void) const
{
	if (!v_ED_Alloc)
		return;

	// Dynamic branch opens with 'mov ebx, [num_edicts+4]' (the search cursor).
	CMemory load = CMemory(reinterpret_cast<uintptr_t>(v_ED_Alloc)).Offset(0x4D);
	if (!load.CheckOpCodes({ 0x8B, 0x1D }))
	{
		Warning(eDLL_T::SERVER, "[GNR-EDICT] num_edicts load shape mismatch at %p -- "
			"forced edicts will not raise the high-water mark\n", load.GetPtr());
		return;
	}

	g_pNumEdicts = load.ResolveRelativeAddress(2, 6).Offset(-4).RCast<int*>();

	// Forced branch: lea r14, [base]; cmp word ptr [r14 + rax*2 + disp32], 0.
	const CMemory base = CMemory(reinterpret_cast<uintptr_t>(v_ED_Alloc)).Offset(0x22);
	const CMemory cmp = CMemory(reinterpret_cast<uintptr_t>(v_ED_Alloc)).Offset(0x29);
	if (base.CheckOpCodes({ 0x4C, 0x8D, 0x35 }) && cmp.CheckOpCodes({ 0x66, 0x41, 0x83, 0xBC, 0x46 }))
	{
		const int32_t disp = *cmp.Offset(5).RCast<const int32_t*>();
		g_pEdictFlags = base.ResolveRelativeAddress(3, 7).Offset(disp).RCast<const uint16_t*>();
	}
	else
		Warning(eDLL_T::SERVER, "[EDICT-RESERVE] edict state table shape mismatch -- reserve off\n");

	// 'mov eax, 89h' -- the dynamic floor the scan starts from.
	CMemory floorImm = CMemory(reinterpret_cast<uintptr_t>(v_ED_Alloc)).Offset(0x60);
	// Stock floor is 0x89; this file rewrites it, so any small floor is accepted.
	const uint8_t* const pFloor = floorImm.RCast<const uint8_t*>();
	if (pFloor[0] != 0xB8 || *reinterpret_cast<const uint32_t*>(pFloor + 1) >= 0x4000u)
	{
		Warning(eDLL_T::SERVER, "[GNR-EDICT] dynamic floor immediate mismatch at %p -- "
			"reserved band not enforced\n", floorImm.GetPtr());
		return;
	}
	g_pDynamicFloorImm = floorImm.Offset(1).RCast<int32_t*>();
}

static void EdictReserve_WriteFloor(const int32_t floor)
{
	DWORD oldProt = 0;
	if (!VirtualProtect(g_pDynamicFloorImm, sizeof(int32_t), PAGE_EXECUTE_READWRITE, &oldProt))
	{
		Warning(eDLL_T::SERVER, "[GNR-EDICT] VirtualProtect failed on the floor immediate (gle=%lu)\n",
			GetLastError());
		return;
	}
	*g_pDynamicFloorImm = floor;
	VirtualProtect(g_pDynamicFloorImm, sizeof(int32_t), oldProt, &oldProt);
	FlushInstructionCache(GetCurrentProcess(), g_pDynamicFloorImm, sizeof(int32_t));
	s_nDynamicFloor = floor;
	Msg(eDLL_T::SERVER, "[GNR-EDICT] ED_Alloc dynamic floor set to %d\n", floor);
}

void VEdictReserve::Detour(const bool bAttach) const
{
	if (!v_ED_Alloc || !g_pNumEdicts)
		return;

	if (bAttach)
		GnrWriters_Attach();
	else
		GnrWriters_Restore();

	const int relocate = bridge_gnr_edict.GetInt();
	if (g_pDynamicFloorImm && relocate > 0 && relocate < EDICT_FORCED_LIMIT)
		EdictReserve_WriteFloor(bAttach ? relocate + 1 : 137);

	DetourSetup(&v_ED_Alloc, &Hook_ED_Alloc, bAttach);
	if (v_EntityDissolve && g_pEdictFlags)
		DetourSetup(&v_EntityDissolve, &Hook_EntityDissolve, bAttach);
}
