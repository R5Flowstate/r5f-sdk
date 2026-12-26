//=============================================================================//
//
// Purpose: [GRAPPLE-CL] diagnostic. See bridge_grapplediag_s30.h.
//
// The gate needs m_playAnimationType == 6, the view-offset entity resolving to
// the predicted first-person proxy, the grapple active (or its attach-pending
// byte), and the proxy's local anim-active byte. Play is the only writer of 6
// on this side; the fire skips it when neither grapple sequence resolves on the
// proxy's model.
//
//=============================================================================//
#include <windows.h>
#include <intrin.h>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include "thirdparty/detours/include/detours.h"
#include "s30_pattern.h"
#include "bridge_grapplediag.h"
#include "s30_image.h"
#include "s30_log.h"

static const uintptr_t kEntityHandleTable = 0x58D4A18; // 32-byte slots, serial at +8
static const uintptr_t kGlobalsPtr = 0x1B4D4A0; // curtime at +0x10

// S30 C_Player.
static const int PLAYER_WALLCLIMB_SETUP = 0x2C7C;
static const int PLAYER_GRAPPLE_POINTS  = 0x2DD4; // m_grapple.m_grapplePointCount
static const int PLAYER_GRAPPLE_PENDING = 0x2DDB;
static const int PLAYER_GRAPPLE_ACTIVE  = 0x2E18; // m_grappleActive
static const int PLAYER_VIEWOFFSET_ENT  = 0x2E88; // m_viewOffsetEntity.viewOffsetEntityHandle
static const int PLAYER_PLAYANIM_TYPE   = 0x3068; // m_playAnimationType (grapple = 6)
static const int PLAYER_PLAYANIM_DETACH = 0x306C; // m_detachGrappleOnPlayAnimationEnd
static const int PLAYER_PLAYANIM_NEXT   = 0x306E; // m_playAnimationNext, two int16
static const int PLAYER_FP_PROXY        = 0x387C; // m_predictedFirstPersonProxy

// S30 C_PredictedFirstPersonProxy.
static const int PROXY_MODELINDEX     = 0x60;
static const int PROXY_SEQ_GATE       = 0xE8;   // float the reselect requires > 0
static const int PROXY_NET_ANIMACTIVE = 0x9A0;  // m_animActive on the wire (datamap m_networkAnimActive)
static const int PROXY_NET_ANIMPREV   = 0x9A1;
static const int PROXY_ANIMACTIVE     = 0x9A2;  // local anim-active the gate reads
static const int PROXY_STUDIOHDR      = 0x1000; // CStudioHdr*, studiohdr_t* at +8
static const int PROXY_ROPE_ATTACH    = 0x1643; // grapple_rope, else l_hand

static const char* const s_pszPatternPlay =
	"48 89 5C 24 08 48 89 6C 24 10 48 89 74 24 18 57 41 56 41 57 48 83 EC 20 45 0F B7 F0 0F B7 F2 48 8B D9 E8 ?? ?? ?? ?? 8B 83 7C 38 00 00";
static const char* const s_pszPatternStop =
	"40 57 48 83 EC 20 83 B9 68 30 00 00 06 48 8B F9 0F 85";
static const char* const s_pszPatternFire =
	"40 53 56 57 48 81 EC 20 01 00 00 48 8B D9 0F 29 BC 24 00 01 00 00 48 8B 0D ?? ?? ?? ?? 48 8B F2 48 8B 01 FF 90 78 07 00 00";

typedef __int64 (*Play_t)(uint8_t* pPlayer, uint16_t nSequence, int16_t nNext);
typedef void (*Stop_t)(uint8_t* pPlayer);
typedef char (*Fire_t)(uint8_t* pPlayer, float* pDir);

static Play_t v_Play = nullptr;
static Stop_t v_Stop = nullptr;
static Fire_t v_Fire = nullptr;

static volatile LONG s_nLines = 0;
static const LONG kMaxLines = 800;
static volatile LONG s_nPlays = 0;

struct GrappleClState_t
{
	int nType;
	int nNext0;
	int nNext1;
	uint32_t nViewEnt;
	uint32_t nProxy;
	uint8_t* pViewEnt;
	uint8_t* pProxy;
	int nPoints;
	uint8_t nActive;
	uint8_t nPending;
	uint8_t nWall;
	uint8_t nDetach;
	uint8_t nNetAnim;
	uint8_t nNetAnimPrev;
	uint8_t nAnim;
	uint8_t nRopeAttach;
	int nModelIndex;
	float flSeqGate;
	char szModel[64];
};

static uint8_t* GrappleCl_Resolve(const uint32_t nHandle)
{
	if (nHandle == 0xFFFFFFFFu)
		return nullptr;
	const uint8_t* const pSlot = reinterpret_cast<const uint8_t*>(S30Image_Base() + kEntityHandleTable) + 0x20 * static_cast<uint16_t>(nHandle);
	if (*reinterpret_cast<const uint32_t*>(pSlot + 8) != (nHandle >> 16))
		return nullptr;
	return *reinterpret_cast<uint8_t* const*>(pSlot);
}

static float GrappleCl_Now(void)
{
	const uint8_t* const pGlobals = *reinterpret_cast<const uint8_t* const*>(S30Image_Base() + kGlobalsPtr);
	return pGlobals ? *reinterpret_cast<const float*>(pGlobals + 0x10) : 0.0f;
}

// Name stored in the proxy's studio header; scanned for the "mdl/" prefix so no
// header-version field offset is assumed.
static void GrappleCl_ModelName(const uint8_t* pProxy, char* pszOut, size_t nOut)
{
	strcpy_s(pszOut, nOut, "-");
	const uint8_t* const pStudio = *reinterpret_cast<const uint8_t* const*>(pProxy + PROXY_STUDIOHDR);
	if (!pStudio)
		return;
	const char* const pHdr = *reinterpret_cast<const char* const*>(pStudio + 8);
	if (!pHdr)
		return;
	strcpy_s(pszOut, nOut, "?");
	for (int i = 0; i + 4 <= 0x100; ++i)
	{
		if (memcmp(pHdr + i, "mdl/", 4) != 0)
			continue;
		size_t n = 0;
		while (n + 1 < nOut && pHdr[i + n] >= 0x20 && pHdr[i + n] < 0x7F)
		{
			pszOut[n] = pHdr[i + n];
			++n;
		}
		pszOut[n] = '\0';
		return;
	}
}

static bool GrappleCl_Capture(uint8_t* p, GrappleClState_t& s)
{
	__try
	{
		s.nType = *reinterpret_cast<const int*>(p + PLAYER_PLAYANIM_TYPE);
		s.nNext0 = *reinterpret_cast<const int16_t*>(p + PLAYER_PLAYANIM_NEXT);
		s.nNext1 = *reinterpret_cast<const int16_t*>(p + PLAYER_PLAYANIM_NEXT + 2);
		s.nViewEnt = *reinterpret_cast<const uint32_t*>(p + PLAYER_VIEWOFFSET_ENT);
		s.nProxy = *reinterpret_cast<const uint32_t*>(p + PLAYER_FP_PROXY);
		s.pViewEnt = GrappleCl_Resolve(s.nViewEnt);
		s.pProxy = GrappleCl_Resolve(s.nProxy);
		s.nPoints = *reinterpret_cast<const int*>(p + PLAYER_GRAPPLE_POINTS);
		s.nActive = p[PLAYER_GRAPPLE_ACTIVE];
		s.nPending = p[PLAYER_GRAPPLE_PENDING];
		s.nWall = p[PLAYER_WALLCLIMB_SETUP];
		s.nDetach = p[PLAYER_PLAYANIM_DETACH];
		s.nNetAnim = s.nNetAnimPrev = s.nAnim = s.nRopeAttach = 0;
		s.nModelIndex = -1;
		s.flSeqGate = 0.0f;
		strcpy_s(s.szModel, "-");
		if (s.pProxy)
		{
			const uint8_t* const q = s.pProxy;
			s.nNetAnim = q[PROXY_NET_ANIMACTIVE];
			s.nNetAnimPrev = q[PROXY_NET_ANIMPREV];
			s.nAnim = q[PROXY_ANIMACTIVE];
			s.nRopeAttach = q[PROXY_ROPE_ATTACH];
			s.nModelIndex = *reinterpret_cast<const int*>(q + PROXY_MODELINDEX);
			s.flSeqGate = *reinterpret_cast<const float*>(q + PROXY_SEQ_GATE);
			GrappleCl_ModelName(q, s.szModel, sizeof(s.szModel));
		}
		return true;
	}
	__except (EXCEPTION_EXECUTE_HANDLER)
	{
		InterlockedExchange(&s_nLines, kMaxLines);
		S30Log("[GRAPPLE-CL] read faulted -- probe off\n");
		return false;
	}
}

static bool GrappleCl_TakeLine(void)
{
	if (s_nLines >= kMaxLines)
		return false;
	return InterlockedIncrement(&s_nLines) <= kMaxLines;
}

static void GrappleCl_Log(const char* pszEvent, const char* pszVerdict, const void* pCaller, const GrappleClState_t& s)
{
	S30LogFile("[GRAPPLE-CL] t=%.3f %s %s from 0x%llX | terms type%c view%c active%c anim%c"
		" | type %d next %d/%d detach %u wall %u act %u pend %u pts %d"
		" | viewEnt %08X proxy %08X%s | net %u/%u anim %u gate %.3f rope %u mdl %d '%s'\n",
		GrappleCl_Now(), pszEvent, pszVerdict, static_cast<unsigned long long>(S30Pattern_Rva(pCaller)),
		(s.nType == 6) ? '+' : '-', (s.pViewEnt == s.pProxy) ? '+' : '-',
		(s.nActive || s.nPending) ? '+' : '-', (s.pProxy && s.nAnim) ? '+' : '-',
		s.nType, s.nNext0, s.nNext1, s.nDetach, s.nWall, s.nActive, s.nPending, s.nPoints,
		s.nViewEnt, s.nProxy, s.pProxy ? "" : " (unresolved)",
		s.nNetAnim, s.nNetAnimPrev, s.nAnim, s.flSeqGate, s.nRopeAttach, s.nModelIndex, s.szModel);
}

static __int64 h_Play(uint8_t* pPlayer, uint16_t nSequence, int16_t nNext)
{
	InterlockedIncrement(&s_nPlays);
	GrappleClState_t pre = {};
	const bool bPre = pPlayer && s_nLines < kMaxLines && GrappleCl_Capture(pPlayer, pre);
	const __int64 nResult = v_Play(pPlayer, nSequence, nNext);
	GrappleClState_t post = {};
	if (bPre && GrappleCl_Capture(pPlayer, post) && GrappleCl_TakeLine())
	{
		char szVerdict[48];
		sprintf_s(szVerdict, "seq %u next %d type %d->%d", nSequence, nNext, pre.nType, post.nType);
		GrappleCl_Log("play", szVerdict, _ReturnAddress(), post);
	}
	return nResult;
}

static void h_Stop(uint8_t* pPlayer)
{
	GrappleClState_t pre = {};
	const bool bPre = pPlayer && s_nLines < kMaxLines && GrappleCl_Capture(pPlayer, pre);
	v_Stop(pPlayer);
	if (bPre && pre.nType == 6 && GrappleCl_TakeLine())
		GrappleCl_Log("stop", "type 6->0", _ReturnAddress(), pre);
}

// Same term order as the fire's own Play gate; what is left after the proxy is
// the two grapple sequence lookups on the proxy's model.
static char h_Fire(uint8_t* pPlayer, float* pDir)
{
	GrappleClState_t pre = {};
	const bool bPre = pPlayer && s_nLines < kMaxLines && GrappleCl_Capture(pPlayer, pre);
	const LONG nPlaysBefore = s_nPlays;
	const char cResult = v_Fire(pPlayer, pDir);
	if (!bPre || pre.nActive)
		return cResult;

	GrappleClState_t post = {};
	if (!GrappleCl_Capture(pPlayer, post) || !post.nActive)
		return cResult;

	const char* pszVerdict = "no-sequence";
	if (s_nPlays != nPlaysBefore)
		pszVerdict = "play";
	else if (post.nWall)
		pszVerdict = "wall";
	else if (post.nType != 0 && post.nType != 6)
		pszVerdict = "type";
	else if (!post.pProxy)
		pszVerdict = "no-proxy";
	if (GrappleCl_TakeLine())
		GrappleCl_Log("fire", pszVerdict, _ReturnAddress(), post);
	return cResult;
}

static bool GrappleCl_FindTarget(const char* pszName, const char* pszPattern, void** ppTarget)
{
	int nMatches = 0;
	*ppTarget = S30Pattern_FindUnique(pszPattern, &nMatches);
	if (!*ppTarget)
		S30Log("[GRAPPLE-CL] %s unresolved (%d matches) -- probe off\n", pszName, nMatches);
	return *ppTarget != nullptr;
}

bool S30GrappleDiag_Install(void)
{
	// The gate check (m_playAnimationType == 6) is not hooked: it is a leaf its
	// callers rely on to leave rcx intact, and a detour there hands them garbage.
	bool bOk = GrappleCl_FindTarget("play", s_pszPatternPlay, reinterpret_cast<void**>(&v_Play));
	bOk &= GrappleCl_FindTarget("stop", s_pszPatternStop, reinterpret_cast<void**>(&v_Stop));
	bOk &= GrappleCl_FindTarget("fire", s_pszPatternFire, reinterpret_cast<void**>(&v_Fire));
	if (!bOk)
		return false;

	DetourTransactionBegin();
	DetourUpdateThread(GetCurrentThread());
	DetourAttach(&reinterpret_cast<PVOID&>(v_Play), h_Play);
	DetourAttach(&reinterpret_cast<PVOID&>(v_Stop), h_Stop);
	DetourAttach(&reinterpret_cast<PVOID&>(v_Fire), h_Fire);
	const LONG nError = DetourTransactionCommit();
	S30Log("[GRAPPLE-CL] play/stop/fire %s\n", nError == NO_ERROR ? "hooked" : "FAILED");
	return nError == NO_ERROR;
}
