#if defined(CLIENT_DLL)
#include "core/stdafx.h"
#include "sys_engine.h"

CEngine* g_pEngine = nullptr;
IEngine::QuitState_t* gsm_Quitting = nullptr;
#else // !CLIENT_DLL
#include "core/stdafx.h"
#include "tier1/cvar.h"
#include "sys_engine.h"
#include "host.h"
#include "engine/server/server.h"
#include "engine/tick_budget.h"
#include "engine/server/netmode.h"
#include "engine/server/snapshot_send.h" // Bridge_SnapSyncSendActive
#include "engine/server/server_bench.h"
#include "engine/server/stall_watchdog.h"
#include "engine/cmd.h"
#include "engine/host_state.h"
#include "game/server/game_globals.h"
#include <atomic>

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <timeapi.h>

// Older SDK headers may lack the Win11 22H2+ timer-resolution throttle flag.
#ifndef PROCESS_POWER_THROTTLING_IGNORE_TIMER_RESOLUTION
#define PROCESS_POWER_THROTTLING_IGNORE_TIMER_RESOLUTION 0x4
#endif

///////////////////////////////////////////////////////////////////////////////
CEngine* g_pEngine = nullptr;
IEngine::QuitState_t* gsm_Quitting = nullptr;

static ConVar server_fps_clampToTicks("server_fps_clampToTicks", "1", FCVAR_RELEASE, "Clamp the server FPS to TIME_TO_TICKS( 1.0f ); minimizes oversampling to reduce CPU usage.", "bool");

static ConVar server_unthrottle("server_unthrottle", "1", FCVAR_RELEASE,
	"Opt the server process out of Windows background power/timer throttling. Win11 ignores the engine's "
	"timeBeginPeriod(1) while the process is backgrounded/occluded, quantizing CEngine::Frame's Sleep(1) "
	"tick wait to 15.625ms steps (50ms tick -> 4 sleeps = 62.5ms = 16Hz).", "bool");

static ConVar server_priority_class("server_priority_class", "-1", FCVAR_RELEASE,
	"Process priority class: -1 = auto (high in the 120 Hz netmode, else normal), 0 = normal, 1 = above normal, "
	"2 = high. At normal a foreground process on the same box (a local client) can hold the frame thread off "
	"the CPU for ~100 ms, which the 120 Hz tick catches up as a multi-tick frame.",
	true, -1.f, true, 2.f);

static void ApplyServerPriorityClass(void)
{
	static int s_nApplied = -2;
	int nWant = server_priority_class.GetInt();
	if (nWant < 0)
		nWant = NetMode_Overhauled() ? 2 : 0;
	if (nWant == s_nApplied)
		return;
	s_nApplied = nWant;

	static const DWORD s_classes[] = { NORMAL_PRIORITY_CLASS, ABOVE_NORMAL_PRIORITY_CLASS, HIGH_PRIORITY_CLASS };
	if (!SetPriorityClass(GetCurrentProcess(), s_classes[nWant]))
		Warning(eDLL_T::SERVER, "[PRIORITY] SetPriorityClass(%d) failed (%lu)\n", nWant, GetLastError());
	else
		Msg(eDLL_T::SERVER, "[PRIORITY] process priority class %d\n", nWant);
}

static ConVar server_frame_thread_priority("server_frame_thread_priority", "0", FCVAR_RELEASE,
	"Frame thread priority within the process class: 0 = normal, 1 = above normal, 2 = highest. The job "
	"workers share the class at normal, so above them the pacer's wake does not wait for a worker's quantum.",
	true, 0.f, true, 2.f);

// Called on the frame thread.
static void ApplyFrameThreadPriority(void)
{
	static int s_nApplied = -1;
	const int nWant = server_frame_thread_priority.GetInt();
	if (nWant == s_nApplied)
		return;
	s_nApplied = nWant;

	static const int s_levels[] = { THREAD_PRIORITY_NORMAL, THREAD_PRIORITY_ABOVE_NORMAL, THREAD_PRIORITY_HIGHEST };
	if (!SetThreadPriority(GetCurrentThread(), s_levels[nWant]))
		Warning(eDLL_T::SERVER, "[PRIORITY] frame thread priority %d failed (%lu)\n", nWant, GetLastError());
	else
		Msg(eDLL_T::SERVER, "[PRIORITY] frame thread priority %d\n", nWant);
}

static ConVar server_long_map_hours("server_long_map_hours", "6", FCVAR_RELEASE,
	"Server time is a float that resets only on a level change: about 1 ms resolution at 2.3 h and a whole "
	"120 Hz tick at 18 h on one map. Past this many hours the map reloads once no human is connected, "
	"with a warning every 10 minutes until then. 0 = off.", true, 0.f, true, 48.f);

static void CheckLongMap(void)
{
	const float flHours = server_long_map_hours.GetFloat();
	if (flHours <= 0.f || !g_pServer || !gpGlobals || !g_pHostState || !g_pHostState->IsRunning())
		return;

	static double s_flNextCheck = 0.0;
	const double flNow = Plat_FloatTime();
	if (flNow < s_flNextCheck)
		return;
	s_flNextCheck = flNow + 60.0;

	const float flCurTime = gpGlobals->curTime;
	if (flCurTime < flHours * 3600.f)
		return;

	const int nHumans = g_pServer->GetNumHumanPlayers();
	if (nHumans > 0)
	{
		static double s_flNextWarn = 0.0;
		if (flNow >= s_flNextWarn)
		{
			s_flNextWarn = flNow + 600.0;
			Warning(eDLL_T::SERVER, "[LONG-MAP] '%s' has run %.1f h (server time %.0f s); reloading once the %d human(s) leave\n",
				g_pHostState->m_levelName, flCurTime / 3600.f, flCurTime, nHumans);
		}
		return;
	}

	Warning(eDLL_T::SERVER, "[LONG-MAP] '%s' has run %.1f h with no humans connected -- reloading it to reset server time\n",
		g_pHostState->m_levelName, flCurTime / 3600.f);
	char szCmd[MAX_MAP_NAME_HOST + 16];
	V_snprintf(szCmd, sizeof(szCmd), "changelevel %s\n", g_pHostState->m_levelName);
	Cbuf_AddText(Cbuf_GetCurrentPlayer(), szCmd, cmd_source_t::kCommandSrcCode);
	s_flNextCheck = flNow + 600.0;
}

static ConVar server_tick_budget("server_tick_budget", "0", FCVAR_RELEASE,
	"Ticks per [TICK-BUDGET] report (0 = off, 100 = every 5s at tick rate 20). Reports the "
	"per-tick PERIOD distribution and the snapshot-send share of it. A 5s average can sit at "
	"19.8 fps while a third of the ticks miss their deadline, which is what players feel.",
	true, 0.f, true, 2000.f);

static std::atomic<long long> s_tbLastScmUs{ 0 };
static std::atomic<long long> s_tbLastWaitUs{ 0 };
static std::atomic<int>       s_tbLastRecipients{ 0 };

bool TickBudget_Armed(void)
{
	return server_tick_budget.GetInt() > 0;
}

void TickBudget_ReportScm(long long scmUs, long long waitUs, int recipients)
{
	s_tbLastScmUs.store(scmUs, std::memory_order_relaxed);
	s_tbLastWaitUs.store(waitUs, std::memory_order_relaxed);
	s_tbLastRecipients.store(recipients, std::memory_order_relaxed);
}

// Work: 0.1ms buckets 0..25.6ms. Period: 0.1ms buckets 0..102.3ms (a 20 Hz period
// is 50ms). The last bucket of each is the overflow tail.
static constexpr int TB_BUCKETS = 257;
static constexpr int TB_PERIOD_BUCKETS = 1024;
static constexpr long long TB_PERIOD_BUCKET_US = 100;

static int TickBudget_Percentile(const unsigned short* hist, const int nBuckets, int total, int pct)
{
	const int want = (total * pct + 99) / 100;
	int seen = 0;

	for (int i = 0; i < nBuckets; ++i)
	{
		seen += hist[i];
		if (seen >= want)
			return i;
	}
	return nBuckets - 1;
}

//-----------------------------------------------------------------------------
// Purpose: census the interval between consecutive simulation ticks. Unlike the
// tick-rate monitor this keeps the distribution, so a tick period that is fine
// on average but spikes past the 50ms deadline is visible instead of averaged
// away -- the failure mode that scales with player count.
//-----------------------------------------------------------------------------
// Work time (inside CEngine::Frame) in 0.1ms buckets 0..25.6ms.
static constexpr long long TB_WORK_BUCKET_US = 100;

static long long TickBudget_FileTime100ns(const FILETIME& ft)
{
	return (static_cast<long long>(ft.dwHighDateTime) << 32) | ft.dwLowDateTime;
}

struct TickBudgetCpu_t
{
	long long m_nWallQpc;
	long long m_nProcKernel; // 100ns
	long long m_nProcUser;
	long long m_nMainCpu;
};

static void TickBudget_SampleCpu(TickBudgetCpu_t& out)
{
	LARGE_INTEGER qpc;
	QueryPerformanceCounter(&qpc);
	out.m_nWallQpc = qpc.QuadPart;

	FILETIME c, e, k, u;
	out.m_nProcKernel = out.m_nProcUser = out.m_nMainCpu = 0;
	if (GetProcessTimes(GetCurrentProcess(), &c, &e, &k, &u))
	{
		out.m_nProcKernel = TickBudget_FileTime100ns(k);
		out.m_nProcUser = TickBudget_FileTime100ns(u);
	}
	// Called on the engine frame thread.
	if (GetThreadTimes(GetCurrentThread(), &c, &e, &k, &u))
		out.m_nMainCpu = TickBudget_FileTime100ns(k) + TickBudget_FileTime100ns(u);
}

//-----------------------------------------------------------------------------
// Purpose: per-human outgoing load. Bridge clients never feed the incoming
// flow, so the netchan's averages (loss, latency) are dead; send totals are
// live and RTT comes from the bridge's own report. A client whose rate sits
// near net_fullyConnectedDataRate is being choked.
//-----------------------------------------------------------------------------
static void TickBudget_ReportNet(void)
{
	static int64_t s_prevBytes[MAX_PLAYERS] = {};
	static int64_t s_prevPkts[MAX_PLAYERS] = {};
	static double s_prevTime = 0.0;

	if (!g_pServer)
		return;

	const double flNow = Plat_FloatTime();
	const double flSpan = flNow - s_prevTime;
	const bool bHaveSpan = s_prevTime > 0.0 && flSpan > 0.1;
	s_prevTime = flNow;

	static ConVar* s_pRate = nullptr;
	if (!s_pRate)
		s_pRate = g_pCVar->FindVar("net_fullyConnectedDataRate");
	const float flRateKB = s_pRate ? s_pRate->GetFloat() / 1024.f : 0.f;

	int nHumans = 0, nNearRate = 0;
	float flOutSum = 0.f, flOutMax = 0.f, flPktSum = 0.f, flRttSum = 0.f, flRttMax = 0.f;
	int nRtt = 0;

	for (int i = 0; i < g_pServer->GetMaxClients() && i < MAX_PLAYERS; ++i)
	{
		const CClient* const pClient = g_pServer->GetClient(i);
		const CNetChan* const pChan = (pClient && pClient->IsHumanPlayer()) ? pClient->GetNetChan() : nullptr;
		if (!pChan)
		{
			s_prevBytes[i] = s_prevPkts[i] = 0;
			continue;
		}

		const int64_t nBytes = pChan->GetTotalData(FLOW_OUTGOING);
		const int64_t nPkts = pChan->GetTotalPackets(FLOW_OUTGOING);
		const bool bValid = bHaveSpan && s_prevBytes[i] > 0 && nBytes >= s_prevBytes[i];
		const float flOut = bValid ? static_cast<float>((nBytes - s_prevBytes[i]) / flSpan / 1024.0) : 0.f;
		const float flPkts = bValid ? static_cast<float>((nPkts - s_prevPkts[i]) / flSpan) : 0.f;
		s_prevBytes[i] = nBytes;
		s_prevPkts[i] = nPkts;

		++nHumans;
		flOutSum += flOut;
		flOutMax = Max(flOutMax, flOut);
		flPktSum += flPkts;
		if (flRateKB > 0.f && flOut > flRateKB * 0.9f)
			++nNearRate;

		const CClientExtended* const pExt = g_pServer->GetClientExtended(i);
		if (pExt && pExt->HasBridgeRttReport())
		{
			const float flRtt = pExt->GetBridgeRtt() * 1000.f;
			flRttSum += flRtt;
			flRttMax = Max(flRttMax, flRtt);
			++nRtt;
		}
	}

	if (!nHumans)
		return;

	Warning(eDLL_T::SERVER,
		"[TICK-NET] %d human(s) | out avg=%.1f max=%.1f total=%.1f KB/s (rate %.0f, %d near it) | "
		"pkts/s avg=%.0f | rtt avg=%.0f max=%.0f ms\n",
		nHumans, flOutSum / nHumans, flOutMax, flOutSum, flRateKB, nNearRate,
		flPktSum / nHumans, nRtt ? flRttSum / nRtt : 0.f, flRttMax);
}

static void MonitorTickBudget(const long long workUs)
{
	static unsigned short s_hist[TB_PERIOD_BUCKETS] = {};
	static unsigned short s_workHist[TB_BUCKETS] = {};
	static long long s_workSumUs = 0, s_workMaxUs = 0;
	static long long s_prevQpc = 0;
	static long long s_sumUs = 0, s_maxUs = 0;
	static long long s_scmSumUs = 0, s_scmMaxUs = 0, s_waitSumUs = 0;
	static int s_count = 0, s_overTick = 0, s_overDouble = 0, s_recipMax = 0;
	static bool s_wasArmed = false;
	static TickBudgetCpu_t s_cpuPrev = {};

	const int window = server_tick_budget.GetInt();
	if (window <= 0)
	{
		s_wasArmed = false;
		return;
	}

	LARGE_INTEGER qpc, freq;
	QueryPerformanceCounter(&qpc);
	QueryPerformanceFrequency(&freq);

	const bool bFirst = !s_wasArmed || !s_prevQpc || freq.QuadPart <= 0;
	const long long prevQpc = s_prevQpc;
	s_prevQpc = qpc.QuadPart;
	s_wasArmed = true;

	// The first tick after arming has no predecessor to measure against.
	if (bFirst)
	{
		TickBudget_SampleCpu(s_cpuPrev);
		NetMode_PacerTakeSpinUs();
		return;
	}

	const long long periodUs = (qpc.QuadPart - prevQpc) * 1000000LL / freq.QuadPart;
	const long long scmUs = s_tbLastScmUs.exchange(0, std::memory_order_relaxed);
	const long long waitUs = s_tbLastWaitUs.exchange(0, std::memory_order_relaxed);
	const int recipients = s_tbLastRecipients.exchange(0, std::memory_order_relaxed);
	if (recipients > s_recipMax) s_recipMax = recipients;
	const int tickRate = HOST_TIME_TO_TICKS(1.0f);
	const long long targetUs = (tickRate > 0 && tickRate <= 300) ? (1000000LL / tickRate) : 50000LL;

	const int bucket = (int)(periodUs / TB_PERIOD_BUCKET_US);
	s_hist[(bucket < 0) ? 0 : (bucket >= TB_PERIOD_BUCKETS ? TB_PERIOD_BUCKETS - 1 : bucket)]++;
	const int workBucket = (int)(workUs / TB_WORK_BUCKET_US);
	s_workHist[(workBucket < 0) ? 0 : (workBucket >= TB_BUCKETS ? TB_BUCKETS - 1 : workBucket)]++;
	s_workSumUs += workUs;
	if (workUs > s_workMaxUs) s_workMaxUs = workUs;
	s_sumUs += periodUs;
	s_scmSumUs += scmUs;
	s_waitSumUs += waitUs;
	if (periodUs > s_maxUs) s_maxUs = periodUs;
	if (scmUs > s_scmMaxUs) s_scmMaxUs = scmUs;
	// 10% over the deadline is late enough to be felt but not so tight that
	// ordinary scheduling noise fills the counter.
	if (periodUs > targetUs + targetUs / 10) s_overTick++;
	if (periodUs > targetUs * 2) s_overDouble++;
	s_count++;

	if (s_count < window)
		return;

	TickBudgetCpu_t cpuNow;
	TickBudget_SampleCpu(cpuNow);
	const double flWall100ns = (double)(cpuNow.m_nWallQpc - s_cpuPrev.m_nWallQpc) * 1e7 / (double)freq.QuadPart;
	const double flProcK = (double)(cpuNow.m_nProcKernel - s_cpuPrev.m_nProcKernel);
	const double flProcU = (double)(cpuNow.m_nProcUser - s_cpuPrev.m_nProcUser);
	const double flMain = (double)(cpuNow.m_nMainCpu - s_cpuPrev.m_nMainCpu);
	const double flCores = flWall100ns > 0.0 ? (flProcK + flProcU) / flWall100ns : 0.0;
	const double flKernelCores = flWall100ns > 0.0 ? flProcK / flWall100ns : 0.0;
	const double flMainPct = flWall100ns > 0.0 ? 100.0 * flMain / flWall100ns : 0.0;
	const long long spinUs = NetMode_PacerTakeSpinUs();
	SYSTEM_INFO si;
	GetSystemInfo(&si);
	s_cpuPrev = cpuNow;

	Warning(eDLL_T::SERVER,
		"[TICK-CPU] process=%.2f cores (kernel %.2f) = %.1f%% of %lu logical | main thread=%.0f%% "
		"(work %.0f%%) | pacer spin avg=%.2f ms/tick\n",
		flCores, flKernelCores, 100.0 * flCores / (si.dwNumberOfProcessors ? si.dwNumberOfProcessors : 1),
		si.dwNumberOfProcessors, flMainPct,
		s_sumUs > 0 ? 100.0 * (double)s_workSumUs / (double)s_sumUs : 0.0,
		(double)spinUs / s_count / 1000.0);

	Warning(eDLL_T::SERVER,
		"[TICK-BUDGET] %d ticks | period avg=%.2f p50=%.1f p95=%.1f max=%.1f ms (target %.2f) | "
		"late %d (%.0f%%) doubled %d | scm avg=%.1f max=%.1f wait avg=%.1f ms | "
		"work avg=%.2f p95=%.1f max=%.2f ms busy=%.0f%% | "
		"syncSend=%d | %d client(s) %d snapshot recipient(s)\n",
		s_count,
		(double)s_sumUs / s_count / 1000.0,
		TickBudget_Percentile(s_hist, TB_PERIOD_BUCKETS, s_count, 50) * (double)TB_PERIOD_BUCKET_US / 1000.0,
		TickBudget_Percentile(s_hist, TB_PERIOD_BUCKETS, s_count, 95) * (double)TB_PERIOD_BUCKET_US / 1000.0,
		(double)s_maxUs / 1000.0,
		(double)targetUs / 1000.0,
		s_overTick, 100.0 * s_overTick / s_count, s_overDouble,
		(double)s_scmSumUs / s_count / 1000.0,
		(double)s_scmMaxUs / 1000.0,
		(double)s_waitSumUs / s_count / 1000.0,
		(double)s_workSumUs / s_count / 1000.0,
		TickBudget_Percentile(s_workHist, TB_BUCKETS, s_count, 95) * (double)TB_WORK_BUCKET_US / 1000.0,
		(double)s_workMaxUs / 1000.0,
		s_sumUs > 0 ? 100.0 * (double)s_workSumUs / (double)s_sumUs : 0.0,
		Bridge_SnapSyncSendActive() ? 1 : 0,
		g_pServer ? g_pServer->GetNumClients() : -1,
		s_recipMax);

	TickBudget_ReportNet();

	memset(s_hist, 0, sizeof(s_hist));
	memset(s_workHist, 0, sizeof(s_workHist));
	s_workSumUs = s_workMaxUs = 0;
	s_sumUs = s_maxUs = 0;
	s_scmSumUs = s_scmMaxUs = s_waitSumUs = 0;
	s_count = s_overTick = s_overDouble = s_recipMax = 0;
}

static inline void ClampServerFPSToTicks()
{
	const int tickRate = HOST_TIME_TO_TICKS(1.0f);

	if (fps_max->GetInt() == tickRate)
		return;

	// Clamp the framerate of the server to its simulation tick rate.
	// This saves a significant amount of CPU time in CEngine::Frame,
	// as the engine uses this to decided when to run a new frame.
	fps_max->SetValue(tickRate);
}

//-----------------------------------------------------------------------------
// Purpose: opt the dedi process out of Windows background power/timer
// throttling so the simulation holds its tick rate while unfocused/occluded.
//
// The engine paces CEngine::Frame with timeBeginPeriod(1) + Sleep(1)
// (r5apex_ds @..). Windows 11 ignores
// the 1ms timer-resolution request for background/occluded processes unless
// the process opts out, so each Sleep(1) becomes ~15.625ms and the 50ms tick
// wait quantizes to 62.5ms = 16Hz. EcoQoS (execution-speed throttling) is
// disabled for the same reason.
//-----------------------------------------------------------------------------
static void UnthrottleServerProcess(void)
{
	PROCESS_POWER_THROTTLING_STATE state;
	memset(&state, 0, sizeof(state));
	state.Version = PROCESS_POWER_THROTTLING_CURRENT_VERSION;

	// StateMask 0 = never throttle execution speed (no EcoQoS/E-core parking).
	state.ControlMask = PROCESS_POWER_THROTTLING_EXECUTION_SPEED;
	state.StateMask   = 0;
	SetProcessInformation(GetCurrentProcess(), ProcessPowerThrottling, &state, sizeof(state));

	// StateMask 0 = always honor timer-resolution requests, even when
	// backgrounded/occluded (Win11 22H2+; older builds fail benignly).
	state.ControlMask = PROCESS_POWER_THROTTLING_IGNORE_TIMER_RESOLUTION;
	state.StateMask   = 0;
	SetProcessInformation(GetCurrentProcess(), ProcessPowerThrottling, &state, sizeof(state));

	// The engine only requests 1ms lazily on its first frame-limiter sleep;
	// request it eagerly so pacing is precise from the very first tick.
	timeBeginPeriod(1);
}

bool CEngine::_Frame(CEngine* thisp)
{
	const bool bPaced = NetMode_PacerActive();

	if (bPaced)
	{
		// The pacer owns frame timing; keep the engine limiter out of its way.
		if (fps_max->GetInt() != 0)
			fps_max->SetValue(0);
	}
	else if (server_fps_clampToTicks.GetBool())
		ClampServerFPSToTicks();

	static bool s_bUnthrottled = false;
	if (!s_bUnthrottled && server_unthrottle.GetBool())
	{
		s_bUnthrottled = true;
		UnthrottleServerProcess();
	}
	ApplyServerPriorityClass();
	ApplyFrameThreadPriority();

	if (bPaced)
		NetMode_PacerWait();

	LARGE_INTEGER workStart;
	QueryPerformanceCounter(&workStart);
	BenchProfile_FrameBegin();
	StallWatchdog_FrameBegin();

	StallWatchdog_FrameBegin();
	const bool bRanFrame = CEngine__Frame(thisp);
	StallWatchdog_FrameEnd();

	LARGE_INTEGER workEnd, qpcFreq;
	QueryPerformanceCounter(&workEnd);
	QueryPerformanceFrequency(&qpcFreq);

	if (bPaced)
		NetMode_PacerAfterFrame(bRanFrame);

	if (bRanFrame)
	{
		const long long workUs = qpcFreq.QuadPart > 0
			? (workEnd.QuadPart - workStart.QuadPart) * 1000000LL / qpcFreq.QuadPart : 0;
		MonitorTickBudget(workUs);
		BenchProfile_FrameEnd(workUs);
		CheckLongMap();
	}

	return bRanFrame;
}

void VEngine::Detour(const bool bAttach) const
{
	DetourSetup(&CEngine__Frame, &CEngine::_Frame, bAttach);
}
#endif // CLIENT_DLL
