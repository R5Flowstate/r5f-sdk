//=============================================================================//
//
// Purpose: user command frame time that never drops simulation time.
//
// S30.1 facts: ClSendTick builds each command's frame time as
//   ft = Hitch(cl.m_frameTime) + carry; ft = min(ft, timescale * usercmd_frametime_max)
// and keeps `carry` only for time below usercmd_frametime_min. Hitch is the
// cl_checkForFrametimeHitch smoother: a frame above ringAvg * thresh returns the
// 128-frame average. cl.m_frameTime comes from the host frame time, which
// _Host_RunFrame clamps to [0.001, 0.1] (x timescale).
//
//=============================================================================//
#include <windows.h>
#include <cstdint>
#include <cstring>
#include <cmath>
#include "thirdparty/detours/include/detours.h"
#include "bridge_frametime.h"
#include "array_clamp.h"
#include "bridge_handshake.h"
#include "s30_log.h"
#include "s30_pattern.h"
#include "engine/shared/cmdq_shed.h"

// The Hitch call in ClSendTick, then the timescale object, the carry and the timescale call.
static const char* const s_pszPatternHitchCall =
	"E8 ?? ?? ?? ?? 48 8B 05 ?? ?? ?? ?? 48 8D 0D ?? ?? ?? ?? 0F 28 F0 F3 0F 58 35 ?? ?? ?? ?? FF 90 60 07 00 00 0F 28 CE 0F 28 F8 F3 0F 5E C8";
// ClSendTick's usercmd_frametime_max read: mov rax, [cvar]; movss xmm9, [rax+58h].
static const char* const s_pszPatternFrameTimeMax =
	"48 8B 05 ?? ?? ?? ?? F3 44 0F 10 48 58 48 8B 05 ?? ?? ?? ?? 83 78 5C 00";
// _Host_RunFrame: raw (scaled) frame time stored before the 0.1 clamp.
static const char* const s_pszPatternHostRaw =
	"41 0F 2E F9 7A 2D 75 2B 0F 5A C4 F3 0F 11 25 ?? ?? ?? ?? F2 0F 5D 05";
// _Host_RunFrame: host frame count, then the clamped host frame time.
static const char* const s_pszPatternHostFrameTime =
	"8B 05 ?? ?? ?? ?? 0F 28 CB F3 0F 58 0D ?? ?? ?? ?? 89 05 ?? ?? ?? ?? 45 8B FE 89 05 ?? ?? ?? ?? 41 8B C6 F3 0F 11 1D";

static const int kTimescaleVfunc = 0x760; // ClSendTick: call [rax+760h] on the timescale object
static const int kConVarFloat = 0x58;      // ConVar float value (ClSendTick reads [cvar+58h])

typedef float (*Hitch_t)(float flFrameTime);
typedef float (*Timescale_t)(void* pThis);

static Hitch_t v_Hitch = nullptr;
static void* s_pTimescaleObj = nullptr;
static const float* s_pflCarry = nullptr;      // ClSendTick's below-minimum carry
static uint8_t* const* s_ppFrameTimeMax = nullptr;
static const float* s_pflHostRaw = nullptr;
static const float* s_pflHostFrameTime = nullptr;
static const int* s_pnHostFrame = nullptr;

static float s_flOwed = 0.0f;
static int s_nLastHostFrame = -1;

// Shed requests land on the netchan path; the frame hook drains them.
static volatile LONG64 s_nShedInUs = 0;
static volatile LONG s_nShedFracBits = 0;
static float s_flShed = 0.0f;

struct FrameTimeStats_t
{
	double flWallStart;
	int nFrames;
	int nSmoothed;
	double flSmoothed;  // what the stock smoother would have dropped
	double flHostClamp; // what the host clamp dropped
	double flCarried;   // time delivered in a later command
	double flDropped;   // owed time past one command, dropped anyway
	double flShed;      // dropped on the dedi's request
	int nShedRequests;
};
static FrameTimeStats_t s_stats = {};

static const uint8_t* FrameTime_Rel32(const uint8_t* pInsn, int nDispOffset, int nInsnLen)
{
	int32_t nRel = 0;
	memcpy(&nRel, pInsn + nDispOffset, sizeof(nRel));
	return pInsn + nInsnLen + nRel;
}

static double FrameTime_Now(void)
{
	static LARGE_INTEGER s_freq = {};
	if (!s_freq.QuadPart)
		QueryPerformanceFrequency(&s_freq);
	LARGE_INTEGER now;
	QueryPerformanceCounter(&now);
	return static_cast<double>(now.QuadPart) / static_cast<double>(s_freq.QuadPart);
}

static void FrameTime_Report(void)
{
	const double flNow = FrameTime_Now();
	if (s_stats.flWallStart <= 0.0)
	{
		s_stats.flWallStart = flNow;
		return;
	}
	if (flNow - s_stats.flWallStart < 10.0)
		return;
	if (s_stats.nSmoothed || s_stats.flHostClamp > 0.0 || s_stats.flCarried > 0.0 || s_stats.flDropped > 0.0
		|| s_stats.nShedRequests)
		S30Log("[FT-CARRY] %.0f s, %d frames: stock would drop %.3f s (smoother %d frames %.3f s, host clamp %.3f s); carried %.3f s, dropped %.3f s past one command; shed %.3f s on %d dedi request(s)\n",
			flNow - s_stats.flWallStart, s_stats.nFrames, s_stats.flSmoothed + s_stats.flHostClamp, s_stats.nSmoothed,
			s_stats.flSmoothed, s_stats.flHostClamp, s_stats.flCarried, s_stats.flDropped, s_stats.flShed, s_stats.nShedRequests);
	s_stats = {};
	s_stats.flWallStart = flNow;
}

static float h_Hitch(float flFrameTime)
{
	// Observe the stock smoother (it keeps its own ring) but do not use its result.
	const float flStock = v_Hitch(flFrameTime);
	if (!(flFrameTime >= 0.0f) || !std::isfinite(flFrameTime))
		return flStock;

	if (S30ArrayClamp_TakeFlag())
	{
		S30Log("[ARR-CLAMP] delta carried an element count above the RecvProp's length -- disconnecting\n");
		S30Bridge_Disconnect();
	}

	++s_stats.nFrames;
	if (flStock < flFrameTime)
	{
		++s_stats.nSmoothed;
		s_stats.flSmoothed += flFrameTime - flStock;
	}

	const int nHostFrame = *s_pnHostFrame;
	if (nHostFrame != s_nLastHostFrame)
	{
		s_nLastHostFrame = nHostFrame;
		const float flLost = *s_pflHostRaw - *s_pflHostFrameTime;
		if (flLost > 0.0f && std::isfinite(flLost))
		{
			s_flOwed += flLost;
			s_stats.flHostClamp += flLost;
		}
	}

	const float flMax = *reinterpret_cast<const float*>(*s_ppFrameTimeMax + kConVarFloat);
	void* const* const pVtable = *reinterpret_cast<void* const* const*>(s_pTimescaleObj);
	const Timescale_t pfnTimescale = reinterpret_cast<Timescale_t>(pVtable[kTimescaleVfunc / sizeof(void*)]);
	const float flScale = pfnTimescale(s_pTimescaleObj);
	if (!(flMax > 0.0f) || !(flScale > 0.0f) || !std::isfinite(flMax) || !std::isfinite(flScale))
	{
		FrameTime_Report();
		return flFrameTime;
	}

	const LONG64 nShedInUs = InterlockedExchange64(&s_nShedInUs, 0);
	if (nShedInUs > 0)
	{
		++s_stats.nShedRequests;
		s_flShed = fminf(s_flShed + static_cast<float>(nShedInUs) * 1e-6f, CMDQ_SHED_MAX_OWED);
	}
	// Time owed to the dedi and time it asked back for cancel first.
	const float flCancel = fminf(s_flOwed, s_flShed);
	s_flOwed -= flCancel;
	s_flShed -= flCancel;
	s_stats.flShed += flCancel;

	// ClSendTick adds its carry and clamps the sum to one command; stay inside that.
	const float flCommand = flScale * flMax;
	const float flRoom = flCommand - *s_pflCarry;
	const float flTotal = flFrameTime + s_flOwed;
	const float flOut = flTotal < flRoom ? flTotal : (flRoom > 0.0f ? flRoom : 0.0f);

	if (flOut > flFrameTime)
		s_stats.flCarried += flOut - flFrameTime;
	s_flOwed = flTotal - flOut;
	if (s_flOwed > flCommand)
	{
		s_stats.flDropped += s_flOwed - flCommand;
		s_flOwed = flCommand;
	}

	// The command is predicted from this value, so dropping time here moves no
	// predicted state; the dedi stops shaving commands the client already ran.
	float flResult = flOut;
	if (s_flShed > 0.0f)
	{
		const LONG nFracBits = s_nShedFracBits;
		float flFrac = 0.0f;
		memcpy(&flFrac, &nFracBits, sizeof(flFrac));
		const float flCut = fminf(s_flShed, flOut * flFrac);
		if (flCut > 0.0f)
		{
			flResult = flOut - flCut;
			s_flShed -= flCut;
			s_stats.flShed += flCut;
		}
	}

	FrameTime_Report();
	return flResult;
}

void S30FrameTime_OnFrame(const unsigned char* pFrame, unsigned int nBytes)
{
	if (nBytes != sizeof(CmdqShedFrame_t))
		return;
	CmdqShedFrame_t frame;
	memcpy(&frame, pFrame, sizeof(frame));
	if (frame.nMagic != CMDQ_SHED_MAGIC || !v_Hitch)
		return;
	if (!std::isfinite(frame.flShed) || !std::isfinite(frame.flFrac) || frame.flShed <= 0.0f
		|| frame.flFrac <= 0.0f || frame.flFrac > 0.9f)
		return;

	const float flShed = fminf(frame.flShed, CMDQ_SHED_MAX_REQUEST);
	LONG nFracBits = 0;
	memcpy(&nFracBits, &frame.flFrac, sizeof(nFracBits));
	InterlockedExchange(&s_nShedFracBits, nFracBits);
	InterlockedExchangeAdd64(&s_nShedInUs, static_cast<LONG64>(flShed * 1e6f));

	static volatile LONG s_nLogged = 0;
	if (InterlockedIncrement(&s_nLogged) <= 32)
		S30Log("[CMDQ-SHED] dedi request seq %u: drop %.4f s from coming commands, at most %.0f%% of each\n",
			frame.nSeq, flShed, frame.flFrac * 100.0f);
}

bool S30FrameTime_Install(void)
{
	if (strstr(GetCommandLineA(), "-s30_stockframetime"))
	{
		S30Log("[FT-CARRY] -s30_stockframetime: the engine drops hitch and clamp time (stock)\n");
		return false;
	}

	int nCall = 0, nMax = 0, nRaw = 0, nHost = 0;
	const uint8_t* const pCall = S30Pattern_FindUnique(s_pszPatternHitchCall, &nCall);
	const uint8_t* const pMax = S30Pattern_FindUnique(s_pszPatternFrameTimeMax, &nMax);
	const uint8_t* const pRaw = S30Pattern_FindUnique(s_pszPatternHostRaw, &nRaw);
	const uint8_t* const pHost = S30Pattern_FindUnique(s_pszPatternHostFrameTime, &nHost);
	if (!pCall || !pMax || !pRaw || !pHost)
	{
		S30Log("[FT-CARRY] unresolved (hitch call %d, frametime max %d, host raw %d, host frametime %d matches) -- "
			"hitch and clamp time is dropped, the player clock falls behind on every hitch\n", nCall, nMax, nRaw, nHost);
		return false;
	}

	v_Hitch = reinterpret_cast<Hitch_t>(const_cast<uint8_t*>(FrameTime_Rel32(pCall, 1, 5)));
	s_pTimescaleObj = const_cast<uint8_t*>(FrameTime_Rel32(pCall + 12, 3, 7));
	s_pflCarry = reinterpret_cast<const float*>(FrameTime_Rel32(pCall + 22, 4, 8));
	s_ppFrameTimeMax = reinterpret_cast<uint8_t* const*>(FrameTime_Rel32(pMax, 3, 7));
	s_pflHostRaw = reinterpret_cast<const float*>(FrameTime_Rel32(pRaw + 11, 4, 8));
	s_pnHostFrame = reinterpret_cast<const int*>(FrameTime_Rel32(pHost, 2, 6));
	s_pflHostFrameTime = reinterpret_cast<const float*>(FrameTime_Rel32(pHost + 35, 4, 8));

	const uintptr_t nHitchRva = S30Pattern_Rva(reinterpret_cast<const void*>(v_Hitch));
	DetourTransactionBegin();
	DetourUpdateThread(GetCurrentThread());
	DetourAttach(&reinterpret_cast<PVOID&>(v_Hitch), h_Hitch);
	const LONG nError = DetourTransactionCommit();
	S30Log("[FT-CARRY] hitch smoother @ 0x%llX %s (commit %ld): command frame time carries hitch, host clamp and max-clamp time\n",
		static_cast<unsigned long long>(nHitchRva), nError == NO_ERROR ? "hooked" : "FAILED", nError);
	return nError == NO_ERROR;
}
