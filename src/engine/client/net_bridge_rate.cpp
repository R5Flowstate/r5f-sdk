//=============================================================================//
//
// Purpose: client side of the server netcode mode.
//
// The stock clock-drift scale averages 24 samples timed with a 1 ms clock and
// can only slow the client down; at 120Hz that is +-12% noise per sample over a
// 0.2 s window, which shrinks every usercmd's frametime. The stock interpolation
// delay is one snapshot interval plus clock_bias_mp, which at 120Hz leaves ~26 ms
// for network jitter. Against a faster-than-20Hz server this file replaces the
// scale with a QPC estimate over a fixed time window and sizes clock_bias_mp from
// measured snapshot arrival jitter.
//
//=============================================================================//
#include "core/stdafx.h"
#include "tier1/cvar.h"
#include "engine/client/net_bridge_internal.h"
#include "engine/client/demo_bridge.h"
#include "engine/client/net_bridge_rate.h"

#include <algorithm>
#include <cmath>
#include <cstring>

static ConVar bridge_netrate_adapt("bridge_netrate_adapt", "1", FCVAR_RELEASE,
	"Against a server ticking faster than 20Hz: time-windowed clock-drift scale, interpolation "
	"buffer sized from arrival jitter, and cl_updaterate_mp matched to the tick. 0 = stock "
	"behaviour on every server. A 20Hz server is always stock.");

static ConVar bridge_netrate_bias_min_ms("bridge_netrate_bias_min_ms", "18", FCVAR_RELEASE,
	"Floor of the adaptive interpolation buffer against a high-rate server, ms (stock clock_bias_mp is 18). "
	"Render delay is one snapshot interval plus this on a calm link.", true, 0.f, true, 60.f);

static ConVar bridge_netrate_diag("bridge_netrate_diag", "0", FCVAR_DEVELOPMENTONLY,
	"[NETRATE] once a second: drift scale, snapshot arrival jitter and interpolation bias.");

// Faster than 25Hz counts as a high-rate server; stock is 0.05.
static constexpr float  NETRATE_HIGHRATE_INTERVAL = 0.04f;
static constexpr double NETRATE_SCALE_WINDOW_SEC  = 1.0;
static constexpr double NETRATE_SCALE_MIN_SPAN    = 0.25;
static constexpr double NETRATE_JITTER_WINDOW_SEC = 2.0;
static constexpr double NETRATE_BIAS_UPDATE_SEC   = 0.25;
static constexpr float  NETRATE_BIAS_MAX_MS       = 60.0f;
static constexpr float  NETRATE_BIAS_BASE_MS      = 6.0f;
static constexpr float  NETRATE_BIAS_JITTER_GAIN  = 1.2f;
static constexpr int    NETRATE_MAX_SAMPLES       = 512;

struct NetRateSample_t
{
	double m_flTime;
	int    m_nTick;
};

static NetRateSample_t s_samples[NETRATE_MAX_SAMPLES];
static int    s_nHead = 0;   // next write slot
static int    s_nCount = 0;
static double s_flLastBiasUpdate = 0.0;
static double s_flLastDiag = 0.0;
static float  s_flBiasMs = 18.0f;
static float  s_flJitterMs = 0.0f;

static bool  s_bHighRate = false;
static char  s_szSavedBias[32] = {};
static char  s_szSavedUpdateRate[32] = {};

static double NetRate_Now(void)
{
	static LARGE_INTEGER s_freq = {};
	if (!s_freq.QuadPart)
		QueryPerformanceFrequency(&s_freq);
	LARGE_INTEGER now;
	QueryPerformanceCounter(&now);
	return static_cast<double>(now.QuadPart) / static_cast<double>(s_freq.QuadPart);
}

static const NetRateSample_t& NetRate_Sample(const int nAge)
{
	return s_samples[(s_nHead - 1 - nAge + NETRATE_MAX_SAMPLES) % NETRATE_MAX_SAMPLES];
}

bool NetRate_HighRateServer(void)
{
	return s_bHighRate;
}

void NetRate_Reset(void)
{
	s_nHead = 0;
	s_nCount = 0;
	s_flLastBiasUpdate = 0.0;
	s_flJitterMs = 0.0f;
}

static void NetRate_SaveAndSet(const char* pszName, char* pszSaved, const size_t nSaved, const char* pszValue)
{
	ConVar* const pVar = g_pCVar->FindVar(pszName);
	if (!pVar)
	{
		Warning(eDLL_T::CLIENT, "[NETRATE] %s not registered\n", pszName);
		return;
	}
	if (pszSaved && !pszSaved[0])
		V_strncpy(pszSaved, pVar->GetString(), static_cast<int>(nSaved));
	pVar->SetValue(pszValue);
}

static void NetRate_Restore(const char* pszName, char* pszSaved)
{
	if (!pszSaved[0])
		return;
	if (ConVar* const pVar = g_pCVar->FindVar(pszName))
		pVar->SetValue(pszSaved);
	pszSaved[0] = '\0';
}

static void NetRate_SetMode(const bool bHigh, const float flInterval)
{
	if (bHigh == s_bHighRate)
		return;

	s_bHighRate = bHigh;
	NetRate_Reset();

	if (bHigh)
	{
		char szRate[16];
		V_snprintf(szRate, sizeof(szRate), "%d", static_cast<int>(lroundf(1.0f / flInterval)));
		NetRate_SaveAndSet("cl_updaterate_mp", s_szSavedUpdateRate, sizeof(s_szSavedUpdateRate), szRate);

		s_flBiasMs = bridge_netrate_bias_min_ms.GetFloat();
		ConVar* const pBias = g_pCVar->FindVar("clock_bias_mp");
		if (pBias && !s_szSavedBias[0])
			V_strncpy(s_szSavedBias, pBias->GetString(), sizeof(s_szSavedBias));

		Msg(eDLL_T::CLIENT, "[NETRATE] high-rate server (%.1f Hz): cl_updaterate_mp %s, adaptive interpolation on\n",
			1.0f / flInterval, szRate);
	}
	else
	{
		NetRate_Restore("cl_updaterate_mp", s_szSavedUpdateRate);
		NetRate_Restore("clock_bias_mp", s_szSavedBias);
		Msg(eDLL_T::CLIENT, "[NETRATE] stock-rate server: client clock and interpolation are stock\n");
	}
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

void NetRate_OnServerTick(ClockDriftView_t* pDrift, const int nServerTick)
{
	if (!pDrift)
		return;

	const float flInterval = S21Bridge_IntervalPerTick();
	NetRate_SetMode(bridge_netrate_adapt.GetBool() && flInterval > 0.0f
		&& flInterval < NETRATE_HIGHRATE_INTERVAL, flInterval);

	if (!s_bHighRate)
		return;

	float flDemoScale = 1.0f;
	if (DemoPlay_TimescaleOverride(&flDemoScale))
		return;

	const double flNow = NetRate_Now();

	// Only a jump back of more than two seconds is a new tick space (changelevel);
	// a slightly older tick is a stale feed and must not restart the window.
	if (s_nCount > 0 && nServerTick <= NetRate_Sample(0).m_nTick)
	{
		if (NetRate_Sample(0).m_nTick - nServerTick < static_cast<int>(2.0f / flInterval))
			return;
		NetRate_Reset();
	}

	s_samples[s_nHead] = { flNow, nServerTick };
	s_nHead = (s_nHead + 1) % NETRATE_MAX_SAMPLES;
	s_nCount = Min(s_nCount + 1, NETRATE_MAX_SAMPLES);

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
	if (flWall >= NETRATE_SCALE_MIN_SPAN && flServer > 0.0)
	{
		const double flScale = flServer / flWall;
		pDrift->m_serverFrameTimeScaleAverage = static_cast<float>(std::clamp(flScale, 0.1, 1.0));
	}

	if (flNow - s_flLastBiasUpdate >= NETRATE_BIAS_UPDATE_SEC)
	{
		s_flLastBiasUpdate = flNow;
		s_flJitterMs = NetRate_ArrivalJitterMs(flNow, flInterval);

		const float flFloor = bridge_netrate_bias_min_ms.GetFloat();
		const float flTarget = std::clamp(NETRATE_BIAS_BASE_MS + NETRATE_BIAS_JITTER_GAIN * s_flJitterMs,
			flFloor, NETRATE_BIAS_MAX_MS);

		// Grow the buffer quickly on new jitter, shrink it slowly once it calms.
		const float flRate = (flTarget > s_flBiasMs) ? 0.5f : 0.1f;
		const float flNext = s_flBiasMs + (flTarget - s_flBiasMs) * flRate;

		if (fabsf(flNext - s_flBiasMs) >= 0.5f || s_flBiasMs == flFloor)
		{
			s_flBiasMs = flNext;
			if (ConVar* const pBias = g_pCVar->FindVar("clock_bias_mp"))
				pBias->SetValue(-s_flBiasMs);
		}
	}

	if (bridge_netrate_diag.GetBool() && flNow - s_flLastDiag >= 1.0)
	{
		s_flLastDiag = flNow;
		Msg(eDLL_T::CLIENT, "[NETRATE] tick=%d scale=%.4f jitterP95=%.1fms bias=%.1fms samples=%d\n",
			nServerTick, pDrift->m_serverFrameTimeScaleAverage, s_flJitterMs, s_flBiasMs, s_nCount);
	}
}
