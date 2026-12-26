//=============================================================================//
//
// Purpose: per-thread engine state for player commands.
//
// Each engine instruction `[F3] [REX] op modrm(rip) disp32 [imm]` whose operand
// lies inside a piece of command state becomes `call rel32` (padded with nops)
// to a stub that performs the same instruction against this thread's storage:
//     writes a GPR from memory:  mov r, gs:[slot]; mov r, [r + 8*obj]; <op r, [r + offset]>; ret
//     the rest:                  push s; mov s, gs:[slot]; mov s, [s + 8*obj]; <op [s + offset]>; pop s; ret
// A candidate is patched only where a decode of its whole region (.pdata
// chunk, or the gap between two) lands on it and ends at the region's end.
// CMoveData and CGameMovement accesses in code reached from ProcessMovement
// keep the engine objects: the movement step's hooks swap its CMoveData in
// under the world lock.
//
//=============================================================================//
#include "core/stdafx.h"
#include "tier0/dbg.h"
#include "tier0/commandline.h"
#include "engine/server/netmode.h"
#include "game_globals.h"
#include "parallel_movement.h"
#include "command_redirect.h"

#include <algorithm>
#include <unordered_map>
#include <unordered_set>
#include <vector>

static constexpr DWORD   TEB_OFF_TLS_SLOTS = 0x1480;
static constexpr DWORD   TEB_TLS_SLOTS     = 64;
static constexpr size_t  MOVEDATA_SIZE     = 0x180;
static constexpr size_t  GAMEMOVEMENT_SIZE = 0x630; // from the scalar deleting destructor
static constexpr int     CR_STUB_SIZE      = 48;
static constexpr int     CR_SITE_MIN       = 5;     // call rel32
static constexpr int     CR_SITE_MAX       = 16;
static constexpr uint8_t UNWIND_CHAININFO  = 0x4;

static constexpr int CR_STATE_COUNT = static_cast<int>(CommandState_t::COUNT);

struct CommandStateObject_s
{
	const char* m_pszName;
	uint8_t*    m_pEngine;
	size_t      m_nSize;
	bool        m_bCommandOnly; // left alone in code reached from ProcessMovement
};

enum CommandInsnKind_e
{
	CR_KIND_DEST = 0, // mov/lea/movzx r, [m]: the register is written, never read
	CR_KIND_GPR,      // the register is read
	CR_KIND_GPR8,     // the same with a byte register, until decoded
	CR_KIND_OTHER     // /digit or xmm operand
};

struct CommandInsn_s
{
	int     m_nLen;
	int     m_nRex;   // index of the REX byte, -1 without one
	int     m_nModRm;
	int     m_nImm;
	int     m_nKind;
	int     m_nGpr;
	int     m_nObject;
	int32_t m_nOffset;
};

struct CommandSite_s
{
	uint8_t* m_pSite;
	int      m_nLen;
	uint8_t  m_original[CR_SITE_MAX];
};

static CommandStateObject_s s_objects[CR_STATE_COUNT] =
{
	{ "move data",     nullptr, MOVEDATA_SIZE,     true  },
	{ "game movement", nullptr, GAMEMOVEMENT_SIZE, true  },
	{ "pred slot A",   nullptr, sizeof(int32_t),   false },
	{ "pred slot B",   nullptr, sizeof(int32_t),   false },
	{ "pred seed",     nullptr, sizeof(int32_t),   false },
	{ "pred player",   nullptr, sizeof(void*),     false },
	{ "sim entity",    nullptr, sizeof(void*),     false },
	{ "sim time",      nullptr, sizeof(float),     false },
	{ "in sim",        nullptr, sizeof(uint8_t),   false },
	{ "sim player",    nullptr, sizeof(void*),     false },
};
static std::vector<CommandSite_s> s_sites;
static bool s_bInstalled = false;

// One TEB direct slot per thread points at that thread's cell table (object -> storage). An
// in-process host has few direct slots left, so the objects share one. Threads that never
// redirect point at the shared engine table.
static DWORD s_nTlsSlot = TLS_OUT_OF_INDEXES;
static uint8_t* s_engineCells[CR_STATE_COUNT];
static thread_local uint8_t* t_cells[CR_STATE_COUNT];

bool CommandRedirect_Installed(void)
{
	return s_bInstalled;
}

void* CommandRedirect_Engine(const CommandState_t eState)
{
	return s_objects[static_cast<int>(eState)].m_pEngine;
}

void* CommandRedirect_ThreadStorage(const CommandState_t eState, void* const pEngine)
{
	if (!s_bInstalled || TlsGetValue(s_nTlsSlot) != t_cells)
		return pEngine;
	return t_cells[static_cast<int>(eState)];
}

void CommandRedirect_SetThread(const CommandState_t eState, void* pStorage)
{
	if (!s_bInstalled)
		return;
	if (TlsGetValue(s_nTlsSlot) != t_cells)
	{
		memcpy(t_cells, s_engineCells, sizeof(t_cells));
		TlsSetValue(s_nTlsSlot, t_cells);
	}
	const int o = static_cast<int>(eState);
	t_cells[o] = pStorage ? static_cast<uint8_t*>(pStorage) : s_objects[o].m_pEngine;
}

void CommandRedirect_OnThreadAttach(void)
{
	if (s_nTlsSlot != TLS_OUT_OF_INDEXES)
		TlsSetValue(s_nTlsSlot, s_engineCells);
}

//-----------------------------------------------------------------------------
// Instruction forms the engine reaches this state with. m_nGpr is the full
// register behind a register operand: without REX, byte registers 4..7 are
// ah..bh of rax..rbx.
//-----------------------------------------------------------------------------
static bool Command_Match(const uint8_t* p, CommandInsn_s& m)
{
	int i = 0;
	const bool bRep = p[i] == 0xF3;
	if (bRep)
		++i;
	m.m_nRex = -1;
	if (p[i] >= 0x40 && p[i] <= 0x4F)
		m.m_nRex = i++;

	m.m_nImm = 0;
	if (p[i] == 0x0F)
	{
		switch (p[i + 1])
		{
		case 0x10: case 0x11: case 0x58: // movss load/store, addss
			if (!bRep)
				return false;
			m.m_nKind = CR_KIND_OTHER;
			break;
		case 0x2E: // ucomiss
			if (bRep)
				return false;
			m.m_nKind = CR_KIND_OTHER;
			break;
		case 0xB6: case 0xB7: // movzx
			if (bRep)
				return false;
			m.m_nKind = CR_KIND_DEST;
			break;
		default:
			return false;
		}
		i += 2;
	}
	else
	{
		if (bRep)
			return false;
		switch (p[i])
		{
		case 0x8B: case 0x8D: m.m_nKind = CR_KIND_DEST; break;
		case 0x89: case 0x39: case 0x3B: m.m_nKind = CR_KIND_GPR; break;
		case 0x88: case 0x38: m.m_nKind = CR_KIND_GPR8; break;
		case 0xC7: m.m_nKind = CR_KIND_OTHER; m.m_nImm = 4; break;
		case 0x83: case 0x80: case 0xC6: m.m_nKind = CR_KIND_OTHER; m.m_nImm = 1; break;
		default:
			return false;
		}
		++i;
	}

	const uint8_t modrm = p[i];
	if ((modrm & 0xC7) != 0x05)
		return false;
	if ((p[i - 1] == 0xC7 || p[i - 1] == 0xC6) && (modrm & 0x38))
		return false;

	m.m_nGpr = -1;
	if (m.m_nKind == CR_KIND_GPR8 && m.m_nRex < 0)
	{
		m.m_nGpr = (modrm >> 3) & 3;
		m.m_nKind = CR_KIND_GPR;
	}
	else if (m.m_nKind != CR_KIND_OTHER)
	{
		m.m_nGpr = ((modrm >> 3) & 7) | (m.m_nRex >= 0 && (p[m.m_nRex] & 0x04) ? 8 : 0);
		if (m.m_nGpr == 4)
			return false;
		if (m.m_nKind == CR_KIND_GPR8)
			m.m_nKind = CR_KIND_GPR;
	}
	m.m_nModRm = i;
	m.m_nLen = i + 5 + m.m_nImm;
	if (m.m_nLen < CR_SITE_MIN || m.m_nLen > CR_SITE_MAX)
		return false;

	int32_t nDisp;
	memcpy(&nDisp, p + i + 1, 4);
	const uintptr_t nTarget = reinterpret_cast<uintptr_t>(p) + m.m_nLen + nDisp;
	for (int o = 0; o < CR_STATE_COUNT; ++o)
	{
		const uintptr_t nBase = reinterpret_cast<uintptr_t>(s_objects[o].m_pEngine);
		if (nTarget >= nBase && nTarget < nBase + s_objects[o].m_nSize)
		{
			m.m_nObject = o;
			m.m_nOffset = static_cast<int32_t>(nTarget - nBase);
			return true;
		}
	}
	return false;
}

static int Command_EmitStub(uint8_t* s, const uint8_t* p, const CommandInsn_s& m)
{
	uint8_t* const s0 = s;
	const uint32_t nTebOff = TEB_OFF_TLS_SLOTS + 8 * s_nTlsSlot;
	const bool bDest = m.m_nKind == CR_KIND_DEST;
	const uint8_t nBase = bDest ? static_cast<uint8_t>(m.m_nGpr & 7) : static_cast<uint8_t>(m.m_nGpr == 0 ? 1 : 0);
	const bool bHigh = bDest && m.m_nGpr >= 8;

	if (!bDest)
		*s++ = static_cast<uint8_t>(0x50 + nBase); // push

	// mov base, gs:[slot]
	*s++ = 0x65;
	*s++ = bHigh ? 0x4C : 0x48;
	*s++ = 0x8B;
	*s++ = static_cast<uint8_t>(0x04 | (nBase << 3));
	*s++ = 0x25;
	memcpy(s, &nTebOff, 4);
	s += 4;

	// mov base, [base + 8 * object]
	*s++ = bHigh ? 0x4D : 0x48;
	*s++ = 0x8B;
	*s++ = static_cast<uint8_t>(0x40 | (nBase << 3) | nBase);
	if (nBase == 4)
		*s++ = 0x24;
	*s++ = static_cast<uint8_t>(8 * m.m_nObject);

	// The instruction itself on [base + offset]; REX keeps W and R, B selects the base.
	for (int k = 0; k < m.m_nModRm; ++k)
	{
		*s++ = k == m.m_nRex ? static_cast<uint8_t>((p[k] & ~0x03) | (bHigh ? 0x01 : 0)) : p[k];
	}
	*s++ = static_cast<uint8_t>((p[m.m_nModRm] & 0x38) | 0x80 | nBase);
	if (nBase == 4)
		*s++ = 0x24;
	memcpy(s, &m.m_nOffset, 4);
	s += 4;
	memcpy(s, p + m.m_nModRm + 5, m.m_nImm);
	s += m.m_nImm;

	if (!bDest)
		*s++ = static_cast<uint8_t>(0x58 + nBase); // pop
	*s++ = 0xC3;
	return static_cast<int>(s - s0);
}

//-----------------------------------------------------------------------------
// Function layout from .pdata
//-----------------------------------------------------------------------------
class CCommandFunctions
{
public:
	explicit CCommandFunctions(const uintptr_t nBase)
		: m_nBase(nBase)
	{
		const IMAGE_NT_HEADERS* const pNt = reinterpret_cast<const IMAGE_NT_HEADERS*>(
			nBase + reinterpret_cast<const IMAGE_DOS_HEADER*>(nBase)->e_lfanew);
		const IMAGE_DATA_DIRECTORY& dir = pNt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXCEPTION];
		m_pFuncs = reinterpret_cast<const RUNTIME_FUNCTION*>(nBase + dir.VirtualAddress);
		m_nFuncs = dir.Size / sizeof(RUNTIME_FUNCTION);

		m_primary.resize(m_nFuncs);
		for (size_t i = 0; i < m_nFuncs; ++i)
		{
			m_primary[i] = Primary(&m_pFuncs[i]);
			m_chunks[m_primary[i]].push_back(static_cast<uint32_t>(i));
		}
	}

	// Primary function start of the code at nRva, 0 outside every function.
	DWORD FunctionOf(const DWORD nRva) const
	{
		const ptrdiff_t i = ChunkAtOrBefore(nRva);
		return i >= 0 && nRva < m_pFuncs[i].EndAddress ? m_primary[i] : 0;
	}

	// The .pdata chunk holding nRva, or the gap between the chunks around it.
	void RegionOf(const DWORD nRva, const DWORD nSecBegin, const DWORD nSecEnd, DWORD& nBegin, DWORD& nEnd) const
	{
		const ptrdiff_t i = ChunkAtOrBefore(nRva);
		if (i >= 0 && nRva < m_pFuncs[i].EndAddress)
		{
			nBegin = m_pFuncs[i].BeginAddress;
			nEnd = m_pFuncs[i].EndAddress;
			return;
		}
		nBegin = i >= 0 ? (std::max)(m_pFuncs[i].EndAddress, nSecBegin) : nSecBegin;
		nEnd = static_cast<size_t>(i + 1) < m_nFuncs ? (std::min)(m_pFuncs[i + 1].BeginAddress, nSecEnd) : nSecEnd;
	}

	void Closure(const DWORD nRoot, std::unordered_set<DWORD>& out) const
	{
		const uint8_t* const p = reinterpret_cast<const uint8_t*>(m_nBase);
		std::vector<DWORD> work;
		out.insert(nRoot);
		work.push_back(nRoot);
		while (!work.empty())
		{
			const DWORD f = work.back();
			work.pop_back();
			const auto it = m_chunks.find(f);
			if (it == m_chunks.end())
				continue;
			for (const uint32_t c : it->second)
			{
				for (DWORD q = m_pFuncs[c].BeginAddress; q + 5 <= m_pFuncs[c].EndAddress; ++q)
				{
					if (p[q] != 0xE8 && p[q] != 0xE9)
						continue;
					int32_t nRel;
					memcpy(&nRel, p + q + 1, 4);
					const DWORD t = static_cast<DWORD>(q + 5 + nRel);
					if (FunctionOf(t) == t && out.insert(t).second)
						work.push_back(t);
				}
			}
		}
	}

private:
	ptrdiff_t ChunkAtOrBefore(const DWORD nRva) const
	{
		const RUNTIME_FUNCTION* const pIt = std::upper_bound(m_pFuncs, m_pFuncs + m_nFuncs, nRva,
			[](const DWORD r, const RUNTIME_FUNCTION& f) { return r < f.BeginAddress; });
		return (pIt - m_pFuncs) - 1;
	}

	DWORD Primary(const RUNTIME_FUNCTION* pFn) const
	{
		for (int nDepth = 0; nDepth < 8; ++nDepth)
		{
			const uint8_t* const pUnwind = reinterpret_cast<const uint8_t*>(m_nBase + pFn->UnwindData);
			if (!((pUnwind[0] >> 3) & UNWIND_CHAININFO))
				break;
			const int nCodes = pUnwind[2];
			pFn = reinterpret_cast<const RUNTIME_FUNCTION*>(pUnwind + 4 + ((nCodes + 1) & ~1) * 2);
		}
		return pFn->BeginAddress;
	}

	uintptr_t               m_nBase;
	const RUNTIME_FUNCTION* m_pFuncs;
	size_t                  m_nFuncs;
	std::vector<DWORD>      m_primary;
	std::unordered_map<DWORD, std::vector<uint32_t>> m_chunks;
};

// True when decoding [nBegin, nEnd) from its start lands on nSite and ends exactly at nEnd.
static bool Command_OnBoundary(const uintptr_t nBase, const DWORD nBegin, const DWORD nEnd, const DWORD nSite)
{
	bool bHit = false;
	DWORD q = nBegin;
	while (q < nEnd)
	{
		if (q == nSite)
			bHit = true;
		const uint8_t* const pNext = static_cast<const uint8_t*>(
			DetourCopyInstruction(nullptr, nullptr, reinterpret_cast<void*>(nBase + q), nullptr, nullptr));
		if (!pNext || pNext <= reinterpret_cast<const uint8_t*>(nBase + q))
			return false;
		q = static_cast<DWORD>(reinterpret_cast<uintptr_t>(pNext) - nBase);
	}
	return bHit && q == nEnd;
}

// Executable pages within rel32 reach of every site in the module.
static uint8_t* Command_AllocNear(const uintptr_t nBase, const size_t nImage, const size_t nSize)
{
	SYSTEM_INFO si;
	GetSystemInfo(&si);
	const uintptr_t nGran = si.dwAllocationGranularity;
	const uintptr_t nFirst = (nBase + nImage + nGran - 1) & ~(nGran - 1);
	for (uintptr_t nTry = nFirst; nTry + nSize < nBase + 0x7FFF0000ull; nTry += nGran)
	{
		void* const p = VirtualAlloc(reinterpret_cast<void*>(nTry), nSize, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
		if (p)
			return static_cast<uint8_t*>(p);
	}
	return nullptr;
}

//-----------------------------------------------------------------------------
static void CommandRedirect_Install(void)
{
	ParallelMoveEngine_s engine;
	ParallelMove_GetEngine(engine);
	s_objects[static_cast<int>(CommandState_t::MOVEDATA)].m_pEngine = engine.m_pMoveData;
	s_objects[static_cast<int>(CommandState_t::GAMEMOVEMENT)].m_pEngine = engine.m_pGameMovement;
	s_objects[static_cast<int>(CommandState_t::PRED_SLOT_A)].m_pEngine = reinterpret_cast<uint8_t*>(engine.m_pPredSlotA);
	s_objects[static_cast<int>(CommandState_t::PRED_SLOT_B)].m_pEngine = reinterpret_cast<uint8_t*>(engine.m_pPredSlotB);
	s_objects[static_cast<int>(CommandState_t::PRED_SEED)].m_pEngine = reinterpret_cast<uint8_t*>(engine.m_pPredSeed);
	s_objects[static_cast<int>(CommandState_t::PRED_PLAYER)].m_pEngine = reinterpret_cast<uint8_t*>(engine.m_pPredPlayer);
	s_objects[static_cast<int>(CommandState_t::SIM_ENTITY)].m_pEngine = reinterpret_cast<uint8_t*>(engine.m_pSimEntity);
	s_objects[static_cast<int>(CommandState_t::SIM_TIME)].m_pEngine = reinterpret_cast<uint8_t*>(engine.m_pflSimTime);
	s_objects[static_cast<int>(CommandState_t::IN_SIM)].m_pEngine = engine.m_pbInSim;
	s_objects[static_cast<int>(CommandState_t::SIM_PLAYER)].m_pEngine = reinterpret_cast<uint8_t*>(engine.m_pSimPlayer);
	for (const CommandStateObject_s& o : s_objects)
	{
		if (!o.m_pEngine || !engine.m_pProcessMovement)
		{
			Warning(eDLL_T::SERVER, "[CMDSTATE] %s (%p) or ProcessMovement (%p) unresolved -- -parallel_commands has no effect\n",
				o.m_pszName, o.m_pEngine, engine.m_pProcessMovement);
			return;
		}
	}

	const uintptr_t nBase = static_cast<uintptr_t>(g_GameDll.GetModuleBase());
	const IMAGE_NT_HEADERS* const pNt = reinterpret_cast<const IMAGE_NT_HEADERS*>(
		nBase + reinterpret_cast<const IMAGE_DOS_HEADER*>(nBase)->e_lfanew);
	const CCommandFunctions funcs(nBase);
	std::unordered_set<DWORD> movement;
	funcs.Closure(static_cast<DWORD>(reinterpret_cast<uintptr_t>(engine.m_pProcessMovement) - nBase), movement);

	struct Pending_s { uint8_t* m_pSite; CommandInsn_s m_insn; };
	std::vector<Pending_s> pending;
	std::unordered_set<DWORD> patchedFuncs;
	int nPerObject[CR_STATE_COUNT] = {};
	int nMovementSites = 0;
	int nRejected = 0;

	const IMAGE_SECTION_HEADER* pSec = IMAGE_FIRST_SECTION(pNt);
	for (WORD sec = 0; sec < pNt->FileHeader.NumberOfSections; ++sec, ++pSec)
	{
		if (!(pSec->Characteristics & IMAGE_SCN_MEM_EXECUTE))
			continue;
		const DWORD nSecBegin = pSec->VirtualAddress;
		const DWORD nSecEnd = pSec->VirtualAddress + pSec->Misc.VirtualSize;
		for (DWORD rva = nSecBegin; rva + CR_SITE_MAX <= nSecEnd; ++rva)
		{
			CommandInsn_s m;
			if (!Command_Match(reinterpret_cast<const uint8_t*>(nBase + rva), m))
				continue;

			DWORD nBegin, nEnd;
			funcs.RegionOf(rva, nSecBegin, nSecEnd, nBegin, nEnd);
			if (!Command_OnBoundary(nBase, nBegin, nEnd, rva))
			{
				++nRejected; // a byte run inside another instruction, or a region the decoder cannot walk
				continue;
			}
			const DWORD nFunc = funcs.FunctionOf(rva);
			if (s_objects[m.m_nObject].m_bCommandOnly && movement.count(nFunc))
			{
				++nMovementSites;
				continue;
			}
			pending.push_back({ reinterpret_cast<uint8_t*>(nBase + rva), m });
			patchedFuncs.insert(nFunc ? nFunc : nBegin);
			++nPerObject[m.m_nObject];
		}
	}
	if (pending.empty())
	{
		Warning(eDLL_T::SERVER, "[CMDSTATE] no sites found -- not redirected\n");
		return;
	}

	s_nTlsSlot = TlsAlloc();
	if (s_nTlsSlot == TLS_OUT_OF_INDEXES || s_nTlsSlot >= TEB_TLS_SLOTS)
	{
		Warning(eDLL_T::SERVER, "[CMDSTATE] TLS slot %lu is outside the TEB's direct slots -- not redirected\n", s_nTlsSlot);
		if (s_nTlsSlot != TLS_OUT_OF_INDEXES)
			TlsFree(s_nTlsSlot);
		s_nTlsSlot = TLS_OUT_OF_INDEXES;
		return;
	}
	for (int o = 0; o < CR_STATE_COUNT; ++o)
		s_engineCells[o] = s_objects[o].m_pEngine;

	uint8_t* const pStubs = Command_AllocNear(nBase, pNt->OptionalHeader.SizeOfImage, pending.size() * CR_STUB_SIZE);
	if (!pStubs)
	{
		Warning(eDLL_T::SERVER, "[CMDSTATE] no stub memory within reach of the module -- not redirected\n");
		return;
	}
	for (size_t k = 0; k < pending.size(); ++k)
	{
		uint8_t* const pStub = pStubs + k * CR_STUB_SIZE;
		const int nStub = Command_EmitStub(pStub, pending[k].m_pSite, pending[k].m_insn);

		char szHex[CR_STUB_SIZE * 3 + 1];
		for (int b = 0; b < nStub; ++b)
			snprintf(szHex + 3 * b, 4, "%02X ", pStub[b]);
		DevMsg(eDLL_T::SERVER, "[CMDSTATE] site %p %s +%#x len %d -> %s\n", pending[k].m_pSite,
			s_objects[pending[k].m_insn.m_nObject].m_pszName, pending[k].m_insn.m_nOffset, pending[k].m_insn.m_nLen, szHex);
	}
	DWORD nOldProt;
	VirtualProtect(pStubs, pending.size() * CR_STUB_SIZE, PAGE_EXECUTE_READ, &nOldProt);

	// Seed before patching: a patched site on an unseeded thread would read null.
	DWORD slots[1] = { s_nTlsSlot };
	void* values[1] = { s_engineCells };
	int nSeeded = 0;
	if (!GameGlobals_SeedThreadSlots(slots, values, 1, &nSeeded) || !nSeeded)
	{
		Warning(eDLL_T::SERVER, "[CMDSTATE] could not reach every thread's TLS slots (%d seeded) -- not redirected\n", nSeeded);
		return;
	}

	s_sites.reserve(pending.size());
	for (size_t k = 0; k < pending.size(); ++k)
	{
		CommandSite_s site;
		site.m_pSite = pending[k].m_pSite;
		site.m_nLen = pending[k].m_insn.m_nLen;
		memcpy(site.m_original, site.m_pSite, site.m_nLen);

		uint8_t patch[CR_SITE_MAX];
		const int32_t nRel = static_cast<int32_t>(reinterpret_cast<intptr_t>(pStubs + k * CR_STUB_SIZE)
			- reinterpret_cast<intptr_t>(site.m_pSite + CR_SITE_MIN));
		patch[0] = 0xE8;
		memcpy(patch + 1, &nRel, 4);
		memset(patch + CR_SITE_MIN, 0x90, site.m_nLen - CR_SITE_MIN);
		GameGlobals_WriteCode(site.m_pSite, patch, site.m_nLen);
		s_sites.push_back(site);
	}
	FlushInstructionCache(GetCurrentProcess(), nullptr, 0);

	s_bInstalled = true;
	char szCounts[256];
	int nPos = 0;
	for (int o = 0; o < CR_STATE_COUNT && nPos < static_cast<int>(sizeof(szCounts)); ++o)
		nPos += snprintf(szCounts + nPos, sizeof(szCounts) - nPos, "%s%s %d", o ? ", " : "", s_objects[o].m_pszName, nPerObject[o]);
	Msg(eDLL_T::SERVER, "[CMDSTATE] redirected per thread: %zu sites in %zu functions (%s); "
		"%d movement-step sites left on the engine objects (%zu functions from ProcessMovement); %d candidates off an instruction boundary; %d threads seeded\n",
		s_sites.size(), patchedFuncs.size(), szCounts, nMovementSites, movement.size(), nRejected, nSeeded);
}

static void CommandRedirect_Uninstall(void)
{
	if (!s_bInstalled)
		return;
	for (const CommandSite_s& site : s_sites)
		GameGlobals_WriteCode(site.m_pSite, site.m_original, site.m_nLen);
	FlushInstructionCache(GetCurrentProcess(), nullptr, 0);
	s_sites.clear();
	s_bInstalled = false;
}

// The 120 Hz netmode turns it on unless -noparallel_commands.
void CommandRedirect_InstallAfterDetours(void)
{
	if (CommandLine()->CheckParm("-noparallel_commands"))
		return;
	if (CommandLine()->CheckParm("-parallel_commands") || NetMode_Overhauled())
		CommandRedirect_Install();
}

void VCommandRedirect::Detour(const bool bAttach) const
{
	if (!bAttach)
		CommandRedirect_Uninstall();
}
