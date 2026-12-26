//=============================================================================//
//
// Purpose: raises the CLIENT script color correction slot table from 32 to 128.
//
// The manager keeps 32 script slots of 16 bytes inline at mgr+0x8 (handle @0,
// weight @8, exclusive @0xC, in-use @0xD, loaded @0xE); stock scripts already
// register 21 of them. The table is moved to a 128-slot block near the module
// and every reader is repointed: the RIP-relative slot leas, the RVA-indexed
// monitor read, the manager-relative leas of SetWeight/SetExclusive/
// AssignMonitor, the release-all loop, the slot math in Release (code cave),
// and every 0x1F index bound. The install is all-or-nothing: each site is
// checked against its stock target first.
//
//=============================================================================//
#include "core/stdafx.h"

#include "tier0/dbg.h"
#include "tier0/memaddr.h"
#include "tier0/memory_patch.h"
#include "colorcorrection_script_grow.h"

#include <cstring>

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

static constexpr size_t   CCG_SLOT_SIZE   = 0x10;
static constexpr int32_t  CCG_STOCK_SLOTS = 32;
static constexpr int32_t  CCG_SLOTS       = 128;             // highest index 0x7F: the imm8 bound limit
static constexpr ptrdiff_t CCG_MGR_SLOTS  = 0x8;             // slot table inside the manager
static constexpr ptrdiff_t CCG_MGR_MONITORS = 0x210;         // int monitors[3]
static constexpr ptrdiff_t CCG_OFF_INUSE  = 0xD;
static constexpr ptrdiff_t CCG_OFF_LOADED = 0xE;
static constexpr size_t   CCG_TABLE_BYTES = CCG_SLOTS * CCG_SLOT_SIZE;
static constexpr size_t   CCG_CAVE_BYTES  = 64;

// Function anchors.
static CMemory s_loadAsync;      // slot scan + slot base lea
static CMemory s_pollAsync;      // slot base lea, manager lea
static CMemory s_loadSync;       // slot base lea
static CMemory s_frameLoop;      // per-frame slot walk (start/end leas)
static CMemory s_monitorRead;    // mov r14d, [module + idx*16 + rva]
static CMemory s_setWeight;
static CMemory s_setExclusive;
static CMemory s_releaseNative;
static CMemory s_assignMonitor;
static CMemory s_releaseAll;     // level shutdown release loop
static CMemory s_release;        // slot = this + idx*16
static CMemory s_pollNative;

struct CCGPatch_s
{
	uint8_t* m_pAddr;
	uint8_t  m_orig[16];
	uint8_t  m_new[16];
	size_t   m_nSize;
};

static CCGPatch_s s_patches[32];
static int        s_nPatches = 0;
static int        s_nApplied = 0;
static uint8_t*   s_pTable = nullptr;
static uint8_t*   s_pCave = nullptr;
static uintptr_t  s_mgr = 0;

static bool CCG_Queue(uint8_t* const pAddr, const void* const pNew, const size_t nSize)
{
	if (!pAddr || nSize > sizeof(CCGPatch_s::m_new) || s_nPatches >= static_cast<int>(sizeof(s_patches) / sizeof(s_patches[0])))
		return false;

	CCGPatch_s& p = s_patches[s_nPatches++];
	p.m_pAddr = pAddr;
	p.m_nSize = nSize;
	memcpy(p.m_orig, pAddr, nSize);
	memcpy(p.m_new, pNew, nSize);
	return true;
}

// 7-byte RIP-relative lea at pInstr whose stock target is s_mgr + nStockOff;
// repointed at pNewTarget.
static bool CCG_QueueLea(uint8_t* const pInstr, const ptrdiff_t nStockOff, const uint8_t* const pNewTarget)
{
	if (!pInstr || (pInstr[0] & 0xF0) != 0x40 || pInstr[1] != 0x8D)
		return false;

	int32_t disp = 0;
	memcpy(&disp, pInstr + 3, sizeof(disp));
	if (reinterpret_cast<uintptr_t>(pInstr + 7) + disp != s_mgr + nStockOff)
		return false;

	const int32_t newDisp = static_cast<int32_t>(pNewTarget - (pInstr + 7));
	return CCG_Queue(pInstr + 3, &newDisp, sizeof(newDisp));
}

// 'cmp reg, 1Fh' (83 xx 1F) -> 7Fh.
static bool CCG_QueueBound(uint8_t* const pInstr)
{
	if (!pInstr || pInstr[0] != 0x83 || pInstr[2] != 0x1F)
		return false;

	const uint8_t imm = CCG_SLOTS - 1;
	return CCG_Queue(pInstr + 2, &imm, sizeof(imm));
}

static void CCG_Rollback(void)
{
	while (s_nApplied > 0)
	{
		const CCGPatch_s& p = s_patches[--s_nApplied];
		Mem_PatchCode(p.m_pAddr, p.m_orig, p.m_nSize);
	}
}

static bool CCG_BuildPatches(void)
{
	uint8_t* const table = s_pTable;

	// LoadAsync: free-slot scan [in-use of slot 0, in-use past the last slot), slot base.
	uint8_t* const la = s_loadAsync.RCast<uint8_t*>();
	if (!CCG_QueueLea(la + 0x10, CCG_MGR_SLOTS + CCG_OFF_INUSE, table + CCG_OFF_INUSE) ||
		!CCG_QueueLea(la + 0x19, CCG_MGR_SLOTS + CCG_STOCK_SLOTS * CCG_SLOT_SIZE + CCG_OFF_INUSE, table + CCG_TABLE_BYTES + CCG_OFF_INUSE) ||
		!CCG_QueueLea(la + 0x60, CCG_MGR_SLOTS, table))
		return false;

	if (!CCG_QueueLea(s_pollAsync.RCast<uint8_t*>() + 0x09, CCG_MGR_SLOTS, table) ||
		!CCG_QueueLea(s_loadSync.RCast<uint8_t*>() + 0x26, CCG_MGR_SLOTS, table))
		return false;

	// Per-frame walk: [loaded of slot 0, loaded past the last slot).
	uint8_t* const fl = s_frameLoop.RCast<uint8_t*>();
	if (!CCG_QueueLea(fl + 0x05, CCG_MGR_SLOTS + CCG_OFF_LOADED, table + CCG_OFF_LOADED) ||
		!CCG_QueueLea(fl + 0x0C, CCG_MGR_SLOTS + CCG_STOCK_SLOTS * CCG_SLOT_SIZE + CCG_OFF_LOADED, table + CCG_TABLE_BYTES + CCG_OFF_LOADED))
		return false;

	// Monitor path: 'mov r14d, [rdx+rax*8+disp32]', rdx = module base.
	{
		uint8_t* const mr = s_monitorRead.RCast<uint8_t*>() + 0x0F;
		static const uint8_t op[] = { 0x44, 0x8B, 0xB4, 0xC2 };
		const uintptr_t base = static_cast<uintptr_t>(g_GameDll.GetModuleBase());
		int32_t disp = 0;
		memcpy(&disp, mr + 4, sizeof(disp));
		if (memcmp(mr, op, sizeof(op)) != 0 || base + disp != s_mgr + CCG_MGR_SLOTS)
			return false;
		const int32_t newDisp = static_cast<int32_t>(reinterpret_cast<intptr_t>(table) - static_cast<intptr_t>(base));
		if (!CCG_Queue(mr + 4, &newDisp, sizeof(newDisp)))
			return false;
	}

	// SetWeight / SetExclusive: manager base used only as slot base - 8.
	uint8_t* const sw = s_setWeight.RCast<uint8_t*>();
	uint8_t* const se = s_setExclusive.RCast<uint8_t*>();
	if (!CCG_QueueBound(sw) || !CCG_QueueLea(sw + 0x0F, 0, table - CCG_MGR_SLOTS) ||
		!CCG_QueueBound(se) || !CCG_QueueLea(se + 0x0F, 0, table - CCG_MGR_SLOTS) ||
		!CCG_QueueBound(s_releaseNative.RCast<uint8_t*>()) ||
		!CCG_QueueBound(s_pollNative.RCast<uint8_t*>()))
		return false;

	// AssignMonitor: the same base also stores monitors[] at +0x210; rebase that disp.
	{
		uint8_t* const am = s_assignMonitor.RCast<uint8_t*>();
		static const uint8_t store[] = { 0x41, 0x89, 0x94, 0x80, 0x10, 0x02, 0x00, 0x00 };
		static const uint8_t msg[] = { 0x41, 0xB8, 0x20, 0x00, 0x00, 0x00 };
		if (!CCG_QueueBound(am + 0x09) || !CCG_QueueLea(am + 0x11, 0, table - CCG_MGR_SLOTS) ||
			memcmp(am + 0x39, store, sizeof(store)) != 0 || memcmp(am + 0x48, msg, sizeof(msg)) != 0)
			return false;
		const int32_t newDisp = static_cast<int32_t>(
			static_cast<intptr_t>(s_mgr + CCG_MGR_MONITORS) - reinterpret_cast<intptr_t>(table - CCG_MGR_SLOTS));
		const int32_t slots = CCG_SLOTS;
		if (!CCG_Queue(am + 0x3D, &newDisp, sizeof(newDisp)) || !CCG_Queue(am + 0x4A, &slots, sizeof(slots)))
			return false;
	}

	// Release-all: 'lea rbx,[rsi+8]; xor edi,edi; nop3' -> 'lea rbx,[rip+table]; xor edi,edi';
	// 'cmp edi,20h; jl' -> 'cmp edi,7Fh; jle'.
	{
		uint8_t* const ra = s_releaseAll.RCast<uint8_t*>();
		static const uint8_t lea[] = { 0x48, 0x8D, 0x59, 0x08, 0x33, 0xFF, 0x0F, 0x1F, 0x00 };
		static const uint8_t loop[] = { 0x83, 0xFF, 0x20, 0x7C };
		if (memcmp(ra + 0x18, lea, sizeof(lea)) != 0 || memcmp(ra + 0x3D, loop, sizeof(loop)) != 0)
			return false;
		uint8_t repl[9] = { 0x48, 0x8D, 0x1D, 0, 0, 0, 0, 0x33, 0xFF };
		const int32_t disp = static_cast<int32_t>(table - (ra + 0x18 + 7));
		memcpy(repl + 3, &disp, sizeof(disp));
		const uint8_t loopNew[] = { 0x83, 0xFF, static_cast<uint8_t>(CCG_SLOTS - 1), 0x7E };
		if (!CCG_Queue(ra + 0x18, repl, sizeof(repl)) || !CCG_Queue(ra + 0x3D, loopNew, sizeof(loopNew)))
			return false;
	}

	// Release: 'movsxd r14,edx; mov rsi,rcx; shl r14,4; add r14,rcx' -> 'mov rsi,rcx; jmp cave'.
	{
		uint8_t* const rl = s_release.RCast<uint8_t*>() + 0x0B;
		static const uint8_t body[] = { 0x4C, 0x63, 0xF2, 0x48, 0x8B, 0xF1, 0x49, 0xC1, 0xE6, 0x04, 0x4C, 0x03, 0xF1 };
		if (memcmp(rl, body, sizeof(body)) != 0)
			return false;

		uint8_t* p = s_pCave;
		static const uint8_t head[] = { 0x4C, 0x63, 0xF2, 0x49, 0xC1, 0xE6, 0x04, 0x48, 0xB8 };   // movsxd r14,edx; shl r14,4; mov rax,
		memcpy(p, head, sizeof(head));
		p += sizeof(head);
		const uint64_t slotBase = reinterpret_cast<uint64_t>(table - CCG_MGR_SLOTS);
		memcpy(p, &slotBase, sizeof(slotBase));
		p += sizeof(slotBase);
		*p++ = 0x4C; *p++ = 0x03; *p++ = 0xF0;                                                     // add r14, rax (rax is dead here)
		*p++ = 0xE9;
		const int32_t back = static_cast<int32_t>((rl + sizeof(body)) - (p + 4));
		memcpy(p, &back, sizeof(back));

		uint8_t repl[13] = { 0x48, 0x8B, 0xF1, 0xE9, 0, 0, 0, 0, 0x90, 0x90, 0x90, 0x90, 0x90 };
		const int32_t to = static_cast<int32_t>(s_pCave - (rl + 8));
		memcpy(repl + 4, &to, sizeof(to));
		if (!CCG_Queue(rl, repl, sizeof(repl)))
			return false;
	}

	return true;
}

static void CCG_Install(void)
{
	if (!s_loadAsync || !s_pollAsync || !s_loadSync || !s_frameLoop || !s_monitorRead || !s_setWeight ||
		!s_setExclusive || !s_releaseNative || !s_assignMonitor || !s_releaseAll || !s_release || !s_pollNative)
	{
		Warning(eDLL_T::CLIENT, "[CC-GROW] pattern unresolved -- script color correction stays at %d slots\n", CCG_STOCK_SLOTS);
		return;
	}

	// 'lea rcx, mgr' in PollAsync.
	s_mgr = s_pollAsync.Offset(0x14).ResolveRelativeAddress(3, 7).GetPtr();

	s_pTable = Mem_AllocNearModule(g_GameDll, CCG_TABLE_BYTES);
	s_pCave = Mem_AllocNearModule(g_GameDll, CCG_CAVE_BYTES);
	if (!s_pTable || !s_pCave)
	{
		Warning(eDLL_T::CLIENT, "[CC-GROW] near-module alloc failed -- script color correction stays at %d slots\n", CCG_STOCK_SLOTS);
		return;
	}

	memset(s_pTable, 0, CCG_TABLE_BYTES);
	memcpy(s_pTable, reinterpret_cast<const void*>(s_mgr + CCG_MGR_SLOTS), CCG_STOCK_SLOTS * CCG_SLOT_SIZE);

	DWORD old = 0;
	VirtualProtect(s_pCave, CCG_CAVE_BYTES, PAGE_EXECUTE_READWRITE, &old);

	s_nPatches = 0;
	if (!CCG_BuildPatches())
	{
		Warning(eDLL_T::CLIENT, "[CC-GROW] site %d does not match the stock layout -- script color correction stays at %d slots\n",
			s_nPatches, CCG_STOCK_SLOTS);
		s_nPatches = 0;
		return;
	}

	VirtualProtect(s_pCave, CCG_CAVE_BYTES, PAGE_EXECUTE_READ, &old);
	FlushInstructionCache(GetCurrentProcess(), s_pCave, CCG_CAVE_BYTES);

	for (s_nApplied = 0; s_nApplied < s_nPatches; ++s_nApplied)
	{
		const CCGPatch_s& p = s_patches[s_nApplied];
		if (!Mem_PatchCode(p.m_pAddr, p.m_new, p.m_nSize))
		{
			Warning(eDLL_T::CLIENT, "[CC-GROW] patch %d failed -- reverted, script color correction stays at %d slots\n",
				s_nApplied, CCG_STOCK_SLOTS);
			CCG_Rollback();
			return;
		}
	}

	Msg(eDLL_T::CLIENT, "[CC-GROW] script color correction slots %d -> %d (%d sites, table %p)\n",
		CCG_STOCK_SLOTS, CCG_SLOTS, s_nPatches, s_pTable);
}

//-----------------------------------------------------------------------------
void VColorCorrectionScriptGrow::GetAdr(void) const
{
	LogFunAdr("ColorCorrection_ScriptLoadAsync", s_loadAsync.RCast<void*>());
	LogFunAdr("ColorCorrection_ScriptRelease", s_release.RCast<void*>());
	LogFunAdr("ColorCorrection_ScriptReleaseAll", s_releaseAll.RCast<void*>());
	LogVarAdr("ColorCorrection_ScriptSlots", s_pTable);
}

void VColorCorrectionScriptGrow::GetFun(void) const
{
	s_loadAsync = Module_FindPattern(g_GameDll,
		"48 89 5C 24 18 57 48 81 EC 50 02 00 00 48 8B FA 48 8D 05 ?? ?? ?? ?? 33 DB 48 8D 0D ?? ?? ?? ?? "
		"80 38 00 74 0D FF C3 48 83 C0 10 48 3B C1 7C F0");
	s_pollAsync = Module_FindPattern(g_GameDll,
		"40 53 48 83 EC 20 48 63 DA 48 8D 05 ?? ?? ?? ?? 48 C1 E3 04 48 8D 0D ?? ?? ?? ?? 48 03 D8");
	s_loadSync = Module_FindPattern(g_GameDll,
		"48 89 5C 24 08 48 89 74 24 10 57 48 83 EC 20 48 8B D1 48 8B F1 E8 ?? ?? ?? ?? 48 63 D8 83 FB FF "
		"0F 84 ?? ?? ?? ?? 48 8D 05 ?? ?? ?? ?? 48 8B FB");
	s_frameLoop = Module_FindPattern(g_GameDll,
		"48 8B 6C 24 70 48 8D 1D ?? ?? ?? ?? 48 8D 3D ?? ?? ?? ?? 66 90 80 7B FF 00 74 1D 80 3B 00 74 18 48 8B 53 F2");
	s_monitorRead = Module_FindPattern(g_GameDll,
		"48 8B C1 41 8B FC 48 03 C0 39 35 ?? ?? ?? ?? 44 8B B4 C2 ?? ?? ?? ?? 7E");
	s_setWeight = Module_FindPattern(g_GameDll,
		"83 FA 1F 77 37 45 33 C0 48 63 CA 48 C1 E1 04 4C 8D 0D ?? ?? ?? ?? 49 8D 41 08 48 03 C1 46 38 44 09 15");
	s_setExclusive = Module_FindPattern(g_GameDll,
		"83 FA 1F 77 3B 45 33 C0 48 63 CA 48 C1 E1 04 4C 8D 15 ?? ?? ?? ?? 49 8D 42 08 48 03");
	s_releaseNative = Module_FindPattern(g_GameDll,
		"83 FA 1F 77 0E 48 8D 0D ?? ?? ?? ?? E8");
	s_assignMonitor = Module_FindPattern(g_GameDll,
		"48 83 EC 28 83 F9 02 77 58 83 FA 1F 77 3A 48 63 C2 4C 8D 05 ?? ?? ?? ?? 48 03 C0 41 80 7C C0 15 00 75 13");
	s_releaseAll = Module_FindPattern(g_GameDll,
		"48 8B F1 48 C7 81 10 02 00 00 FF FF FF FF C7 81 18 02 00 00 FF FF FF FF 48 8D 59 08 33 FF 0F 1F 00 "
		"80 7B 0D 00 74 10 48 83 3B 00 74 0A 8B D7 48 8B CE E8 ?? ?? ?? ?? FF C7 48 83 C3 10 83 FF 20 7C DF");
	s_release = Module_FindPattern(g_GameDll,
		"48 89 74 24 18 41 56 48 83 EC 20 4C 63 F2 48 8B F1 49 C1 E6 04 4C 03 F1 41 80 7E 15 00");
	s_pollNative = Module_FindPattern(g_GameDll,
		"83 FA 1F 77 0A 45 33 C0 E8");
}

void VColorCorrectionScriptGrow::Detour(const bool bAttach) const
{
	if (bAttach)
	{
		if (!s_nApplied)
			CCG_Install();
		return;
	}

	CCG_Rollback();
}
