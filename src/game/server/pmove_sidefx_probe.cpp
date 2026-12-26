//=============================================================================//
//
// Purpose: dev probe -- logs every write player movement makes to the game's
// and the SDK's global data, by code site.
//
// During sampled movement windows on the frame thread the writable sections
// of r5apex_ds and server.dll are made read-only. A first-chance vectored
// handler logs each faulting write (code site, target), lets the instruction
// through with a single step and re-protects the page. Everything the handler
// touches lives in VirtualAlloc memory, never in a protected section.
//
//=============================================================================//
#include "core/stdafx.h"
#include "tier0/dbg.h"
#include "tier1/cvar.h"
#include "pmove_sidefx_probe.h"

#include <cstdio>

static ConVar sv_pmove_sidefx_probe("sv_pmove_sidefx_probe", "0", FCVAR_DEVELOPMENTONLY,
	"Dev probe: sample this many player movement windows with the game and SDK data sections "
	"write-protected, log every global write by code site, then report and turn itself off. 0 = off.",
	true, 0.f, true, 100000.f);

static ConVar sv_pmove_sidefx_interval_ms("sv_pmove_sidefx_interval_ms", "40", FCVAR_DEVELOPMENTONLY,
	"Minimum milliseconds between two sampled movement windows.", true, 1.f, true, 10000.f);

static ConVar sv_pmove_sidefx_stacks("sv_pmove_sidefx_stacks", "0", FCVAR_DEVELOPMENTONLY,
	"Record the first callers of each write site. The walk runs on the faulting thread's stack inside "
	"the exception handler; deep script stacks can overflow, which ends the process without a dump.");

static ConVar sv_pmove_sidefx_scope("sv_pmove_sidefx_scope", "0", FCVAR_DEVELOPMENTONLY,
	"What one sampled window covers: 0 = a movement step, 1 = a whole player command (run it with "
	"sv_parallel_movement 0 so the command does not park mid-window).", true, 0.f, true, 1.f);

extern "C" IMAGE_DOS_HEADER __ImageBase;

static constexpr int    FX_MAX_REGIONS = 8192;
static constexpr int    FX_SITES       = 1 << 15;
static constexpr DWORD  FX_PAGE        = 0x1000;

struct FxRegion_s
{
	uintptr_t m_nBase;
	size_t    m_nSize;
	DWORD     m_nProt;   // original
	DWORD     m_nRoProt; // while watched: read-only, executable if it was
};

static constexpr int FX_STACK = 10;

struct FxSite_s
{
	uintptr_t m_nRip;
	uintptr_t m_nTarget;
	uint32_t  m_nCount;
	uintptr_t m_stack[FX_STACK]; // callers of the writing function, first occurrence
};

// Last exceptions the handler saw, newest at (m_nEvents - 1) % FX_EVENTS. The state lives in a
// file mapping, so a process that dies mid-window still leaves these on disk.
static constexpr int FX_EVENTS = 64;

struct FxEvent_s
{
	uint32_t  m_nTid;
	uint32_t  m_nCode;
	uint64_t  m_nRip;
	uint64_t  m_nTarget;
	uint32_t  m_nAccess; // 0 read, 1 write, 8 execute
	uint32_t  m_nAction; // 0 passed on, 1 recorded write, 2 other-thread write, 3 restored page, 4 single step
};

struct FxState_s
{
	uint32_t      m_nMagic;
	volatile LONG m_nEvents;
	FxEvent_s     m_events[FX_EVENTS];
	volatile LONG m_bActive;
	DWORD         m_nTid;
	int           m_nRegions;
	FxRegion_s    m_regions[FX_MAX_REGIONS];
	uintptr_t     m_nModBase[2];
	uintptr_t     m_nModEnd[2];
	volatile LONG m_nOtherThreadFaults;
	uint32_t      m_nWindows;
	uint32_t      m_nWrites;
	uint32_t      m_nDropped;
	FxSite_s      m_sites[FX_SITES];
};

static FxState_s* s_pFx = nullptr;
static PVOID      s_hVeh = nullptr;
static LARGE_INTEGER s_nLastWindow = {};

// Page re-protected after this thread's single step; 0 = none.
static thread_local uintptr_t t_nPendingPage = 0;

static const FxRegion_s* Fx_FindRegion(const uintptr_t nAddr)
{
	for (int i = 0; i < s_pFx->m_nRegions; ++i)
	{
		const FxRegion_s& r = s_pFx->m_regions[i];
		if (nAddr >= r.m_nBase && nAddr < r.m_nBase + r.m_nSize)
			return &r;
	}
	return nullptr;
}

static bool s_bFxStacks = false;

static void Fx_Record(const uintptr_t nRip, const uintptr_t nTarget)
{
	++s_pFx->m_nWrites;
	uint32_t h = static_cast<uint32_t>((nRip * 0x9E3779B97F4A7C15ull) ^ (nTarget >> 3));
	for (int nProbe = 0; nProbe < 64; ++nProbe, ++h)
	{
		FxSite_s& e = s_pFx->m_sites[h & (FX_SITES - 1)];
		if (!e.m_nRip)
		{
			e.m_nRip = nRip;
			e.m_nTarget = nTarget;

			// The walk starts in this handler; keep the frames past the faulting site.
			if (s_bFxStacks)
			{
				void* frames[32] = {};
				const USHORT nFrames = RtlCaptureStackBackTrace(0, 32, frames, nullptr);
				int nOut = 0;
				bool bPast = false;
				for (USHORT i = 0; i < nFrames && nOut < FX_STACK; ++i)
				{
					const uintptr_t a = reinterpret_cast<uintptr_t>(frames[i]);
					if (!bPast)
					{
						bPast = a == nRip;
						continue;
					}
					e.m_stack[nOut++] = a;
				}
			}
		}
		if (e.m_nRip == nRip && e.m_nTarget == nTarget)
		{
			++e.m_nCount;
			return;
		}
	}
	++s_pFx->m_nDropped;
}

static void Fx_Event(FxState_s* const pFx, const PEXCEPTION_POINTERS pInfo, const uint32_t nAccess,
	const uint64_t nTarget, const uint32_t nAction)
{
	const LONG n = InterlockedIncrement(&pFx->m_nEvents) - 1;
	FxEvent_s& e = pFx->m_events[n % FX_EVENTS];
	e.m_nTid = GetCurrentThreadId();
	e.m_nCode = pInfo->ExceptionRecord->ExceptionCode;
	e.m_nRip = pInfo->ContextRecord->Rip;
	e.m_nTarget = nTarget;
	e.m_nAccess = nAccess;
	e.m_nAction = nAction;
}

static LONG CALLBACK Fx_VectoredHandler(PEXCEPTION_POINTERS pInfo)
{
	FxState_s* const pFx = s_pFx;
	if (!pFx)
		return EXCEPTION_CONTINUE_SEARCH;

	const PEXCEPTION_RECORD pRec = pInfo->ExceptionRecord;

	if (pRec->ExceptionCode == STATUS_SINGLE_STEP)
	{
		const uintptr_t nPage = t_nPendingPage;
		if (!nPage)
		{
			Fx_Event(pFx, pInfo, 0, 0, 0);
			return EXCEPTION_CONTINUE_SEARCH;
		}
		t_nPendingPage = 0;
		const FxRegion_s* const pPageRegion = pFx->m_bActive ? Fx_FindRegion(nPage) : nullptr;
		if (pPageRegion)
		{
			DWORD nOld;
			VirtualProtect(reinterpret_cast<void*>(nPage), FX_PAGE, pPageRegion->m_nRoProt, &nOld);
		}
		pInfo->ContextRecord->EFlags &= ~0x100u;
		return EXCEPTION_CONTINUE_EXECUTION;
	}

	if (pRec->ExceptionCode != STATUS_ACCESS_VIOLATION || pRec->NumberParameters < 2)
	{
		Fx_Event(pFx, pInfo, 0, 0, 0);
		return EXCEPTION_CONTINUE_SEARCH;
	}

	const uint32_t nAccess = static_cast<uint32_t>(pRec->ExceptionInformation[0]);
	const uintptr_t nTarget = static_cast<uintptr_t>(pRec->ExceptionInformation[1]);
	const FxRegion_s* const pRegion = Fx_FindRegion(nTarget);
	if (!pRegion)
	{
		Fx_Event(pFx, pInfo, nAccess, nTarget, 0);
		return EXCEPTION_CONTINUE_SEARCH;
	}

	const uintptr_t nPage = nTarget & ~static_cast<uintptr_t>(FX_PAGE - 1);
	DWORD nOld;
	VirtualProtect(reinterpret_cast<void*>(nPage), FX_PAGE, pRegion->m_nProt, &nOld);

	// A read or execute of a watched page only happens if its protection was wrong; give it back.
	if (nAccess != 1)
	{
		Fx_Event(pFx, pInfo, nAccess, nTarget, 3);
		return EXCEPTION_CONTINUE_EXECUTION;
	}

	// After the window a page another thread re-protected late just gets its access back.
	if (!pFx->m_bActive)
		return EXCEPTION_CONTINUE_EXECUTION;

	// Another thread writing a watched page (a lock it spins on, a job counter) keeps the page
	// writable for the rest of the window: re-protecting would fault on every spin.
	if (GetCurrentThreadId() != pFx->m_nTid)
	{
		InterlockedIncrement(&pFx->m_nOtherThreadFaults);
		Fx_Event(pFx, pInfo, nAccess, nTarget, 2);
		Fx_Record(static_cast<uintptr_t>(pInfo->ContextRecord->Rip), nTarget | 1ull << 63);
		return EXCEPTION_CONTINUE_EXECUTION;
	}
	Fx_Record(static_cast<uintptr_t>(pInfo->ContextRecord->Rip), nTarget);

	t_nPendingPage = nPage;
	pInfo->ContextRecord->EFlags |= 0x100u;
	return EXCEPTION_CONTINUE_EXECUTION;
}

static void Fx_AddModuleRegions(const uintptr_t nBase, const int nSlot)
{
	const IMAGE_DOS_HEADER* const pDos = reinterpret_cast<const IMAGE_DOS_HEADER*>(nBase);
	const IMAGE_NT_HEADERS* const pNt = reinterpret_cast<const IMAGE_NT_HEADERS*>(nBase + pDos->e_lfanew);
	s_pFx->m_nModBase[nSlot] = nBase;
	s_pFx->m_nModEnd[nSlot] = nBase + pNt->OptionalHeader.SizeOfImage;

	const IMAGE_SECTION_HEADER* pSec = IMAGE_FIRST_SECTION(pNt);
	for (WORD i = 0; i < pNt->FileHeader.NumberOfSections; ++i, ++pSec)
	{
		if (!(pSec->Characteristics & IMAGE_SCN_MEM_WRITE))
			continue;

		uintptr_t nAddr = nBase + pSec->VirtualAddress;
		const uintptr_t nEnd = nAddr + pSec->Misc.VirtualSize;
		while (nAddr < nEnd && s_pFx->m_nRegions < FX_MAX_REGIONS)
		{
			MEMORY_BASIC_INFORMATION mbi;
			if (!VirtualQuery(reinterpret_cast<void*>(nAddr), &mbi, sizeof(mbi)))
				break;
			const uintptr_t nRegEnd = Min(reinterpret_cast<uintptr_t>(mbi.BaseAddress) + mbi.RegionSize, nEnd);
			const DWORD nProt = mbi.Protect & 0xFF;
			if (mbi.State == MEM_COMMIT && !(mbi.Protect & PAGE_GUARD)
				&& (nProt == PAGE_READWRITE || nProt == PAGE_WRITECOPY || nProt == PAGE_EXECUTE_READWRITE))
			{
				FxRegion_s& r = s_pFx->m_regions[s_pFx->m_nRegions++];
				r.m_nBase = nAddr;
				r.m_nSize = nRegEnd - nAddr;
				r.m_nProt = mbi.Protect;
				r.m_nRoProt = (nProt == PAGE_EXECUTE_READWRITE ? PAGE_EXECUTE_READ : PAGE_READONLY) | (mbi.Protect & ~0xFFu);
			}
			nAddr = nRegEnd;
		}
	}
}

static bool Fx_Arm(void)
{
	if (!s_pFx)
	{
		// Backed by a file so the event ring survives a process that dies inside a window.
		char szPath[MAX_PATH];
		const DWORD nLen = GetModuleFileNameA(nullptr, szPath, sizeof(szPath));
		char* const pSlash = (nLen && nLen < sizeof(szPath)) ? strrchr(szPath, '\\') : nullptr;
		HANDLE hMap = nullptr;
		if (pSlash)
		{
			pSlash[1] = '\0';
			V_strcat_sized(szPath, "platform\\logs\\pmove_sidefx.state", sizeof(szPath));
			const HANDLE hFile = CreateFileA(szPath, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ, nullptr,
				CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
			if (hFile != INVALID_HANDLE_VALUE)
			{
				hMap = CreateFileMappingA(hFile, nullptr, PAGE_READWRITE, 0, static_cast<DWORD>(sizeof(FxState_s)), nullptr);
				CloseHandle(hFile);
			}
		}
		if (hMap)
		{
			s_pFx = static_cast<FxState_s*>(MapViewOfFile(hMap, FILE_MAP_WRITE, 0, 0, sizeof(FxState_s)));
			CloseHandle(hMap);
		}
		if (!s_pFx)
			s_pFx = static_cast<FxState_s*>(VirtualAlloc(nullptr, sizeof(FxState_s), MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
		if (!s_pFx)
		{
			Warning(eDLL_T::SERVER, "[PMOVE-FX] state allocation failed\n");
			return false;
		}
	}
	memset(s_pFx, 0, sizeof(FxState_s));
	s_pFx->m_nMagic = 0x46585331; // 'FXS1'

	// SDK data stays unwatched: write-protecting the DLL that hosts the handler kills the
	// process silently. SDK side effects are audited in source instead.
	const uintptr_t nSdkBase = reinterpret_cast<uintptr_t>(&__ImageBase);
	const IMAGE_NT_HEADERS* const pSdkNt = reinterpret_cast<const IMAGE_NT_HEADERS*>(
		nSdkBase + reinterpret_cast<const IMAGE_DOS_HEADER*>(nSdkBase)->e_lfanew);
	s_pFx->m_nModBase[1] = nSdkBase;
	s_pFx->m_nModEnd[1] = nSdkBase + pSdkNt->OptionalHeader.SizeOfImage;
	const int nSdkRegions = 0;
	Fx_AddModuleRegions(static_cast<uintptr_t>(g_GameDll.GetModuleBase()), 0);
	if (s_pFx->m_nRegions >= FX_MAX_REGIONS)
		Warning(eDLL_T::SERVER, "[PMOVE-FX] region cap %d reached -- part of the game data is not watched\n", FX_MAX_REGIONS);

	s_hVeh = AddVectoredExceptionHandler(1, &Fx_VectoredHandler);
	if (!s_hVeh)
	{
		Warning(eDLL_T::SERVER, "[PMOVE-FX] vectored handler registration failed\n");
		return false;
	}

	size_t nBytes = 0;
	for (int i = 0; i < s_pFx->m_nRegions; ++i)
		nBytes += s_pFx->m_regions[i].m_nSize;
	Msg(eDLL_T::SERVER, "[PMOVE-FX] armed: %d writable regions (%d in the SDK), %.1f MB watched during movement windows\n",
		s_pFx->m_nRegions, nSdkRegions, nBytes / (1024.0 * 1024.0));
	return true;
}

static void Fx_FormatAddr(char* pszOut, const size_t nOut, const uintptr_t nAddr)
{
	if (nAddr >= s_pFx->m_nModBase[0] && nAddr < s_pFx->m_nModEnd[0])
		V_snprintf(pszOut, static_cast<int>(nOut), "ds:%llX", static_cast<unsigned long long>(0x140000000ull + (nAddr - s_pFx->m_nModBase[0])));
	else if (nAddr >= s_pFx->m_nModBase[1] && nAddr < s_pFx->m_nModEnd[1])
		V_snprintf(pszOut, static_cast<int>(nOut), "sdk:+%llX", static_cast<unsigned long long>(nAddr - s_pFx->m_nModBase[1]));
	else
		V_snprintf(pszOut, static_cast<int>(nOut), "%llX", static_cast<unsigned long long>(nAddr));
}

static void Fx_Report(void)
{
	char szPath[MAX_PATH];
	const DWORD nLen = GetModuleFileNameA(nullptr, szPath, sizeof(szPath));
	char* const pSlash = (nLen && nLen < sizeof(szPath)) ? strrchr(szPath, '\\') : nullptr;
	FILE* pFile = nullptr;
	if (pSlash)
	{
		pSlash[1] = '\0';
		V_strcat_sized(szPath, "platform\\logs\\pmove_sidefx.csv", sizeof(szPath));
		if (fopen_s(&pFile, szPath, "w") != 0)
			pFile = nullptr;
	}
	if (pFile)
		fprintf(pFile, "site,target,count,thread,callers\n");

	int nSites = 0;
	for (int i = 0; i < FX_SITES; ++i)
	{
		const FxSite_s& e = s_pFx->m_sites[i];
		if (!e.m_nRip)
			continue;
		++nSites;
		if (pFile)
		{
			char szRip[40], szTarget[40], szStack[FX_STACK * 24] = {};
			const bool bOther = (e.m_nTarget >> 63) != 0;
			Fx_FormatAddr(szRip, sizeof(szRip), e.m_nRip);
			Fx_FormatAddr(szTarget, sizeof(szTarget), e.m_nTarget & ~(1ull << 63));
			int nStackLen = 0;
			for (int k = 0; k < FX_STACK && e.m_stack[k]; ++k)
			{
				char szFrame[40];
				Fx_FormatAddr(szFrame, sizeof(szFrame), e.m_stack[k]);
				nStackLen += V_snprintf(szStack + nStackLen, static_cast<int>(sizeof(szStack)) - nStackLen, "%s%s", k ? " " : "", szFrame);
				if (nStackLen >= static_cast<int>(sizeof(szStack)) - 1)
					break;
			}
			fprintf(pFile, "%s,%s,%u,%s,%s\n", szRip, szTarget, e.m_nCount, bOther ? "other" : "frame", szStack);
		}
	}
	if (pFile)
		fclose(pFile);

	Warning(eDLL_T::SERVER, "[PMOVE-FX] %u movement windows: %u global writes at %d distinct (site, target) pairs, "
		"%u not recorded, %ld faults from other threads -> %s\n",
		s_pFx->m_nWindows, s_pFx->m_nWrites, nSites, s_pFx->m_nDropped, s_pFx->m_nOtherThreadFaults,
		pFile ? szPath : "(csv not written)");
}

static void Fx_Disarm(void)
{
	if (s_hVeh)
	{
		RemoveVectoredExceptionHandler(s_hVeh);
		s_hVeh = nullptr;
	}
}

void PMoveSideFx_Begin(const PMoveSideFxScope_t eScope)
{
	if (eScope != sv_pmove_sidefx_scope.GetInt())
		return;
	const int nWant = sv_pmove_sidefx_probe.GetInt();
	if (nWant <= 0)
	{
		if (s_hVeh)
			Fx_Disarm();
		return;
	}

	LARGE_INTEGER nNow, nFreq;
	QueryPerformanceCounter(&nNow);
	QueryPerformanceFrequency(&nFreq);
	if (s_nLastWindow.QuadPart
		&& (nNow.QuadPart - s_nLastWindow.QuadPart) * 1000 < static_cast<LONGLONG>(sv_pmove_sidefx_interval_ms.GetInt()) * nFreq.QuadPart)
		return;

	if (!s_hVeh && !Fx_Arm())
	{
		sv_pmove_sidefx_probe.SetValue(0);
		return;
	}
	s_bFxStacks = sv_pmove_sidefx_stacks.GetBool();
	s_nLastWindow = nNow;

	s_pFx->m_nTid = GetCurrentThreadId();
	InterlockedExchange(&s_pFx->m_bActive, 1);
	for (int i = 0; i < s_pFx->m_nRegions; ++i)
	{
		DWORD nOld;
		VirtualProtect(reinterpret_cast<void*>(s_pFx->m_regions[i].m_nBase), s_pFx->m_regions[i].m_nSize, s_pFx->m_regions[i].m_nRoProt, &nOld);
	}
}

void PMoveSideFx_End(const PMoveSideFxScope_t eScope)
{
	if (eScope != sv_pmove_sidefx_scope.GetInt())
		return;
	if (!s_pFx || !s_pFx->m_bActive || s_pFx->m_nTid != GetCurrentThreadId())
		return;

	for (int i = 0; i < s_pFx->m_nRegions; ++i)
	{
		DWORD nOld;
		VirtualProtect(reinterpret_cast<void*>(s_pFx->m_regions[i].m_nBase), s_pFx->m_regions[i].m_nSize, s_pFx->m_regions[i].m_nProt, &nOld);
	}
	InterlockedExchange(&s_pFx->m_bActive, 0);
	++s_pFx->m_nWindows;

	if (static_cast<int>(s_pFx->m_nWindows) >= sv_pmove_sidefx_probe.GetInt())
	{
		Fx_Report();
		sv_pmove_sidefx_probe.SetValue(0);
	}
}
