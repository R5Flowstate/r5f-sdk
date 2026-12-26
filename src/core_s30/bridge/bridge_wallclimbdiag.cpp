//=============================================================================//
//
// Purpose: [WALLCLIMB-CL] diagnostic. See bridge_wallclimbdiag_s30.h.
//
// The setup refuses on four play-animation gates and the melee flag, then
// traces along -wallNormal from the base eye. Each decision is logged once per
// predicted time so it joins the dedi's [WALLCLIMB-SV] line on t=.
//
//=============================================================================//
#include <windows.h>
#include <cstdint>
#include <cstdio>
#include "thirdparty/detours/include/detours.h"
#include "s30_pattern.h"
#include "bridge_wallclimbdiag.h"
#include "s30_image.h"
#include "s30_log.h"

static const uintptr_t kGlobalsPtr = 0x1B4D4A0; // curtime at +0x10

// S30 C_Player.
static const int PLAYER_WEAPON_DISABLED = 0x1A79; // m_weaponDisabledFlags
static const int PLAYER_WALL_NORMAL     = 0x2B38; // wall-run normal
static const int PLAYER_WALLCLIMB_SETUP = 0x2C7C;
static const int PLAYER_PLAYANIM_TYPE   = 0x3068;
static const int PLAYER_MELEE_ACTIVE    = 0x337C;

// Setup prologue; the four gate calls and the eye call sit at fixed offsets in it.
static const char* const s_pszPatternSetup =
	"48 89 5C 24 18 48 89 7C 24 20 55 48 8D AC 24 10 FE FF FF 48 81 EC F0 02 00 00 48 8B FA 48 8B D9 E8 ?? ?? ?? ?? 84 C0 0F 85";
static const int kGateCalls[4] = { 0x20, 0x30, 0x40, 0x50 };
static const int kEyeCall = 0x98;

typedef __int64 (*Setup_t)(uint8_t* pPlayer, void* pHull);
typedef bool (*Gate_t)(uint8_t* pPlayer);
typedef float* (*Eye_t)(uint8_t* pPlayer, float* pOut);

static Setup_t v_Setup = nullptr;
static Gate_t s_gates[4] = {};
static Eye_t s_eye = nullptr;

static volatile LONG s_nLines = 0;
static const LONG kMaxLines = 600;
static float s_flLastTime = -1.0f;
static int s_nLastOutcome = -1;

static float WallClimbCl_Now(void)
{
	const uint8_t* const pGlobals = *reinterpret_cast<const uint8_t* const*>(S30Image_Base() + kGlobalsPtr);
	return pGlobals ? *reinterpret_cast<const float*>(pGlobals + 0x10) : 0.0f;
}

static void* WallClimbCl_CallTarget(const uint8_t* pCall)
{
	if (pCall[0] != 0xE8)
		return nullptr;
	return const_cast<uint8_t*>(pCall + 5 + *reinterpret_cast<const int32_t*>(pCall + 1));
}

static __int64 h_Setup(uint8_t* pPlayer, void* pHull)
{
	if (!pPlayer || s_nLines >= kMaxLines)
		return v_Setup(pPlayer, pHull);

	const uint8_t nPre = pPlayer[PLAYER_WALLCLIMB_SETUP];
	int nGate = 0;
	for (int i = 0; i < 4 && !nGate; ++i)
		if (s_gates[i](pPlayer))
			nGate = i + 1;
	const uint8_t nMelee = pPlayer[PLAYER_MELEE_ACTIVE];
	float eye[3] = {};
	s_eye(pPlayer, eye);

	const __int64 nResult = v_Setup(pPlayer, pHull);
	const uint8_t nPost = pPlayer[PLAYER_WALLCLIMB_SETUP];

	const float t = WallClimbCl_Now();
	const int nOutcome = nPost * 2 + nPre;
	if (t == s_flLastTime && nOutcome == s_nLastOutcome)
		return nResult;
	// Repeated refusals only every 0.1 s; every set or clear is kept.
	if (nPre == nPost && nOutcome == s_nLastOutcome && t - s_flLastTime < 0.1f && t >= s_flLastTime)
		return nResult;
	s_flLastTime = t;
	s_nLastOutcome = nOutcome;
	if (InterlockedIncrement(&s_nLines) > kMaxLines)
		return nResult;

	const char* pszWhy = nGate ? "gate" : (nMelee ? "melee" : "trace");
	const float* const n = reinterpret_cast<const float*>(pPlayer + PLAYER_WALL_NORMAL);
	S30LogFile("[WALLCLIMB-CL] t=%.3f setUp %u->%u %s%s gate=%d melee=%u playAnim=%d wpnDis=%02X"
		" eye=%.2f %.2f %.2f n=%.3f %.3f %.3f\n",
		t, nPre, nPost, (nPost || nPre) ? "" : "refused:", (nPost || nPre) ? "" : pszWhy, nGate, nMelee,
		*reinterpret_cast<const int*>(pPlayer + PLAYER_PLAYANIM_TYPE), pPlayer[PLAYER_WEAPON_DISABLED],
		eye[0], eye[1], eye[2], n[0], n[1], n[2]);
	return nResult;
}

bool S30WallClimbDiag_Install(void)
{
	int nMatches = 0;
	uint8_t* const pSetup = static_cast<uint8_t*>(S30Pattern_FindUnique(s_pszPatternSetup, &nMatches));
	if (!pSetup)
	{
		S30Log("[WALLCLIMB-CL] setup unresolved (%d matches) -- probe off\n", nMatches);
		return false;
	}
	for (int i = 0; i < 4; ++i)
		s_gates[i] = reinterpret_cast<Gate_t>(WallClimbCl_CallTarget(pSetup + kGateCalls[i]));
	s_eye = reinterpret_cast<Eye_t>(WallClimbCl_CallTarget(pSetup + kEyeCall));
	for (int i = 0; i < 4; ++i)
	{
		if (!s_gates[i] || !s_eye)
		{
			S30Log("[WALLCLIMB-CL] setup gate/eye calls moved -- probe off\n");
			return false;
		}
	}

	v_Setup = reinterpret_cast<Setup_t>(pSetup);
	DetourTransactionBegin();
	DetourUpdateThread(GetCurrentThread());
	DetourAttach(&reinterpret_cast<PVOID&>(v_Setup), h_Setup);
	const LONG nError = DetourTransactionCommit();
	S30Log("[WALLCLIMB-CL] climb setup %s\n", nError == NO_ERROR ? "hooked" : "FAILED");
	return nError == NO_ERROR;
}
