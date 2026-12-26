//=============================================================================//
//
// Purpose: the queued packet sender sleeps until its next packet is due.
//
// The sender thread keeps a millisecond clock and sends each queued packet
// once the clock reaches the packet's time. A packet due in 1-2 ms is waited
// for by spinning (net_queuedPackets_SkipSmallSleeps), which under a 120 Hz
// send load keeps one core busy on QueryPerformanceCounter and the queue lock.
// Its wait call is pointed here: the thread sleeps on its wake event and a
// high-resolution timer until shortly before the millisecond the packet is
// due, then the stock loop spins the rest, so packets leave at the same
// clock tick as before.
//
//=============================================================================//
#include "core/stdafx.h"
#include "tier0/dbg.h"
#include "tier0/memory_patch.h"
#include "tier1/cvar.h"
#include "public/tier0/memaddr.h"
#include "engine/server/netmode.h"
#include "queued_packet_wait.h"

static ConVar net_queued_wait_precise("net_queued_wait_precise", "-1", FCVAR_RELEASE | FCVAR_ACCESSIBLE_FROM_THREADS,
	"Queued packet sender: a packet due within 2 ms is waited for with a high-resolution timer instead of a spin. "
	"-1 = auto (on in the 120 Hz netmode, else off); 0 = spin (stock); 1 = on.");
static ConVar net_queued_wait_spin_us("net_queued_wait_spin_us", "200", FCVAR_RELEASE | FCVAR_ACCESSIBLE_FROM_THREADS,
	"Queued packet sender: microseconds before the due millisecond where the timer wait ends and the stock spin "
	"takes over.", true, 0.f, true, 1000.f);

static uint8_t*             s_pSender = nullptr;       // sender thread proc
static const LARGE_INTEGER* s_pClockStart = nullptr;   // QPC at the sender clock's zero
static const int64_t*       s_pTicksPerMs = nullptr;
static const uint8_t*       s_pFakeClock = nullptr;    // set: the clock advances by a fixed step, not QPC
static uint8_t*             s_pWaitCall = nullptr;     // 'call [WaitForSingleObject]'
static void**               s_ppWaitSlot = nullptr;    // near-module pointer the call is redirected through
static int32_t              s_nWaitDispStock = 0;

static DWORD WINAPI QPW_Wait(HANDLE hEvent, DWORD nMs)
{
	if (nMs > 2 || *s_pFakeClock)
		return WaitForSingleObject(hEvent, nMs);
	if (!NetMode_LeverOn(net_queued_wait_precise.GetInt()))
		return WAIT_TIMEOUT;

	static HANDLE s_hTimer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
	const int64_t nTicksPerMs = *s_pTicksPerMs;
	if (!s_hTimer || nTicksPerMs <= 0)
		return WAIT_TIMEOUT;

	LARGE_INTEGER now;
	QueryPerformanceCounter(&now);
	const int64_t nElapsed = now.QuadPart - s_pClockStart->QuadPart;
	int64_t nNowMs = nElapsed / nTicksPerMs;
	// The loop read its clock a few microseconds before this call; just past a
	// boundary the due time may belong to the previous millisecond, so wake early.
	if (nElapsed - nNowMs * nTicksPerMs < nTicksPerMs / 50)
		--nNowMs;

	const int64_t nSpin = nTicksPerMs * net_queued_wait_spin_us.GetInt() / 1000;
	const int64_t nRemain = s_pClockStart->QuadPart + (nNowMs + nMs) * nTicksPerMs - nSpin - now.QuadPart;
	if (nRemain <= 0)
		return WAIT_TIMEOUT;

	LARGE_INTEGER due;
	due.QuadPart = -(nRemain * 10000 / nTicksPerMs);  // relative, 100 ns units
	if (!due.QuadPart || !SetWaitableTimerEx(s_hTimer, &due, 0, nullptr, nullptr, nullptr, 0))
		return WAIT_TIMEOUT;

	const HANDLE handles[2] = { hEvent, s_hTimer };
	const DWORD nRet = WaitForMultipleObjects(2, handles, FALSE, nMs + 1);
	if (nRet == WAIT_OBJECT_0)
	{
		CancelWaitableTimer(s_hTimer);
		return WAIT_OBJECT_0;
	}
	return WAIT_TIMEOUT;
}

void VQueuedPacketWait::GetAdr(void) const
{
	LogFunAdr("QueuedPacketSender_Thread", s_pSender);
	LogVarAdr("QueuedPacketSender_ClockStart", s_pClockStart);
	LogVarAdr("QueuedPacketSender_TicksPerMs", s_pTicksPerMs);
}

void VQueuedPacketWait::GetFun(void) const
{
	Module_FindPattern(g_GameDll,
		"48 8B C4 53 55 56 57 41 54 41 55 41 56 41 57 48 81 EC 88 02 00 00 0F 29 70 A8 4C 8B F9")
		.GetPtr(s_pSender);
}

void VQueuedPacketWait::GetVar(void) const
{
	if (!s_pSender)
		return;

	const CMemory fn(reinterpret_cast<uintptr_t>(s_pSender));
	const CMemory start = fn.Offset(0x66);
	const CMemory tpm = fn.Offset(0x82);
	const CMemory fake = fn.Offset(0x8F);
	const CMemory call = fn.Offset(0xD6);
	if (!start.CheckOpCodes({ 0x48, 0x8D, 0x0D }) || !tpm.CheckOpCodes({ 0x48, 0x89, 0x15 })
		|| !fake.CheckOpCodes({ 0x80, 0x3D }) || !call.CheckOpCodes({ 0xFF, 0x15 }))
	{
		Warning(eDLL_T::SERVER, "[QUEUED-WAIT] sender loop shape mismatch at %p -- stock spin\n", fn.RCast<void*>());
		s_pSender = nullptr;
		return;
	}
	s_pClockStart = start.ResolveRelativeAddress(3, 7).RCast<const LARGE_INTEGER*>();
	s_pTicksPerMs = tpm.ResolveRelativeAddress(3, 7).RCast<const int64_t*>();
	s_pFakeClock = fake.ResolveRelativeAddress(2, 7).RCast<const uint8_t*>();
	s_pWaitCall = call.RCast<uint8_t*>();
}

void VQueuedPacketWait::Detour(const bool bAttach) const
{
	if (!s_pWaitCall)
		return;

	if (!bAttach)
	{
		if (s_ppWaitSlot)
			Mem_PatchCode(s_pWaitCall + 2, &s_nWaitDispStock, sizeof(s_nWaitDispStock));
		return;
	}

	s_ppWaitSlot = reinterpret_cast<void**>(Mem_AllocNearModule(g_GameDll, sizeof(void*)));
	if (!s_ppWaitSlot)
	{
		Warning(eDLL_T::SERVER, "[QUEUED-WAIT] no memory near the module -- stock spin\n");
		return;
	}
	*s_ppWaitSlot = reinterpret_cast<void*>(&QPW_Wait);
	memcpy(&s_nWaitDispStock, s_pWaitCall + 2, sizeof(s_nWaitDispStock));
	const int32_t nDisp = static_cast<int32_t>(reinterpret_cast<uint8_t*>(s_ppWaitSlot) - (s_pWaitCall + 6));
	if (!Mem_PatchCode(s_pWaitCall + 2, &nDisp, sizeof(nDisp)))
		Warning(eDLL_T::SERVER, "[QUEUED-WAIT] call patch failed -- stock spin\n");
}
