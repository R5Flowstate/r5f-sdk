//=============================================================================//
//
// Purpose: reports slow client host frames with the main thread's hottest stacks.
//
// The main thread publishes one timestamp per frame. A separate thread polls it;
// past the threshold it copies the stack, resumes the main thread, then unwinds
// the copy. It reports once the frame ends. Time outside the
// host frame is not counted, so an unfocused client's parked wait stays silent.
//
//=============================================================================//
#include <windows.h>
#include <intrin.h>
#include <dbghelp.h>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <atomic>
#include "frame_watchdog.h"
#include "s30_log.h"

static constexpr double kThresholdMs = 33.0;
static constexpr double kSampleEveryMs = 8.0;
static constexpr DWORD kPollMs = 4;
static constexpr int kMaxSamples = 64;
static constexpr int kMaxDepth = 40;
static constexpr int kReportHot = 10;
static constexpr int kReportPath = 20;
static constexpr ULONGLONG kMinReportGapMs = 1000;
static constexpr ULONGLONG kHealthWindowMs = 10000;

struct Sample_s
{
	uintptr_t nAddr[kMaxDepth];
	int nDepth;
};

static std::atomic<long long> s_nBeginQpc{ 0 };
static std::atomic<unsigned> s_nSerial{ 0 };
static std::atomic<long> s_nSlowFrames{ 0 };
static std::atomic<long> s_nWorstUs{ 0 };
static std::atomic<long> s_nLastSlowUs{ 0 };
static HANDLE s_hMainThread = nullptr;
static const NT_TIB* s_pMainTib = nullptr;
static double s_flQpcPerMs = 0.0;

static Sample_s s_samples[kMaxSamples];
static int s_nSamples = 0;
static ULONG64 s_nCyclesAtStart = 0;
static unsigned long long s_nTscAtStart = 0;

static long long Qpc(void)
{
	LARGE_INTEGER n;
	QueryPerformanceCounter(&n);
	return n.QuadPart;
}

// Only the watchdog uses this buffer. Keep the original virtual addresses so
// frame pointers and saved registers need no fixups. Drop a truncated tail.
struct StackCopy_s
{
	DWORD64 nLow, nHigh, nRsp;
	SIZE_T nBytes;
	BYTE data[64 * 1024];
};
static StackCopy_s s_stack;

static BOOL CALLBACK ReadSample(HANDLE hProcess, DWORD64 nAddr, PVOID pDest, DWORD nSize, LPDWORD pRead)
{
	*pRead = 0;
	if (nAddr >= s_stack.nLow && nAddr < s_stack.nHigh)
	{
		const DWORD64 nOffset = nAddr - s_stack.nRsp;
		if (nOffset >= s_stack.nBytes || nSize > s_stack.nBytes - nOffset)
			return FALSE;
		memcpy(pDest, s_stack.data + nOffset, nSize);
		*pRead = nSize;
		return TRUE;
	}
	// Code and unwind tables can belong to a DLL that has since unloaded.
	SIZE_T nRead = 0;
	if (!ReadProcessMemory(hProcess, reinterpret_cast<const void*>(nAddr), pDest, nSize, &nRead))
		return FALSE;
	*pRead = static_cast<DWORD>(nRead);
	return TRUE;
}

static PVOID CALLBACK FunctionEntry(HANDLE, DWORD64 nPc)
{
	DWORD64 nBase = 0;
	return RtlLookupFunctionEntry(nPc, &nBase, nullptr);
}

static DWORD64 CALLBACK ModuleBase(HANDLE, DWORD64 nPc)
{
	DWORD64 nBase = 0;
	if (RtlLookupFunctionEntry(nPc, &nBase, nullptr))
		return nBase;
	MEMORY_BASIC_INFORMATION info = {};
	return VirtualQuery(reinterpret_cast<const void*>(nPc), &info, sizeof(info))
		? reinterpret_cast<DWORD64>(info.AllocationBase) : 0;
}

static int WalkMain(uintptr_t* const pOut, const int nMax)
{
	CONTEXT ctx = {};
	ctx.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER;
	if (SuspendThread(s_hMainThread) == static_cast<DWORD>(-1))
		return 0;

	// No unwinding here. The suspended thread can own a lock needed by the
	// unwinder itself. Only capture registers and copy committed stack bytes.
	s_stack.nBytes = 0;
	if (GetThreadContext(s_hMainThread, &ctx))
	{
		s_stack.nLow = reinterpret_cast<DWORD64>(s_pMainTib->StackLimit);
		s_stack.nHigh = reinterpret_cast<DWORD64>(s_pMainTib->StackBase);
		s_stack.nRsp = ctx.Rsp;
		if (ctx.Rsp >= s_stack.nLow && ctx.Rsp < s_stack.nHigh)
		{
			const DWORD64 nAvailable = s_stack.nHigh - ctx.Rsp;
			s_stack.nBytes = nAvailable < sizeof(s_stack.data) ? nAvailable : sizeof(s_stack.data);
			__movsb(s_stack.data, reinterpret_cast<const BYTE*>(ctx.Rsp), s_stack.nBytes);
		}
	}
	ResumeThread(s_hMainThread);
	if (!s_stack.nBytes)
		return 0;

	STACKFRAME64 frame = {};
	frame.AddrPC = { ctx.Rip, 0, AddrModeFlat };
	frame.AddrStack = { ctx.Rsp, 0, AddrModeFlat };
	frame.AddrFrame = { ctx.Rbp, 0, AddrModeFlat };
	int n = 0;
	DWORD64 nPrevious = 0;
	while (n < nMax && StackWalk64(IMAGE_FILE_MACHINE_AMD64, GetCurrentProcess(), s_hMainThread,
		&frame, &ctx, ReadSample, FunctionEntry, ModuleBase, nullptr))
	{
		const DWORD64 nRsp = frame.AddrStack.Offset;
		if (!frame.AddrPC.Offset || nRsp <= nPrevious || nRsp - s_stack.nRsp >= s_stack.nBytes)
			break;
		pOut[n++] = frame.AddrPC.Offset;
		nPrevious = nRsp;
	}
	return n;
}

static void Report(const double flMs)
{
	static uintptr_t s_nAddr[kMaxSamples * kMaxDepth];
	static int s_nCount[kMaxSamples * kMaxDepth];
	static int s_nLeafDepth[kMaxSamples * kMaxDepth];
	int nHot = 0;
	for (int s = 0; s < s_nSamples; ++s)
	{
		const Sample_s& smp = s_samples[s];
		for (int d = 0; d < smp.nDepth; ++d)
		{
			bool bSeen = false;
			for (int e = 0; e < d && !bSeen; ++e)
				bSeen = smp.nAddr[e] == smp.nAddr[d];
			if (bSeen)
				continue;
			int h = 0;
			while (h < nHot && s_nAddr[h] != smp.nAddr[d])
				++h;
			if (h == nHot)
			{
				s_nAddr[nHot] = smp.nAddr[d];
				s_nCount[nHot] = 0;
				s_nLeafDepth[nHot] = d;
				++nHot;
			}
			++s_nCount[h];
			if (d < s_nLeafDepth[h])
				s_nLeafDepth[h] = d;
		}
	}

	// Low means the thread was blocked (lock, disk, page fault), not computing. Thread cycles count in TSC units.
	ULONG64 nCycles = s_nCyclesAtStart;
	QueryThreadCycleTime(s_hMainThread, &nCycles);
	const unsigned long long nTsc = __rdtsc() - s_nTscAtStart;
	const int nCpuPct = nTsc ? static_cast<int>((nCycles - s_nCyclesAtStart) * 100 / nTsc) : 0;
	S30LogFile("[FRAME-STALL] frame took %.1f ms, %d stack sample(s), on CPU %d%%\n", flMs, s_nSamples, nCpuPct);
	if (s_nSamples <= 0)
		return;

	char szAddr[128];
	char szLine[1400];
	int nLen = snprintf(szLine, sizeof(szLine), "[FRAME-STALL]   hot:");
	for (int k = 0; k < kReportHot && k < nHot; ++k)
	{
		int nBest = -1;
		for (int h = 0; h < nHot; ++h)
		{
			if (s_nCount[h] > 0 && (nBest < 0 || s_nCount[h] > s_nCount[nBest] ||
				(s_nCount[h] == s_nCount[nBest] && s_nLeafDepth[h] < s_nLeafDepth[nBest])))
				nBest = h;
		}
		if (nBest < 0 || nLen >= static_cast<int>(sizeof(szLine)) - 140)
			break;
		S30Log_FormatAddress(reinterpret_cast<const void*>(s_nAddr[nBest]), szAddr, sizeof(szAddr));
		nLen += snprintf(szLine + nLen, sizeof(szLine) - nLen, " %s x%d", szAddr, s_nCount[nBest]);
		s_nCount[nBest] = 0;
	}
	S30LogFile("%s\n", szLine);

	const Sample_s& mid = s_samples[s_nSamples / 2];
	nLen = snprintf(szLine, sizeof(szLine), "[FRAME-STALL]   path:");
	for (int d = 0; d < mid.nDepth && d < kReportPath && nLen < static_cast<int>(sizeof(szLine)) - 140; ++d)
	{
		S30Log_FormatAddress(reinterpret_cast<const void*>(mid.nAddr[d]), szAddr, sizeof(szAddr));
		nLen += snprintf(szLine + nLen, sizeof(szLine) - nLen, " %s", szAddr);
	}
	S30LogFile("%s\n", szLine);
}

static DWORD WINAPI WatchdogThread(LPVOID)
{
	unsigned nTrackedSerial = 0;
	long long nTrackedBegin = 0;
	bool bTracking = false;
	double flLastSampleMs = 0.0;
	ULONGLONG nNextHealthMs = GetTickCount64() + kHealthWindowMs;
	ULONGLONG nNextReportMs = 0;
	long nSkipped = 0;

	for (;;)
	{
		Sleep(kPollMs);

		const unsigned nSerial = s_nSerial.load(std::memory_order_acquire);
		const long long nBegin = s_nBeginQpc.load(std::memory_order_acquire);
		const long long nNow = Qpc();

		if (bTracking && nSerial != nTrackedSerial)
		{
			bTracking = false;
			const ULONGLONG nNowMs = GetTickCount64();
			if (nNowMs >= nNextReportMs)
			{
				nNextReportMs = nNowMs + kMinReportGapMs;
				if (nSkipped)
					S30LogFile("[FRAME-STALL] %ld slow frame(s) not reported (one report a second)\n", nSkipped);
				nSkipped = 0;
				Report(s_nLastSlowUs.load(std::memory_order_relaxed) / 1000.0);
			}
			else
			{
				++nSkipped;
			}
		}

		const ULONGLONG nTickMs = GetTickCount64();
		if (nTickMs >= nNextHealthMs)
		{
			nNextHealthMs = nTickMs + kHealthWindowMs;
			const long nSlow = s_nSlowFrames.exchange(0, std::memory_order_relaxed);
			const long nWorstUs = s_nWorstUs.exchange(0, std::memory_order_relaxed);
			if (nSlow > 0)
				S30LogFile("[FRAME-HEALTH] 10 s: %ld host frame(s) over %.0f ms, worst %.1f ms\n", nSlow, kThresholdMs, nWorstUs / 1000.0);
		}

		if (!nBegin)
			continue;
		const double flElapsed = static_cast<double>(nNow - nBegin) / s_flQpcPerMs;
		if (flElapsed < kThresholdMs)
			continue;

		if (!bTracking || nBegin != nTrackedBegin)
		{
			bTracking = true;
			nTrackedBegin = nBegin;
			nTrackedSerial = nSerial;
			s_nSamples = 0;
			flLastSampleMs = -kSampleEveryMs;
			s_nCyclesAtStart = 0;
			QueryThreadCycleTime(s_hMainThread, &s_nCyclesAtStart);
			s_nTscAtStart = __rdtsc();
		}
		if (s_nSamples < kMaxSamples && flElapsed - flLastSampleMs >= kSampleEveryMs)
		{
			Sample_s& smp = s_samples[s_nSamples];
			smp.nDepth = WalkMain(smp.nAddr, kMaxDepth);
			if (smp.nDepth > 0)
				++s_nSamples;
			flLastSampleMs = flElapsed;
		}
	}
}

static void Init(void)
{
	LARGE_INTEGER freq;
	QueryPerformanceFrequency(&freq);
	s_flQpcPerMs = static_cast<double>(freq.QuadPart) / 1000.0;

	if (!DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &s_hMainThread,
		THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE, 0))
	{
		S30Log("[FRAME-STALL] watchdog disabled: cannot open the main thread (%lu)\n", GetLastError());
		return;
	}
	s_pMainTib = reinterpret_cast<const NT_TIB*>(NtCurrentTeb());

	const HANDLE hThread = CreateThread(nullptr, 64 * 1024, WatchdogThread, nullptr, 0, nullptr);
	if (!hThread)
	{
		S30Log("[FRAME-STALL] watchdog disabled: thread creation failed (%lu)\n", GetLastError());
		return;
	}
	SetThreadPriority(hThread, THREAD_PRIORITY_ABOVE_NORMAL);
	SetThreadDescription(hThread, L"FrameWatchdog");
	CloseHandle(hThread);
	S30LogFile("[FRAME-STALL] watchdog armed: host frames over %.0f ms are reported\n", kThresholdMs);
}

void S30FrameWatchdog_FrameBegin(void)
{
	static bool s_bInit = false;
	if (!s_bInit)
	{
		s_bInit = true;
		Init();
	}
	s_nBeginQpc.store(Qpc(), std::memory_order_release);
}

void S30FrameWatchdog_FrameEnd(void)
{
	const long long nBegin = s_nBeginQpc.load(std::memory_order_relaxed);
	s_nBeginQpc.store(0, std::memory_order_release);
	if (nBegin && s_flQpcPerMs > 0.0)
	{
		const double flMs = static_cast<double>(Qpc() - nBegin) / s_flQpcPerMs;
		if (flMs >= kThresholdMs)
		{
			s_nSlowFrames.fetch_add(1, std::memory_order_relaxed);
			const long nUs = static_cast<long>(flMs * 1000.0);
			s_nLastSlowUs.store(nUs, std::memory_order_relaxed);
			if (nUs > s_nWorstUs.load(std::memory_order_relaxed))
				s_nWorstUs.store(nUs, std::memory_order_relaxed);
		}
	}
	s_nSerial.fetch_add(1, std::memory_order_acq_rel);
}
