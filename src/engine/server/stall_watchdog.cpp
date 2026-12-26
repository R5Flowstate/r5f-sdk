//=============================================================================//
//
// Purpose: server frame stall watchdog.
//
// The frame thread only publishes two timestamps per frame. A separate thread
// polls them; past the threshold it suspends the frame thread just long enough
// to unwind its stack into static storage (no allocation, no locks taken while
// it is suspended), and reports once the frame thread moves on. A frame that
// never ends is reported every few seconds and can leave a minidump.
//
//=============================================================================//
#include "core/stdafx.h"
#include "tier0/dbg.h"
#include "tier0/tier0_iface.h"
#include "tier1/cvar.h"
#include "engine/server/server.h"
#include "engine/host_state.h"
#include "game/server/util_server.h"
#include "engine/server/stall_watchdog.h"

#include <atomic>
#include <cstring>
#include <dbghelp.h>
#include <intrin.h>

static ConVar sv_stall_ms("sv_stall_ms", "40", FCVAR_DEVELOPMENTONLY | FCVAR_ACCESSIBLE_FROM_THREADS,
	"Report a server frame, or a gap between frames, longer than this (ms) with the frame thread's hottest "
	"native frames. 0 = off.", true, 0.f, true, 60000.f);
static ConVar sv_stall_dump_sec("sv_stall_dump_sec", "0", FCVAR_DEVELOPMENTONLY | FCVAR_ACCESSIBLE_FROM_THREADS,
	"Write a minidump (once per stall) when the frame thread has been stuck this long (s). 0 = never.",
	true, 0.f, true, 600.f);
static ConVar sv_tick_health_sec("sv_tick_health_sec", "10", FCVAR_DEVELOPMENTONLY,
	"Every N s, log [TICK-HEALTH] if the server ran under 98% of its tick rate, had frames that carried "
	"several ticks, or stalled. Silent while healthy. 0 = off.", true, 0.f, true, 3600.f);

static constexpr int STALL_MAX_SAMPLES = 128;
static constexpr int STALL_MAX_DEPTH   = 48;
static constexpr int STALL_REPORT_HOT  = 10;
static constexpr int STALL_REPORT_PATH = 24;
static constexpr int STALL_POLL_MS     = 4;
static constexpr double STALL_INTERIM_MS = 5000.0;

static std::atomic<long long> s_nFrameBeginQpc{ 0 }; // 0 = outside a frame
static std::atomic<long long> s_nFrameEndQpc{ 0 };
static std::atomic<long long> s_nEndedBeginQpc{ 0 }; // begin of the frame that ended at s_nFrameEndQpc
static std::atomic<unsigned> s_nFrameSerial{ 0 };
static std::atomic<bool> s_bActiveAtBegin{ false };
static std::atomic<int> s_nStallsReported{ 0 };

static HANDLE s_hFrameThread = nullptr;
static const NT_TIB* s_pFrameTib = nullptr; // fiber switches keep its stack bounds current
static double s_flQpcPerMs = 0.0;

struct StallSample_s
{
	uintptr_t m_nAddr[STALL_MAX_DEPTH];
	int m_nDepth;
};

struct StallRecord_s
{
	bool m_bActive;
	bool m_bInFrame;
	bool m_bActiveServer;
	bool m_bDumped;
	unsigned m_nSerial;
	long long m_nStartQpc;
	double m_flLastSampleMs;
	double m_flNextInterimMs;
	int m_nSamples;
	int m_nTickAtStart;
	ULONG64 m_nThreadCyclesAtStart;
	unsigned long long m_nTscAtStart;
	StallSample_s m_samples[STALL_MAX_SAMPLES];
};

static StallRecord_s s_stall;

static long long Stall_Qpc(void)
{
	LARGE_INTEGER qpc;
	QueryPerformanceCounter(&qpc);
	return qpc.QuadPart;
}

static double Stall_Ms(const long long nFrom, const long long nTo)
{
	return s_flQpcPerMs > 0.0 ? static_cast<double>(nTo - nFrom) / s_flQpcPerMs : 0.0;
}

// Runs with the frame thread suspended: reads its stack only, inside the bounds
// its TEB holds for the stack it is on (thread or fiber), and stops at the
// first frame that does not move up.
static int Stall_Walk(uintptr_t* const pOut, const int nMax)
{
	if (SuspendThread(s_hFrameThread) == static_cast<DWORD>(-1))
		return 0;

	int n = 0;
	CONTEXT ctx;
	memset(&ctx, 0, sizeof(ctx));
	ctx.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER;
	const ULONG_PTR nStackLow = reinterpret_cast<ULONG_PTR>(s_pFrameTib->StackLimit);
	const ULONG_PTR nStackHigh = reinterpret_cast<ULONG_PTR>(s_pFrameTib->StackBase);
	if (GetThreadContext(s_hFrameThread, &ctx))
	{
		while (n < nMax && ctx.Rip)
		{
			if (ctx.Rsp < nStackLow || ctx.Rsp + 8 > nStackHigh)
				break;
			pOut[n++] = static_cast<uintptr_t>(ctx.Rip);

			const DWORD64 nPrevRsp = ctx.Rsp;
			DWORD64 nImageBase = 0;
			PRUNTIME_FUNCTION pFunc = RtlLookupFunctionEntry(ctx.Rip, &nImageBase, nullptr);
			if (pFunc)
			{
				PVOID pHandlerData = nullptr;
				DWORD64 nEstablisher = 0;
				RtlVirtualUnwind(UNW_FLAG_NHANDLER, nImageBase, ctx.Rip, pFunc, &ctx, &pHandlerData, &nEstablisher, nullptr);
			}
			else
			{
				// Leaf function: the return address is on top of the stack.
				ctx.Rip = *reinterpret_cast<const DWORD64*>(ctx.Rsp);
				ctx.Rsp += 8;
			}
			if (ctx.Rsp <= nPrevRsp)
				break;
		}
	}
	ResumeThread(s_hFrameThread);
	return n;
}

// Game frames carry the stall; OS frames above them say what it waits on.
static void Stall_FormatAddr(char* const pszOut, const size_t nOut, const uintptr_t nAddr)
{
	HMODULE hMod = nullptr;
	if (!GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
		reinterpret_cast<LPCSTR>(nAddr), &hMod) || !hMod)
	{
		snprintf(pszOut, nOut, "%p", reinterpret_cast<void*>(nAddr));
		return;
	}
	char szPath[MAX_PATH];
	const DWORD nLen = GetModuleFileNameA(hMod, szPath, sizeof(szPath));
	const char* pszName = szPath;
	for (DWORD i = 0; i < nLen; ++i)
	{
		if (szPath[i] == '\\' || szPath[i] == '/')
			pszName = szPath + i + 1;
	}
	const uintptr_t nRva = nAddr - reinterpret_cast<uintptr_t>(hMod);
	if (_strnicmp(pszName, "r5apex", 6) == 0)
		snprintf(pszOut, nOut, "0x%llX", static_cast<unsigned long long>(0x140000000ull + nRva)); // IDA image base
	else
		snprintf(pszOut, nOut, "%s+0x%llX", pszName, static_cast<unsigned long long>(nRva));
}

static void Stall_Report(const bool bFinal, const double flMs)
{
	StallRecord_s& r = s_stall;
	const int nTickNow = gpGlobals ? gpGlobals->tickCount : -1;
	const char* const pszWhere = r.m_bInFrame ? "frame" : "gap between frames";
	const char* const pszLoad = r.m_bActiveServer ? "" : " (server not active: level load or shutdown)";

	// Low means the thread was blocked (lock, disk, page fault), not computing. Thread cycles count in TSC units.
	ULONG64 nCycles = r.m_nThreadCyclesAtStart;
	QueryThreadCycleTime(s_hFrameThread, &nCycles);
	const unsigned long long nTsc = __rdtsc() - r.m_nTscAtStart;
	const int nCpuPct = nTsc ? static_cast<int>((nCycles - r.m_nThreadCyclesAtStart) * 100 / nTsc) : 0;

	Warning(eDLL_T::SERVER, "[STALL] %s %s %.1f ms%s, tick %d -> %d, %d stack sample(s)%s, on CPU %d%%\n",
		pszWhere, bFinal ? "took" : "STILL RUNNING after", flMs, pszLoad, r.m_nTickAtStart, nTickNow,
		r.m_nSamples, (g_pHostState && g_pHostState->m_levelName[0]) ? "" : " (no level)", nCpuPct);
	if (r.m_nSamples <= 0)
		return;

	// Inclusive count per address: how many samples had it anywhere on the stack.
	static uintptr_t s_nHotAddr[STALL_MAX_SAMPLES * STALL_MAX_DEPTH];
	static int s_nHotCount[STALL_MAX_SAMPLES * STALL_MAX_DEPTH];
	static int s_nHotDepth[STALL_MAX_SAMPLES * STALL_MAX_DEPTH];
	int nHot = 0;
	for (int s = 0; s < r.m_nSamples; ++s)
	{
		const StallSample_s& smp = r.m_samples[s];
		for (int d = 0; d < smp.m_nDepth; ++d)
		{
			bool bSeenInSample = false;
			for (int e = 0; e < d; ++e)
			{
				if (smp.m_nAddr[e] == smp.m_nAddr[d])
				{
					bSeenInSample = true;
					break;
				}
			}
			if (bSeenInSample)
				continue;
			int h = 0;
			while (h < nHot && s_nHotAddr[h] != smp.m_nAddr[d])
				++h;
			if (h == nHot)
			{
				s_nHotAddr[nHot] = smp.m_nAddr[d];
				s_nHotCount[nHot] = 0;
				s_nHotDepth[nHot] = d;
				++nHot;
			}
			++s_nHotCount[h];
			if (d < s_nHotDepth[h])
				s_nHotDepth[h] = d;
		}
	}

	// The deepest frame present in most samples is where the time went; list
	// leaf-side first among frames of equal count.
	char szAddr[160];
	char szLine[1024];
	int nLen = snprintf(szLine, sizeof(szLine), "[STALL]   hot:");
	static bool s_bUsed[STALL_MAX_SAMPLES * STALL_MAX_DEPTH];
	memset(s_bUsed, 0, sizeof(bool) * nHot);
	for (int k = 0; k < STALL_REPORT_HOT; ++k)
	{
		int nBest = -1;
		for (int h = 0; h < nHot; ++h)
		{
			if (s_bUsed[h])
				continue;
			if (nBest < 0 || s_nHotCount[h] > s_nHotCount[nBest] ||
				(s_nHotCount[h] == s_nHotCount[nBest] && s_nHotDepth[h] < s_nHotDepth[nBest]))
				nBest = h;
		}
		if (nBest < 0)
			break;
		s_bUsed[nBest] = true;
		Stall_FormatAddr(szAddr, sizeof(szAddr), s_nHotAddr[nBest]);
		nLen += snprintf(szLine + nLen, sizeof(szLine) - nLen, " %s x%d", szAddr, s_nHotCount[nBest]);
		if (nLen >= static_cast<int>(sizeof(szLine)) - 1)
			break;
	}
	Warning(eDLL_T::SERVER, "%s\n", szLine);

	// One representative path: the middle sample, leaf first.
	const StallSample_s& mid = r.m_samples[r.m_nSamples / 2];
	nLen = snprintf(szLine, sizeof(szLine), "[STALL]   path:");
	for (int d = 0; d < mid.m_nDepth && d < STALL_REPORT_PATH; ++d)
	{
		Stall_FormatAddr(szAddr, sizeof(szAddr), mid.m_nAddr[d]);
		nLen += snprintf(szLine + nLen, sizeof(szLine) - nLen, " %s", szAddr);
		if (nLen >= static_cast<int>(sizeof(szLine)) - 1)
			break;
	}
	Warning(eDLL_T::SERVER, "%s\n", szLine);
}

static void Stall_WriteDump(const double flMs)
{
	typedef BOOL(WINAPI* PFN_MiniDump)(HANDLE, DWORD, HANDLE, MINIDUMP_TYPE,
		PMINIDUMP_EXCEPTION_INFORMATION, PMINIDUMP_USER_STREAM_INFORMATION, PMINIDUMP_CALLBACK_INFORMATION);
	HMODULE hDbg = LoadLibraryA("dbghelp.dll");
	const PFN_MiniDump pfnDump = hDbg ? reinterpret_cast<PFN_MiniDump>(GetProcAddress(hDbg, "MiniDumpWriteDump")) : nullptr;
	if (!pfnDump)
	{
		Warning(eDLL_T::SERVER, "[STALL] minidump skipped: MiniDumpWriteDump unavailable\n");
		return;
	}
	char szPath[512];
	snprintf(szPath, sizeof(szPath), "%s/stall_%u.dmp", g_LogSessionDirectory.c_str(), s_stall.m_nSerial);
	HANDLE hFile = CreateFileA(szPath, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
	if (hFile == INVALID_HANDLE_VALUE)
	{
		Warning(eDLL_T::SERVER, "[STALL] minidump skipped: cannot create '%s'\n", szPath);
		return;
	}
	const BOOL bOk = pfnDump(GetCurrentProcess(), GetCurrentProcessId(), hFile,
		static_cast<MINIDUMP_TYPE>(MiniDumpWithThreadInfo | MiniDumpWithIndirectlyReferencedMemory), nullptr, nullptr, nullptr);
	CloseHandle(hFile);
	Warning(eDLL_T::SERVER, "[STALL] frame thread stuck %.0f ms: minidump %s '%s'\n", flMs, bOk ? "written" : "FAILED", szPath);
}

static void Stall_Begin(const bool bInFrame, const unsigned nSerial, const long long nStartQpc)
{
	StallRecord_s& r = s_stall;
	r.m_bActive = true;
	r.m_bInFrame = bInFrame;
	r.m_bActiveServer = s_bActiveAtBegin.load(std::memory_order_relaxed);
	r.m_bDumped = false;
	r.m_nSerial = nSerial;
	r.m_nStartQpc = nStartQpc;
	r.m_flLastSampleMs = -1.0;
	r.m_flNextInterimMs = STALL_INTERIM_MS;
	r.m_nSamples = 0;
	r.m_nTickAtStart = gpGlobals ? gpGlobals->tickCount : -1;
	r.m_nThreadCyclesAtStart = 0;
	QueryThreadCycleTime(s_hFrameThread, &r.m_nThreadCyclesAtStart);
	r.m_nTscAtStart = __rdtsc();
}

static DWORD WINAPI Stall_ThreadProc(LPVOID)
{
	for (;;)
	{
		const float flThresholdMs = sv_stall_ms.GetFloat();
		if (flThresholdMs <= 0.f)
		{
			s_stall.m_bActive = false;
			Sleep(250);
			continue;
		}
		Sleep(STALL_POLL_MS);

		const long long nBegin = s_nFrameBeginQpc.load(std::memory_order_acquire);
		const long long nEnd = s_nFrameEndQpc.load(std::memory_order_acquire);
		const unsigned nSerial = s_nFrameSerial.load(std::memory_order_acquire);
		const long long nNow = Stall_Qpc();
		const bool bInFrame = nBegin != 0;
		const long long nStart = bInFrame ? nBegin : nEnd;
		if (!nStart)
			continue;
		const double flElapsed = Stall_Ms(nStart, nNow);

		StallRecord_s& r = s_stall;
		if (r.m_bActive && (r.m_nSerial != nSerial || r.m_bInFrame != bInFrame))
		{
			// The stalled frame (or gap) is over; its length is start to the next edge.
			long long nEdge = nBegin;
			if (r.m_bInFrame)
				nEdge = (s_nEndedBeginQpc.load(std::memory_order_acquire) == r.m_nStartQpc) ? nEnd : nNow;
			const double flMs = Stall_Ms(r.m_nStartQpc, nEdge > r.m_nStartQpc ? nEdge : nNow);
			r.m_bActive = false;
			s_nStallsReported.fetch_add(1, std::memory_order_relaxed);
			Stall_Report(true, flMs);
		}

		if (flElapsed < flThresholdMs)
			continue;

		if (!r.m_bActive)
			Stall_Begin(bInFrame, nSerial, nStart);

		// Sample at a quarter of the threshold so a short stall still gets a few.
		const double flSampleEvery = flThresholdMs / 4.0 > STALL_POLL_MS ? flThresholdMs / 4.0 : STALL_POLL_MS;
		if (r.m_nSamples < STALL_MAX_SAMPLES && (r.m_flLastSampleMs < 0.0 || flElapsed - r.m_flLastSampleMs >= flSampleEvery))
		{
			StallSample_s& smp = r.m_samples[r.m_nSamples];
			smp.m_nDepth = Stall_Walk(smp.m_nAddr, STALL_MAX_DEPTH);
			if (smp.m_nDepth > 0)
				++r.m_nSamples;
			r.m_flLastSampleMs = flElapsed;
		}

		const float flDumpSec = sv_stall_dump_sec.GetFloat();
		if (!r.m_bDumped && flDumpSec > 0.f && flElapsed >= 1000.0 * flDumpSec)
		{
			r.m_bDumped = true;
			Stall_WriteDump(flElapsed);
		}
		if (flElapsed >= r.m_flNextInterimMs)
		{
			r.m_flNextInterimMs = flElapsed + STALL_INTERIM_MS;
			Stall_Report(false, flElapsed);
		}
	}
}

static void Stall_Init(void)
{
	LARGE_INTEGER freq;
	QueryPerformanceFrequency(&freq);
	s_flQpcPerMs = static_cast<double>(freq.QuadPart) / 1000.0;

	if (!DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &s_hFrameThread,
		THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE, 0))
	{
		Warning(eDLL_T::SERVER, "[STALL] watchdog disabled: cannot open the frame thread (%lu)\n", GetLastError());
		return;
	}
	s_pFrameTib = reinterpret_cast<const NT_TIB*>(NtCurrentTeb());

	HANDLE hThread = CreateThread(nullptr, 64 * 1024, Stall_ThreadProc, nullptr, 0, nullptr);
	if (!hThread)
	{
		Warning(eDLL_T::SERVER, "[STALL] watchdog disabled: thread creation failed (%lu)\n", GetLastError());
		return;
	}
	SetThreadPriority(hThread, THREAD_PRIORITY_ABOVE_NORMAL);
	SetThreadDescription(hThread, L"StallWatchdog");
	CloseHandle(hThread);
	Msg(eDLL_T::SERVER, "[STALL] watchdog armed: frames or gaps over %.0f ms are reported (sv_stall_ms)\n", sv_stall_ms.GetFloat());
}

void StallWatchdog_FrameBegin(void)
{
	static bool s_bInit = false;
	if (!s_bInit)
	{
		s_bInit = true;
		Stall_Init();
	}
	s_bActiveAtBegin.store(g_pServer && g_pServer->IsActive() && g_pHostState && g_pHostState->IsRunning(),
		std::memory_order_relaxed);
	s_nFrameBeginQpc.store(Stall_Qpc(), std::memory_order_release);
}

// Frame thread only. Silent while the server keeps its rate.
static void TickHealth_Frame(const long long nBeginQpc, const long long nEndQpc)
{
	static long long s_nWindowQpc = 0;
	static int s_nWindowTick = -1, s_nLastTick = -1, s_nMultiFrames = 0, s_nWorstTicks = 0;
	static double s_flWorstMs = 0.0;

	const float flWindowSec = sv_tick_health_sec.GetFloat();
	const bool bActive = flWindowSec > 0.f && gpGlobals && g_pServer && g_pServer->IsActive() && gpGlobals->tickInterval > 0.f;
	const int nTick = bActive ? gpGlobals->tickCount : -1;
	if (!bActive || nTick < s_nLastTick || s_nWindowTick < 0)
	{
		s_nWindowQpc = nEndQpc;
		s_nWindowTick = s_nLastTick = nTick;
		s_nMultiFrames = s_nWorstTicks = 0;
		s_flWorstMs = 0.0;
		return;
	}

	const int nRan = nTick - s_nLastTick;
	s_nLastTick = nTick;
	if (nRan > 1)
		++s_nMultiFrames;
	if (nRan > s_nWorstTicks)
		s_nWorstTicks = nRan;
	const double flFrameMs = Stall_Ms(nBeginQpc, nEndQpc);
	if (flFrameMs > s_flWorstMs)
		s_flWorstMs = flFrameMs;

	const double flSec = Stall_Ms(s_nWindowQpc, nEndQpc) / 1000.0;
	if (flSec < flWindowSec)
		return;

	const double flRate = (nTick - s_nWindowTick) / flSec;
	const double flTarget = 1.0 / gpGlobals->tickInterval;
	const int nStalls = StallWatchdog_TakeCount();
	if (flRate < 0.98 * flTarget || s_nMultiFrames > 0 || nStalls > 0)
	{
		Warning(eDLL_T::SERVER, "[TICK-HEALTH] %.0f s: %.1f of %.0f ticks/s, %d frame(s) ran several ticks (most %d), "
			"worst frame %.1f ms, %d stall(s), %d client(s)\n",
			flSec, flRate, flTarget, s_nMultiFrames, s_nWorstTicks, s_flWorstMs, nStalls, g_pServer->GetNumClients());
	}
	s_nWindowQpc = nEndQpc;
	s_nWindowTick = nTick;
	s_nMultiFrames = s_nWorstTicks = 0;
	s_flWorstMs = 0.0;
}

void StallWatchdog_FrameEnd(void)
{
	const long long nBeginQpc = s_nFrameBeginQpc.load(std::memory_order_relaxed);
	const long long nEndQpc = Stall_Qpc();
	s_nEndedBeginQpc.store(nBeginQpc, std::memory_order_relaxed);
	s_nFrameEndQpc.store(nEndQpc, std::memory_order_release);
	s_nFrameSerial.fetch_add(1, std::memory_order_acq_rel);
	s_nFrameBeginQpc.store(0, std::memory_order_release);
	if (nBeginQpc)
		TickHealth_Frame(nBeginQpc, nEndQpc);
}

int StallWatchdog_TakeCount(void)
{
	return s_nStallsReported.exchange(0, std::memory_order_relaxed);
}
