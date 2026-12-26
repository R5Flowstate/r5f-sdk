//=============================================================================//
//
// Purpose: per-tick server cost census ([BENCH]) and the bench_players load
// harness.
//
// Every phase is summed per engine frame and divided by the ticks that frame
// ran, so a frame that carried three ticks reports the cost of one. Snapshot
// sends run on job workers and are reported as core time, with the per-tick
// cost they would reach at a full lobby of recipients.
//
//=============================================================================//
#include "core/stdafx.h"
#include "tier0/dbg.h"
#include "tier1/cvar.h"
#include "vscript/vscript.h"
#include "engine/server/server.h"
#include "engine/client/client.h"
#include "game/shared/edict_dirty.h"
#include "game/shared/shareddefs.h"
#include "game/server/player.h"
#include "game/server/util_server.h"
#include "game/server/bot_cmd.h"
#include "game/server/parallel_movement.h"
#include "game/server/parallel_postthink.h"
#include "engine/server/jobpool.h"
#include "engine/server/snapshot_diag.h"
#include "engine/server/server_bench.h"
#include "engine/server/netmode.h"
#include "engine/server/snapshot_send.h"

#include <algorithm>
#include <climits>
#include <cmath>
#include <cstring>
#include "game/server/melee_lunge_probe.h"
#include "game/server/physics_main.h"

static ConVar bench_profile("bench_profile", "0", FCVAR_DEVELOPMENTONLY,
	"[BENCH] per-tick cost census: think, commands, movement, weapons, script, snapshot build "
	"and per-client send. 1 = on.");
static ConVar bench_report_sec("bench_report_sec", "2", FCVAR_DEVELOPMENTONLY,
	"Seconds per [BENCH] report.", true, 0.5f, true, 60.f);
static ConVar bench_recipients("bench_recipients", "120", FCVAR_DEVELOPMENTONLY,
	"Lobby size the per-client send cost is projected to in [BENCH].", true, 1.f, true, 128.f);
static ConVar bench_sqthread_ms("bench_sqthread_ms", "1", FCVAR_DEVELOPMENTONLY,
	"While the [BENCH] census is on, log every script thread resume that takes at least this many ms.",
	true, 0.f, true, 100.f);

static ConVar bench_natives("bench_natives", "1", FCVAR_DEVELOPMENTONLY,
	"While the [BENCH] census is on, time every script native call on the frame thread and report the costliest.");

static ConVar bench_traces("bench_traces", "0", FCVAR_DEVELOPMENTONLY,
	"While the [BENCH] census is on, count engine traces per player command by calling site, "
	"their cost, and how many repeat a trace already run in the same command.");

static ConVar bench_spike_ms("bench_spike_ms", "0", FCVAR_DEVELOPMENTONLY,
	"While the [BENCH] census is on, log [BENCH-SPIKE] for every frame whose work per tick reaches this many ms: "
	"its phases against the last report's per-tick averages, toss steps, script thread resumes and the change in "
	"networked entities. Each report adds a spike summary with the tick period the spikes repeat at. 0 = off.",
	true, 0.f, true, 100.f);

static ConVar bench_report_rows("bench_report_rows", "0", FCVAR_DEVELOPMENTONLY,
	"Rows per [BENCH] table (entity classes, script natives, snapshot classes, script resumes). 0 = the short default.",
	true, 0.f, true, 64.f);

static ConVar bench_resume_census("bench_resume_census", "0", FCVAR_DEVELOPMENTONLY,
	"While the [BENCH] census is on, time every script thread resume and report them per thread function and wait site.");

static ConVar bench_sqprof_us("bench_sqprof_us", "50", FCVAR_DEVELOPMENTONLY,
	"While the [BENCH] census is on, sample the script call stack at native calls this often (us) inside a "
	"script thread resume; a logged resume of 4 ms or more lists its costliest script functions. 0 = off.",
	true, 0.f, true, 10000.f);

static int s_nSqThreadLogs = 0;

static int BenchProfile_Rows(const int nDefault, const int nMax)
{
	const int nRows = bench_report_rows.GetInt();
	return Min(nRows > 0 ? nRows : nDefault, nMax);
}

//-----------------------------------------------------------------------------
// Trace census: frame thread only, so no locking. A repeat is a trace whose
// ray, mask, filter type and calling site match one already run in the same
// player command.
//-----------------------------------------------------------------------------
struct BenchTraceSite_s
{
	uintptr_t m_nCaller;
	uintptr_t m_nParent;  // sampled one frame further up
	uint32_t  m_nCalls;
	uint32_t  m_nRepeats;
	uint64_t  m_nTsc;
};

static constexpr int BENCH_TRACE_SITES = 512;
static constexpr int BENCH_TRACE_RECENT = 64;
static constexpr int BENCH_TRACE_REPORT = 14;
static constexpr uint32_t BENCH_TRACE_PARENT_EVERY = 32;

static BenchTraceSite_s s_traceSites[BENCH_TRACE_SITES];
static uint64_t s_traceRecent[BENCH_TRACE_RECENT];
static int      s_nTraceRecent = 0;
static uint32_t s_nTraceCmdSerial = 0;
static uint64_t s_nTraceInCmd = 0, s_nTraceOutCmd = 0, s_nTraceRepeats = 0;
static uint64_t s_nTraceTscIn = 0, s_nTraceTscOut = 0, s_nTraceTscRepeat = 0;

static void BenchTraces_Reset(void)
{
	memset(s_traceSites, 0, sizeof(s_traceSites));
	s_nTraceRecent = 0;
	s_nTraceInCmd = s_nTraceOutCmd = s_nTraceRepeats = 0;
	s_nTraceTscIn = s_nTraceTscOut = s_nTraceTscRepeat = 0;
}

static uint64_t BenchTraces_Hash(uint64_t h, const void* p, const size_t n)
{
	const uint8_t* const b = static_cast<const uint8_t*>(p);
	for (size_t i = 0; i < n; ++i)
		h = (h ^ b[i]) * 1099511628211ull;
	return h;
}

__declspec(noinline) void BenchTraces_Record(const void* pRay, const unsigned int nMask, const void* pFilter,
	const void* pCaller, const uint64_t nTsc)
{
	if (!pRay || !ThreadInMainOrServerFrameThread())
		return;

	const uintptr_t nCaller = reinterpret_cast<uintptr_t>(pCaller);
	const bool bInCmd = g_nBenchCmdDepth > 0;
	bool bRepeat = false;

	if (bInCmd)
	{
		if (g_nBenchCmdSerial != s_nTraceCmdSerial)
		{
			s_nTraceCmdSerial = g_nBenchCmdSerial;
			s_nTraceRecent = 0;
		}

		// Ray_t: start, delta, start offset, extents, up at 16-byte strides (w of the
		// first three is padding), axis transform +0x50, flags and detail +0x5C..+0x68.
		const uint8_t* const r = static_cast<const uint8_t*>(pRay);
		uint64_t h = 14695981039346656037ull;
		h = BenchTraces_Hash(h, r + 0x00, 12);
		h = BenchTraces_Hash(h, r + 0x10, 12);
		h = BenchTraces_Hash(h, r + 0x20, 12);
		h = BenchTraces_Hash(h, r + 0x30, 16);
		h = BenchTraces_Hash(h, r + 0x40, 12);
		h = BenchTraces_Hash(h, r + 0x50, 8);
		h = BenchTraces_Hash(h, r + 0x5C, 12);
		h = BenchTraces_Hash(h, &nMask, sizeof(nMask));
		const void* const pFilterVt = pFilter ? *static_cast<void* const*>(pFilter) : nullptr;
		h = BenchTraces_Hash(h, &pFilterVt, sizeof(pFilterVt));
		h = BenchTraces_Hash(h, &nCaller, sizeof(nCaller));

		for (int i = 0; i < s_nTraceRecent; ++i)
		{
			if (s_traceRecent[i] == h)
			{
				bRepeat = true;
				break;
			}
		}
		if (!bRepeat && s_nTraceRecent < BENCH_TRACE_RECENT)
			s_traceRecent[s_nTraceRecent++] = h;

		++s_nTraceInCmd;
		s_nTraceTscIn += nTsc;
		if (bRepeat)
		{
			++s_nTraceRepeats;
			s_nTraceTscRepeat += nTsc;
		}
	}
	else
	{
		++s_nTraceOutCmd;
		s_nTraceTscOut += nTsc;
	}

	uint32_t k = static_cast<uint32_t>(nCaller >> 2) * 2654435761u;
	for (int nProbe = 0; nProbe < 16; ++nProbe, ++k)
	{
		BenchTraceSite_s& e = s_traceSites[k & (BENCH_TRACE_SITES - 1)];
		if (!e.m_nCaller)
			e.m_nCaller = nCaller;
		if (e.m_nCaller != nCaller)
			continue;

		if (e.m_nCalls % BENCH_TRACE_PARENT_EVERY == 0)
		{
			// [0] is this function's return into the hook, [1] the hook's return into
			// the calling site, [2] the site's own caller.
			void* frames[3] = {};
			if (RtlCaptureStackBackTrace(0, 3, frames, nullptr) == 3)
				e.m_nParent = reinterpret_cast<uintptr_t>(frames[2]);
		}
		++e.m_nCalls;
		e.m_nTsc += nTsc;
		if (bRepeat)
			++e.m_nRepeats;
		return;
	}
}

static void BenchTraces_FormatAddr(char* pszOut, const size_t nOut, const uintptr_t nAddr)
{
	const uintptr_t nBase = static_cast<uintptr_t>(g_GameDll.GetModuleBase());
	const uintptr_t nSize = static_cast<uintptr_t>(g_GameDll.GetModuleSize());
	if (nAddr >= nBase && nAddr < nBase + nSize)
		V_snprintf(pszOut, static_cast<int>(nOut), "ds:%llX", static_cast<unsigned long long>(0x140000000ull + (nAddr - nBase)));
	else if (nAddr)
		V_snprintf(pszOut, static_cast<int>(nOut), "sdk:%llX", static_cast<unsigned long long>(nAddr));
	else
		V_strncpy(pszOut, "?", static_cast<int>(nOut));
}

static void BenchTraces_Report(const double flTscPerMs, const double flTicks, const uint64_t nCmds)
{
	if (!g_bBenchTraces.load(std::memory_order_relaxed) || flTscPerMs <= 0.0 || flTicks <= 0.0)
		return;

	const double flCmds = static_cast<double>(Max(nCmds, 1ull));
	Warning(eDLL_T::SERVER,
		"[BENCH] traces: %.2f per command, %.2f us per command | outside commands %.1f per tick, %.2f ms/tick | "
		"repeats in a command %.1f%% of in-command traces, %.2f ms/tick\n",
		s_nTraceInCmd / flCmds, 1000.0 * s_nTraceTscIn / flTscPerMs / flCmds,
		s_nTraceOutCmd / flTicks, s_nTraceTscOut / flTscPerMs / flTicks,
		s_nTraceInCmd ? 100.0 * s_nTraceRepeats / s_nTraceInCmd : 0.0,
		s_nTraceTscRepeat / flTscPerMs / flTicks);

	int top[BENCH_TRACE_REPORT];
	for (int k = 0; k < BENCH_TRACE_REPORT; ++k)
		top[k] = -1;
	for (int i = 0; i < BENCH_TRACE_SITES; ++i)
	{
		if (!s_traceSites[i].m_nCaller)
			continue;
		for (int k = 0; k < BENCH_TRACE_REPORT; ++k)
		{
			if (top[k] < 0 || s_traceSites[i].m_nTsc > s_traceSites[top[k]].m_nTsc)
			{
				for (int j = BENCH_TRACE_REPORT - 1; j > k; --j)
					top[j] = top[j - 1];
				top[k] = i;
				break;
			}
		}
	}

	for (int k = 0; k < BENCH_TRACE_REPORT && top[k] >= 0; ++k)
	{
		const BenchTraceSite_s& e = s_traceSites[top[k]];
		char szCaller[32], szParent[32];
		BenchTraces_FormatAddr(szCaller, sizeof(szCaller), e.m_nCaller);
		BenchTraces_FormatAddr(szParent, sizeof(szParent), e.m_nParent);
		Warning(eDLL_T::SERVER, "[BENCH]   trace site %s <- %s: %.2f per command, %.2f us each, %.3f ms/tick, %.0f%% repeats\n",
			szCaller, szParent, e.m_nCalls / flCmds, 1000.0 * e.m_nTsc / flTscPerMs / Max(e.m_nCalls, 1u),
			e.m_nTsc / flTscPerMs / flTicks, e.m_nCalls ? 100.0 * e.m_nRepeats / e.m_nCalls : 0.0);
	}
}

//-----------------------------------------------------------------------------
// Script native census: frame thread only, so no locking. Self time excludes
// nested native calls; script bytecode a native runs (callbacks) stays in its self time.
//-----------------------------------------------------------------------------
struct BenchNative_s
{
	const void* m_pKey;
	char        m_szName[48];
	uint32_t    m_nCalls;
	uint64_t    m_nSelfTsc;
	uint64_t    m_nInclTsc;
	uint64_t    m_nMaxTsc;
};

static constexpr int BENCH_NATIVE_SLOTS = 2048;
static constexpr int BENCH_NATIVE_MAX_DEPTH = 64;
static constexpr int BENCH_NATIVE_REPORT = 12;
static constexpr int BENCH_NATIVE_REPORT_MAX = 64;

static BenchNative_s s_natives[BENCH_NATIVE_SLOTS];
static uint64_t      s_nNativeChildTsc[BENCH_NATIVE_MAX_DEPTH];
static int           s_nNativeDepth = 0;
static bool          s_bBenchNatives = false;

// Script lines inside the script thread resume being timed (frame thread only).
// Natives are keyed by native and calling line; bytecode by the line that makes
// the next top-level native call (slot -1).
struct BenchResumeSite_s
{
	int         m_nSlot;
	const char* m_pszSourceKey;
	int         m_nLine;
	uint32_t    m_nCalls;
	uint64_t    m_nSelfTsc;
	char        m_szCaller[64];
};

static constexpr int BENCH_RESUME_SITES = 256;
static constexpr int BENCH_RESUME_INDEX = 1024;

struct BenchResumeTable_s
{
	BenchResumeSite_s m_sites[BENCH_RESUME_SITES];
	int16_t           m_index[BENCH_RESUME_INDEX];
	int               m_nCount;
	int               m_nDropped;

	void Reset(void)
	{
		m_nCount = 0;
		m_nDropped = 0;
		memset(m_index, 0xFF, sizeof(m_index));
	}
};

static BenchResumeTable_s s_resumeNatives;
static BenchResumeTable_s s_resumeBytecode;
static uint64_t s_nResumeLastTsc = 0;
static bool s_bResumeActive = false;

static void BenchNatives_Reset(void)
{
	memset(s_natives, 0, sizeof(s_natives));
}

static void BenchNatives_NoteResume(BenchResumeTable_s& t, const int nSlot, const uint64_t nSelf,
	const char* const pszFunc, const char* const pszSource, const int nLine)
{
	uint32_t h = (static_cast<uint32_t>(nSlot) * 2654435761u) ^ (static_cast<uint32_t>(reinterpret_cast<uintptr_t>(pszSource) >> 3) * 40503u)
		^ static_cast<uint32_t>(nLine) * 97u;
	int16_t* pIndex = nullptr;
	for (int nProbe = 0; nProbe < BENCH_RESUME_INDEX; ++nProbe, ++h)
	{
		int16_t& idx = t.m_index[h & (BENCH_RESUME_INDEX - 1)];
		if (idx < 0)
		{
			pIndex = &idx;
			break;
		}
		BenchResumeSite_s& r = t.m_sites[idx];
		if (r.m_nSlot == nSlot && r.m_pszSourceKey == pszSource && r.m_nLine == nLine)
		{
			++r.m_nCalls;
			r.m_nSelfTsc += nSelf;
			return;
		}
	}
	if (!pIndex || t.m_nCount >= BENCH_RESUME_SITES)
	{
		++t.m_nDropped;
		return;
	}

	*pIndex = static_cast<int16_t>(t.m_nCount);
	BenchResumeSite_s& r = t.m_sites[t.m_nCount++];
	r.m_nSlot = nSlot;
	r.m_pszSourceKey = pszSource;
	r.m_nLine = nLine;
	r.m_nCalls = 1;
	r.m_nSelfTsc = nSelf;

	const char* pszFile = pszSource ? pszSource : "?";
	if (const char* const pszSlash = strrchr(pszFile, '/'))
		pszFile = pszSlash + 1;
	V_snprintf(r.m_szCaller, sizeof(r.m_szCaller), "%s %s:%d", pszFunc ? pszFunc : "?", pszFile, nLine);
}

// Native closure: name SQString at +0x88, its text at +0x40. Returns the slot, or -1 when full.
static int BenchNatives_Record(const void* const pClosure, const uint64_t nSelf, const uint64_t nIncl)
{
	uint32_t h = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(pClosure) >> 4) * 2654435761u;
	for (int nProbe = 0; nProbe < 16; ++nProbe, ++h)
	{
		BenchNative_s& e = s_natives[h & (BENCH_NATIVE_SLOTS - 1)];
		if (!e.m_pKey)
		{
			e.m_pKey = pClosure;
			const uint8_t* const pName = *reinterpret_cast<const uint8_t* const*>(reinterpret_cast<const uint8_t*>(pClosure) + 0x88);
			V_strncpy(e.m_szName, pName ? reinterpret_cast<const char*>(pName + 0x40) : "?", sizeof(e.m_szName));
		}
		if (e.m_pKey != pClosure)
			continue;

		++e.m_nCalls;
		e.m_nSelfTsc += nSelf;
		e.m_nInclTsc += nIncl;
		if (nIncl > e.m_nMaxTsc)
			e.m_nMaxTsc = nIncl;
		return static_cast<int>(&e - s_natives);
	}
	return -1;
}

static void BenchNatives_Report(const double flTscPerMs, const double flTicks)
{
	if (!s_bBenchNatives || flTscPerMs <= 0.0 || flTicks <= 0.0)
		return;

	const int nRows = BenchProfile_Rows(BENCH_NATIVE_REPORT, BENCH_NATIVE_REPORT_MAX);
	int top[BENCH_NATIVE_REPORT_MAX];
	for (int k = 0; k < nRows; ++k)
		top[k] = -1;

	uint64_t nTotalSelf = 0;
	for (int i = 0; i < BENCH_NATIVE_SLOTS; ++i)
	{
		if (!s_natives[i].m_pKey)
			continue;
		nTotalSelf += s_natives[i].m_nSelfTsc;
		for (int k = 0; k < nRows; ++k)
		{
			if (top[k] < 0 || s_natives[i].m_nSelfTsc > s_natives[top[k]].m_nSelfTsc)
			{
				for (int j = nRows - 1; j > k; --j)
					top[j] = top[j - 1];
				top[k] = i;
				break;
			}
		}
	}

	Warning(eDLL_T::SERVER, "[BENCH] script natives: %.2f ms/tick self total (frame thread)\n", nTotalSelf / flTscPerMs / flTicks);
	for (int k = 0; k < nRows && top[k] >= 0; ++k)
	{
		const BenchNative_s& e = s_natives[top[k]];
		Warning(eDLL_T::SERVER, "[BENCH]   %-40s self %.3f ms/tick, incl %.3f | %u calls, %.1f us each, max %.2f ms\n",
			e.m_szName, e.m_nSelfTsc / flTscPerMs / flTicks, e.m_nInclTsc / flTscPerMs / flTicks,
			e.m_nCalls, 1000.0 * e.m_nSelfTsc / flTscPerMs / Max(e.m_nCalls, 1u), e.m_nMaxTsc / flTscPerMs);
	}
}

//-----------------------------------------------------------------------------
// Script resume census: frame thread only. Every resume is keyed by the thread's
// entry function and the two innermost frames it was parked in; time is self
// time, a resume run inside another resume is taken out of the outer one.
//-----------------------------------------------------------------------------
struct BenchResumeFunc_s
{
	const char* m_pszEntry;
	const char* m_pszSrc0;
	const char* m_pszSrc1;
	int         m_nLine0;
	int         m_nLine1;
	uint32_t    m_nCalls;
	uint64_t    m_nTsc;
	uint64_t    m_nMaxTsc;
	char        m_szName[64];
	char        m_szWait[128];
};

static constexpr int BENCH_RESUME_FUNCS = 1024;
static constexpr int BENCH_RESUME_DEPTH = 32;

static BenchResumeFunc_s s_resumeFuncs[BENCH_RESUME_FUNCS];
static int      s_nResumeFuncsDropped = 0;
static uint64_t s_nResumeChildTsc[BENCH_RESUME_DEPTH];
static int      s_nResumeDepth = 0;
static bool     s_bResumeCensus = false;

static void BenchResumes_Reset(void)
{
	memset(s_resumeFuncs, 0, sizeof(s_resumeFuncs));
	s_nResumeFuncsDropped = 0;
}

static const char* BenchResumes_File(const char* const pszSource)
{
	const char* pszFile = pszSource ? pszSource : "?";
	if (const char* const pszSlash = strrchr(pszFile, '/'))
		pszFile = pszSlash + 1;
	return pszFile;
}

static void BenchResumes_Record(const char* const pszEntry, const char* const pszFunc0, const char* const pszSrc0, const int nLine0,
	const char* const pszFunc1, const char* const pszSrc1, const int nLine1, const uint64_t nSelf)
{
	uint32_t h = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(pszEntry) >> 3) * 2654435761u
		^ static_cast<uint32_t>(reinterpret_cast<uintptr_t>(pszSrc0) >> 3) * 40503u
		^ static_cast<uint32_t>(nLine0) * 97u ^ static_cast<uint32_t>(nLine1) * 7919u;
	for (int nProbe = 0; nProbe < 32; ++nProbe, ++h)
	{
		BenchResumeFunc_s& r = s_resumeFuncs[h & (BENCH_RESUME_FUNCS - 1)];
		if (!r.m_nCalls)
		{
			r.m_pszEntry = pszEntry;
			r.m_pszSrc0 = pszSrc0;
			r.m_pszSrc1 = pszSrc1;
			r.m_nLine0 = nLine0;
			r.m_nLine1 = nLine1;
			V_strncpy(r.m_szName, pszEntry ? pszEntry : "?", sizeof(r.m_szName));
			if (pszFunc1)
				V_snprintf(r.m_szWait, sizeof(r.m_szWait), "%s %s:%d <- %s %s:%d", pszFunc0 ? pszFunc0 : "?",
					BenchResumes_File(pszSrc0), nLine0, pszFunc1, BenchResumes_File(pszSrc1), nLine1);
			else
				V_snprintf(r.m_szWait, sizeof(r.m_szWait), "%s %s:%d", pszFunc0 ? pszFunc0 : "?", BenchResumes_File(pszSrc0), nLine0);
		}
		else if (r.m_pszEntry != pszEntry || r.m_pszSrc0 != pszSrc0 || r.m_nLine0 != nLine0
			|| r.m_pszSrc1 != pszSrc1 || r.m_nLine1 != nLine1)
			continue;

		++r.m_nCalls;
		r.m_nTsc += nSelf;
		if (nSelf > r.m_nMaxTsc)
			r.m_nMaxTsc = nSelf;
		return;
	}
	++s_nResumeFuncsDropped;
}

static void BenchResumes_Report(const double flTscPerMs, const double flTicks)
{
	if (!s_bResumeCensus || flTscPerMs <= 0.0 || flTicks <= 0.0)
		return;

	static int s_order[BENCH_RESUME_FUNCS];
	int nOrder = 0;
	uint64_t nTsc = 0, nCalls = 0;
	for (int i = 0; i < BENCH_RESUME_FUNCS; ++i)
	{
		if (!s_resumeFuncs[i].m_nCalls)
			continue;
		s_order[nOrder++] = i;
		nTsc += s_resumeFuncs[i].m_nTsc;
		nCalls += s_resumeFuncs[i].m_nCalls;
	}
	std::sort(s_order, s_order + nOrder, [](const int a, const int b) { return s_resumeFuncs[a].m_nTsc > s_resumeFuncs[b].m_nTsc; });

	Warning(eDLL_T::SERVER, "[BENCH] script resumes: %.3f ms/tick self, %.1f/tick, %d sites (%d untracked)\n",
		nTsc / flTscPerMs / flTicks, nCalls / flTicks, nOrder, s_nResumeFuncsDropped);
	for (int k = 0; k < Min(nOrder, BenchProfile_Rows(16, 64)); ++k)
	{
		const BenchResumeFunc_s& r = s_resumeFuncs[s_order[k]];
		Warning(eDLL_T::SERVER, "[BENCH]   resume %-44s %.3f ms/tick, %.2f/tick, %.1f us each, max %.2f ms | at %s\n",
			r.m_szName, r.m_nTsc / flTscPerMs / flTicks, r.m_nCalls / flTicks,
			1000.0 * r.m_nTsc / flTscPerMs / Max(r.m_nCalls, 1u), r.m_nMaxTsc / flTscPerMs, r.m_szWait);
	}
}

//-----------------------------------------------------------------------------
// Entity simulation census: frame thread only, outermost simulate or think of
// an entity outside player simulations, keyed by vtable.
//-----------------------------------------------------------------------------
struct BenchEntClass_s
{
	const void* m_pVtable;
	char        m_szName[40];
	uint32_t    m_nCalls;
	uint64_t    m_nTsc;
	uint64_t    m_nMaxTsc;
};

static constexpr int       BENCH_ENT_CLASSES = 512;
static constexpr int       BENCH_ENT_REPORT = 10;
static constexpr int       BENCH_ENT_REPORT_MAX = 64;
static constexpr ptrdiff_t ENT_OFF_CLASSNAME = 0x78; // string_t, the text itself

static BenchEntClass_s s_entClasses[BENCH_ENT_CLASSES];
static thread_local int t_nBenchEntDepth = 0;

static void BenchEnts_Reset(void)
{
	memset(s_entClasses, 0, sizeof(s_entClasses));
}

static void BenchEnts_Record(const void* const pEnt, const uint64_t nTsc)
{
	const void* const pVtable = *static_cast<const void* const*>(pEnt);
	uint32_t h = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(pVtable) >> 3) * 2654435761u;
	for (int nProbe = 0; nProbe < 16; ++nProbe, ++h)
	{
		BenchEntClass_s& e = s_entClasses[h & (BENCH_ENT_CLASSES - 1)];
		if (!e.m_pVtable)
		{
			e.m_pVtable = pVtable;
			const char* const pszName = *reinterpret_cast<const char* const*>(static_cast<const uint8_t*>(pEnt) + ENT_OFF_CLASSNAME);
			V_strncpy(e.m_szName, pszName ? pszName : "?", sizeof(e.m_szName));
		}
		if (e.m_pVtable != pVtable)
			continue;

		++e.m_nCalls;
		e.m_nTsc += nTsc;
		if (nTsc > e.m_nMaxTsc)
			e.m_nMaxTsc = nTsc;
		return;
	}
}

static void BenchEnts_Report(const double flTscPerMs, const double flTicks)
{
	if (flTscPerMs <= 0.0 || flTicks <= 0.0)
		return;

	const int nRows = BenchProfile_Rows(BENCH_ENT_REPORT, BENCH_ENT_REPORT_MAX);
	int top[BENCH_ENT_REPORT_MAX];
	for (int k = 0; k < nRows; ++k)
		top[k] = -1;
	for (int i = 0; i < BENCH_ENT_CLASSES; ++i)
	{
		if (!s_entClasses[i].m_pVtable)
			continue;
		for (int k = 0; k < nRows; ++k)
		{
			if (top[k] < 0 || s_entClasses[i].m_nTsc > s_entClasses[top[k]].m_nTsc)
			{
				for (int j = nRows - 1; j > k; --j)
					top[j] = top[j - 1];
				top[k] = i;
				break;
			}
		}
	}

	for (int k = 0; k < nRows && top[k] >= 0; ++k)
	{
		const BenchEntClass_s& e = s_entClasses[top[k]];
		char szVtable[32];
		BenchTraces_FormatAddr(szVtable, sizeof(szVtable), reinterpret_cast<uintptr_t>(e.m_pVtable));
		Warning(eDLL_T::SERVER, "[BENCH]   entity %-32s %s: %.3f ms/tick, %.1f/tick, %.1f us each, max %.2f ms\n",
			e.m_szName, szVtable, e.m_nTsc / flTscPerMs / flTicks, e.m_nCalls / flTicks,
			1000.0 * e.m_nTsc / flTscPerMs / Max(e.m_nCalls, 1u), e.m_nMaxTsc / flTscPerMs);
	}
}

//-----------------------------------------------------------------------------
// Accumulators
//-----------------------------------------------------------------------------
struct BenchAcc_s
{
	std::atomic<uint64_t> m_nTsc{ 0 };
	std::atomic<uint32_t> m_nCalls{ 0 };
	std::atomic<uint64_t> m_nMaxTsc{ 0 };
};

static BenchAcc_s s_acc[BENCH_COUNT];

void BenchProfile_Add(const BenchPhase_t ePhase, const uint64_t nTsc)
{
	BenchAcc_s& acc = s_acc[ePhase];
	acc.m_nTsc.fetch_add(nTsc, std::memory_order_relaxed);
	acc.m_nCalls.fetch_add(1, std::memory_order_relaxed);

	uint64_t nMax = acc.m_nMaxTsc.load(std::memory_order_relaxed);
	while (nTsc > nMax && !acc.m_nMaxTsc.compare_exchange_weak(nMax, nTsc, std::memory_order_relaxed))
	{
	}
}

// 0.05 ms buckets up to 25.6 ms; the last bucket is the overflow tail.
static constexpr int    BENCH_BUCKETS = 513;
static constexpr double BENCH_BUCKET_MS = 0.05;

struct BenchHist_s
{
	uint32_t m_nBucket[BENCH_BUCKETS];
	double   m_flSum;
	double   m_flMax;
	int      m_nCount;

	void Add(const double flMs)
	{
		const int i = static_cast<int>(flMs / BENCH_BUCKET_MS);
		++m_nBucket[(i < 0) ? 0 : (i >= BENCH_BUCKETS ? BENCH_BUCKETS - 1 : i)];
		m_flSum += flMs;
		if (flMs > m_flMax)
			m_flMax = flMs;
		++m_nCount;
	}

	double Percentile(const int nPct) const
	{
		const int nWant = (m_nCount * nPct + 99) / 100;
		int nSeen = 0;
		for (int i = 0; i < BENCH_BUCKETS; ++i)
		{
			nSeen += m_nBucket[i];
			if (nSeen >= nWant)
				return (i + 1) * BENCH_BUCKET_MS;
		}
		return BENCH_BUCKETS * BENCH_BUCKET_MS;
	}

	double Avg(void) const
	{
		return m_nCount ? m_flSum / m_nCount : 0.0;
	}
};

enum BenchHistId_t
{
	BHIST_WORK = 0,
	BHIST_THINK,
	BHIST_USERCMD,
	BHIST_SCM,
	BHIST_CPU,  // frame thread cycles while the frame ran
	BHIST_COUNT
};

struct BenchWindow_s
{
	BenchHist_s m_hist[BHIST_COUNT];
	double      m_flPhaseMs[BENCH_COUNT];
	uint64_t    m_nPhaseCalls[BENCH_COUNT];
	double      m_flSendMaxMs;
	double      m_flSendLagMaxMs;
	int         m_nFrames;
	int         m_nTicks;
	int         m_nRecipientSum;
	uint64_t    m_nTsc0;
	LONGLONG    m_nQpc0;

	// The slowest frame of the window, phase by phase.
	double      m_flWorstWorkMs;
	double      m_flWorstCpuMs;
	int         m_nWorstTicks;
	double      m_flWorstPhaseMs[BENCH_COUNT];
	uint64_t    m_nWorstCalls[BENCH_COUNT];

	// The slowest one-tick frame: what starts a backlog, where the worst frame above is
	// usually the catch-up that follows it.
	double      m_flWorst1WorkMs;
	double      m_flWorst1CpuMs;
	double      m_flWorst1PhaseMs[BENCH_COUNT];
	uint64_t    m_nWorst1Calls[BENCH_COUNT];
	int         m_nOverBudget1;   // one-tick frames longer than a tick
	int         m_nPacerMisses;
};

static BenchWindow_s s_window;
static bool s_bWindowOpen = false;

//-----------------------------------------------------------------------------
// Heavy-frame census: frames over bench_spike_ms, split into phases that do not
// nest, against the per-tick averages of the last report. Frame thread only.
//-----------------------------------------------------------------------------
enum BenchSpikeGroup_t
{
	BSG_BOTPASS = 0,
	BSG_HUMANLOOP,
	BSG_ENTITIES,
	BSG_ENGINE_OTHER,
	BSG_THINK_OTHER,
	BSG_SQTHREADS,
	BSG_LAGCOMP,
	BSG_GAMEFRAME_OTHER,
	BSG_SNAPSHOT,
	BSG_REST,
	BSG_COUNT
};

static const char* const s_pszSpikeGroup[BSG_COUNT] = {
	"bot pass", "human loop", "entities", "engine other", "think other",
	"script threads", "lag comp", "gameframe other", "snapshot", "outside gameframe"
};

static constexpr int BENCH_SPIKE_RING = 512;
static constexpr int BENCH_SPIKE_RESUME_FUNCS = 16;
static constexpr int BENCH_SPIKE_LOGS_PER_WINDOW = 24;

struct BenchSpikeResume_s
{
	const char* m_pszKey;
	uint32_t    m_nCount;
	char        m_szName[48];
};

static float  s_flSpikeMs = 0.f;
static double s_flSpikeBase[BSG_COUNT];
static bool   s_bSpikeBaseValid = false;
static int    s_nSpikes = 0;
static int    s_nSpikeLogs = 0;
static int    s_nSpikeDominant[BSG_COUNT];
static double s_flSpikeExcess[BSG_COUNT];
static int    s_nSpikeTicks[BENCH_SPIKE_RING];
static int    s_nPackCountLast = -1;

static BenchSpikeResume_s s_spikeResumes[BENCH_SPIKE_RESUME_FUNCS];
static int      s_nSpikeResumeFuncs = 0;
static uint32_t s_nSpikeResumes = 0;

static void BenchSpike_ResetWindow(void)
{
	s_nSpikes = 0;
	s_nSpikeLogs = 0;
	memset(s_nSpikeDominant, 0, sizeof(s_nSpikeDominant));
	memset(s_flSpikeExcess, 0, sizeof(s_flSpikeExcess));
}

static void BenchSpike_NoteResume(const char* const pszKey, const char* const pszName)
{
	++s_nSpikeResumes;
	for (int i = 0; i < s_nSpikeResumeFuncs; ++i)
	{
		if (s_spikeResumes[i].m_pszKey == pszKey)
		{
			++s_spikeResumes[i].m_nCount;
			return;
		}
	}
	if (s_nSpikeResumeFuncs >= BENCH_SPIKE_RESUME_FUNCS)
		return;
	BenchSpikeResume_s& r = s_spikeResumes[s_nSpikeResumeFuncs++];
	r.m_pszKey = pszKey;
	r.m_nCount = 1;
	V_strncpy(r.m_szName, pszName ? pszName : "?", sizeof(r.m_szName));
}

static void BenchSpike_Groups(double* const g, const double* const p, const double flWorkMs)
{
	g[BSG_BOTPASS]         = p[BENCH_BOTSIM];
	g[BSG_HUMANLOOP]       = p[BENCH_PLAYERLOOP];
	g[BSG_ENTITIES]        = p[BENCH_ENTSIM];
	g[BSG_ENGINE_OTHER]    = p[BENCH_ENGTHINK] - p[BENCH_PLAYERLOOP] - p[BENCH_ENTSIM];
	g[BSG_THINK_OTHER]     = p[BENCH_THINK] - p[BENCH_BOTSIM] - p[BENCH_ENGTHINK];
	g[BSG_SQTHREADS]       = p[BENCH_SQTHREADS];
	g[BSG_LAGCOMP]         = p[BENCH_LAGCOMP];
	g[BSG_GAMEFRAME_OTHER] = p[BENCH_GAMEFRAME] - p[BENCH_THINK] - p[BENCH_SQTHREADS] - p[BENCH_LAGCOMP];
	g[BSG_SNAPSHOT]        = p[BENCH_SCM];
	g[BSG_REST]            = flWorkMs - p[BENCH_GAMEFRAME] - p[BENCH_SCM];
}

static int BenchSpike_PackCount(void)
{
	static constexpr ptrdiff_t MGR_OFF_PACKCOUNT_SPIKE = 4 * 271025;
	const uintptr_t mgr = SnapshotRing_Mgr();
	return mgr ? *reinterpret_cast<const int*>(mgr + MGR_OFF_PACKCOUNT_SPIKE) : -1;
}

// p: phase ms of the frame per tick; pCalls: raw counts.
static void BenchSpike_Frame(const int nTick, const int nRan, const double flWorkPerTick, const double flCpuPerTick,
	const double* const p, const uint64_t* const pCalls)
{
	const int nPack = BenchSpike_PackCount();
	const int nPackDelta = (s_nPackCountLast >= 0 && nPack >= 0) ? nPack - s_nPackCountLast : 0;
	s_nPackCountLast = nPack;

	if (flWorkPerTick < s_flSpikeMs)
		return;

	double g[BSG_COUNT];
	BenchSpike_Groups(g, p, flWorkPerTick);

	int top[4] = { -1, -1, -1, -1 };
	for (int i = 0; i < BSG_COUNT; ++i)
	{
		const double d = g[i] - (s_bSpikeBaseValid ? s_flSpikeBase[i] : 0.0);
		s_flSpikeExcess[i] += d;
		for (int k = 0; k < 4; ++k)
		{
			if (top[k] < 0 || d > g[top[k]] - (s_bSpikeBaseValid ? s_flSpikeBase[top[k]] : 0.0))
			{
				for (int j = 3; j > k; --j)
					top[j] = top[j - 1];
				top[k] = i;
				break;
			}
		}
	}
	++s_nSpikeDominant[top[0]];
	s_nSpikeTicks[s_nSpikes % BENCH_SPIKE_RING] = nTick;
	++s_nSpikes;

	if (s_nSpikeLogs >= BENCH_SPIKE_LOGS_PER_WINDOW)
		return;
	++s_nSpikeLogs;

	char szPhases[256];
	int nLen = 0;
	for (int k = 0; k < 4 && top[k] >= 0; ++k)
	{
		const int i = top[k];
		nLen += V_snprintf(szPhases + nLen, sizeof(szPhases) - nLen, "%s%s %.2f (%+.2f)", k ? ", " : "",
			s_pszSpikeGroup[i], g[i], g[i] - (s_bSpikeBaseValid ? s_flSpikeBase[i] : 0.0));
	}

	char szResumes[192];
	int nResLen = 0;
	szResumes[0] = '\0';
	for (int k = 0; k < 3; ++k)
	{
		int nBest = -1;
		for (int i = 0; i < s_nSpikeResumeFuncs; ++i)
			if (s_spikeResumes[i].m_nCount && (nBest < 0 || s_spikeResumes[i].m_nCount > s_spikeResumes[nBest].m_nCount))
				nBest = i;
		if (nBest < 0)
			break;
		nResLen += V_snprintf(szResumes + nResLen, sizeof(szResumes) - nResLen, "%s%s x%u", k ? ", " : " (",
			s_spikeResumes[nBest].m_szName, s_spikeResumes[nBest].m_nCount);
		s_spikeResumes[nBest].m_nCount = 0;
	}
	if (nResLen)
		V_strncat(szResumes, ")", sizeof(szResumes));

	Warning(eDLL_T::SERVER, "[BENCH-SPIKE] tick %d (mod 120 = %d) work %.2f ms/tick (%d tick(s), cpu %.2f) | %s | "
		"commands %llu: weapon %.2f, script %.2f x%llu, move %.2f, job waits %.2f x%llu | "
		"toss %llu | script resumes %u%s | networked entities %d (%+d) | snapshot shed %llu\n",
		nTick, nTick % 120, flWorkPerTick, nRan, flCpuPerTick, szPhases,
		static_cast<unsigned long long>(pCalls[BENCH_USERCMD]), p[BENCH_WEAPON], p[BENCH_SCRIPT],
		static_cast<unsigned long long>(pCalls[BENCH_SCRIPT]), p[BENCH_MOVE], p[BENCH_JOBWAIT],
		static_cast<unsigned long long>(pCalls[BENCH_JOBWAIT]),
		static_cast<unsigned long long>(pCalls[BENCH_TOSS]), s_nSpikeResumes, szResumes, nPack, nPackDelta,
		static_cast<unsigned long long>(pCalls[BENCH_SHED]));
}

static void BenchSpike_EndFrame(void)
{
	s_nSpikeResumeFuncs = 0;
	s_nSpikeResumes = 0;
}

// Smallest period whose busiest residue holds at least 3 spikes and 3x its uniform share.
static int BenchSpike_Period(const int nWindowTicks, int* pnAtResidue, int* pnResidue)
{
	static const int s_periods[] = { 2, 3, 4, 5, 6, 8, 10, 12, 15, 20, 24, 30, 40, 60, 120, 240, 360, 480, 600, 1200 };
	const int nSpikes = Min(s_nSpikes, BENCH_SPIKE_RING);
	double flBestLift = 0.0;
	int nBest = 0;
	for (const int nPeriod : s_periods)
	{
		if (nPeriod * 2 > nWindowTicks)
			break;
		static int s_residues[1200];
		memset(s_residues, 0, sizeof(int) * nPeriod);
		int nMax = 0, nArg = 0;
		for (int i = 0; i < nSpikes; ++i)
		{
			const int r = ((s_nSpikeTicks[i] % nPeriod) + nPeriod) % nPeriod;
			if (++s_residues[r] > nMax)
			{
				nMax = s_residues[r];
				nArg = r;
			}
		}
		const double flLift = static_cast<double>(nMax) * nPeriod / nSpikes;
		if (nMax >= 4 && flLift >= 3.0 && flLift > flBestLift * 1.1)
		{
			flBestLift = flLift;
			nBest = nPeriod;
			*pnAtResidue = nMax;
			*pnResidue = nArg;
		}
	}
	return nBest;
}

static void BenchSpike_Report(const BenchWindow_s& w)
{
	const double flTicks = static_cast<double>(w.m_nTicks);
	double p[BENCH_COUNT];
	for (int i = 0; i < BENCH_COUNT; ++i)
		p[i] = w.m_flPhaseMs[i] / flTicks;
	BenchSpike_Groups(s_flSpikeBase, p, w.m_hist[BHIST_WORK].Avg());
	s_bSpikeBaseValid = true;

	if (!s_nSpikes)
	{
		Warning(eDLL_T::SERVER, "[BENCH-SPIKE] window: 0 of %d frames at %.2f ms/tick or more\n", w.m_nFrames, s_flSpikeMs);
		return;
	}

	char szExcess[512];
	int nLen = 0;
	bool bUsed[BSG_COUNT] = {};
	for (int k = 0; k < BSG_COUNT; ++k)
	{
		int nBest = -1;
		for (int i = 0; i < BSG_COUNT; ++i)
			if (!bUsed[i] && (nBest < 0 || s_flSpikeExcess[i] > s_flSpikeExcess[nBest]))
				nBest = i;
		if (nBest < 0 || s_flSpikeExcess[nBest] / s_nSpikes < 0.05)
			break;
		bUsed[nBest] = true;
		nLen += V_snprintf(szExcess + nLen, sizeof(szExcess) - nLen, "%s%s %+.2f (top in %d)", k ? ", " : "",
			s_pszSpikeGroup[nBest], s_flSpikeExcess[nBest] / s_nSpikes, s_nSpikeDominant[nBest]);
	}
	if (!nLen)
		V_strncpy(szExcess, "none over 0.05", sizeof(szExcess));

	int nAt = 0, nResidue = 0;
	const int nPeriod = BenchSpike_Period(w.m_nTicks, &nAt, &nResidue);
	char szPeriod[96];
	if (nPeriod)
		V_snprintf(szPeriod, sizeof(szPeriod), "every %d ticks (%d of %d at tick %% %d = %d)",
			nPeriod, nAt, Min(s_nSpikes, BENCH_SPIKE_RING), nPeriod, nResidue);
	else
		V_strncpy(szPeriod, "none", sizeof(szPeriod));

	Warning(eDLL_T::SERVER, "[BENCH-SPIKE] window: %d of %d frames (%.1f%%) at %.2f ms/tick or more | mean excess per spike: %s | "
		"period: %s\n", s_nSpikes, w.m_nFrames, 100.0 * s_nSpikes / Max(w.m_nFrames, 1), s_flSpikeMs, szExcess, szPeriod);
}

// Machine and process cpu over the window: another process on the box (a local client)
// takes cores the job workers and the frame thread would otherwise run on.
struct BenchCpuSample_s
{
	uint64_t m_nIdle, m_nKernel, m_nUser; // whole machine, 100 ns
	uint64_t m_nProc;                      // this process, 100 ns
};
static BenchCpuSample_s s_cpu0;

static uint64_t BenchCpu_Ft(const FILETIME& ft)
{
	return (static_cast<uint64_t>(ft.dwHighDateTime) << 32) | ft.dwLowDateTime;
}

static void BenchCpu_Sample(BenchCpuSample_s& s)
{
	FILETIME idle, kernel, user, c, e, pk, pu;
	memset(&s, 0, sizeof(s));
	if (GetSystemTimes(&idle, &kernel, &user))
	{
		s.m_nIdle = BenchCpu_Ft(idle);
		s.m_nKernel = BenchCpu_Ft(kernel); // includes idle
		s.m_nUser = BenchCpu_Ft(user);
	}
	if (GetProcessTimes(GetCurrentProcess(), &c, &e, &pk, &pu))
		s.m_nProc = BenchCpu_Ft(pk) + BenchCpu_Ft(pu);
}
static bool s_bCensusDue = false; // a pack-list census is wanted before the next report
static int  s_nLastTick = -1;

static LONGLONG BenchProfile_Qpc(void)
{
	LARGE_INTEGER li;
	QueryPerformanceCounter(&li);
	return li.QuadPart;
}

static void BenchProfile_OpenWindow(void)
{
	memset(&s_window, 0, sizeof(s_window));
	BenchCpu_Sample(s_cpu0);
	s_window.m_nTsc0 = __rdtsc();
	s_window.m_nQpc0 = BenchProfile_Qpc();
	for (BenchAcc_s& acc : s_acc)
	{
		acc.m_nTsc.store(0, std::memory_order_relaxed);
		acc.m_nCalls.store(0, std::memory_order_relaxed);
		acc.m_nMaxTsc.store(0, std::memory_order_relaxed);
	}
	s_bWindowOpen = true;
	s_bCensusDue = true;
	s_nSqThreadLogs = 0;
	BenchSpike_ResetWindow();
	BenchNatives_Reset();
	BenchTraces_Reset();
	BenchEnts_Reset();
	BenchResumes_Reset();
}

static int BenchProfile_Recipients(int* pnHumans, int* pnBots)
{
	int nHumans = 0, nBots = 0;
	if (g_pServer)
	{
		for (int i = 0; i < g_pServer->GetMaxClients() && i < MAX_PLAYERS; ++i)
		{
			const CClient* const pClient = g_pServer->GetClient(i);
			if (!pClient || !pClient->IsActive())
				continue;
			if (pClient->IsFakeClient())
				++nBots;
			else
				++nHumans;
		}
	}
	if (pnHumans)
		*pnHumans = nHumans;
	if (pnBots)
		*pnBots = nBots;
	return nHumans + (std::min)(nBots, SnapshotSend_StressRecipients());
}

//-----------------------------------------------------------------------------
// Snapshot composition: what the last pack list held, per network class, and
// how much of it changed since. Changed entities are re-encoded prop by prop;
// the rest are copied from the previous snapshot.
//-----------------------------------------------------------------------------
static constexpr ptrdiff_t SV_OFF_NETWORKABLES  = 8 * 5916352; // IServerNetworkable*[edict]
static constexpr ptrdiff_t SV_OFF_EDICT_FLAGS   = 8 * 5902016; // uint16_t[edict], 0x200 = changed
static constexpr ptrdiff_t NETWORKABLE_OFF_SC   = 16;          // ServerClass*
static constexpr ptrdiff_t SC_OFF_NAME          = 0x00;
static constexpr ptrdiff_t SC_OFF_CLASSID       = 0x18;
static constexpr ptrdiff_t MGR_OFF_PACKLIST     = 2 * 542080;  // uint16_t edicts of the last pack
static constexpr ptrdiff_t MGR_OFF_PACKCOUNT    = 4 * 271025;
static constexpr ptrdiff_t MGR_OFF_CLASSSIZE    = 32960;       // {props & 0x7FF, dwords}[classID]
static constexpr uint16_t  EDICT_FLAG_CHANGED   = 0x200;
static constexpr int       BENCH_MAX_CLASSES    = 1024;

struct BenchClassCensus_s
{
	const char* m_pszName;
	uint32_t    m_nEnts;
	uint32_t    m_nChanged;
	uint32_t    m_nProps;
	uint32_t    m_nDwords;
};

static BenchClassCensus_s s_classCensus[BENCH_MAX_CLASSES];
static bool s_bCensusValid = false;

void BenchProfile_SnapshotCensus(void)
{
	if (!s_bCensusDue || !g_bBenchProfile.load(std::memory_order_relaxed) || !g_pServer)
		return;
	s_bCensusDue = false;

	const uintptr_t mgr = SnapshotRing_Mgr();
	if (!mgr)
		return;

	const uintptr_t sv = reinterpret_cast<uintptr_t>(g_pServer);
	const int nList = *reinterpret_cast<const int*>(mgr + MGR_OFF_PACKCOUNT);
	if (nList <= 0 || nList > 0x4000)
		return;

	memset(s_classCensus, 0, sizeof(s_classCensus));
	const uint16_t* const pList = reinterpret_cast<const uint16_t*>(mgr + MGR_OFF_PACKLIST);
	const uint16_t* const pFlags = reinterpret_cast<const uint16_t*>(sv + SV_OFF_EDICT_FLAGS);
	const uintptr_t* const pNetworkables = reinterpret_cast<const uintptr_t*>(sv + SV_OFF_NETWORKABLES);

	for (int i = 0; i < nList; ++i)
	{
		const uint16_t nEdict = pList[i];
		const uintptr_t nw = pNetworkables[nEdict];
		const uintptr_t sc = nw ? *reinterpret_cast<const uintptr_t*>(nw + NETWORKABLE_OFF_SC) : 0;
		if (!sc)
			continue;

		const int nClass = *reinterpret_cast<const int*>(sc + SC_OFF_CLASSID);
		if (nClass < 0 || nClass >= BENCH_MAX_CLASSES)
			continue;

		BenchClassCensus_s& c = s_classCensus[nClass];
		if (!c.m_pszName)
		{
			const uint32_t* const pSize = reinterpret_cast<const uint32_t*>(mgr + MGR_OFF_CLASSSIZE + 8 * nClass);
			c.m_pszName = *reinterpret_cast<const char* const*>(sc + SC_OFF_NAME);
			c.m_nProps = pSize[0] & 0x7FF;
			c.m_nDwords = pSize[1];
		}
		++c.m_nEnts;
		if (pFlags[nEdict] & EDICT_FLAG_CHANGED)
			++c.m_nChanged;
	}
	s_bCensusValid = true;
}

static void BenchProfile_ReportCensus(void)
{
	if (!s_bCensusValid)
		return;
	s_bCensusValid = false;

	uint64_t nEnts = 0, nChanged = 0, nDwords = 0, nChangedProps = 0, nChangedDwords = 0, nProps = 0;
	int top[8] = { -1, -1, -1, -1, -1, -1, -1, -1 };
	for (int i = 0; i < BENCH_MAX_CLASSES; ++i)
	{
		const BenchClassCensus_s& c = s_classCensus[i];
		if (!c.m_nEnts)
			continue;
		nEnts += c.m_nEnts;
		nChanged += c.m_nChanged;
		nProps += static_cast<uint64_t>(c.m_nEnts) * c.m_nProps;
		nDwords += static_cast<uint64_t>(c.m_nEnts) * c.m_nDwords;
		nChangedProps += static_cast<uint64_t>(c.m_nChanged) * c.m_nProps;
		nChangedDwords += static_cast<uint64_t>(c.m_nChanged) * c.m_nDwords;

		// Rank by encode work (changed props), then by copied volume.
		const uint64_t w = static_cast<uint64_t>(c.m_nChanged) * c.m_nProps * 64 + c.m_nEnts * c.m_nDwords / 64;
		for (int k = 0; k < 8; ++k)
		{
			const BenchClassCensus_s* const pTop = top[k] >= 0 ? &s_classCensus[top[k]] : nullptr;
			const uint64_t wt = pTop ? static_cast<uint64_t>(pTop->m_nChanged) * pTop->m_nProps * 64
				+ pTop->m_nEnts * pTop->m_nDwords / 64 : 0;
			if (!pTop || w > wt)
			{
				for (int m = 7; m > k; --m)
					top[m] = top[m - 1];
				top[k] = i;
				break;
			}
		}
	}

	Warning(eDLL_T::SERVER,
		"[BENCH] snapshot: %llu entities (%llu changed) | %llu props, %llu dwords (%.1f MB) | "
		"re-encoded %llu props / %llu dwords, copied %llu dwords\n",
		static_cast<unsigned long long>(nEnts), static_cast<unsigned long long>(nChanged),
		static_cast<unsigned long long>(nProps), static_cast<unsigned long long>(nDwords),
		(nProps * 8 + nDwords * 4) / (1024.0 * 1024.0),
		static_cast<unsigned long long>(nChangedProps), static_cast<unsigned long long>(nChangedDwords),
		static_cast<unsigned long long>(nDwords - nChangedDwords));

	char szLine[1024];
	int nLen = 0;
	for (int k = 0; k < 8 && top[k] >= 0; ++k)
	{
		const BenchClassCensus_s& c = s_classCensus[top[k]];
		nLen += V_snprintf(szLine + nLen, sizeof(szLine) - nLen, "%s%s %u/%u x%u/%u",
			k ? " | " : "", c.m_pszName ? c.m_pszName : "?", c.m_nChanged, c.m_nEnts, c.m_nProps, c.m_nDwords);
		if (nLen >= static_cast<int>(sizeof(szLine)) - 1)
			break;
	}
	Warning(eDLL_T::SERVER, "[BENCH] snapshot classes (changed/ents x props/dwords): %s\n", szLine);

	if (bench_report_rows.GetInt() <= 0)
		return;
	static int s_order[BENCH_MAX_CLASSES];
	int nOrder = 0;
	for (int i = 0; i < BENCH_MAX_CLASSES; ++i)
		if (s_classCensus[i].m_nEnts)
			s_order[nOrder++] = i;
	std::sort(s_order, s_order + nOrder, [](const int a, const int b)
		{
			const BenchClassCensus_s& ca = s_classCensus[a];
			const BenchClassCensus_s& cb = s_classCensus[b];
			return static_cast<uint64_t>(ca.m_nEnts) * ca.m_nDwords > static_cast<uint64_t>(cb.m_nEnts) * cb.m_nDwords;
		});
	for (int k = 0; k < Min(nOrder, BenchProfile_Rows(8, 64)); ++k)
	{
		const BenchClassCensus_s& c = s_classCensus[s_order[k]];
		Warning(eDLL_T::SERVER, "[BENCH]   snapclass %-32s ents %u changed %u props %u dwords %u\n",
			c.m_pszName ? c.m_pszName : "?", c.m_nEnts, c.m_nChanged, c.m_nProps, c.m_nDwords);
	}
}

int BenchProfile_LastPackList(const uint16_t** ppList)
{
	*ppList = nullptr;
	const uintptr_t mgr = SnapshotRing_Mgr();
	if (!mgr)
		return 0;
	const int nList = *reinterpret_cast<const int*>(mgr + MGR_OFF_PACKCOUNT);
	if (nList <= 0 || nList > 0x4000)
		return 0;
	*ppList = reinterpret_cast<const uint16_t*>(mgr + MGR_OFF_PACKLIST);
	return nList;
}

bool BenchProfile_EdictNet(const int nEdict, const char** ppszServerClass, uint16_t* pnFlags)
{
	*ppszServerClass = nullptr;
	*pnFlags = 0;
	if (!g_pServer || nEdict < 0 || nEdict >= MAX_EDICTS)
		return false;
	const uintptr_t sv = reinterpret_cast<uintptr_t>(g_pServer);
	*pnFlags = reinterpret_cast<const uint16_t*>(sv + SV_OFF_EDICT_FLAGS)[nEdict];
	const uintptr_t nw = reinterpret_cast<const uintptr_t*>(sv + SV_OFF_NETWORKABLES)[nEdict];
	const uintptr_t sc = nw ? *reinterpret_cast<const uintptr_t*>(nw + NETWORKABLE_OFF_SC) : 0;
	if (sc)
		*ppszServerClass = *reinterpret_cast<const char* const*>(sc + SC_OFF_NAME);
	return true;
}

static int BenchProbes_TakeThreadCount(void);

static void BenchProfile_ReportFrame(const char* const pszLabel, const double flWorkMs, const double flCpuMs,
	const int nTicks, const double* const p, const uint64_t* const pCalls)
{
	Warning(eDLL_T::SERVER,
		"[BENCH] %s %.2f ms (%d tick(s), cpu %.2f): gameframe %.2f (think %.2f, commands %.2f x%llu: move %.2f weapon %.2f, script %.2f x%llu, "
		"script threads %.2f, lag comp record own %.2f, threat detection %.2f, job waits %.2f x%llu) | "
		"snapshot %.2f (pack %.2f, merge %.2f, transmit %.2f) | rest %.2f || bot pass %.2f (fibers %.2f, round barrier %.2f x%llu), "
		"engine %.2f (human loop %.2f, entities %.2f x%llu), toss %.2f x%llu\n",
		pszLabel, flWorkMs, nTicks, flCpuMs, p[BENCH_GAMEFRAME], p[BENCH_THINK], p[BENCH_USERCMD],
		static_cast<unsigned long long>(pCalls[BENCH_USERCMD]), p[BENCH_MOVE], p[BENCH_WEAPON],
		p[BENCH_SCRIPT], static_cast<unsigned long long>(pCalls[BENCH_SCRIPT]),
		p[BENCH_SQTHREADS], p[BENCH_LAGCOMP] - p[BENCH_ENTSCRIPT], p[BENCH_ENTSCRIPT], p[BENCH_JOBWAIT],
		static_cast<unsigned long long>(pCalls[BENCH_JOBWAIT]),
		p[BENCH_SCM], p[BENCH_PACK], p[BENCH_MERGE], p[BENCH_TRANSMIT],
		flWorkMs - p[BENCH_GAMEFRAME] - p[BENCH_SCM],
		p[BENCH_BOTSIM], p[BENCH_RESUME], p[BENCH_ROUNDWAIT], static_cast<unsigned long long>(pCalls[BENCH_ROUNDWAIT]),
		p[BENCH_ENGTHINK], p[BENCH_PLAYERLOOP], p[BENCH_ENTSIM], static_cast<unsigned long long>(pCalls[BENCH_ENTSIM]),
		p[BENCH_TOSS], static_cast<unsigned long long>(pCalls[BENCH_TOSS]));
}

static void BenchProfile_Report(const double flWallSec)
{
	const BenchWindow_s& w = s_window;
	if (w.m_nTicks <= 0 || w.m_nFrames <= 0)
		return;

	int nHumans = 0, nBots = 0;
	BenchProfile_Recipients(&nHumans, &nBots);
	const int nWorkers = JobPool_WorkerCount();
	const double flTicks = static_cast<double>(w.m_nTicks);
	const double flBudgetMs = TICK_INTERVAL > 0.0f ? 1000.0 * TICK_INTERVAL : 50.0;

	const uint64_t nCmds = w.m_nPhaseCalls[BENCH_USERCMD];
	const double flCmdUs = nCmds ? 1000.0 * w.m_flPhaseMs[BENCH_USERCMD] / nCmds : 0.0;
	const double flMoveUs = nCmds ? 1000.0 * w.m_flPhaseMs[BENCH_MOVE] / nCmds : 0.0;
	const double flWeaponUs = nCmds ? 1000.0 * w.m_flPhaseMs[BENCH_WEAPON] / nCmds : 0.0;

	BenchCpuSample_s cpu1;
	BenchCpu_Sample(cpu1);
	const double flBoxTotal = static_cast<double>((cpu1.m_nKernel - s_cpu0.m_nKernel) + (cpu1.m_nUser - s_cpu0.m_nUser));
	const double flBoxBusy = flBoxTotal - static_cast<double>(cpu1.m_nIdle - s_cpu0.m_nIdle);
	const double flWall100ns = flWallSec * 1e7;
	const double flProcCores = flWall100ns > 0.0 ? (cpu1.m_nProc - s_cpu0.m_nProc) / flWall100ns : 0.0;
	const double flBoxCores = flWall100ns > 0.0 ? flBoxBusy / flWall100ns : 0.0;

	Warning(eDLL_T::SERVER,
		"[BENCH] %.1fs | %d frames %d ticks (%.1f ticks/s, %.2f ticks/frame) | players %d (humans %d, bots %d) | "
		"%d job worker(s) | one-tick frames over a tick %d | pacer misses %d | cpu: this process %.2f cores, "
		"other processes %.2f cores, box %.0f%% busy\n",
		flWallSec, w.m_nFrames, w.m_nTicks, flTicks / flWallSec, flTicks / w.m_nFrames,
		nHumans + nBots, nHumans, nBots, nWorkers, w.m_nOverBudget1, w.m_nPacerMisses,
		flProcCores, flBoxCores - flProcCores, flBoxTotal > 0.0 ? 100.0 * flBoxBusy / flBoxTotal : 0.0);

	Warning(eDLL_T::SERVER,
		"[BENCH] ms/tick: work avg=%.2f p95=%.2f max=%.2f | think avg=%.2f p95=%.2f | "
		"commands avg=%.2f p95=%.2f (%.1f/tick, %.1f us each: move %.1f, weapon %.1f) | "
		"script %.2f, threads %.2f | lag comp record own %.2f | threat detection %.2f | job waits %.2f | gameframe %.2f | "
		"snapshot build avg=%.2f p95=%.2f, merge %.2f\n",
		w.m_hist[BHIST_WORK].Avg(), w.m_hist[BHIST_WORK].Percentile(95), w.m_hist[BHIST_WORK].m_flMax,
		w.m_hist[BHIST_THINK].Avg(), w.m_hist[BHIST_THINK].Percentile(95),
		w.m_hist[BHIST_USERCMD].Avg(), w.m_hist[BHIST_USERCMD].Percentile(95),
		nCmds / flTicks, flCmdUs, flMoveUs, flWeaponUs,
		w.m_flPhaseMs[BENCH_SCRIPT] / flTicks, w.m_flPhaseMs[BENCH_SQTHREADS] / flTicks,
		(w.m_flPhaseMs[BENCH_LAGCOMP] - w.m_flPhaseMs[BENCH_ENTSCRIPT]) / flTicks, w.m_flPhaseMs[BENCH_ENTSCRIPT] / flTicks,
		w.m_flPhaseMs[BENCH_JOBWAIT] / flTicks,
		w.m_flPhaseMs[BENCH_GAMEFRAME] / flTicks,
		w.m_hist[BHIST_SCM].Avg(), w.m_hist[BHIST_SCM].Percentile(95),
		w.m_flPhaseMs[BENCH_MERGE] / flTicks);

	if (w.m_nPhaseCalls[BENCH_WORLDHOLD])
	{
		const double nHolds = static_cast<double>(w.m_nPhaseCalls[BENCH_WORLDHOLD]);
		Warning(eDLL_T::SERVER,
			"[BENCH] movement world lock: %.1f holds/tick, hold %.2f core-ms/tick (%.1f us each), wait %.2f core-ms/tick\n",
			nHolds / flTicks, w.m_flPhaseMs[BENCH_WORLDHOLD] / flTicks, w.m_flPhaseMs[BENCH_WORLDHOLD] * 1000.0 / nHolds,
			w.m_flPhaseMs[BENCH_WORLDWAIT] / flTicks);
	}

	const double* const ph = w.m_flPhaseMs;
	const uint64_t nRepels = w.m_nPhaseCalls[BENCH_REPEL];
	Warning(eDLL_T::SERVER,
		"[BENCH] movement core-ms/tick: move %.2f (%.1f us per command) | player repel %.2f (%.1f/tick, %.2f us each) | "
		"entity-list traces %.2f (%.1f per command, %.2f us each) | long entity lists copied %.1f/tick\n",
		ph[BENCH_MOVE] / flTicks, flMoveUs, ph[BENCH_REPEL] / flTicks, nRepels / flTicks,
		nRepels ? 1000.0 * ph[BENCH_REPEL] / nRepels : 0.0,
		ph[BENCH_MOVETRACE] / flTicks, nCmds ? static_cast<double>(w.m_nPhaseCalls[BENCH_MOVETRACE]) / nCmds : 0.0,
		w.m_nPhaseCalls[BENCH_MOVETRACE] ? 1000.0 * ph[BENCH_MOVETRACE] / w.m_nPhaseCalls[BENCH_MOVETRACE] : 0.0,
		w.m_nPhaseCalls[BENCH_MOVELIST] / flTicks);
	const BenchHist_s& cpu = w.m_hist[BHIST_CPU];
	const double flWorkAvg = w.m_hist[BHIST_WORK].Avg();
	Warning(eDLL_T::SERVER,
		"[BENCH] frame thread cpu: avg %.2f of work %.2f ms/tick (%.0f%% running), p95 %.2f | worst frame cpu %.2f of %.2f ms\n",
		cpu.Avg(), flWorkAvg, flWorkAvg > 0.0 ? 100.0 * cpu.Avg() / flWorkAvg : 0.0, cpu.Percentile(95),
		w.m_flWorstCpuMs, w.m_flWorstWorkMs);

	// Bot and human player passes both run player fibers and round barriers;
	// what is left of them is the scheduler and bot command building.
	const double flRounds = static_cast<double>(w.m_nPhaseCalls[BENCH_ROUNDWAIT]);
	const double flSched = ph[BENCH_BOTSIM] + ph[BENCH_PLAYERLOOP] - ph[BENCH_RESUME] - ph[BENCH_ROUNDWAIT];
	Warning(eDLL_T::SERVER,
		"[BENCH] think split ms/tick: bot pass %.2f, engine %.2f (human loop %.2f, entities %.2f x%.0f, rest %.2f), other %.2f | "
		"fibers %.2f x%.0f (commands %.2f, around them %.2f) | round barrier %.2f x%.1f (own steps %.2f, waiting %.2f) | "
		"scheduler and bot commands %.2f\n",
		ph[BENCH_BOTSIM] / flTicks, ph[BENCH_ENGTHINK] / flTicks, ph[BENCH_PLAYERLOOP] / flTicks,
		ph[BENCH_ENTSIM] / flTicks, w.m_nPhaseCalls[BENCH_ENTSIM] / flTicks,
		(ph[BENCH_ENGTHINK] - ph[BENCH_PLAYERLOOP] - ph[BENCH_ENTSIM]) / flTicks,
		(ph[BENCH_THINK] - ph[BENCH_BOTSIM] - ph[BENCH_ENGTHINK]) / flTicks,
		ph[BENCH_RESUME] / flTicks, w.m_nPhaseCalls[BENCH_RESUME] / flTicks,
		ph[BENCH_USERCMD] / flTicks, (ph[BENCH_RESUME] - ph[BENCH_USERCMD]) / flTicks,
		ph[BENCH_ROUNDWAIT] / flTicks, flRounds / flTicks, ph[BENCH_ROUNDSTEP] / flTicks,
		(ph[BENCH_ROUNDWAIT] - ph[BENCH_ROUNDSTEP]) / flTicks, flSched / flTicks);

	const uint64_t nListeners = w.m_nPhaseCalls[BENCH_THREATLISTENER];
	Warning(eDLL_T::SERVER,
		"[BENCH] threat detection ms/tick: gather and listener pass %.2f x%.1f | listeners %.2f core-ms (%.0f/tick, %.1f us each)\n",
		ph[BENCH_THREATJOB] / flTicks, w.m_nPhaseCalls[BENCH_THREATJOB] / flTicks,
		ph[BENCH_THREATLISTENER] / flTicks, nListeners / flTicks,
		nListeners ? 1000.0 * ph[BENCH_THREATLISTENER] / nListeners : 0.0);

	const uint64_t nAnimBlocks = w.m_nPhaseCalls[BENCH_POSTANIM];
	const uint64_t nBoneItems = w.m_nPhaseCalls[BENCH_BONEITEM];
	Warning(eDLL_T::SERVER,
		"[BENCH] post pass ms/tick: wrappers %.2f x%.0f | hoisted anim pass %.2f x%.1f (blocks %.2f core-ms, %.0f/tick, %.1f us each) | "
		"bone prefill %.2f (%.2f core-ms, %.0f/tick, %.1f us each) | parent prefill %.2f (%.2f core-ms, %.1f/tick)\n",
		ph[BENCH_POSTPASS] / flTicks, w.m_nPhaseCalls[BENCH_POSTPASS] / flTicks,
		ph[BENCH_POSTHOIST] / flTicks, w.m_nPhaseCalls[BENCH_POSTHOIST] / flTicks,
		ph[BENCH_POSTANIM] / flTicks, nAnimBlocks / flTicks,
		nAnimBlocks ? 1000.0 * ph[BENCH_POSTANIM] / nAnimBlocks : 0.0,
		ph[BENCH_BONEPREFILL] / flTicks, ph[BENCH_BONEITEM] / flTicks, nBoneItems / flTicks,
		nBoneItems ? 1000.0 * ph[BENCH_BONEITEM] / nBoneItems : 0.0,
		ph[BENCH_PARENTPREFILL] / flTicks, ph[BENCH_PARENTITEM] / flTicks,
		w.m_nPhaseCalls[BENCH_PARENTITEM] / flTicks);

	const uint64_t nRewinds = w.m_nPhaseCalls[BENCH_LAGSTART];
	const uint64_t nToss = w.m_nPhaseCalls[BENCH_TOSS];
	Warning(eDLL_T::SERVER,
		"[BENCH] weapons: %.2f ms/tick | lag comp rewind %.2f ms/tick (%.1f/tick, %.1f us each), restore %.2f | "
		"toss %.2f ms/tick (%.1f steps/tick, %.1f us each; move sweeps %.2f, %.1f us each)\n",
		ph[BENCH_WEAPON] / flTicks,
		ph[BENCH_LAGSTART] / flTicks, nRewinds / flTicks, nRewinds ? 1000.0 * ph[BENCH_LAGSTART] / nRewinds : 0.0,
		ph[BENCH_LAGFINISH] / flTicks,
		ph[BENCH_TOSS] / flTicks, nToss / flTicks, nToss ? 1000.0 * ph[BENCH_TOSS] / nToss : 0.0,
		ph[BENCH_TOSSSWEEP] / flTicks, w.m_nPhaseCalls[BENCH_TOSSSWEEP]
			? 1000.0 * ph[BENCH_TOSSSWEEP] / w.m_nPhaseCalls[BENCH_TOSSSWEEP] : 0.0);

	const uint64_t nSends = w.m_nPhaseCalls[BENCH_SEND];
	const double flSendEachMs = nSends ? w.m_flPhaseMs[BENCH_SEND] / nSends : 0.0;
	const double flSendCorePerTick = w.m_flPhaseMs[BENCH_SEND] / flTicks;
	const double flAvgRecipients = static_cast<double>(w.m_nRecipientSum) / w.m_nFrames;
	const int nProject = bench_recipients.GetInt();
	const double flProjCore = (flAvgRecipients > 0.0) ? flSendCorePerTick * nProject / flAvgRecipients : 0.0;

	Warning(eDLL_T::SERVER,
		"[BENCH] send: %llu snapshot(s) (%.1f/s) to %.1f recipient(s), %.3f ms each (max %.2f) = %.2f core-ms/tick | "
		"at %d recipients: %.1f core-ms/tick = %.2f ms/tick over %d worker(s)\n",
		static_cast<unsigned long long>(nSends), nSends / flWallSec, flAvgRecipients, flSendEachMs,
		w.m_flSendMaxMs, flSendCorePerTick, nProject, flProjCore,
		nWorkers > 0 ? flProjCore / nWorkers : flProjCore, nWorkers);

	const uint64_t nLagged = w.m_nPhaseCalls[BENCH_SENDLAG];
	const uint64_t nPending = w.m_nPhaseCalls[BENCH_SENDPENDING];
	int nSame = 0, nPrev = 0, nOther = 0;
	SnapshotSend_TakeWireBias(&nSame, &nPrev, &nOther);
	Warning(eDLL_T::SERVER,
		"[BENCH] human sends: %llu done inside SendClientMessages, %llu after it returned (avg %.2f ms, max %.2f ms after) | "
		"last tick's send job waited at the next SendClientMessages %llu time(s), %.3f ms each | "
		"encoded tick = current %d, previous %d, other %d\n",
		static_cast<unsigned long long>(w.m_nPhaseCalls[BENCH_SENDINSCM]), static_cast<unsigned long long>(nLagged),
		nLagged ? w.m_flPhaseMs[BENCH_SENDLAG] / nLagged : 0.0, w.m_flSendLagMaxMs,
		static_cast<unsigned long long>(nPending), nPending ? w.m_flPhaseMs[BENCH_SENDPENDING] / nPending : 0.0,
		nSame, nPrev, nOther);

	const uint64_t nShed = w.m_nPhaseCalls[BENCH_SHED];
	const uint64_t nSnaps = w.m_nPhaseCalls[BENCH_SCM] - (std::min)(nShed, w.m_nPhaseCalls[BENCH_SCM]);
	if (nSnaps)
	{
		const double flPackWall = w.m_flPhaseMs[BENCH_PACK] / nSnaps;
		const double flPackCpu = w.m_flPhaseMs[BENCH_PACKITEM] / nSnaps;
		const int nThreads = BenchProbes_TakeThreadCount();
		Warning(eDLL_T::SERVER,
			"[BENCH] per snapshot ms (%llu, %llu catch-up tick(s) shed): total %.2f | pack wall %.2f, job cpu %.2f in %.0f items on %d thread(s) (%.1fx) | "
			"transmit %.2f | send fan-out %.2f | merge %.2f\n",
			static_cast<unsigned long long>(nSnaps), static_cast<unsigned long long>(nShed),
			w.m_flPhaseMs[BENCH_SCM] / nSnaps,
			flPackWall, flPackCpu, static_cast<double>(w.m_nPhaseCalls[BENCH_PACKITEM]) / nSnaps, nThreads,
			flPackWall > 0.0 ? flPackCpu / flPackWall : 0.0,
			w.m_flPhaseMs[BENCH_TRANSMIT] / nSnaps, w.m_flPhaseMs[BENCH_SENDJOBS] / nSnaps,
			w.m_flPhaseMs[BENCH_MERGE] / nSnaps);
	}

	if (w.m_flWorstWorkMs > 0.0)
		BenchProfile_ReportFrame("worst frame", w.m_flWorstWorkMs, w.m_flWorstCpuMs, w.m_nWorstTicks,
			w.m_flWorstPhaseMs, w.m_nWorstCalls);
	if (w.m_flWorst1WorkMs > 0.0)
		BenchProfile_ReportFrame("worst one-tick frame", w.m_flWorst1WorkMs, w.m_flWorst1CpuMs, 1,
			w.m_flWorst1PhaseMs, w.m_nWorst1Calls);

	BenchProfile_ReportCensus();
	const double flReportTscPerMs = static_cast<double>(__rdtsc() - w.m_nTsc0) / (1000.0 * flWallSec);
	BenchEnts_Report(flReportTscPerMs, flTicks);
	BenchNatives_Report(flReportTscPerMs, flTicks);
	BenchResumes_Report(flReportTscPerMs, flTicks);
	BenchTraces_Report(flReportTscPerMs, flTicks, nCmds);

	double flLateSumMs = 0.0, flLateMaxMs = 0.0;
	int nPaced = 0, nLate = 0;
	NetMode_PacerTakeOvershoot(&flLateSumMs, &flLateMaxMs, &nPaced, &nLate);
	if (nPaced)
		Warning(eDLL_T::SERVER, "[BENCH] pacer: %d frame(s) waited for, released late avg %.3f ms, max %.2f ms, %d over 0.25 ms\n",
			nPaced, flLateSumMs / nPaced, flLateMaxMs, nLate);

	if (s_flSpikeMs > 0.f)
		BenchSpike_Report(w);

	const double flP95 = w.m_hist[BHIST_WORK].Percentile(95);
	Warning(eDLL_T::SERVER, "[BENCH] budget %.2f ms/tick: frame thread p95 %.2f ms = %s\n",
		flBudgetMs, flP95, flP95 <= flBudgetMs * 0.72 ? "clean" : (flP95 <= flBudgetMs ? "tight" : "OVER"));
}

// Thread cycles exclude time the OS ran something else; wall minus cpu is
// time the frame thread was blocked or preempted.
static ULONG64 s_nFrameCycles0 = 0;

void BenchProfile_FrameBegin(void)
{
	s_nFrameCycles0 = 0;
	if (g_bBenchProfile.load(std::memory_order_relaxed))
		QueryThreadCycleTime(GetCurrentThread(), &s_nFrameCycles0);
}

void BenchProfile_FrameEnd(const long long nWorkUs)
{
	ULONG64 nFrameCycles = 0;
	if (s_nFrameCycles0 && QueryThreadCycleTime(GetCurrentThread(), &nFrameCycles))
		nFrameCycles -= s_nFrameCycles0;

	const bool bOn = bench_profile.GetBool();
	g_bBenchProfile.store(bOn, std::memory_order_relaxed);
	s_bBenchNatives = bOn && bench_natives.GetBool();
	s_bResumeCensus = bOn && bench_resume_census.GetBool();
	g_bBenchTraces.store(bOn && bench_traces.GetBool(), std::memory_order_relaxed);
	const float flSpikeMs = bOn ? bench_spike_ms.GetFloat() : 0.f;
	if (flSpikeMs != s_flSpikeMs)
		s_bSpikeBaseValid = false;
	s_flSpikeMs = flSpikeMs;
	if (!bOn || !gpGlobals)
	{
		s_bWindowOpen = false;
		s_nLastTick = -1;
		BenchSpike_EndFrame();
		return;
	}

	const int nTick = gpGlobals->tickCount;
	const int nRan = (s_nLastTick < 0) ? 1 : nTick - s_nLastTick;
	s_nLastTick = nTick;

	if (!s_bWindowOpen)
	{
		BenchProfile_OpenWindow();
		BenchSpike_EndFrame();
		return;
	}

	uint64_t nTsc[BENCH_COUNT], nCalls[BENCH_COUNT], nMax[BENCH_COUNT];
	for (int i = 0; i < BENCH_COUNT; ++i)
	{
		nTsc[i] = s_acc[i].m_nTsc.exchange(0, std::memory_order_relaxed);
		nCalls[i] = s_acc[i].m_nCalls.exchange(0, std::memory_order_relaxed);
		nMax[i] = s_acc[i].m_nMaxTsc.exchange(0, std::memory_order_relaxed);
	}

	const uint64_t nTscNow = __rdtsc();
	const LONGLONG nQpcNow = BenchProfile_Qpc();
	LARGE_INTEGER freq;
	QueryPerformanceFrequency(&freq);
	const double flWallMs = 1000.0 * static_cast<double>(nQpcNow - s_window.m_nQpc0) / static_cast<double>(freq.QuadPart);
	const double flTscPerMs = flWallMs > 0.0 ? static_cast<double>(nTscNow - s_window.m_nTsc0) / flWallMs : 0.0;
	if (flTscPerMs <= 0.0)
		return;

	// A frame that ran no tick still sent nothing and simulated nothing.
	if (nRan > 0)
	{
		const double flTicks = static_cast<double>(nRan);
		BenchWindow_s& w = s_window;
		w.m_hist[BHIST_WORK].Add(nWorkUs / 1000.0 / flTicks);
		w.m_hist[BHIST_THINK].Add(nTsc[BENCH_THINK] / flTscPerMs / flTicks);
		w.m_hist[BHIST_USERCMD].Add(nTsc[BENCH_USERCMD] / flTscPerMs / flTicks);
		w.m_hist[BHIST_SCM].Add(nTsc[BENCH_SCM] / flTscPerMs / flTicks);
		const double flCpuMs = nFrameCycles / flTscPerMs;
		w.m_hist[BHIST_CPU].Add(flCpuMs / flTicks);
		++w.m_nFrames;
		w.m_nTicks += nRan;

		const double flWorkMs = nWorkUs / 1000.0;
		if (nRan == 1)
		{
			if (TICK_INTERVAL > 0.0f && flWorkMs > 1000.0 * TICK_INTERVAL)
				++w.m_nOverBudget1;
			if (flWorkMs > w.m_flWorst1WorkMs)
			{
				w.m_flWorst1WorkMs = flWorkMs;
				w.m_flWorst1CpuMs = flCpuMs;
				for (int i = 0; i < BENCH_COUNT; ++i)
				{
					w.m_flWorst1PhaseMs[i] = nTsc[i] / flTscPerMs;
					w.m_nWorst1Calls[i] = nCalls[i];
				}
			}
		}
		if (flWorkMs > w.m_flWorstWorkMs)
		{
			w.m_flWorstWorkMs = flWorkMs;
			w.m_flWorstCpuMs = flCpuMs;
			w.m_nWorstTicks = nRan;
			for (int i = 0; i < BENCH_COUNT; ++i)
			{
				w.m_flWorstPhaseMs[i] = nTsc[i] / flTscPerMs;
				w.m_nWorstCalls[i] = nCalls[i];
			}
		}
		w.m_nRecipientSum += BenchProfile_Recipients(nullptr, nullptr);

		if (s_flSpikeMs > 0.f)
		{
			double p[BENCH_COUNT];
			for (int i = 0; i < BENCH_COUNT; ++i)
				p[i] = nTsc[i] / flTscPerMs / flTicks;
			BenchSpike_Frame(nTick, nRan, flWorkMs / flTicks, flCpuMs / flTicks, p, nCalls);
		}
	}
	BenchSpike_EndFrame();

	for (int i = 0; i < BENCH_COUNT; ++i)
	{
		s_window.m_flPhaseMs[i] += nTsc[i] / flTscPerMs;
		s_window.m_nPhaseCalls[i] += nCalls[i];
	}
	s_window.m_nPacerMisses += NetMode_PacerTakeMisses();
	const double flSendMax = nMax[BENCH_SEND] / flTscPerMs;
	if (flSendMax > s_window.m_flSendMaxMs)
		s_window.m_flSendMaxMs = flSendMax;
	const double flSendLagMax = nMax[BENCH_SENDLAG] / flTscPerMs;
	if (flSendLagMax > s_window.m_flSendLagMaxMs)
		s_window.m_flSendLagMaxMs = flSendLagMax;

	if (flWallMs >= 1000.0 * bench_report_sec.GetFloat())
	{
		BenchProfile_Report(flWallMs / 1000.0);
		BenchProfile_OpenWindow();
	}
}

//-----------------------------------------------------------------------------
// Snapshot sub-phase probes
//-----------------------------------------------------------------------------
static int64_t (*v_SV_PackEntities)(void* pSnapshot, void* pPackInfo) = nullptr;
static int64_t (*v_SV_PackJobItem)(int nItem) = nullptr;
static int64_t (*v_SV_DispatchSends)(int nClients, void* a2, void* a3) = nullptr;

// Distinct threads that ran pack items this window (0 = empty slot).
static std::atomic<DWORD> s_packThreads[32];

static void BenchProbes_NoteThread(void)
{
	const DWORD nTid = GetCurrentThreadId();
	for (std::atomic<DWORD>& slot : s_packThreads)
	{
		DWORD nCur = slot.load(std::memory_order_relaxed);
		if (nCur == nTid)
			return;
		if (!nCur && slot.compare_exchange_strong(nCur, nTid, std::memory_order_relaxed))
			return;
		if (nCur == nTid)
			return;
	}
}

static int BenchProbes_TakeThreadCount(void)
{
	int n = 0;
	for (std::atomic<DWORD>& slot : s_packThreads)
		if (slot.exchange(0, std::memory_order_relaxed))
			++n;
	return n;
}

typedef int64_t(__fastcall* PFN_BenchPassthrough)(void*, void*, void*, void*);
static PFN_BenchPassthrough v_SV_ScriptThreadsFrame = nullptr;
static PFN_BenchPassthrough v_SV_LagCompRecord = nullptr;
static PFN_BenchPassthrough v_SV_EntityScriptInstances = nullptr;
static PFN_BenchPassthrough v_JT_WaitJob = nullptr;

static int64_t __fastcall BenchProbes_ScriptThreadsFrame(void* a1, void* a2, void* a3, void* a4)
{
	const CBenchScope bench(BENCH_SQTHREADS);
	return v_SV_ScriptThreadsFrame(a1, a2, a3, a4);
}

static int64_t __fastcall BenchProbes_LagCompRecord(void* a1, void* a2, void* a3, void* a4)
{
	const CBenchScope bench(BENCH_LAGCOMP);
	return v_SV_LagCompRecord(a1, a2, a3, a4);
}

static int64_t __fastcall BenchProbes_EntityScriptInstances(void* a1, void* a2, void* a3, void* a4)
{
	const CBenchScope bench(BENCH_ENTSCRIPT);
	return v_SV_EntityScriptInstances(a1, a2, a3, a4);
}

static int64_t (*v_SV_TraceRayAgainstList)(void* pThis, void* pRay, void* pList, uint32_t nMask, void* pFilter, void* pTrace) = nullptr;

static int64_t BenchProbes_TraceRayAgainstList(void* pThis, void* pRay, void* pList, uint32_t nMask, void* pFilter, void* pTrace)
{
	if (!g_bBenchTraces.load(std::memory_order_relaxed))
	{
		if (!g_bBenchProfile.load(std::memory_order_relaxed) || !ParallelMove_InWorkerStep())
			return v_SV_TraceRayAgainstList(pThis, pRay, pList, nMask, pFilter, pTrace);
		const uint64_t nMoveStart = __rdtsc();
		const int64_t r = v_SV_TraceRayAgainstList(pThis, pRay, pList, nMask, pFilter, pTrace);
		BenchProfile_Add(BENCH_MOVETRACE, __rdtsc() - nMoveStart);
		return r;
	}

	const uint64_t nStart = __rdtsc();
	const int64_t r = v_SV_TraceRayAgainstList(pThis, pRay, pList, nMask, pFilter, pTrace);
	BenchTraces_Record(pRay, nMask, pFilter, _ReturnAddress(), __rdtsc() - nStart);
	return r;
}

static int64_t __fastcall BenchProbes_WaitJob(void* a1, void* a2, void* a3, void* a4)
{
	if (!g_bBenchProfile.load(std::memory_order_relaxed) || !ThreadInMainOrServerFrameThread())
		return v_JT_WaitJob(a1, a2, a3, a4);
	const CBenchScope bench(BENCH_JOBWAIT);
	return v_JT_WaitJob(a1, a2, a3, a4);
}

struct BenchSqStackInfo_s
{
	const char* m_pszFunc;
	const char* m_pszSource;
	int         m_nLine;
};

static constexpr ptrdiff_t SQVM_OFF_CALLDEPTH = 0x50;

// Engine stack-info reader: level 0 is the innermost frame; nDepth is the VM's call depth.
static int64_t(*v_SQVM_StackInfos)(void* pVM, int nLevel, BenchSqStackInfo_s* pOut, int nDepth) = nullptr;
static bool(*v_SQVM_ResumeThread)(void* pScriptVM, void** pThread) = nullptr;

// Script-function sampling inside one outer resume: at a native call at least the
// interval after the previous sample, the elapsed time goes to every function on
// the stack (inclusive, once per sample) and to the innermost one (self).
struct BenchSqProfFunc_s
{
	const char* m_pszFunc;
	const char* m_pszSource;
	uint64_t    m_nInclTsc;
	uint64_t    m_nSelfTsc;
	uint32_t    m_nStamp;
};

static constexpr int    BENCH_SQPROF_FUNCS     = 512;
static constexpr int    BENCH_SQPROF_DEPTH     = 48;
static constexpr int    BENCH_SQPROF_ROWS      = 12;
static constexpr double BENCH_SQPROF_REPORT_MS = 4.0;

static BenchSqProfFunc_s s_sqProf[BENCH_SQPROF_FUNCS];
static int      s_nSqProfDropped = 0;
static uint32_t s_nSqProfStamp = 0;
static uint64_t s_nSqProfLastTsc = 0;
static uint64_t s_nSqProfIntervalTsc = 0;
static bool     s_bSqProfReady = false;    // the resume that just ended was sampled
static double   s_flSqProfTscPerUs = 3000.0; // refined from each timed resume

static void BenchSqProf_Begin(const uint64_t nNow)
{
	const float flUs = bench_sqprof_us.GetFloat();
	s_nSqProfIntervalTsc = flUs > 0.f ? static_cast<uint64_t>(flUs * s_flSqProfTscPerUs) : 0;
	if (!s_nSqProfIntervalTsc)
		return;
	memset(s_sqProf, 0, sizeof(s_sqProf));
	s_nSqProfDropped = 0;
	s_nSqProfLastTsc = nNow;
}

static BenchSqProfFunc_s* BenchSqProf_Slot(const char* const pszFunc, const char* const pszSource)
{
	uint32_t h = (static_cast<uint32_t>(reinterpret_cast<uintptr_t>(pszFunc) >> 3) * 2654435761u)
		^ (static_cast<uint32_t>(reinterpret_cast<uintptr_t>(pszSource) >> 3) * 40503u);
	for (int nProbe = 0; nProbe < 32; ++nProbe, ++h)
	{
		BenchSqProfFunc_s& e = s_sqProf[h & (BENCH_SQPROF_FUNCS - 1)];
		if (!e.m_pszFunc)
		{
			e.m_pszFunc = pszFunc;
			e.m_pszSource = pszSource;
			return &e;
		}
		if (e.m_pszFunc == pszFunc && e.m_pszSource == pszSource)
			return &e;
	}
	++s_nSqProfDropped;
	return nullptr;
}

static void BenchSqProf_Sample(void* const pVM, const uint64_t nNow)
{
	if (!s_nSqProfIntervalTsc || nNow - s_nSqProfLastTsc < s_nSqProfIntervalTsc)
		return;
	const uint64_t nDelta = nNow - s_nSqProfLastTsc;
	s_nSqProfLastTsc = nNow;

	const int nVmDepth = *reinterpret_cast<const int*>(reinterpret_cast<const uint8_t*>(pVM) + SQVM_OFF_CALLDEPTH);
	if (nVmDepth <= 0 || nVmDepth > 1024)
		return;

	++s_nSqProfStamp;
	const int nLevels = Min(nVmDepth, BENCH_SQPROF_DEPTH);
	for (int nLevel = 0; nLevel < nLevels; ++nLevel)
	{
		BenchSqStackInfo_s info{};
		if (v_SQVM_StackInfos(pVM, nLevel, &info, nVmDepth) < 0 || !info.m_pszFunc)
			break;
		BenchSqProfFunc_s* const e = BenchSqProf_Slot(info.m_pszFunc, info.m_pszSource);
		if (!e)
			continue;
		if (nLevel == 0)
			e->m_nSelfTsc += nDelta;
		if (e->m_nStamp != s_nSqProfStamp)
		{
			e->m_nStamp = s_nSqProfStamp;
			e->m_nInclTsc += nDelta;
		}
	}
}

static void BenchSqProf_Report(const double flTscPerMs)
{
	if (!s_bSqProfReady || flTscPerMs <= 0.0)
		return;

	int order[BENCH_SQPROF_FUNCS];
	int nOrder = 0;
	for (int i = 0; i < BENCH_SQPROF_FUNCS; ++i)
		if (s_sqProf[i].m_pszFunc && s_sqProf[i].m_nInclTsc)
			order[nOrder++] = i;
	std::sort(order, order + nOrder, [](const int a, const int b) { return s_sqProf[a].m_nInclTsc > s_sqProf[b].m_nInclTsc; });

	Warning(eDLL_T::SERVER, "[BENCH]   script functions (sampled every %.0f us, %d dropped):\n",
		bench_sqprof_us.GetFloat(), s_nSqProfDropped);
	for (int k = 0; k < nOrder && k < BENCH_SQPROF_ROWS; ++k)
	{
		const BenchSqProfFunc_s& e = s_sqProf[order[k]];
		const char* pszFile = e.m_pszSource ? e.m_pszSource : "?";
		if (const char* const pszSlash = strrchr(pszFile, '/'))
			pszFile = pszSlash + 1;
		Warning(eDLL_T::SERVER, "[BENCH]     %6.2f ms incl %6.2f self  %s (%s)\n",
			e.m_nInclTsc / flTscPerMs, e.m_nSelfTsc / flTscPerMs, e.m_pszFunc, pszFile);
	}
}

typedef char(*PFN_SQVM_CallNative)(void* pVM, void* pClosure, int nArgs, unsigned int nStackBase, void* pRetVal,
	uint8_t* pSuspend, char bTypeCheck, int nFlags);
static PFN_SQVM_CallNative v_SQVM_CallNative = nullptr;

static char BenchProbes_CallNative(void* pVM, void* pClosure, int nArgs, unsigned int nStackBase, void* pRetVal,
	uint8_t* pSuspend, char bTypeCheck, int nFlags)
{
	if (!s_bBenchNatives || !pClosure || s_nNativeDepth >= BENCH_NATIVE_MAX_DEPTH || !ThreadInMainOrServerFrameThread())
		return v_SQVM_CallNative(pVM, pClosure, nArgs, nStackBase, pRetVal, pSuspend, bTypeCheck, nFlags);

	const uint64_t nEnter = __rdtsc();

	// Level 0 is the script function making this call; the native's own frame is not pushed yet.
	BenchSqStackInfo_s caller{};
	if (s_bResumeActive && v_SQVM_StackInfos)
	{
		const int nVmDepth = *reinterpret_cast<const int*>(reinterpret_cast<const uint8_t*>(pVM) + SQVM_OFF_CALLDEPTH);
		if (nVmDepth > 0 && nVmDepth <= 1024)
			v_SQVM_StackInfos(pVM, 0, &caller, nVmDepth);

		BenchSqProf_Sample(pVM, nEnter);

		// Bytecode run inside a native (sort comparators, callbacks) stays in that native's self time.
		if (s_nNativeDepth == 0 && nEnter > s_nResumeLastTsc)
			BenchNatives_NoteResume(s_resumeBytecode, -1, nEnter - s_nResumeLastTsc, caller.m_pszFunc, caller.m_pszSource, caller.m_nLine);
	}

	const int nDepth = s_nNativeDepth++;
	s_nNativeChildTsc[nDepth] = 0;
	const uint64_t nStart = __rdtsc();
	const char bResult = v_SQVM_CallNative(pVM, pClosure, nArgs, nStackBase, pRetVal, pSuspend, bTypeCheck, nFlags);
	const uint64_t nIncl = __rdtsc() - nStart;
	s_nNativeDepth = nDepth;

	const uint64_t nChild = s_nNativeChildTsc[nDepth];
	if (nDepth > 0)
		s_nNativeChildTsc[nDepth - 1] += nIncl;
	const uint64_t nSelf = nIncl > nChild ? nIncl - nChild : 0;
	const int nSlot = BenchNatives_Record(pClosure, nSelf, nIncl);
	if (s_bResumeActive)
	{
		if (nSlot >= 0)
			BenchNatives_NoteResume(s_resumeNatives, nSlot, nSelf, caller.m_pszFunc, caller.m_pszSource, caller.m_nLine);
		if (nDepth == 0)
			s_nResumeLastTsc = __rdtsc();
	}
	return bResult;
}

static constexpr int BENCH_SQTHREAD_LOGS_PER_WINDOW = 48;

static void BenchProbes_DescribeFrame(void* const pVM, const int nLevel, const int nDepth, char* const pszOut, const size_t nOut)
{
	BenchSqStackInfo_s info{};
	if (v_SQVM_StackInfos(pVM, nLevel, &info, nDepth) < 0 || !info.m_pszFunc)
	{
		V_strncpy(pszOut, "?", nOut);
		return;
	}
	V_snprintf(pszOut, nOut, "%s (%s:%d)", info.m_pszFunc, info.m_pszSource ? info.m_pszSource : "?", info.m_nLine);
}

static uint64_t BenchProbes_SortResumeTable(BenchResumeTable_s& t)
{
	std::sort(t.m_sites, t.m_sites + t.m_nCount,
		[](const BenchResumeSite_s& a, const BenchResumeSite_s& b) { return a.m_nSelfTsc > b.m_nSelfTsc; });

	uint64_t nTsc = 0;
	for (int i = 0; i < t.m_nCount; ++i)
		nTsc += t.m_sites[i].m_nSelfTsc;
	return nTsc;
}

static void BenchProbes_ReportResumeNatives(const double flTscPerMs, const double flTotalMs)
{
	const double flNativeMs = BenchProbes_SortResumeTable(s_resumeNatives) / flTscPerMs;
	Warning(eDLL_T::SERVER, "[BENCH]   natives %.2f ms at %d call sites (%d untracked), bytecode %.2f ms\n",
		flNativeMs, s_resumeNatives.m_nCount, s_resumeNatives.m_nDropped, Max(flTotalMs - flNativeMs, 0.0));
	for (int i = 0; i < s_resumeNatives.m_nCount && i < 10; ++i)
	{
		const BenchResumeSite_s& r = s_resumeNatives.m_sites[i];
		Warning(eDLL_T::SERVER, "[BENCH]     %-28s %.2f ms x%u  from %s\n",
			s_natives[r.m_nSlot].m_szName, r.m_nSelfTsc / flTscPerMs, r.m_nCalls, r.m_szCaller);
	}

	const double flBytecodeMs = BenchProbes_SortResumeTable(s_resumeBytecode) / flTscPerMs;
	Warning(eDLL_T::SERVER, "[BENCH]   bytecode %.2f ms before the next native, at %d lines (%d untracked)\n",
		flBytecodeMs, s_resumeBytecode.m_nCount, s_resumeBytecode.m_nDropped);
	for (int i = 0; i < s_resumeBytecode.m_nCount && i < 8; ++i)
	{
		const BenchResumeSite_s& r = s_resumeBytecode.m_sites[i];
		Warning(eDLL_T::SERVER, "[BENCH]     bytecode %.2f ms x%u  at %s\n",
			r.m_nSelfTsc / flTscPerMs, r.m_nCalls, r.m_szCaller);
	}
}

// pThread[0] is the thread's own SQVM; it may be released inside the resume, so names are copied first.
static bool BenchProbes_ResumeThreadTimed(void* pScriptVM, void** pThread)
{
	if (s_flSpikeMs > 0.f && v_SQVM_StackInfos && pThread && pThread[0] && ThreadInMainOrServerFrameThread())
	{
		const int nSpikeDepth = *reinterpret_cast<const int*>(reinterpret_cast<const uint8_t*>(pThread[0]) + SQVM_OFF_CALLDEPTH);
		BenchSqStackInfo_s entry{};
		if (nSpikeDepth > 0 && nSpikeDepth <= 1024)
			v_SQVM_StackInfos(pThread[0], nSpikeDepth - 1, &entry, nSpikeDepth);
		BenchSpike_NoteResume(entry.m_pszFunc, entry.m_pszFunc);
	}

	if (!g_bBenchProfile.load(std::memory_order_relaxed) || !v_SQVM_StackInfos
		|| s_nSqThreadLogs >= BENCH_SQTHREAD_LOGS_PER_WINDOW || !ThreadInMainOrServerFrameThread())
		return v_SQVM_ResumeThread(pScriptVM, pThread);

	void* const pVM = pThread ? pThread[0] : nullptr;
	const int nDepth = pVM ? *reinterpret_cast<const int*>(reinterpret_cast<const uint8_t*>(pVM) + SQVM_OFF_CALLDEPTH) : 0;
	if (nDepth <= 0 || nDepth > 1024)
		return v_SQVM_ResumeThread(pScriptVM, pThread);

	char szEntry[160];
	char szWait[160];
	BenchProbes_DescribeFrame(pVM, nDepth - 1, nDepth, szEntry, sizeof(szEntry));
	BenchProbes_DescribeFrame(pVM, 0, nDepth, szWait, sizeof(szWait));

	const bool bOuter = !s_bResumeActive;
	if (bOuter)
	{
		s_bResumeActive = true;
		s_resumeNatives.Reset();
		s_resumeBytecode.Reset();
		s_nResumeLastTsc = __rdtsc();
		BenchSqProf_Begin(s_nResumeLastTsc);
	}

	// Thread cycles exclude time the OS ran something else; wall minus cpu is preemption.
	const HANDLE hSelf = GetCurrentThread();
	ULONG64 nCyc0 = 0, nCyc1 = 0;
	QueryThreadCycleTime(hSelf, &nCyc0);
	const uint64_t nTsc0 = __rdtsc();
	const LONGLONG nQpc0 = BenchProfile_Qpc();
	const bool bResult = v_SQVM_ResumeThread(pScriptVM, pThread);
	const LONGLONG nQpc1 = BenchProfile_Qpc();
	const uint64_t nTsc1 = __rdtsc();
	QueryThreadCycleTime(hSelf, &nCyc1);

	if (bOuter)
	{
		s_bResumeActive = false;
		s_bSqProfReady = s_nSqProfIntervalTsc != 0;
		s_nSqProfIntervalTsc = 0;
	}

	LARGE_INTEGER freq;
	QueryPerformanceFrequency(&freq);
	const double flMs = 1000.0 * static_cast<double>(nQpc1 - nQpc0) / static_cast<double>(freq.QuadPart);
	if (flMs >= 1.0)
		s_flSqProfTscPerUs = static_cast<double>(nTsc1 - nTsc0) / (flMs * 1000.0);
	if (flMs >= bench_sqthread_ms.GetFloat())
	{
		const double flTscPerMs = flMs > 0.0 ? static_cast<double>(nTsc1 - nTsc0) / flMs : 0.0;
		const double flCpuMs = flTscPerMs > 0.0 ? static_cast<double>(nCyc1 - nCyc0) / flTscPerMs : 0.0;
		++s_nSqThreadLogs;
		Warning(eDLL_T::SERVER, "[BENCH] script thread %.2f ms (cpu %.2f) tick %d: %s, resumed at %s\n",
			flMs, flCpuMs, gpGlobals ? gpGlobals->tickCount : -1, szEntry, szWait);
		if (bOuter && (s_resumeNatives.m_nCount > 0 || s_resumeBytecode.m_nCount > 0) && flTscPerMs > 0.0)
			BenchProbes_ReportResumeNatives(flTscPerMs, static_cast<double>(nTsc1 - nTsc0) / flTscPerMs);
		if (bOuter && flMs >= BENCH_SQPROF_REPORT_MS && flTscPerMs > 0.0)
			BenchSqProf_Report(flTscPerMs);
	}
	return bResult;
}

static bool BenchProbes_ResumeThread(void* pScriptVM, void** pThread)
{
	if (!s_bResumeCensus || !v_SQVM_StackInfos || !pThread || !pThread[0] || s_nResumeDepth >= BENCH_RESUME_DEPTH
		|| !ThreadInMainOrServerFrameThread())
		return BenchProbes_ResumeThreadTimed(pScriptVM, pThread);

	void* const pVM = pThread[0];
	const int nDepth = *reinterpret_cast<const int*>(reinterpret_cast<const uint8_t*>(pVM) + SQVM_OFF_CALLDEPTH);
	if (nDepth <= 0 || nDepth > 1024)
		return BenchProbes_ResumeThreadTimed(pScriptVM, pThread);

	BenchSqStackInfo_s entry{}, wait0{}, wait1{};
	v_SQVM_StackInfos(pVM, nDepth - 1, &entry, nDepth);
	v_SQVM_StackInfos(pVM, 0, &wait0, nDepth);
	if (nDepth > 1)
		v_SQVM_StackInfos(pVM, 1, &wait1, nDepth);

	const int nLevel = s_nResumeDepth++;
	s_nResumeChildTsc[nLevel] = 0;
	const uint64_t nStart = __rdtsc();
	const bool bResult = BenchProbes_ResumeThreadTimed(pScriptVM, pThread);
	const uint64_t nIncl = __rdtsc() - nStart;
	s_nResumeDepth = nLevel;
	if (nLevel > 0)
		s_nResumeChildTsc[nLevel - 1] += nIncl;

	const uint64_t nChild = s_nResumeChildTsc[nLevel];
	BenchResumes_Record(entry.m_pszFunc, wait0.m_pszFunc, wait0.m_pszSource, wait0.m_nLine,
		nDepth > 1 ? wait1.m_pszFunc : nullptr, nDepth > 1 ? wait1.m_pszSource : nullptr, nDepth > 1 ? wait1.m_nLine : 0,
		nIncl > nChild ? nIncl - nChild : 0);
	return bResult;
}

static int64_t BenchProbes_PackEntities(void* pSnapshot, void* pPackInfo)
{
	const CBenchScope bench(BENCH_PACK);
	return v_SV_PackEntities(pSnapshot, pPackInfo);
}

static int64_t BenchProbes_PackJobItem(int nItem)
{
	if (g_bBenchProfile.load(std::memory_order_relaxed))
		BenchProbes_NoteThread();
	const CBenchScope bench(BENCH_PACKITEM);
	return v_SV_PackJobItem(nItem);
}

static int64_t BenchProbes_DispatchSends(int nClients, void* a2, void* a3)
{
	const CBenchScope bench(BENCH_SENDJOBS);
	return v_SV_DispatchSends(nClients, a2, a3);
}

//-----------------------------------------------------------------------------
// Think probes
//-----------------------------------------------------------------------------
static uint32_t(*v_SV_EntitySimulate)(void* pEnt) = nullptr;
static char(*v_SV_EntityRunThink)(void* pEnt, int nMode) = nullptr;
static float(*v_SV_PhysicsToss)(void* pEnt, float flDt, void* pScratch) = nullptr;
static int64_t(*v_SV_RunHumanPlayers)(char bSimulating, float flCurTime) = nullptr;
static int64_t(*v_SV_LagCompStart)(int64_t a1, int64_t a2, int a3, void* a4, void* a5, int64_t a6, float a7, float a8) = nullptr;
static int64_t(*v_SV_LagCompFinish)(void) = nullptr;
static int64_t(*v_SV_RepelFromPlayers)(void* pPlayer, float* pVecWish) = nullptr;

// Player simulations (commands, fibers) are reported on their own.
static bool BenchEnts_Timed(void)
{
	return g_bBenchProfile.load(std::memory_order_relaxed) && t_nBenchEntDepth == 0 && g_nBenchCmdDepth == 0
		&& !g_pBenchParkedTsc && !ParallelMove_InWorkerStep() && ThreadInMainOrServerFrameThread();
}

static uint32_t BenchProbes_EntitySimulate(void* pEnt)
{
	if (!pEnt || !BenchEnts_Timed())
		return v_SV_EntitySimulate(pEnt);

	++t_nBenchEntDepth;
	const uint64_t nStart = __rdtsc();
	const uint32_t r = v_SV_EntitySimulate(pEnt);
	const uint64_t nTsc = __rdtsc() - nStart;
	--t_nBenchEntDepth;
	BenchProfile_Add(BENCH_ENTSIM, nTsc);
	BenchEnts_Record(pEnt, nTsc);
	return r;
}

static char BenchProbes_EntityRunThink(void* pEnt, int nMode)
{
	if (!pEnt || !BenchEnts_Timed())
		return v_SV_EntityRunThink(pEnt, nMode);

	++t_nBenchEntDepth;
	const uint64_t nStart = __rdtsc();
	const char r = v_SV_EntityRunThink(pEnt, nMode);
	const uint64_t nTsc = __rdtsc() - nStart;
	--t_nBenchEntDepth;
	BenchProfile_Add(BENCH_ENTSIM, nTsc);
	BenchEnts_Record(pEnt, nTsc);
	return r;
}

static thread_local int t_nBenchTossDepth = 0;

static float BenchProbes_PhysicsToss(void* pEnt, float flDt, void* pScratch)
{
	const CBenchScope bench(BENCH_TOSS);
	// A zero-length move returns a clear trace; the think ran first in the stock toss too.
	if (Physics_TossAtRest(pEnt))
		return v_SV_EntityRunThink(pEnt, 0) ? 1.0f : 0.0f;

	++t_nBenchTossDepth;
	const float r = v_SV_PhysicsToss(pEnt, flDt, pScratch);
	--t_nBenchTossDepth;
	return r;
}

static void(*v_SV_TossSweep)(void* pEnt, const float* pStart, const float* pEnd, void* pTrace) = nullptr;

static void BenchProbes_TossSweep(void* pEnt, const float* pStart, const float* pEnd, void* pTrace)
{
	if (!t_nBenchTossDepth)
		return v_SV_TossSweep(pEnt, pStart, pEnd, pTrace);
	const CBenchScope bench(BENCH_TOSSSWEEP);
	v_SV_TossSweep(pEnt, pStart, pEnd, pTrace);
}

static int64_t BenchProbes_RunHumanPlayers(char bSimulating, float flCurTime)
{
	int64_t r;
	{
		const CBenchScope bench(BENCH_PLAYERLOOP);
		r = v_SV_RunHumanPlayers(bSimulating, flCurTime);
	}
	ParallelPostThink_AfterPlayerLoop(flCurTime);
	return r;
}

static int64_t BenchProbes_LagCompStart(int64_t a1, int64_t a2, int a3, void* a4, void* a5, int64_t a6, float a7, float a8)
{
	const CBenchScope bench(BENCH_LAGSTART);
	const int64_t r = v_SV_LagCompStart(a1, a2, a3, a4, a5, a6, a7, a8);
	MeleeLunge_OnLagCompStarted();
	return r;
}

static int64_t BenchProbes_LagCompFinish(void)
{
	if (MeleeLunge_HoldLagCompFinish())
		return 0;

	int64_t r;
	{
		const CBenchScope bench(BENCH_LAGFINISH);
		r = v_SV_LagCompFinish();
	}
	MeleeLunge_OnLagCompFinished();
	return r;
}

static int64_t BenchProbes_RepelFromPlayers(void* pPlayer, float* pVecWish)
{
	const CBenchScope bench(BENCH_REPEL);
	return v_SV_RepelFromPlayers(pPlayer, pVecWish);
}

void VBenchProbes::GetAdr(void) const
{
	LogFunAdr("SV_PackEntities", v_SV_PackEntities);
	LogFunAdr("SV_PackJobItem", v_SV_PackJobItem);
	LogFunAdr("SV_DispatchSends", v_SV_DispatchSends);
	LogFunAdr("SV_ScriptThreadsFrame", v_SV_ScriptThreadsFrame);
	LogFunAdr("SV_LagCompRecord", v_SV_LagCompRecord);
	LogFunAdr("SV_EntityScriptInstances", v_SV_EntityScriptInstances);
	LogFunAdr("JT_WaitJob", v_JT_WaitJob);
	LogFunAdr("SV_TraceRayAgainstList", v_SV_TraceRayAgainstList);
	LogFunAdr("SQVM_ResumeThread", v_SQVM_ResumeThread);
	LogFunAdr("SQVM_StackInfos", v_SQVM_StackInfos);
	LogFunAdr("SQVM_CallNative", v_SQVM_CallNative);
	LogFunAdr("SV_EntitySimulate", v_SV_EntitySimulate);
	LogFunAdr("SV_EntityRunThink", v_SV_EntityRunThink);
	LogFunAdr("SV_PhysicsToss", v_SV_PhysicsToss);
	LogFunAdr("SV_RunHumanPlayers", v_SV_RunHumanPlayers);
	LogFunAdr("SV_LagCompStart", v_SV_LagCompStart);
	LogFunAdr("SV_LagCompFinish", v_SV_LagCompFinish);
	LogFunAdr("SV_RepelFromPlayers", v_SV_RepelFromPlayers);
}

void VBenchProbes::GetFun(void) const
{
	Module_FindPattern(g_GameDll, "40 53 55 56 57 41 56 48 83 EC 50 33 DB 48 8B FA 4C 8B F1 48 39 5A 10 0F 84")
		.GetPtr(v_SV_PackEntities);
	Module_FindPattern(g_GameDll, "48 89 5C 24 18 55 56 57 41 54 41 55 41 56 41 57 48 8D AC 24 70 D8 FF FF B8 90 28 00 00 E8")
		.GetPtr(v_SV_PackJobItem);
	Module_FindPattern(g_GameDll, "48 89 54 24 10 53 55 56 41 56 41 57 48 83 EC 50 65 48 8B 04 25 58 00 00 00 45 33 FF 48 63 D9")
		.GetPtr(v_SV_DispatchSends);

	Module_FindPattern(g_GameDll, "48 83 EC 48 48 83 3D ?? ?? ?? ?? 00 0F 84 ?? ?? ?? ?? 80 3D ?? ?? ?? ?? 00 0F 85 ?? ?? ?? ?? 83")
		.GetPtr(v_SV_ScriptThreadsFrame);
	Module_FindPattern(g_GameDll, "48 89 4C 24 08 55 48 8D 6C 24 A9 48 81 EC E0 00")
		.GetPtr(v_SV_LagCompRecord);
	Module_FindPattern(g_GameDll, "48 81 EC 88 00 00 00 80 3D ?? ?? ?? ?? 00 0F 84 ?? ?? ?? ?? 8B 0D ?? ?? ?? ?? 0F 29 74 24 50 C6")
		.GetPtr(v_SV_EntityScriptInstances);
	Module_FindPattern(g_GameDll, "48 89 6C 24 10 48 89 74 24 18 48 89 7C 24 20 41 56 48 83 EC 30 8B F9 49 8B E8 8B F1 4C 8D 05")
		.GetPtr(v_JT_WaitJob);
	Module_FindPattern(g_GameDll, "40 55 53 57 41 54 41 57 48 8D AC 24 10 E4 FF FF B8 F0 1C 00 00 E8")
		.GetPtr(v_SV_TraceRayAgainstList);
	Module_FindPattern(g_GameDll, "40 53 41 57 48 83 EC 48 80 7A 49 00 48 8B DA 4C 8B F9 74 0A 32 C0")
		.GetPtr(v_SQVM_ResumeThread);
	Module_FindPattern(g_GameDll, "33 C0 44 2B CA 49 89 00 49 89 40 08 49 89 40 10 49 63 C1 48 8D 14 C0 48 8B 41 48 81 7C D0 D8 00 20 00 08")
		.GetPtr(v_SQVM_StackInfos);
	Module_FindPattern(g_GameDll, "48 89 5C 24 18 55 56 57 41 56 41 57 48 83 EC 40 33 FF 41 8B E9 45 8B F8 4C 8B F2 48 8B D9 40 38 BC 24 A0 00 00 00")
		.GetPtr(v_SQVM_CallNative);
	if (!v_SQVM_CallNative)
		Warning(eDLL_T::SERVER, "[BENCH] script native probe unresolved\n");

	// Base entity simulate: movetype switch, toss at movetypes 4-6.
	Module_FindPattern(g_GameDll, "40 53 48 81 EC E0 01 00 00 0F B6 15 ?? ?? ?? ?? 48 8B D9 8B 89 30 02 00 00 8B C1 C1 E8 1F 3A C2")
		.GetPtr(v_SV_EntitySimulate);
	Module_FindPattern(g_GameDll, "48 89 5C 24 20 55 48 83 EC 30 8B 81 30 02 00 00 8B EA C1 E8 16 48 8B D9 A8 01 B0 01 0F 85")
		.GetPtr(v_SV_EntityRunThink);
	Module_FindPattern(g_GameDll, "40 55 53 57 48 8D AC 24 20 FE FF FF 48 81 EC E0 02 00 00 0F 29 B4 24 C0 02 00 00 33 D2 0F 28 F1")
		.GetPtr(v_SV_PhysicsToss);
	// Entity move sweep (entity, start, end, trace) the toss step's push calls.
	Module_FindPattern(g_GameDll, "48 89 5C 24 20 48 89 54 24 10 56 57 41 54 41 55 41 57 48 81 EC C0 02 00 00 48 8B 01 4D 8B F9 4D 8B E8 48 8B DA 48 8B F9 FF 90 D0 05 00 00")
		.GetPtr(v_SV_TossSweep);
	Module_FindPattern(g_GameDll, "40 53 41 56 48 81 EC 68 04 00 00 44 0F B6 F1 0F 29 BC 24 40 04 00 00 48 8B 0D")
		.GetPtr(v_SV_RunHumanPlayers);
	Module_FindPattern(g_GameDll, "48 8B C4 4C 89 48 20 44 89 40 18 48 89 50 10 48 89 48 08 57 41 55 48 81 EC A8 00 00 00")
		.GetPtr(v_SV_LagCompStart);
	Module_FindPattern(g_GameDll, "48 83 EC 38 48 89 5C 24 40 48 8B 1D ?? ?? ?? ?? 48 C7 05 ?? ?? ?? ?? FF FF FF FF 48 85 DB")
		.GetPtr(v_SV_LagCompFinish);
	// Walks every player per movement step; the per-pair visitor is owned by VRepelRealmGate.
	Module_FindPattern(g_GameDll, "48 89 5C 24 08 57 48 83 EC 70 44 8B 05 ?? ?? ?? ?? 48 8B D9 48 8B 81 08 5F 00 00 48 8B FA 41 8B 0C 00 F7 C1 F9 FF FF FF")
		.GetPtr(v_SV_RepelFromPlayers);
	if (!v_SV_RepelFromPlayers)
		Warning(eDLL_T::SERVER, "[BENCH] repel probe unresolved\n");

	if (!v_SV_EntitySimulate || !v_SV_EntityRunThink || !v_SV_PhysicsToss || !v_SV_RunHumanPlayers
		|| !v_SV_LagCompStart || !v_SV_LagCompFinish)
		Warning(eDLL_T::SERVER, "[BENCH] think probes unresolved (simulate %p think %p toss %p players %p lag comp %p/%p)\n",
			v_SV_EntitySimulate, v_SV_EntityRunThink, v_SV_PhysicsToss, v_SV_RunHumanPlayers,
			v_SV_LagCompStart, v_SV_LagCompFinish);

	if (!v_SV_PackEntities || !v_SV_PackJobItem || !v_SV_DispatchSends)
		Warning(eDLL_T::SERVER, "[BENCH] snapshot probes unresolved (pack %p item %p sends %p)\n",
			v_SV_PackEntities, v_SV_PackJobItem, v_SV_DispatchSends);
	if (!v_SV_ScriptThreadsFrame || !v_SV_LagCompRecord || !v_SV_EntityScriptInstances || !v_JT_WaitJob)
		Warning(eDLL_T::SERVER, "[BENCH] frame probes unresolved (script threads %p lag comp %p ent scripts %p job wait %p)\n",
			v_SV_ScriptThreadsFrame, v_SV_LagCompRecord, v_SV_EntityScriptInstances, v_JT_WaitJob);
	if (!v_SQVM_ResumeThread || !v_SQVM_StackInfos)
		Warning(eDLL_T::SERVER, "[BENCH] script thread probe unresolved (resume %p stackinfos %p)\n",
			v_SQVM_ResumeThread, v_SQVM_StackInfos);
}

void VBenchProbes::Detour(const bool bAttach) const
{
	if (v_SV_PackEntities)
		DetourSetup(&v_SV_PackEntities, &BenchProbes_PackEntities, bAttach);
	if (v_SV_PackJobItem)
		DetourSetup(&v_SV_PackJobItem, &BenchProbes_PackJobItem, bAttach);
	if (v_SV_DispatchSends)
		DetourSetup(&v_SV_DispatchSends, &BenchProbes_DispatchSends, bAttach);
	if (v_SV_ScriptThreadsFrame)
		DetourSetup(&v_SV_ScriptThreadsFrame, &BenchProbes_ScriptThreadsFrame, bAttach);
	if (v_SV_LagCompRecord)
		DetourSetup(&v_SV_LagCompRecord, &BenchProbes_LagCompRecord, bAttach);
	if (v_SV_EntityScriptInstances)
		DetourSetup(&v_SV_EntityScriptInstances, &BenchProbes_EntityScriptInstances, bAttach);
	if (v_JT_WaitJob)
		DetourSetup(&v_JT_WaitJob, &BenchProbes_WaitJob, bAttach);
	if (v_SV_TraceRayAgainstList)
		DetourSetup(&v_SV_TraceRayAgainstList, &BenchProbes_TraceRayAgainstList, bAttach);
	if (v_SQVM_ResumeThread && v_SQVM_StackInfos)
		DetourSetup(&v_SQVM_ResumeThread, &BenchProbes_ResumeThread, bAttach);
	if (v_SQVM_CallNative)
		DetourSetup(&v_SQVM_CallNative, &BenchProbes_CallNative, bAttach);
	if (v_SV_EntitySimulate)
		DetourSetup(&v_SV_EntitySimulate, &BenchProbes_EntitySimulate, bAttach);
	if (v_SV_EntityRunThink)
		DetourSetup(&v_SV_EntityRunThink, &BenchProbes_EntityRunThink, bAttach);
	if (v_SV_PhysicsToss)
		DetourSetup(&v_SV_PhysicsToss, &BenchProbes_PhysicsToss, bAttach);
	if (v_SV_TossSweep)
		DetourSetup(&v_SV_TossSweep, &BenchProbes_TossSweep, bAttach);
	if (v_SV_RunHumanPlayers)
		DetourSetup(&v_SV_RunHumanPlayers, &BenchProbes_RunHumanPlayers, bAttach);
	if (v_SV_LagCompStart)
		DetourSetup(&v_SV_LagCompStart, &BenchProbes_LagCompStart, bAttach);
	if (v_SV_LagCompFinish)
		DetourSetup(&v_SV_LagCompFinish, &BenchProbes_LagCompFinish, bAttach);
	if (v_SV_RepelFromPlayers)
		DetourSetup(&v_SV_RepelFromPlayers, &BenchProbes_RepelFromPlayers, bAttach);
}

//-----------------------------------------------------------------------------
// bench_players
//-----------------------------------------------------------------------------
static bool s_bBenchArmed = false;
static bool s_bBenchFire = true;
static int  s_nBenchArmTick = 0;

// Next live player after nSlot, so every bot has someone to track and shoot.
static int BenchPlayers_NextTarget(const int nSlot)
{
	if (!g_pServer)
		return -1;

	const int nMax = Min(g_pServer->GetMaxClients(), static_cast<int>(MAX_PLAYERS));
	for (int k = 1; k < nMax; ++k)
	{
		const int i = (nSlot + k) % nMax;
		const CClient* const pClient = g_pServer->GetClient(i);
		if (!pClient || !pClient->IsActive())
			continue;
		const CPlayer* const pPlayer = UTIL_PlayerByIndex(pClient->GetHandle());
		if (pPlayer && pPlayer->GetLifeState() == 0)
			return pClient->GetHandle();
	}
	return -1;
}

void BenchPlayers_Frame(void)
{
	if (!s_bBenchArmed || !g_pServer || !gpGlobals)
		return;

	// Spawned and respawned bots are armed within a quarter second.
	const int nPeriod = Max(1, static_cast<int>(0.25f / Max(TICK_INTERVAL, 0.001f)));
	if (gpGlobals->tickCount - s_nBenchArmTick < nPeriod)
		return;
	s_nBenchArmTick = gpGlobals->tickCount;

	const int nMax = Min(g_pServer->GetMaxClients(), static_cast<int>(MAX_PLAYERS));
	for (int i = 0; i < nMax; ++i)
	{
		const CClient* const pClient = g_pServer->GetClient(i);
		if (!pClient || !pClient->IsActive() || !pClient->IsFakeClient())
			continue;

		CPlayer* const pPlayer = UTIL_PlayerByIndex(pClient->GetHandle());
		if (!pPlayer || pPlayer->GetLifeState() != 0 || BotCmd_IsProgrammed(pPlayer))
			continue;

		BotCmd_BenchArm(pPlayer, BenchPlayers_NextTarget(i), s_bBenchFire);
	}
}

static void BenchPlayers_Disarm(void)
{
	s_bBenchArmed = false;
	if (!g_pServer)
		return;

	const int nMax = Min(g_pServer->GetMaxClients(), static_cast<int>(MAX_PLAYERS));
	for (int i = 0; i < nMax; ++i)
	{
		const CClient* const pClient = g_pServer->GetClient(i);
		if (!pClient || !pClient->IsActive() || !pClient->IsFakeClient())
			continue;
		if (CPlayer* const pPlayer = UTIL_PlayerByIndex(pClient->GetHandle()))
			BotCmd_BenchDisarm(pPlayer);
	}
}

void BenchPlayers_LevelShutdown(void)
{
	s_bBenchArmed = false;
}

static void CC_BenchPlayers_f(const CCommand& args)
{
	if (!g_pServer || !g_pServer->IsActive())
	{
		Warning(eDLL_T::SERVER, "bench_players: no active server\n");
		return;
	}

	const int nWant = (args.ArgC() >= 2) ? atoi(args.Arg(1)) : 0;
	if (nWant <= 0)
	{
		BenchPlayers_Disarm();
		bench_profile.SetValue(0);
		Msg(eDLL_T::SERVER, "[BENCH] bench_players off: bots idle, census off\n");
		return;
	}

	// Re-arm bots already running a program so a new fire setting reaches them.
	BenchPlayers_Disarm();
	s_bBenchFire = (args.ArgC() >= 3) ? atoi(args.Arg(2)) != 0 : true;

	int nHumans = 0, nBots = 0;
	BenchProfile_Recipients(&nHumans, &nBots);
	const int nRoom = g_pServer->GetMaxClients() - (nHumans + nBots);
	const int nSpawn = Min(nWant - (nHumans + nBots), nRoom);

	if (nSpawn > 0)
	{
		char szCode[32];
		V_snprintf(szCode, sizeof(szCode), "SpawnBots(%d)", nSpawn);
		Script_Execute(szCode, SQCONTEXT::SERVER);
	}
	if (nWant - (nHumans + nBots) > nRoom)
		Warning(eDLL_T::SERVER, "[BENCH] maxplayers %d caps the bench at %d players\n",
			g_pServer->GetMaxClients(), g_pServer->GetMaxClients());

	s_bBenchArmed = true;
	s_nBenchArmTick = -INT_MAX / 2;
	bench_profile.SetValue(1);
	Msg(eDLL_T::SERVER, "[BENCH] bench_players %d: spawning %d bot(s), arming every bot (strafe, track, fire=%d); "
		"[BENCH] reports every %.1fs\n", nWant, Max(nSpawn, 0), s_bBenchFire ? 1 : 0, bench_report_sec.GetFloat());
}

static ConCommand bench_players("bench_players", CC_BenchPlayers_f,
	"Load test: fill the server to <count> players with bots that strafe, track and shoot, and turn on "
	"the [BENCH] census. Usage: bench_players <count> [fire 0/1]; bench_players 0 stops.",
	FCVAR_DEVELOPMENTONLY | FCVAR_GAMEDLL | FCVAR_SERVER_FRAME_THREAD);
