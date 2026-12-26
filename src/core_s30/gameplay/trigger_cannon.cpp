//=============================================================================//
//
// Purpose: gravity-cannon air-control lock, client half.
//
// The dedi strips the along-the-launch component of the wish direction for the
// length of a gravity-cannon flight. S30's AirMove does that only while the
// launcher-flight status effect is up, and the cannon launch never raises it,
// so this applies the same projection from the trigger the predicted launch
// was handed, over the trigger's solved flight time stamped at launch.
//
// The lock is armed when the predicted launch is taken and is read on AirMove
// entry only.
//
//=============================================================================//
#include <windows.h>
#include <cstdint>
#include <cmath>
#include "thirdparty/detours/include/detours.h"
#include "trigger_cannon.h"
#include "concommand.h"
#include "s30_image.h"
#include "s30_log.h"
#include "s30_pattern.h"

static const char* const s_pszPatternLaunch =
	"4C 8B DC 49 89 6B 20 41 56 48 81 EC C0 00 00 00 F3 0F 10 8A F8 09 00 00 0F 57 C0 0F 2F C8";
static const char* const s_pszPatternAirMove =
	"48 8B C4 55 56 48 8D A8 F8 FB FF FF 48 81 EC F8 04 00 00 8B 15 ?? ?? ?? ?? 4C 8D 8D 10 04 00 00 0F 29 70 B8 48 8B F1";

static const ptrdiff_t CTX_PLAYER = 0x08;
static const ptrdiff_t CTX_MOVEDATA = 0x10;
static const ptrdiff_t MV_WISHDIR = 0x70;
static const ptrdiff_t PL_DEBOUNCE = 0x34C;
static const ptrdiff_t TRIG_FLIGHTTIME = 0xA00;
static const ptrdiff_t TRIG_LAUNCHDIR = 0xA74;
static const uintptr_t kGlobalsPtr = 0x1B4D4A0; // curtime +0x10
static const float kMinHoriz = 1e-6f;

typedef void (*Launch_t)(void* ctx, void* pTrigger);
typedef int64_t (*AirMove_t)(void* ctx, float flFrameTime, char bFlag);
static Launch_t v_Launch = nullptr;
static AirMove_t v_AirMove = nullptr;

static const float* s_pflLock = nullptr;
static const float* s_pflMaxTime = nullptr;

// Movement only runs for the locally predicted player, so one window is enough.
static const void* s_pLockedPlayer = nullptr;
static float s_flLockExpire = 0.0f;
static float s_flLockDirX = 0.0f;
static float s_flLockDirY = 0.0f;

static float Cannon_CurTime(void)
{
	const uint8_t* const pGlobals = *reinterpret_cast<const uint8_t* const*>(S30Image_Base() + kGlobalsPtr);
	return pGlobals ? *reinterpret_cast<const float*>(pGlobals + 0x10) : 0.0f;
}

static bool Cannon_LockOn(void)
{
	return !s_pflLock || *s_pflLock != 0.0f;
}

static void Cannon_Arm(const void* pPlayer, const uint8_t* pTrigger)
{
	const float flFlight = *reinterpret_cast<const float*>(pTrigger + TRIG_FLIGHTTIME);
	if (!std::isfinite(flFlight) || flFlight <= 0.0f)
		return;
	const float* const pDir = reinterpret_cast<const float*>(pTrigger + TRIG_LAUNCHDIR);
	const float flHoriz = std::sqrt(pDir[0] * pDir[0] + pDir[1] * pDir[1]);
	if (!std::isfinite(flHoriz) || flHoriz < kMinHoriz)
		return;
	float flMax = s_pflMaxTime ? *s_pflMaxTime : 8.0f;
	if (!std::isfinite(flMax) || flMax <= 0.0f)
		flMax = 8.0f;
	s_pLockedPlayer = pPlayer;
	s_flLockExpire = Cannon_CurTime() + (flFlight < flMax ? flFlight : flMax);
	s_flLockDirX = pDir[0] / flHoriz;
	s_flLockDirY = pDir[1] / flHoriz;
}

static void h_Launch(void* ctx, void* pTrigger)
{
	uint8_t* const pPlayer = (ctx && pTrigger) ? *reinterpret_cast<uint8_t**>(static_cast<uint8_t*>(ctx) + CTX_PLAYER) : nullptr;
	if (!pPlayer)
		return v_Launch(ctx, pTrigger);
	const float flBefore = *reinterpret_cast<const float*>(pPlayer + PL_DEBOUNCE);
	v_Launch(ctx, pTrigger);
	// The launch has gates of its own; the debounce stamp is what says it happened.
	if (*reinterpret_cast<const float*>(pPlayer + PL_DEBOUNCE) != flBefore && Cannon_LockOn())
		Cannon_Arm(pPlayer, static_cast<const uint8_t*>(pTrigger));
}

static int64_t h_AirMove(void* ctx, float flFrameTime, char bFlag)
{
	float* pWish = nullptr;
	float saved[3] = {};
	if (ctx && Cannon_LockOn())
	{
		const void* const pPlayer = *reinterpret_cast<void**>(static_cast<uint8_t*>(ctx) + CTX_PLAYER);
		uint8_t* const pMove = *reinterpret_cast<uint8_t**>(static_cast<uint8_t*>(ctx) + CTX_MOVEDATA);
		if (pMove && pPlayer && pPlayer == s_pLockedPlayer && s_flLockExpire > Cannon_CurTime())
		{
			pWish = reinterpret_cast<float*>(pMove + MV_WISHDIR);
			saved[0] = pWish[0];
			saved[1] = pWish[1];
			saved[2] = pWish[2];
			const float flAlong = pWish[0] * s_flLockDirX + pWish[1] * s_flLockDirY;
			if (std::isfinite(flAlong))
			{
				pWish[0] -= flAlong * s_flLockDirX;
				pWish[1] -= flAlong * s_flLockDirY;
			}
		}
	}
	const int64_t nResult = v_AirMove(ctx, flFrameTime, bFlag);
	if (pWish)
	{
		pWish[0] = saved[0];
		pWish[1] = saved[1];
		pWish[2] = saved[2];
	}
	return nResult;
}

void S30TriggerCannon_RegisterConVars(void)
{
	if (S30ConCommand_RegisterConVar("bridge_trigger_cannon_lock", "1",
		"Restrict air control for the duration of a gravity-cannon flight. Must be set the same on client and server."))
		s_pflLock = S30ConCommand_GetFloatSlot("bridge_trigger_cannon_lock");
	if (S30ConCommand_RegisterConVar("bridge_trigger_cannon_lock_max_time", "8.0",
		"Upper bound on how long one gravity-cannon flight may hold air control."))
		s_pflMaxTime = S30ConCommand_GetFloatSlot("bridge_trigger_cannon_lock_max_time");
}

bool S30TriggerCannon_Install(void)
{
	int nLaunch = 0, nAir = 0;
	v_Launch = reinterpret_cast<Launch_t>(S30Pattern_FindUnique(s_pszPatternLaunch, &nLaunch));
	v_AirMove = reinterpret_cast<AirMove_t>(S30Pattern_FindUnique(s_pszPatternAirMove, &nAir));
	// Either half alone is worse than neither.
	if (!v_Launch || !v_AirMove)
	{
		S30Log("[TRIG-CANNON] unresolved (launch %d, air move %d matches) -- set bridge_trigger_cannon_lock 0 on the server\n",
			nLaunch, nAir);
		v_Launch = nullptr;
		v_AirMove = nullptr;
		return false;
	}
	DetourTransactionBegin();
	DetourUpdateThread(GetCurrentThread());
	DetourAttach(&reinterpret_cast<PVOID&>(v_Launch), h_Launch);
	DetourAttach(&reinterpret_cast<PVOID&>(v_AirMove), h_AirMove);
	const LONG nError = DetourTransactionCommit();
	S30Log("[TRIG-CANNON] air-control lock %s\n", nError == NO_ERROR ? "hooked" : "FAILED");
	return nError == NO_ERROR;
}
