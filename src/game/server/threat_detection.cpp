//=============================================================================//
//
// Purpose: threat detection listener pass on the engine job workers, and the
// listener update rate.
//
//=============================================================================//
#include "core/stdafx.h"
#include "tier0/dbg.h"
#include "tier1/cvar.h"
#include "public/tier0/memaddr.h"
#include "engine/server/server_bench.h"
#include "engine/server/netmode.h"
#include "game/server/parallel_movement.h"
#include "threat_detection.h"

#include <intrin.h>

static ConVar sv_parallel_threats("sv_parallel_threats", "-1", FCVAR_RELEASE,
	"Threat detection: 1 = each listener's pass over the gathered threats runs on the engine job workers; "
	"0 = all listeners in turn on one job; -1 = auto (1 in the 120 Hz netmode, else 0).",
	true, -1.f, true, 1.f);

static ConVar sv_threat_detection_rate("sv_threat_detection_rate", "20", FCVAR_RELEASE,
	"Threat detection listener update rate in Hz. Listeners are split into groups that take turns, so each "
	"one updates at this rate with the time since its last update (20 = the stock 20 Hz server). 0 = every listener on every snapshot tick.",
	true, 0.f, true, 120.f);

static void     (*v_ThreatDetection_Gather)(void) = nullptr;
static void     (*v_ThreatDetection_Listener)(uint32_t nListener) = nullptr;
static uint32_t* s_pnThreatListeners = nullptr;
// Seconds since the last pass; every listener accumulator scales by it.
static float*   s_pflThreatDelta = nullptr;
static uint8_t* s_pThreatListenerRecords = nullptr;

static constexpr ptrdiff_t TD_LISTENER_STRIDE     = 0x1A80;
static constexpr ptrdiff_t TD_LISTENER_OFF_HANDLE = 0x1A40;

static constexpr int TD_MAX_GROUPS    = 128;
static constexpr int TD_MAX_LISTENERS = 1024;

static float    s_flGroupTime[TD_MAX_GROUPS];
static int      s_nGroups = 1;
static uint32_t s_nGroupTurn = 0;
static int      s_dueListeners[TD_MAX_LISTENERS];

static void TD_RunListener(const int nListener)
{
	const uint64_t nStart = g_bBenchProfile.load(std::memory_order_relaxed) ? __rdtsc() : 0;
	v_ThreatDetection_Listener(static_cast<uint32_t>(nListener));
	if (nStart)
		BenchProfile_Add(BENCH_THREATLISTENER, __rdtsc() - nStart);
}

static void TD_RunDueListener(const int nItem)
{
	TD_RunListener(s_dueListeners[nItem]);
}

static bool TD_ParallelOn(void)
{
	const int nMode = sv_parallel_threats.GetInt();
	return (nMode < 0 ? NetMode_Overhauled() : nMode > 0) && ParallelMove_ForEachReady();
}

static void TD_RunListeners(const int nCount, const ParallelMoveItem_t pfnItem)
{
	if (TD_ParallelOn())
	{
		ParallelMove_ForEach(nCount, pfnItem);
		return;
	}
	for (int i = 0; i < nCount; ++i)
		pfnItem(i);
}

static int TD_GroupCount(const float flDelta)
{
	const float flRate = sv_threat_detection_rate.GetFloat();
	if (flRate <= 0.f || flDelta <= 0.f || !s_pflThreatDelta || !s_pThreatListenerRecords)
		return 1;

	const int nGroups = static_cast<int>(1.0f / (flRate * flDelta) + 0.5f);
	return Clamp(nGroups, 1, TD_MAX_GROUPS);
}

// Runs only the group whose turn it is, with the time that group has waited.
// The engine's per-tick delta is restored before returning: the apply that
// follows decays the script threat zones by it.
static void TD_RunGroupTurn(const uint32_t nListeners, const int nGroups)
{
	const float flDelta = *s_pflThreatDelta;

	if (nGroups != s_nGroups)
	{
		s_nGroups = nGroups;
		s_nGroupTurn = 0;
		for (int g = 0; g < TD_MAX_GROUPS; ++g)
			s_flGroupTime[g] = 0.f;
		DevMsg(eDLL_T::SERVER, "[THREATS] listener rate %.0f Hz: %d groups take turns\n",
			sv_threat_detection_rate.GetFloat(), nGroups);
	}

	for (int g = 0; g < nGroups; ++g)
		s_flGroupTime[g] += flDelta;

	const int nTurn = static_cast<int>(s_nGroupTurn++ % static_cast<uint32_t>(nGroups));

	int nDue = 0;
	const uint32_t nCap = (nListeners < TD_MAX_LISTENERS) ? nListeners : TD_MAX_LISTENERS;
	for (uint32_t i = 0; i < nCap; ++i)
	{
		const uint32_t nHandle = *reinterpret_cast<const uint32_t*>(
			s_pThreatListenerRecords + TD_LISTENER_STRIDE * i + TD_LISTENER_OFF_HANDLE);
		if (static_cast<int>((nHandle & 0xFFFF) % static_cast<uint32_t>(nGroups)) == nTurn)
			s_dueListeners[nDue++] = static_cast<int>(i);
	}

	*s_pflThreatDelta = s_flGroupTime[nTurn];
	s_flGroupTime[nTurn] = 0.f;
	TD_RunListeners(nDue, &TD_RunDueListener);
	*s_pflThreatDelta = flDelta;
}

// The gather fills the threat list, then visits the listeners; with the count
// held at zero it only gathers, and the listeners run after it.
static void Hook_ThreatDetection_Gather(void)
{
	const CBenchScope bench(BENCH_THREATJOB);
	const int nGroups = s_pflThreatDelta ? TD_GroupCount(*s_pflThreatDelta) : 1;
	if (nGroups <= 1 && !TD_ParallelOn())
	{
		s_nGroups = 1;
		return v_ThreatDetection_Gather();
	}

	const uint32_t nListeners = *s_pnThreatListeners;
	*s_pnThreatListeners = 0;
	v_ThreatDetection_Gather();
	*s_pnThreatListeners = nListeners;

	if (nGroups <= 1)
	{
		s_nGroups = 1;
		TD_RunListeners(static_cast<int>(nListeners), &TD_RunListener);
		return;
	}
	TD_RunGroupTurn(nListeners, nGroups);
}

///////////////////////////////////////////////////////////////////////////////
void VThreatDetection::GetAdr(void) const
{
	LogFunAdr("ThreatDetection_Gather", v_ThreatDetection_Gather);
	LogFunAdr("ThreatDetection_Listener", v_ThreatDetection_Listener);
	LogVarAdr("ThreatDetection_ListenerCount", s_pnThreatListeners);
	LogVarAdr("ThreatDetection_Delta", s_pflThreatDelta);
	LogVarAdr("ThreatDetection_Listeners", s_pThreatListenerRecords);
}

void VThreatDetection::GetFun(void) const
{
	// Job body: gather loop over the players, then +0x9A cmp [rip+listener count], edi;
	// +0xA4 call ListenerPass(index).
	const CMemory gather = Module_FindPattern(g_GameDll,
		"48 89 5C 24 08 57 48 83 EC 20 4C 8B 05 ?? ?? ?? ?? 48 8D 05 ?? ?? ?? ?? 33 FF 48 89 44 24 38 89 3D ?? ?? ?? ?? BB 01 00 00 00");
	if (!gather || !gather.Offset(0x9A).CheckOpCodes({ 0x39, 0x3D }) || !gather.Offset(0xA4).CheckOpCodes({ 0xE8 }))
	{
		Warning(eDLL_T::SERVER, "[THREATS] threat detection job pattern unresolved -- sv_parallel_threats has no effect\n");
		return;
	}
	gather.GetPtr(v_ThreatDetection_Gather);
	gather.Offset(0xA4).FollowNearCall().GetPtr(v_ThreatDetection_Listener);
	s_pnThreatListeners = gather.Offset(0x9A).ResolveRelativeAddress(0x2, 0x6).RCast<uint32_t*>();

	// Listener pass: +0x16 imul r15, rax, 1A80h; +0x1D lea rax, [rip+records]; +0x27 mov ecx, [r15+1A40h].
	const CMemory listener(reinterpret_cast<uintptr_t>(v_ThreatDetection_Listener));
	if (listener.Offset(0x16).CheckOpCodes({ 0x4C, 0x69, 0xF8, 0x80, 0x1A, 0x00, 0x00 })
		&& listener.Offset(0x1D).CheckOpCodes({ 0x48, 0x8D, 0x05 })
		&& listener.Offset(0x27).CheckOpCodes({ 0x41, 0x8B, 0x8F, 0x40, 0x1A, 0x00, 0x00 }))
	{
		s_pThreatListenerRecords = listener.Offset(0x1D).ResolveRelativeAddress(0x3, 0x7).RCast<uint8_t*>();
	}

	// Category decay: movss xmm0, [rip+delta]; sub rdx, 14h; dec r9; ... mulss xmm0, [rdx+4]; subss xmm1, xmm0.
	Module_FindPattern(g_GameDll,
		"F3 0F 10 05 ?? ?? ?? ?? 48 83 EA 14 49 FF C9 F3 0F 10 0A F3 0F 59 42 04 F3 0F 5C C8 0F 2F D1")
		.ResolveRelativeAddressSelf(0x4, 0x8).GetPtr(s_pflThreatDelta);

	if (!s_pThreatListenerRecords || !s_pflThreatDelta)
		Warning(eDLL_T::SERVER, "[THREATS] listener records %p / delta %p unresolved -- sv_threat_detection_rate has no effect\n",
			s_pThreatListenerRecords, s_pflThreatDelta);
}

void VThreatDetection::Detour(const bool bAttach) const
{
	if (!v_ThreatDetection_Gather || !v_ThreatDetection_Listener || !s_pnThreatListeners)
		return;
	DetourSetup(&v_ThreatDetection_Gather, &Hook_ThreatDetection_Gather, bAttach);
}
