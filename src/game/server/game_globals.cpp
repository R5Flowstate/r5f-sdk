//=============================================================================//
//
// Purpose: per-thread views of engine singletons for parallel movement.
//
// Two engine objects are reached through rip-relative instructions that a
// movement task must see as its own:
//   gpGlobals    -- every read is `mov r64, [rip+gp]` (the pointer variable)
//   move helper  -- every address taken is `lea r64, [rip+helper]`
// With -parallel_movement each such 7-byte instruction becomes `call [abs32]`
// through a pointer table in the low 2 GB. The form holds no relative
// displacement, so detour trampolines and SDK code caves that copy it verbatim
// still reach the stub. Each stub reads this thread's TLS slot:
//     gpGlobals:   mov r, gs:[TlsSlots + 8*slot]; mov r, [r]; ret  (slot = CGlobalVars**)
//     move helper: mov r, gs:[TlsSlots + 8*slot]; ret              (slot = helper*)
// Every thread's slots start at the engine objects, so a thread that never
// sets its own reads exactly what it read before.
//
//=============================================================================//
#include "core/stdafx.h"
#include "tier0/dbg.h"
#include "tier0/commandline.h"
#include "public/tier0/memaddr.h"
#include "game/server/movehelper_server.h"
#include "game_globals.h"
#include "parallel_movement.h"
#include "engine/server/netmode.h"

#include <tlhelp32.h>
#include <vector>

static constexpr DWORD TEB_OFF_TLS_SLOTS = 0x1480;
static constexpr DWORD TEB_TLS_SLOTS     = 64;
static constexpr int   GG_STUB_SIZE      = 32;
static constexpr int   GG_REGS           = 16;

struct GameGlobalsSite_s
{
	uint8_t* m_pSite;
	uint8_t  m_original[7];
};

struct GameRedirect_s
{
	const char*  m_pszName;
	uint8_t      m_nOpcode;     // 0x8B for a load of the target, 0x8D for its address
	bool         m_bIndirect;   // the TLS slot holds a pointer to the value, not the value
	uintptr_t    m_nTarget;     // address the rip-relative operand resolves to
	void*        m_pDefault;    // slot value on a thread that set none
	DWORD        m_nTlsSlot;
	uint8_t*     m_pStubs;
	uint8_t**    m_pTable;      // below 2 GB
	std::vector<GameGlobalsSite_s> m_sites;
};

enum
{
	GG_REDIRECT_GLOBALS = 0,
	GG_REDIRECT_MOVEHELPER,
	GG_REDIRECT_COUNT
};

static CGlobalVars**  s_ppEngineVar = nullptr; // the engine's own gpGlobals variable
static GameRedirect_s s_redirects[GG_REDIRECT_COUNT];
static bool           s_bRedirected = false;

bool GameGlobals_EngineRedirected(void)
{
	return s_bRedirected;
}

static void GameGlobals_SetSlot(const GameRedirect_s& r, void* pValue)
{
	if (r.m_nTlsSlot != TLS_OUT_OF_INDEXES)
		TlsSetValue(r.m_nTlsSlot, pValue ? pValue : r.m_pDefault);
}

void GameGlobals_SetThreadCell(CGlobalVars** ppGlobals)
{
	t_ppThreadGlobals = ppGlobals;
	GameGlobals_SetSlot(s_redirects[GG_REDIRECT_GLOBALS], ppGlobals);
}

void GameGlobals_SetThreadMoveHelper(void* pHelper)
{
	GameGlobals_SetSlot(s_redirects[GG_REDIRECT_MOVEHELPER], pHelper);
}

void GameGlobals_OnThreadAttach(void)
{
	for (const GameRedirect_s& r : s_redirects)
		GameGlobals_SetSlot(r, nullptr);
}

//-----------------------------------------------------------------------------
// Seeds every slot of every thread that already exists; DLL_THREAD_ATTACH
// covers the ones created later.
//-----------------------------------------------------------------------------
struct GG_ThreadBasicInfo_s
{
	LONG      m_nExitStatus;
	PVOID     m_pTeb;
	PVOID     m_clientId[2];
	ULONG_PTR m_nAffinity;
	LONG      m_nPriority;
	LONG      m_nBasePriority;
};

typedef LONG(NTAPI* PFN_NtQueryInformationThread)(HANDLE, int, PVOID, ULONG, PULONG);

bool GameGlobals_SeedThreadSlots(const DWORD* pSlots, void* const* pValues, const int nSlots, int* pnSeeded)
{
	*pnSeeded = 0;
	const PFN_NtQueryInformationThread pfnQuery = reinterpret_cast<PFN_NtQueryInformationThread>(
		GetProcAddress(GetModuleHandleA("ntdll.dll"), "NtQueryInformationThread"));
	if (!pfnQuery)
		return false;

	const HANDLE hSnap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
	if (hSnap == INVALID_HANDLE_VALUE)
		return false;

	const DWORD nPid = GetCurrentProcessId();
	const DWORD nSelf = GetCurrentThreadId();
	bool bOk = true;

	THREADENTRY32 te;
	te.dwSize = sizeof(te);
	for (BOOL b = Thread32First(hSnap, &te); b; b = Thread32Next(hSnap, &te))
	{
		if (te.th32OwnerProcessID != nPid)
			continue;
		if (te.th32ThreadID == nSelf)
		{
			for (int i = 0; i < nSlots; ++i)
				TlsSetValue(pSlots[i], pValues[i]);
			++*pnSeeded;
			continue;
		}

		const HANDLE hThread = OpenThread(THREAD_QUERY_INFORMATION, FALSE, te.th32ThreadID);
		if (!hThread)
			continue; // exited since the snapshot

		GG_ThreadBasicInfo_s tbi = {};
		if (pfnQuery(hThread, 0, &tbi, sizeof(tbi), nullptr) >= 0 && tbi.m_pTeb)
		{
			for (int i = 0; i < nSlots; ++i)
				*reinterpret_cast<void**>(static_cast<uint8_t*>(tbi.m_pTeb) + TEB_OFF_TLS_SLOTS + 8 * pSlots[i]) = pValues[i];
			++*pnSeeded;
		}
		else
			bOk = false;
		CloseHandle(hThread);
	}
	CloseHandle(hSnap);
	return bOk;
}

//-----------------------------------------------------------------------------
// Stubs
//-----------------------------------------------------------------------------
// The table must sit below 2 GB: `call [abs32]` sign-extends its address.
uint8_t** GameGlobals_AllocLow(const size_t nSize)
{
	SYSTEM_INFO si;
	GetSystemInfo(&si);
	const uintptr_t nGran = si.dwAllocationGranularity;
	for (uintptr_t nTry = 0x10000000ull; nTry < 0x7FFF0000ull; nTry += nGran)
	{
		void* const p = VirtualAlloc(reinterpret_cast<void*>(nTry), nSize, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
		if (p)
			return static_cast<uint8_t**>(p);
	}
	return nullptr;
}

static void GameGlobals_EmitStub(uint8_t* p, const int nReg, const DWORD nTlsSlot, const bool bIndirect)
{
	const uint8_t nLow = static_cast<uint8_t>(nReg & 7);
	const bool bHigh = nReg >= 8;
	const uint32_t nTebOff = TEB_OFF_TLS_SLOTS + 8 * nTlsSlot;

	// mov r, gs:[nTebOff]
	*p++ = 0x65;
	*p++ = static_cast<uint8_t>(0x48 | (bHigh ? 0x04 : 0));
	*p++ = 0x8B;
	*p++ = static_cast<uint8_t>(0x04 | (nLow << 3));
	*p++ = 0x25;
	memcpy(p, &nTebOff, 4);
	p += 4;

	if (bIndirect)
	{
		// mov r, [r]
		*p++ = static_cast<uint8_t>(0x48 | (bHigh ? 0x05 : 0));
		*p++ = 0x8B;
		if (nLow == 4)
		{
			*p++ = static_cast<uint8_t>(0x04 | (nLow << 3));
			*p++ = 0x24;
		}
		else if (nLow == 5)
		{
			*p++ = static_cast<uint8_t>(0x45 | (nLow << 3));
			*p++ = 0x00;
		}
		else
			*p++ = static_cast<uint8_t>((nLow << 3) | nLow);
	}

	*p = 0xC3;
}

//-----------------------------------------------------------------------------
// Sites: `REX.W op r, [rip+disp32]` whose operand resolves to the target.
//-----------------------------------------------------------------------------
static bool GameGlobals_FindSites(GameRedirect_s& r)
{
	const uintptr_t nBase = static_cast<uintptr_t>(g_GameDll.GetModuleBase());
	const IMAGE_NT_HEADERS* const pNt = reinterpret_cast<const IMAGE_NT_HEADERS*>(
		nBase + reinterpret_cast<const IMAGE_DOS_HEADER*>(nBase)->e_lfanew);
	const IMAGE_SECTION_HEADER* pSec = IMAGE_FIRST_SECTION(pNt);

	r.m_sites.clear();
	for (WORD s = 0; s < pNt->FileHeader.NumberOfSections; ++s, ++pSec)
	{
		if (!(pSec->Characteristics & IMAGE_SCN_MEM_EXECUTE))
			continue;

		uint8_t* const pStart = reinterpret_cast<uint8_t*>(nBase + pSec->VirtualAddress);
		const size_t nLen = pSec->Misc.VirtualSize;
		for (size_t i = 0; i + 7 <= nLen; ++i)
		{
			uint8_t* const p = pStart + i;
			if ((p[0] != 0x48 && p[0] != 0x4C) || p[1] != r.m_nOpcode || (p[2] & 0xC7) != 0x05)
				continue;
			int32_t nDisp;
			memcpy(&nDisp, p + 3, 4);
			if (reinterpret_cast<uintptr_t>(p + 7) + nDisp != r.m_nTarget)
				continue;

			const int nReg = ((p[2] >> 3) & 7) | (p[0] == 0x4C ? 8 : 0);
			if (nReg == 4)
			{
				Warning(eDLL_T::SERVER, "[GLOBALS] %s: rsp destination at %p -- not redirected\n", r.m_pszName, p);
				return false;
			}
			GameGlobalsSite_s site;
			site.m_pSite = p;
			memcpy(site.m_original, p, 7);
			r.m_sites.push_back(site);
			i += 6;
		}
	}
	return !r.m_sites.empty();
}

void GameGlobals_WriteCode(uint8_t* p, const uint8_t* pBytes, const size_t n)
{
	DWORD nOld;
	VirtualProtect(p, n, PAGE_EXECUTE_READWRITE, &nOld);
	memcpy(p, pBytes, n);
	VirtualProtect(p, n, nOld, &nOld);
}

static bool GameGlobals_Prepare(GameRedirect_s& r, uint8_t** pTable)
{
	r.m_nTlsSlot = TlsAlloc();
	if (r.m_nTlsSlot == TLS_OUT_OF_INDEXES || r.m_nTlsSlot >= TEB_TLS_SLOTS)
	{
		Warning(eDLL_T::SERVER, "[GLOBALS] %s: TLS slot %lu is outside the TEB's direct slots\n", r.m_pszName, r.m_nTlsSlot);
		if (r.m_nTlsSlot != TLS_OUT_OF_INDEXES)
			TlsFree(r.m_nTlsSlot);
		r.m_nTlsSlot = TLS_OUT_OF_INDEXES;
		return false;
	}
	if (!GameGlobals_FindSites(r))
	{
		Warning(eDLL_T::SERVER, "[GLOBALS] %s: no engine sites found\n", r.m_pszName);
		return false;
	}
	r.m_pStubs = static_cast<uint8_t*>(VirtualAlloc(nullptr, GG_REGS * GG_STUB_SIZE, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE));
	if (!r.m_pStubs)
		return false;
	r.m_pTable = pTable;
	for (int reg = 0; reg < GG_REGS; ++reg)
	{
		GameGlobals_EmitStub(r.m_pStubs + reg * GG_STUB_SIZE, reg, r.m_nTlsSlot, r.m_bIndirect);
		r.m_pTable[reg] = r.m_pStubs + reg * GG_STUB_SIZE;
	}
	return true;
}

static void GameGlobals_Patch(const GameRedirect_s& r)
{
	for (const GameGlobalsSite_s& site : r.m_sites)
	{
		const int nReg = ((site.m_original[2] >> 3) & 7) | (site.m_original[0] == 0x4C ? 8 : 0);
		const uint32_t nCell = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(&r.m_pTable[nReg]));
		uint8_t patch[7] = { 0xFF, 0x14, 0x25, 0, 0, 0, 0 }; // call qword ptr [abs32]
		memcpy(patch + 3, &nCell, 4);
		GameGlobals_WriteCode(site.m_pSite, patch, sizeof(patch));
	}
}

static void GameGlobals_Install(void)
{
	if (!s_ppEngineVar || !s_MoveHelperServer)
	{
		Warning(eDLL_T::SERVER, "[GLOBALS] engine gpGlobals (%p) or move helper (%p) unresolved -- -parallel_movement has no effect\n",
			s_ppEngineVar, s_MoveHelperServer);
		return;
	}

	GameRedirect_s& g = s_redirects[GG_REDIRECT_GLOBALS];
	g.m_pszName = "gpGlobals";
	g.m_nOpcode = 0x8B;
	g.m_bIndirect = true;
	g.m_nTarget = reinterpret_cast<uintptr_t>(s_ppEngineVar);
	g.m_pDefault = s_ppEngineVar;

	GameRedirect_s& h = s_redirects[GG_REDIRECT_MOVEHELPER];
	h.m_pszName = "move helper";
	h.m_nOpcode = 0x8D;
	h.m_bIndirect = false;
	h.m_nTarget = reinterpret_cast<uintptr_t>(s_MoveHelperServer);
	h.m_pDefault = s_MoveHelperServer;

	uint8_t** const pTables = GameGlobals_AllocLow(GG_REDIRECT_COUNT * GG_REGS * sizeof(void*));
	if (!pTables)
	{
		Warning(eDLL_T::SERVER, "[GLOBALS] no free page below 2 GB -- not redirected\n");
		return;
	}
	for (int i = 0; i < GG_REDIRECT_COUNT; ++i)
	{
		if (!GameGlobals_Prepare(s_redirects[i], pTables + i * GG_REGS))
		{
			Warning(eDLL_T::SERVER, "[GLOBALS] %s could not be prepared -- not redirected\n", s_redirects[i].m_pszName);
			return;
		}
	}
	DWORD nOldProt;
	VirtualProtect(pTables, GG_REDIRECT_COUNT * GG_REGS * sizeof(void*), PAGE_READONLY, &nOldProt);

	// Seed before patching: a patched site on an unseeded thread would read null.
	DWORD slots[GG_REDIRECT_COUNT];
	void* values[GG_REDIRECT_COUNT];
	for (int i = 0; i < GG_REDIRECT_COUNT; ++i)
	{
		slots[i] = s_redirects[i].m_nTlsSlot;
		values[i] = s_redirects[i].m_pDefault;
	}
	int nSeeded = 0;
	if (!GameGlobals_SeedThreadSlots(slots, values, GG_REDIRECT_COUNT, &nSeeded) || !nSeeded)
	{
		Warning(eDLL_T::SERVER, "[GLOBALS] could not reach every thread's TLS slots (%d seeded) -- not redirected\n", nSeeded);
		return;
	}

	for (const GameRedirect_s& r : s_redirects)
		GameGlobals_Patch(r);
	FlushInstructionCache(GetCurrentProcess(), nullptr, 0);

	s_bRedirected = true;
	Msg(eDLL_T::SERVER, "[GLOBALS] redirected per thread: gpGlobals %zu sites, move helper %zu sites, table %p, %d threads seeded\n",
		g.m_sites.size(), h.m_sites.size(), pTables, nSeeded);
}

static void GameGlobals_Uninstall(void)
{
	if (!s_bRedirected)
		return;
	for (const GameRedirect_s& r : s_redirects)
		for (const GameGlobalsSite_s& site : r.m_sites)
			GameGlobals_WriteCode(site.m_pSite, site.m_original, sizeof(site.m_original));
	FlushInstructionCache(GetCurrentProcess(), nullptr, 0);
	s_bRedirected = false;
}

//-----------------------------------------------------------------------------
void VGameGlobals::GetAdr(void) const
{
	LogVarAdr("g_pEngineGlobalsVar", s_ppEngineVar);
}

void VGameGlobals::GetVar(void) const
{
	for (GameRedirect_s& r : s_redirects)
		r.m_nTlsSlot = TLS_OUT_OF_INDEXES;

	// The engine's only store to its gpGlobals: mov rax, [rsp+80h]; mov [rip+gp], rax.
	const CMemory store = Module_FindPattern(g_GameDll, "48 8B 84 24 80 00 00 00 48 89 05 ?? ?? ?? ?? 75 05 E8");
	if (store)
		s_ppEngineVar = store.Offset(0x8).ResolveRelativeAddress(0x3, 0x7).RCast<CGlobalVars**>();
}

// After the detour commit, so the boot trampolines keep the original
// instructions; sites a detour jmp overwrote no longer match and are left to it.
// The 120 Hz netmode turns parallel movement on unless -noparallel_movement.
void GameGlobals_InstallAfterDetours(void)
{
	if (CommandLine()->CheckParm("-noparallel_movement"))
		return;
	const bool bByNetMode = NetMode_Overhauled();
	if (!bByNetMode && !CommandLine()->CheckParm("-parallel_movement"))
		return;

	GameGlobals_Install();
	if (bByNetMode && GameGlobals_EngineRedirected())
		ParallelMove_SetBootMode(2);
}

void VGameGlobals::Detour(const bool bAttach) const
{
	if (!bAttach)
		GameGlobals_Uninstall();
}
