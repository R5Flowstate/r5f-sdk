//=============================================================================//
//
// Purpose: server netcode mode -- Original (stock 20Hz) or Overhauled (20-120 Hz, 120 by default).
//
// Original mode touches nothing here. Overhauled mode raises the tick and
// snapshot rate and reshapes every server structure that was sized as a count
// of 20Hz ticks: the lag-compensation history (16 -> 64 ticks), the ground
// displacement history (bucketed back to 20Hz spacing) and frame pacing.
//
//=============================================================================//
#include "core/stdafx.h"
#include "tier0/dbg.h"
#include "tier0/module.h"
#include "tier0/commandline.h"
#include "tier1/cvar.h"
#include "public/tier0/memaddr.h"
#include "game/shared/edict_dirty.h"
#include "game/shared/shareddefs.h"
#include "engine/host.h"
#include "netmode.h"

#include <cstdint>
#include <cstring>
#include <cmath>
#include <vector>
#include <iterator>
#include <climits>

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

static ConVar bridge_netmode("bridge_netmode", "0", FCVAR_RELEASE,
	"Server netcode mode, latched at launch from +bridge_netmode: 0 = Original (stock 20Hz), "
	"1 = Overhauled (bridge_tickrate tick and snapshots, 120 Hz by default). Changing it at runtime has no effect.",
	true, 0.f, true, 1.f);

static ConVar bridge_netmode_pacer("bridge_netmode_pacer", "2", FCVAR_RELEASE,
	"Overhauled mode frame pacing on a high-resolution timer instead of the engine's Sleep(1) limiter. "
	"1 = fixed schedule, re-anchored after a late frame; 2 = start each frame when the engine's tick "
	"accumulator owes exactly one tick, so a late frame is repaid from the next frames' slack instead "
	"of becoming a two-tick frame. 0 = engine limiter.",
	true, 0.f, true, 2.f);

static ConVar bridge_netmode_pacer_margin_ms("bridge_netmode_pacer_margin_ms", "0.25", FCVAR_RELEASE,
	"Pacer mode 2: how far past the tick boundary a frame starts, against clock jitter between the "
	"pacer and the engine's frame clock.",
	true, 0.05f, true, 4.f);

static int s_nNetMode = -1;

bool NetMode_Overhauled(void)
{
	if (s_nNetMode < 0)
	{
		const char* pszVal = nullptr;
		s_nNetMode = (CommandLine()->CheckParm("+bridge_netmode", &pszVal)
			&& pszVal && atoi(pszVal) == 1) ? 1 : 0;
	}
	return s_nNetMode == 1;
}

static ConVar bridge_tickrate("bridge_tickrate", "120", FCVAR_RELEASE,
	"Overhauled mode tick and snapshot rate in Hz, latched at launch from +bridge_tickrate. "
	"Changing it at runtime has no effect.",
	true, 20.f, true, 120.f);

static constexpr int   NETMODE_TICKRATE_MIN      = 20;
static constexpr int   NETMODE_TICKRATE_MAX      = 120;
static constexpr int   NETMODE_TICKRATE_DEFAULT  = 120;
// The engine clamps a client's update rate to 100; at faster ticks that still
// rounds to one snapshot per tick.
static constexpr int   NETMODE_CLIENT_RATE_CAP   = 100;
static constexpr float NETMODE_ORIGINAL_INTERVAL = 0.05f;

static int s_nTickRate = 0;

int NetMode_TickRate(void)
{
	if (!s_nTickRate)
	{
		const char* pszVal = nullptr;
		int nRate = NETMODE_TICKRATE_DEFAULT;
		const bool bArg = CommandLine()->CheckParm("+bridge_tickrate", &pszVal) && pszVal;
		if (bArg)
			nRate = atoi(pszVal);
		s_nTickRate = Clamp(nRate, NETMODE_TICKRATE_MIN, NETMODE_TICKRATE_MAX);
		bridge_tickrate.SetValue(s_nTickRate);
		if (NetMode_Overhauled())
			Msg(eDLL_T::SERVER, "[NETMODE] tick rate %d Hz (+bridge_tickrate %s)\n",
				s_nTickRate, bArg ? pszVal : "not set");
		if (bArg && s_nTickRate != nRate)
			Warning(eDLL_T::SERVER, "[NETMODE] +bridge_tickrate '%s' is outside %d..%d -- using %d Hz\n",
				pszVal, NETMODE_TICKRATE_MIN, NETMODE_TICKRATE_MAX, s_nTickRate);
	}
	return NetMode_Overhauled() ? s_nTickRate : 20;
}

float NetMode_TickInterval(void)
{
	return NetMode_Overhauled() ? 1.0f / static_cast<float>(NetMode_TickRate()) : NETMODE_ORIGINAL_INTERVAL;
}

//-----------------------------------------------------------------------------
// Level settings
//-----------------------------------------------------------------------------
struct NetModeConVarValue_t
{
	const char* m_pszName;
	char        m_szValue[24];
};

void NetMode_ApplyLevelConvars(void)
{
	if (!NetMode_Overhauled())
		return;

	const int nRate = NetMode_TickRate();
	const int nClientRate = Min(nRate, NETMODE_CLIENT_RATE_CAP);
	NetModeConVarValue_t values[] = {
		{ "base_tickinterval_mp",           {} },
		{ "sv_updaterate_mp",               {} },
		{ "sv_minupdaterate",               {} },
		{ "sv_maxupdaterate",               {} },
		{ "net_fullyConnectedDataRate",     "1048576" },
		{ "players_updatePingTickInterval", {} },
		// Sends and the history merge run as jobs side by side; the in-frame snapshot wait still holds the frame.
		{ "sv_asyncSendSnapshot",           "1" },
		// 1-2 ms packet waits go to the timer wait in queued_packet_wait.cpp instead of a spin.
		{ "net_queuedPackets_SkipSmallSleeps", "0" },
		// A FULL must land well inside the snapshot ring (4 s) or its baseline is evicted
		// on arrival and the next snapshot is another FULL. Stock 64000 B/s is 4.4 s for 280 KB.
		{ "net_datablock_slowRate",         {} },
		{ "net_datablock_fastRate",         {} },
	};
	const ConVar* const pLoopbackOnly = g_pCVar->FindVar("sv_loopback_only");
	const int nBlockRate = (pLoopbackOnly && pLoopbackOnly->GetBool()) ? 1048576 : 262144;
	V_snprintf(values[8].m_szValue, sizeof(values[8].m_szValue), "%d", nBlockRate);
	V_snprintf(values[9].m_szValue, sizeof(values[9].m_szValue), "%d", nBlockRate);
	V_snprintf(values[0].m_szValue, sizeof(values[0].m_szValue), "%.10f", 1.0 / nRate);
	V_snprintf(values[1].m_szValue, sizeof(values[1].m_szValue), "%d", nRate);
	V_snprintf(values[2].m_szValue, sizeof(values[2].m_szValue), "%d", nClientRate);
	V_snprintf(values[3].m_szValue, sizeof(values[3].m_szValue), "%d", nClientRate);
	V_snprintf(values[5].m_szValue, sizeof(values[5].m_szValue), "%d", nRate);

	int nMissing = 0;
	for (const NetModeConVarValue_t& entry : values)
	{
		ConVar* const pVar = g_pCVar->FindVar(entry.m_pszName);
		if (!pVar)
		{
			Warning(eDLL_T::SERVER, "[NETMODE] %s not registered -- Overhauled value '%s' not applied\n",
				entry.m_pszName, entry.m_szValue);
			++nMissing;
			continue;
		}

		// base_tickinterval_mp registers with min 0.01, which would clamp 1/120 to 100Hz.
		const float flWant = static_cast<float>(atof(entry.m_szValue));
		float flBound;
		if (pVar->GetMin(flBound) && flWant < flBound)
			pVar->SetMin(flWant);
		if (pVar->GetMax(flBound) && flWant > flBound)
			pVar->SetMax(flWant);

		pVar->SetValue(entry.m_szValue);

		if (fabsf(pVar->GetFloat() - flWant) > flWant * 1e-4f)
		{
			Warning(eDLL_T::SERVER, "[NETMODE] %s reads %g after set, wanted %s\n",
				entry.m_pszName, pVar->GetFloat(), entry.m_szValue);
			++nMissing;
		}
	}

	Msg(eDLL_T::SERVER, "[NETMODE] Overhauled level settings applied (%d not applied)\n", nMissing);
}

//-----------------------------------------------------------------------------
// Lag-compensation history grow
//
// Per entity the engine allocates one 0x6AE8-byte block: header, a ring of 16
// 0x5E0-byte records at +0x118 indexed by (tick & 0xF), then restore records.
// Overhauled mode moves the ring past the old block end and gives it 64 slots,
// so the restore records keep their offsets and only ring addressing changes.
//-----------------------------------------------------------------------------
static constexpr uint32_t LAGCOMP_BLOCK_STOCK = 0x6AE8;
static constexpr uint32_t LAGCOMP_RECORD_SIZE = 0x5E0;
static constexpr uint32_t LAGCOMP_RING_SLOTS  = 64;
static constexpr uint32_t LAGCOMP_BLOCK_GROWN = LAGCOMP_BLOCK_STOCK + LAGCOMP_RING_SLOTS * LAGCOMP_RECORD_SIZE;
static_assert(LAGCOMP_BLOCK_GROWN == 0x1E2E8, "grown lag-comp block size");

enum LagCompFunc_t
{
	LCF_FREEALL = 0,  // frees every block at shutdown
	LCF_REMOVE,       // frees one entity's block
	LCF_RECORD,       // per-tick recorder; allocates and constructs blocks
	LCF_OWNERVEL,     // owner velocity between two records
	LCF_START,        // start: clamps ticks-back, frees stale blocks
	LCF_INTERP,       // interpolates a record pair
	LCF_FREELIST,     // drains the deferred-free list
	LCF_STORE,        // writes the record for this tick
	LCF_GATE,         // per-entity rewind gate; rejects a player whose stamp differs
	LCF_RESTORE,      // restores the newest record after a rewind
	LCF_COUNT
};

static uintptr_t s_lagCompFunc[LCF_COUNT] = {};

struct LagCompSite_t
{
	LagCompFunc_t m_eFunc;
	uint32_t      m_nOffset;
	const char*   m_pszStock;
	const char*   m_pszGrown;
};

static const LagCompSite_t s_lagCompSites[] = {
	// block size: allocations and sized frees
	{ LCF_FREEALL,  0x077, "BA E8 6A 00 00", "BA E8 E2 01 00" },
	{ LCF_REMOVE,   0x0D8, "BA E8 6A 00 00", "BA E8 E2 01 00" },
	{ LCF_RECORD,   0x796, "BA E8 6A 00 00", "BA E8 E2 01 00" },
	{ LCF_RECORD,   0xBE5, "BA E8 6A 00 00", "BA E8 E2 01 00" },
	{ LCF_START,    0x3FB, "BA E8 6A 00 00", "BA E8 E2 01 00" },
	{ LCF_FREELIST, 0x094, "BA E8 6A 00 00", "BA E8 E2 01 00" },

	// ring base +0x118 -> +0x6AE8
	{ LCF_RECORD,   0x7B1, "49 8D B7 18 01 00 00", "49 8D B7 E8 6A 00 00" },
	{ LCF_RECORD,   0xC13, "49 8D B6 18 01 00 00", "49 8D B6 E8 6A 00 00" },
	{ LCF_INTERP,   0x066, "49 8D 98 18 01 00 00", "49 8D 98 E8 6A 00 00" },
	{ LCF_INTERP,   0x080, "4D 8D A8 18 01 00 00", "4D 8D A8 E8 6A 00 00" },
	{ LCF_STORE,    0x010, "49 8D B8 18 01 00 00", "49 8D B8 E8 6A 00 00" },

	// ring construction loops: 16 -> 64 records
	{ LCF_RECORD,   0x7C8, "41 BC 10 00 00 00", "41 BC 40 00 00 00" },
	{ LCF_RECORD,   0xBFC, "41 BF 10 00 00 00", "41 BF 40 00 00 00" },

	// slot index mask 0xF -> 0x3F
	{ LCF_OWNERVEL, 0x0DC, "83 E0 0F", "83 E0 3F" },
	{ LCF_OWNERVEL, 0x0EF, "83 E1 0F", "83 E1 3F" },
	{ LCF_INTERP,   0x08F, "83 E0 0F", "83 E0 3F" },
	{ LCF_INTERP,   0x0F3, "83 E1 0F", "83 E1 3F" },
	{ LCF_STORE,    0x036, "83 E0 0F", "83 E0 3F" },

	// ticks-back clamp 15 -> 63
	{ LCF_OWNERVEL, 0x0C7, "B8 0F 00 00 00", "B8 3F 00 00 00" },
	{ LCF_START,    0x574, "B8 0F 00 00 00", "B8 3F 00 00 00" },

	// record fields read as [slot*0x5E0 + block + 0x118 + field]
	{ LCF_OWNERVEL, 0x0F2, "F3 43 0F 10 8C 01 70 01 00 00", "F3 43 0F 10 8C 01 40 6B 00 00" },
	{ LCF_OWNERVEL, 0x103, "F3 42 0F 10 84 00 70 01 00 00", "F3 42 0F 10 84 00 40 6B 00 00" },
	{ LCF_OWNERVEL, 0x14C, "F3 43 0F 10 84 01 60 01 00 00", "F3 43 0F 10 84 01 30 6B 00 00" },
	{ LCF_OWNERVEL, 0x156, "F3 42 0F 10 A4 00 60 01 00 00", "F3 42 0F 10 A4 00 30 6B 00 00" },
	{ LCF_OWNERVEL, 0x160, "F3 43 0F 10 9C 01 68 01 00 00", "F3 43 0F 10 9C 01 38 6B 00 00" },
	{ LCF_OWNERVEL, 0x16E, "F3 43 0F 10 8C 01 64 01 00 00", "F3 43 0F 10 8C 01 34 6B 00 00" },
	{ LCF_OWNERVEL, 0x178, "F3 42 0F 10 94 00 64 01 00 00", "F3 42 0F 10 94 00 34 6B 00 00" },
	{ LCF_OWNERVEL, 0x192, "F3 42 0F 10 84 00 68 01 00 00", "F3 42 0F 10 84 00 38 6B 00 00" },

	// gate: record stamp at +0x5D8 for the target slot and the one before it
	{ LCF_GATE,     0x0A2, "83 E0 0F", "83 E0 3F" },
	{ LCF_GATE,     0x0AC, "3B 94 28 F0 06 00 00", "3B 94 28 C0 70 00 00" },
	{ LCF_GATE,     0x0BE, "83 E0 0F", "83 E0 3F" },
	{ LCF_GATE,     0x0C8, "3B 94 28 F0 06 00 00", "3B 94 28 C0 70 00 00" },

	// gate: per-slot bounds at block +0x18 (16-byte stride). STORE already writes
	// 64 slots there, which spills into the old ring area the grow leaves unused.
	{ LCF_GATE,     0x292, "83 E3 0F", "83 E3 3F" },

	// restore: newest record, field +0x60
	{ LCF_RESTORE,  0x6C0, "49 8D B7 78 01 00 00", "49 8D B7 48 6B 00 00" },
	{ LCF_RESTORE,  0x6C9, "83 E0 0F", "83 E0 3F" },
};

static bool s_bLagCompGrown = false;

static std::vector<uint8_t> NetMode_ParseBytes(const char* pszHex)
{
	std::vector<uint8_t> out;
	for (const char* p = pszHex; *p; )
	{
		while (*p == ' ')
			++p;
		if (!p[0] || !p[1])
			break;
		char sz[3] = { p[0], p[1], 0 };
		out.push_back(static_cast<uint8_t>(strtoul(sz, nullptr, 16)));
		p += 2;
	}
	return out;
}

static void NetMode_PatchLagComp(const bool bGrow)
{
	if (bGrow == s_bLagCompGrown)
		return;

	for (int i = 0; i < LCF_COUNT; ++i)
	{
		if (!s_lagCompFunc[i])
		{
			Warning(eDLL_T::SERVER, "[NETMODE] lag-comp function %d unresolved -- history stays 16 ticks\n", i);
			return;
		}
	}

	// All sites must match before any is written: a half-grown block is a heap overrun.
	for (const LagCompSite_t& site : s_lagCompSites)
	{
		const CMemory mem(s_lagCompFunc[site.m_eFunc] + site.m_nOffset);
		if (!mem.CheckOpCodes(NetMode_ParseBytes(bGrow ? site.m_pszStock : site.m_pszGrown)))
		{
			Warning(eDLL_T::SERVER, "[NETMODE] lag-comp site func %d +0x%X does not match -- "
				"history stays %d ticks\n", site.m_eFunc, site.m_nOffset, s_bLagCompGrown ? 64 : 16);
			return;
		}
	}

	for (const LagCompSite_t& site : s_lagCompSites)
	{
		const CMemory mem(s_lagCompFunc[site.m_eFunc] + site.m_nOffset);
		mem.Patch(NetMode_ParseBytes(bGrow ? site.m_pszGrown : site.m_pszStock));
	}

	s_bLagCompGrown = bGrow;
	Msg(eDLL_T::SERVER, "[NETMODE] lag-comp history %s: %u-tick ring, %u-byte block (%zu sites)\n",
		bGrow ? "grown" : "restored", bGrow ? LAGCOMP_RING_SLOTS : 16u,
		bGrow ? LAGCOMP_BLOCK_GROWN : LAGCOMP_BLOCK_STOCK, std::size(s_lagCompSites));
}

//-----------------------------------------------------------------------------
// Ground displacement history
//
// CPlayer keeps 16 {time, dx, dy, dz} entries of the displacement its ground
// entity applied, one per distinct server time, and the melee lunge rewinds
// through them. At 120Hz 16 entries span 133 ms; merging every update inside a
// 20Hz bucket into the newest entry keeps the ring spanning 0.8 s as in stock.
//-----------------------------------------------------------------------------
static constexpr ptrdiff_t PLAYER_OFF_GROUNDHIST       = 0x769C; // 16 x {float time, float delta[3]}
static constexpr ptrdiff_t PLAYER_OFF_GROUNDHIST_COUNT = 0x779C;
static constexpr float     GROUNDHIST_BUCKET_SEC       = 0.05f;

static const uint8_t* s_pbInPlayerSim  = nullptr; // set while the engine simulates a player
static const float*   s_pflPlayerSimTime = nullptr; // curtime captured at that simulate's entry
static const float*   s_pflHistoryTime = nullptr; // explicit time override, 0 when unused

void NetMode_BaseVelHistoryPre(void* pPlayer, NetModeBaseVelHistory_t& state)
{
	state.m_pTime = nullptr;
	state.m_flSaved = 0.0f;

	if (!NetMode_Overhauled() || !pPlayer || !s_pbInPlayerSim || !s_pflPlayerSimTime || !s_pflHistoryTime || !gpGlobals)
		return;

	uint8_t* const p = static_cast<uint8_t*>(pPlayer);
	const int nCount = *reinterpret_cast<const int*>(p + PLAYER_OFF_GROUNDHIST_COUNT);
	float* const pLastTime = reinterpret_cast<float*>(p + PLAYER_OFF_GROUNDHIST + 16 * ((nCount - 1) & 0xF));

	float flNow = *s_pbInPlayerSim ? *s_pflPlayerSimTime : *s_pflHistoryTime;
	if (!*s_pbInPlayerSim && flNow == 0.0f)
		flNow = gpGlobals->curTime;

	const float flLast = *pLastTime;
	if (flLast <= 0.0f || flNow <= flLast || flNow - flLast >= GROUNDHIST_BUCKET_SEC - 0.25f * TICK_INTERVAL)
		return;

	// Equal times take the engine's merge branch, which leaves the stamp alone.
	state.m_pTime = pLastTime;
	state.m_flSaved = flLast;
	*pLastTime = flNow;
}

void NetMode_BaseVelHistoryPost(const NetModeBaseVelHistory_t& state)
{
	if (state.m_pTime)
		*state.m_pTime = state.m_flSaved;
}

//-----------------------------------------------------------------------------
// Frame pacing
//
// The engine limiter discards the overshoot of every frame, so ticks drift
// against frames and periodically land two to a frame; its Sleep(1)+spin wait
// also burns a quarter of an 8.3 ms period. Overhauled mode waits on a
// high-resolution timer for an absolute schedule and nudges the schedule
// whenever a frame runs no tick.
//-----------------------------------------------------------------------------
static HANDLE   s_hPacerTimer = nullptr;
static LONGLONG s_nQpcFreq = 0;
static LONGLONG s_nNextFrameQpc = 0;
static int      s_nLastTickCount = INT_MIN;
static LONGLONG s_nSpinQpc = 0;
static LONGLONG s_nReleaseQpc = 0;  // when the last wait released a frame
static LONGLONG s_nRanStartQpc = 0; // release of the last frame the engine ran
static float    s_flRanRemainder = 0.0f;
static int      s_nPacerMisses = 0; // frames whose tick count the accumulator did not predict
static LONGLONG s_nOvershootSum = 0;
static LONGLONG s_nOvershootMax = 0;
static int      s_nOvershootFrames = 0;
static int      s_nOvershootLate = 0;  // released more than a quarter millisecond late

static constexpr double PACER_SPIN_SEC     = 0.0006;
static constexpr double PACER_PHASE_NUDGE  = 0.0005;

bool NetMode_PacerActive(void)
{
	return NetMode_Overhauled() && bridge_netmode_pacer.GetBool() && s_hPacerTimer && s_nQpcFreq > 0;
}

static LONGLONG NetMode_QpcNow(void)
{
	LARGE_INTEGER li;
	QueryPerformanceCounter(&li);
	return li.QuadPart;
}

void NetMode_PacerWait(void)
{
	if (!s_nNextFrameQpc)
	{
		s_nReleaseQpc = NetMode_QpcNow();
		return;
	}

	const LONGLONG nSpin = static_cast<LONGLONG>(PACER_SPIN_SEC * s_nQpcFreq);
	LONGLONG nNow = NetMode_QpcNow();
	const LONGLONG nRemain = s_nNextFrameQpc - nNow;

	if (nRemain > nSpin)
	{
		LARGE_INTEGER due;
		due.QuadPart = -static_cast<LONGLONG>((nRemain - nSpin) * 10000000.0 / s_nQpcFreq);
		if (SetWaitableTimer(s_hPacerTimer, &due, 0, nullptr, nullptr, FALSE))
			WaitForSingleObject(s_hPacerTimer, INFINITE);
	}

	const LONGLONG nSpinStart = NetMode_QpcNow();
	while ((nNow = NetMode_QpcNow()) < s_nNextFrameQpc)
		YieldProcessor();
	s_nSpinQpc += nNow - nSpinStart;
	s_nReleaseQpc = nNow;

	// A frame due before this wait started was behind schedule, not released late.
	if (nRemain > 0)
	{
		const LONGLONG nLate = nNow - s_nNextFrameQpc;
		s_nOvershootSum += nLate;
		if (nLate > s_nOvershootMax)
			s_nOvershootMax = nLate;
		if (nLate * 4000 > s_nQpcFreq)
			++s_nOvershootLate;
		++s_nOvershootFrames;
	}
}

int NetMode_PacerTakeMisses(void)
{
	const int n = s_nPacerMisses;
	s_nPacerMisses = 0;
	return n;
}

void NetMode_PacerTakeOvershoot(double* pflSumMs, double* pflMaxMs, int* pnFrames, int* pnLate)
{
	const double flQpcPerMs = s_nQpcFreq > 0 ? s_nQpcFreq / 1000.0 : 1.0;
	*pflSumMs = s_nOvershootSum / flQpcPerMs;
	*pflMaxMs = s_nOvershootMax / flQpcPerMs;
	*pnFrames = s_nOvershootFrames;
	*pnLate = s_nOvershootLate;
	s_nOvershootSum = s_nOvershootMax = 0;
	s_nOvershootFrames = s_nOvershootLate = 0;
}

// The engine adds the time between frame starts to host_remainder and runs one tick
// per whole interval in it. Starting the next frame when the remainder reaches one
// interval plus a margin runs exactly one tick; a frame that ends past that point
// starts the next at once, and the remainder it leaves shortens the wait after it.
static void NetMode_PacerAfterFrameLocked(const int nRan)
{
	const double flInterval = g_pCommonHostState ? g_pCommonHostState->interval_per_tick : 0.0;
	if (!host_remainder || flInterval <= 0.0)
		return;

	if (s_nRanStartQpc)
	{
		const double flElapsed = static_cast<double>(s_nReleaseQpc - s_nRanStartQpc) / s_nQpcFreq;
		const int nPredicted = static_cast<int>((s_flRanRemainder + flElapsed) / flInterval);
		if (nPredicted != nRan)
			++s_nPacerMisses;
	}

	const float flRemainder = fminf(fmaxf(*host_remainder, 0.0f), static_cast<float>(flInterval));
	s_nRanStartQpc = s_nReleaseQpc;
	s_flRanRemainder = flRemainder;

	const double flWait = flInterval + bridge_netmode_pacer_margin_ms.GetFloat() * 0.001 - flRemainder;
	s_nNextFrameQpc = s_nRanStartQpc + static_cast<LONGLONG>(flWait * s_nQpcFreq);
}

long long NetMode_PacerTakeSpinUs(void)
{
	if (s_nQpcFreq <= 0)
		return 0;
	const long long nUs = s_nSpinQpc * 1000000LL / s_nQpcFreq;
	s_nSpinQpc = 0;
	return nUs;
}

void NetMode_PacerAfterFrame(const bool bRanFrame)
{
	if (!bRanFrame || !gpGlobals)
		return;

	const float flInterval = TICK_INTERVAL;
	if (flInterval <= 0.0f)
		return;

	const LONGLONG nPeriod = static_cast<LONGLONG>(static_cast<double>(flInterval) * s_nQpcFreq);
	const LONGLONG nNow = NetMode_QpcNow();

	const int nTick = gpGlobals->tickCount;
	const int nRan = (s_nLastTickCount == INT_MIN) ? 1 : nTick - s_nLastTickCount;
	s_nLastTickCount = nTick;

	if (bridge_netmode_pacer.GetInt() == 2)
	{
		NetMode_PacerAfterFrameLocked(nRan);
		return;
	}
	s_nRanStartQpc = 0;

	if (!s_nNextFrameQpc)
	{
		s_nNextFrameQpc = nNow + nPeriod;
		return;
	}

	s_nNextFrameQpc += nPeriod;

	// Behind schedule the engine already owes ticks, so run the next frame at once;
	// a wait here locks the host into multi-tick frames once a tick costs > half a period.
	if (nNow - s_nNextFrameQpc > 0)
	{
		s_nNextFrameQpc = nNow;
		return;
	}

	// A frame that ran no tick started just before the engine's tick boundary.
	if (nRan == 0)
		s_nNextFrameQpc += static_cast<LONGLONG>(PACER_PHASE_NUDGE * s_nQpcFreq);
}

static void NetMode_PacerInit(void)
{
	LARGE_INTEGER li;
	if (!QueryPerformanceFrequency(&li) || li.QuadPart <= 0)
		return;
	s_nQpcFreq = li.QuadPart;

	s_hPacerTimer = CreateWaitableTimerExW(nullptr, nullptr,
		CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
	if (!s_hPacerTimer)
		Warning(eDLL_T::SERVER, "[NETMODE] high-resolution timer unavailable (%lu) -- engine limiter kept\n",
			GetLastError());
}

//-----------------------------------------------------------------------------
void VNetMode::GetAdr(void) const
{
	for (int i = 0; i < LCF_COUNT; ++i)
		LogFunAdr("NetMode_LagCompFunc", reinterpret_cast<void*>(s_lagCompFunc[i]));
	LogVarAdr("NetMode_InPlayerSim", s_pbInPlayerSim);
}

void VNetMode::GetFun(void) const
{
	s_lagCompFunc[LCF_FREEALL] = Module_FindPattern(g_GameDll,
		"48 89 5C 24 10 56 48 83 EC 20 0F B7 1D ?? ?? ?? ?? 48 8D 0D ?? ?? ?? ?? 0F B7 D3 E8").GetPtr();
	s_lagCompFunc[LCF_REMOVE] = Module_FindPattern(g_GameDll,
		"48 89 5C 24 18 48 89 4C 24 08 56 48").GetPtr();
	s_lagCompFunc[LCF_RECORD] = Module_FindPattern(g_GameDll,
		"48 89 4C 24 08 55 48 8D 6C 24 A9 48 81 EC E0 00").GetPtr();
	s_lagCompFunc[LCF_OWNERVEL] = Module_FindPattern(g_GameDll,
		"48 89 5C 24 10 48 89 4C 24 08 57 48 83 EC 30 49").GetPtr();
	s_lagCompFunc[LCF_START] = Module_FindPattern(g_GameDll,
		"48 8B C4 4C 89 48 20 44 89 40 18 48 89 50 10 48").GetPtr();
	s_lagCompFunc[LCF_INTERP] = Module_FindPattern(g_GameDll,
		"4C 89 4C 24 20 55 56 41 54 41 56 48").GetPtr();
	s_lagCompFunc[LCF_FREELIST] = Module_FindPattern(g_GameDll,
		"48 83 EC 38 48 89 5C 24 40 48 8B 1D").GetPtr();
	s_lagCompFunc[LCF_STORE] = Module_FindPattern(g_GameDll,
		"48 8B C4 53 56 57 41 57 48 83 EC 78").GetPtr();
	s_lagCompFunc[LCF_GATE] = Module_FindPattern(g_GameDll,
		"40 55 56 57 48 81 EC C0 00 00 00 49 8B E8 48 8B FA 4C 8B 84 24 00 01 00 00").GetPtr();
	s_lagCompFunc[LCF_RESTORE] = Module_FindPattern(g_GameDll,
		"4C 8B DC 4D 89 43 18 49 89 53 10 49 89 4B 08 53 56 41 57 48 81 EC B0 00 00 00 0F B7 82 DE 00 00 00").GetPtr();

	// Player ground-velocity step (owned by VBasePush); only its time globals are read here.
	const CMemory moveBaseVel = Module_FindPattern(g_GameDll,
		"48 89 74 24 18 55 57 41 54 41 56 41 57 48 8D AC 24 70 FE FF FF 48 81 EC 90 02 00 00 4C 8B 49 08 4C 8D 1D");
	if (moveBaseVel)
	{
		// +0x13C movzx r10d, byte; +0x144 movss xmm3, float; +0x14C movss xmm1, float
		const CMemory flag = moveBaseVel.Offset(0x13C);
		const CMemory simTime = moveBaseVel.Offset(0x144);
		const CMemory histTime = moveBaseVel.Offset(0x14C);
		if (flag.CheckOpCodes({ 0x44, 0x0F, 0xB6, 0x15 })
			&& simTime.CheckOpCodes({ 0xF3, 0x0F, 0x10, 0x1D })
			&& histTime.CheckOpCodes({ 0xF3, 0x0F, 0x10, 0x0D }))
		{
			s_pbInPlayerSim = flag.ResolveRelativeAddress(0x4, 0x8).RCast<const uint8_t*>();
			s_pflPlayerSimTime = simTime.ResolveRelativeAddress(0x4, 0x8).RCast<const float*>();
			s_pflHistoryTime = histTime.ResolveRelativeAddress(0x4, 0x8).RCast<const float*>();
		}
	}

	if (NetMode_Overhauled() && !s_pbInPlayerSim)
		Warning(eDLL_T::SERVER, "[NETMODE] ground-history time globals unresolved -- ring stays per tick\n");
}

void VNetMode::Detour(const bool bAttach) const
{
	if (!NetMode_Overhauled())
	{
		if (bAttach)
			Msg(eDLL_T::SERVER, "[NETMODE] Original (stock 20Hz)\n");
		return;
	}

	if (bAttach)
	{
		bridge_netmode.SetValue(1);
		NetMode_PacerInit();
		Msg(eDLL_T::SERVER, "[NETMODE] Overhauled (%d Hz)\n", NetMode_TickRate());
	}

	NetMode_PatchLagComp(bAttach);
}
