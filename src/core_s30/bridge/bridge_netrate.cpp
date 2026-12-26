//=============================================================================//
//
// Purpose: client side of the server netcode mode (see the header).
//
// The engine target time is tick * interval - interval + clock_bias_mp / 1000,
// so a larger buffer is a more negative bias (stock -18). The bias is applied
// only around the drift call: the user's clock_bias_mp keeps its own value.
//
//=============================================================================//
#include <windows.h>
#include <cstdint>
#include <cstring>
#include <cmath>
#include <algorithm>
#include "thirdparty/detours/include/detours.h"
#include "bridge_netrate.h"
#include "bridge_netchan.h"
#include "concommand.h"
#include "s30_log.h"
#include "s30_pattern.h"

// CClockDriftMgr::SetServerTick(mgr, tick)
static const char* const s_pszPatternSetServerTick =
	"48 8B C4 48 89 58 08 55 48 8D 68 A1 48 81 EC A0 00 00 00 0F 29 70 E8 48 8B D9 0F 29 78 D8 89 91 8C 00 00 00 F3 0F 10 35";

static const int kDriftScaleAverage = 0x78;

static constexpr float  NETRATE_HIGHRATE_INTERVAL = 0.04f;
static constexpr double NETRATE_SCALE_WINDOW_SEC  = 1.0;
static constexpr double NETRATE_SCALE_MIN_SPAN    = 0.25;
static constexpr double NETRATE_JITTER_WINDOW_SEC = 2.0;
static constexpr double NETRATE_BIAS_UPDATE_SEC   = 0.25;
static constexpr double NETRATE_DIAG_SEC          = 5.0;
static constexpr float  NETRATE_BIAS_MAX_MS       = 60.0f;
static constexpr float  NETRATE_BIAS_BASE_MS      = 6.0f;
static constexpr float  NETRATE_BIAS_JITTER_GAIN  = 1.2f;
static constexpr int    NETRATE_MAX_SAMPLES       = 512;

typedef void (*SetServerTick_t)(uint8_t* pMgr, int nTick);
static SetServerTick_t v_SetServerTick = nullptr;

struct NetRateSample_t
{
	double m_flTime;
	int    m_nTick;
};

static NetRateSample_t s_samples[NETRATE_MAX_SAMPLES];
static int    s_nHead = 0;
static int    s_nCount = 0;
static double s_flLastBiasUpdate = 0.0;
static double s_flLastDiag = 0.0;
static float  s_flBiasMs = 18.0f;
static float  s_flJitterMs = 0.0f;
static bool   s_bHighRate = false;

static float* s_pflAdapt = nullptr;
static float* s_pflBiasMin = nullptr;
static float* s_pflDiag = nullptr;
static float* s_pflClockBias = nullptr;

static double NetRate_Now(void)
{
	static LARGE_INTEGER s_freq = {};
	if (!s_freq.QuadPart)
		QueryPerformanceFrequency(&s_freq);
	LARGE_INTEGER now;
	QueryPerformanceCounter(&now);
	return static_cast<double>(now.QuadPart) / static_cast<double>(s_freq.QuadPart);
}

static float NetRate_Var(float*& pSlot, const char* pszName, float flDefault)
{
	if (!pSlot)
		pSlot = S30ConCommand_GetFloatSlot(pszName);
	return pSlot ? *pSlot : flDefault;
}

static const NetRateSample_t& NetRate_Sample(const int nAge)
{
	return s_samples[(s_nHead - 1 - nAge + NETRATE_MAX_SAMPLES) % NETRATE_MAX_SAMPLES];
}

bool S30NetRate_HighRateServer(void)
{
	return s_bHighRate;
}

void S30NetRate_Reset(void)
{
	s_nHead = 0;
	s_nCount = 0;
	s_flLastBiasUpdate = 0.0;
	s_flJitterMs = 0.0f;
}

static void NetRate_SetMode(const bool bHigh, const float flInterval)
{
	if (bHigh == s_bHighRate)
		return;
	s_bHighRate = bHigh;
	S30NetRate_Reset();
	if (bHigh)
	{
		s_flBiasMs = NetRate_Var(s_pflBiasMin, "bridge_netrate_bias_min_ms", 18.0f);
		S30Log("[NETRATE] high-rate server (%.1f Hz): adaptive clock drift and interpolation on\n", 1.0f / flInterval);
	}
	else
		S30Log("[NETRATE] stock-rate server: client clock and interpolation are stock\n");
}

// Late arrival relative to the earliest arrival in the window, 95th percentile,
// against the line fitted through arrival time over server time: a server that
// steadily ticks a little slow is a slope, not jitter.
static float NetRate_ArrivalJitterMs(const double flNow, const float flInterval)
{
	static double s_server[NETRATE_MAX_SAMPLES];
	static double s_arrival[NETRATE_MAX_SAMPLES];
	int n = 0;
	for (int i = 0; i < s_nCount; ++i)
	{
		const NetRateSample_t& s = NetRate_Sample(i);
		if (flNow - s.m_flTime > NETRATE_JITTER_WINDOW_SEC)
			break;
		s_server[n] = static_cast<double>(s.m_nTick - NetRate_Sample(0).m_nTick) * flInterval;
		s_arrival[n] = s.m_flTime - flNow;
		++n;
	}
	if (n < 8)
		return 0.0f;

	double flMeanX = 0.0, flMeanY = 0.0;
	for (int i = 0; i < n; ++i)
	{
		flMeanX += s_server[i];
		flMeanY += s_arrival[i];
	}
	flMeanX /= n;
	flMeanY /= n;
	double flSxx = 0.0, flSxy = 0.0;
	for (int i = 0; i < n; ++i)
	{
		const double dx = s_server[i] - flMeanX;
		flSxx += dx * dx;
		flSxy += dx * (s_arrival[i] - flMeanY);
	}
	const double flSlope = flSxx > 0.0 ? flSxy / flSxx : 1.0;

	for (int i = 0; i < n; ++i)
		s_arrival[i] -= flMeanY + flSlope * (s_server[i] - flMeanX);

	const double flMin = *std::min_element(s_arrival, s_arrival + n);
	const int nP95 = (n * 95) / 100;
	std::nth_element(s_arrival, s_arrival + nP95, s_arrival + n);
	return static_cast<float>((s_arrival[nP95] - flMin) * 1000.0);
}

static void NetRate_OnServerTick(uint8_t* pMgr, const int nServerTick, const float flInterval)
{
	const double flNow = NetRate_Now();

	// Only a jump back of more than two seconds is a new tick space (changelevel);
	// a slightly older tick is a stale feed and must not restart the window.
	if (s_nCount > 0 && nServerTick <= NetRate_Sample(0).m_nTick)
	{
		if (NetRate_Sample(0).m_nTick - nServerTick < static_cast<int>(2.0f / flInterval))
			return;
		S30NetRate_Reset();
	}

	s_samples[s_nHead] = { flNow, nServerTick };
	s_nHead = (s_nHead + 1) % NETRATE_MAX_SAMPLES;
	s_nCount = (std::min)(s_nCount + 1, NETRATE_MAX_SAMPLES);

	// Drift scale: wall time over server time across the window, as one ratio.
	int nOld = 0;
	for (int i = 1; i < s_nCount; ++i)
	{
		if (flNow - NetRate_Sample(i).m_flTime > NETRATE_SCALE_WINDOW_SEC)
			break;
		nOld = i;
	}
	const NetRateSample_t& old = NetRate_Sample(nOld);
	const double flWall = flNow - old.m_flTime;
	const double flServer = static_cast<double>(nServerTick - old.m_nTick) * flInterval;
	float* const pflScale = reinterpret_cast<float*>(pMgr + kDriftScaleAverage);
	if (flWall >= NETRATE_SCALE_MIN_SPAN && flServer > 0.0)
		*pflScale = static_cast<float>(std::clamp(flServer / flWall, 0.1, 1.0));

	if (flNow - s_flLastBiasUpdate >= NETRATE_BIAS_UPDATE_SEC)
	{
		s_flLastBiasUpdate = flNow;
		s_flJitterMs = NetRate_ArrivalJitterMs(flNow, flInterval);

		const float flFloor = NetRate_Var(s_pflBiasMin, "bridge_netrate_bias_min_ms", 18.0f);
		const float flTarget = std::clamp(NETRATE_BIAS_BASE_MS + NETRATE_BIAS_JITTER_GAIN * s_flJitterMs,
			flFloor, NETRATE_BIAS_MAX_MS);

		// Grow the buffer quickly on new jitter, shrink it slowly once it calms.
		const float flRate = (flTarget > s_flBiasMs) ? 0.5f : 0.1f;
		const float flNext = s_flBiasMs + (flTarget - s_flBiasMs) * flRate;
		if (fabsf(flNext - s_flBiasMs) >= 0.5f || s_flBiasMs < flFloor)
			s_flBiasMs = (std::max)(flNext, flFloor);
	}

	if (NetRate_Var(s_pflDiag, "bridge_netrate_diag", 1.0f) != 0.0f && flNow - s_flLastDiag >= NETRATE_DIAG_SEC)
	{
		s_flLastDiag = flNow;
		S30Log("[NETRATE] tick=%d scale=%.4f jitterP95=%.1fms bias=%.1fms samples=%d\n",
			nServerTick, *pflScale, s_flJitterMs, s_flBiasMs, s_nCount);
	}
}

static void h_SetServerTick(uint8_t* pMgr, int nTick)
{
	const float flInterval = S30Netchan_TickInterval();
	NetRate_SetMode(NetRate_Var(s_pflAdapt, "bridge_netrate_adapt", 1.0f) != 0.0f
		&& flInterval > 0.0f && flInterval < NETRATE_HIGHRATE_INTERVAL, flInterval);

	if (!s_bHighRate || !pMgr)
	{
		v_SetServerTick(pMgr, nTick);
		return;
	}

	if (!s_pflClockBias)
		s_pflClockBias = S30ConCommand_GetFloatSlot("clock_bias_mp");
	float flUserBias = 0.0f;
	if (s_pflClockBias)
	{
		flUserBias = *s_pflClockBias;
		*s_pflClockBias = -s_flBiasMs;
	}
	v_SetServerTick(pMgr, nTick);
	if (s_pflClockBias)
		*s_pflClockBias = flUserBias;

	NetRate_OnServerTick(pMgr, nTick, flInterval);
}

void S30NetRate_RegisterConVars(void)
{
	int n = 0;
	n += S30ConCommand_RegisterConVar("bridge_netrate_adapt", "1",
		"Against a server ticking faster than 25Hz: time-windowed clock-drift scale and an interpolation "
		"buffer sized from arrival jitter. 0 = stock on every server.");
	n += S30ConCommand_RegisterConVar("bridge_netrate_bias_min_ms", "18",
		"Floor of the adaptive interpolation buffer against a high-rate server, ms (stock clock_bias_mp is -18).");
	n += S30ConCommand_RegisterConVar("bridge_netrate_diag", "1",
		"[NETRATE] every 5 s against a high-rate server: drift scale, arrival jitter and interpolation buffer.");
	S30Log("[NETRATE] registered %d of 3 convars\n", n);
}

bool S30NetRate_Install(void)
{
	int nMatches = 0;
	uint8_t* const pFunc = S30Pattern_FindUnique(s_pszPatternSetServerTick, &nMatches);
	if (!pFunc)
	{
		S30Log("[NETRATE] clock drift SetServerTick unresolved (%d matches) -- 120Hz clock adaptation off\n", nMatches);
		return false;
	}
	v_SetServerTick = reinterpret_cast<SetServerTick_t>(pFunc);
	DetourTransactionBegin();
	DetourUpdateThread(GetCurrentThread());
	DetourAttach(&reinterpret_cast<PVOID&>(v_SetServerTick), h_SetServerTick);
	const LONG nError = DetourTransactionCommit();
	S30Log("[NETRATE] SetServerTick @ 0x%llX %s (commit %ld)\n",
		static_cast<unsigned long long>(S30Pattern_Rva(pFunc)), nError == NO_ERROR ? "hooked" : "FAILED", nError);
	return nError == NO_ERROR;
}
