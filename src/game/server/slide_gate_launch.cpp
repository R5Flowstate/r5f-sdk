//=============================================================================//
//
// Purpose: Nitro Gate launch. See slide_gate_launch.h.
//
//=============================================================================//
#include "core/stdafx.h"

#include "slide_gate_launch.h"
#include "glide.h"
#include "trigger_cannon.h"
#include "player.h"
#include "vscript_server.h"
#include "game/shared/edict_dirty.h"
#include "game/shared/player_extend_sidecar.h"
#include "vscript/languages/squirrel_re/include/sqvm.h"
#include "vscript/languages/squirrel_re/vsquirrel.h"
#include "vscript/languages/squirrel_re/include/squirrel.h"
#include "game/shared/vscript_gamedll_defs.h"
#include <cmath>

#include "game/server/game_globals.h"

// CGameMovement ctx / CMoveData (same layout mantle_boost.cpp established).
static constexpr ptrdiff_t SGL_CTX_OFF_MOVEDATA  = 16;
static constexpr ptrdiff_t SGL_MV_OFF_FORWARD2D  = 96;   // float[3], view forward flattened
static constexpr ptrdiff_t SGL_MV_OFF_VELOCITY   = 304;  // float[3]
static constexpr ptrdiff_t SGL_PLAYER_OFF_PREV_GROUND_NORMAL = 0x724C; // float[3]
static constexpr ptrdiff_t SGL_TRIG_OFF_LAUNCHPOWER = 0xD28; // float m_launchPower
static constexpr ptrdiff_t SGL_ENT_OFF_LIFESTATE      = 0x499;  // char m_lifeState
static constexpr ptrdiff_t SGL_PLAYER_OFF_PHASE_START = 0x15B4; // float m_phaseShiftTimeStart
static constexpr ptrdiff_t SGL_PLAYER_OFF_PHASE_END   = 0x15B8; // float m_phaseShiftTimeEnd

static constexpr float SGL_DEBOUNCE = 1.0f;
// Enter callbacks of the touch that launched land within this of the launch.
static constexpr float SGL_SAME_TOUCH_WINDOW = 0.1f;
static constexpr float SGL_MIN_DIRECTION = 0.01f;

static ConVar bridge_slide_gate_trace("bridge_slide_gate_trace", "0", FCVAR_DEVELOPMENTONLY,
	"[SLIDEGATE] Log every Nitro Gate launch.");

static void (__fastcall* v_CGameMovement__TryBeginSlide)(void* ctx, const float* pGroundNormal, char bFromAir) = nullptr;
// Runs the trigger's SetEnterCallback script function with (trigger, player); no-op when none is set.
static void (__fastcall* v_CTriggerCylinderHeavy__RunEnterCallback)(void* pTrigger, void* pPlayer) = nullptr;

static inline float SGL_CurTime(void)
{
	return gpGlobals ? gpGlobals->curTime : 0.0f;
}

// A living player inside a phase shift passes through the gate (movement clock).
static bool SGL_IsPhaseShifted(const void* pPlayer)
{
	const uint8_t* const pBytes = static_cast<const uint8_t*>(pPlayer);
	if (pBytes[SGL_ENT_OFF_LIFESTATE] != 0)
		return false;
	const float flNow = TriggerPass_MovementTime();
	return flNow >= *reinterpret_cast<const float*>(pBytes + SGL_PLAYER_OFF_PHASE_START)
		&& flNow <= *reinterpret_cast<const float*>(pBytes + SGL_PLAYER_OFF_PHASE_END);
}

static inline float SGL_DebounceExpire(const void* pPlayer)
{
	return PlayerExtend_GetF32(pPlayer, offsetof(PlayerExtendWire, m_slideGateDebounceExpireTime));
}

static inline bool SGL_IsDebounced(const void* pPlayer)
{
	return SGL_CurTime() <= SGL_DebounceExpire(pPlayer);
}

void SlideGateLaunch_LogSkip(const void* pPlayer, const char* pszReason)
{
	static int s_nSkipLogs = 0;
	static const char* s_pszLastReason = nullptr;
	static float s_flLastLog = -1.0f;

	if (!pPlayer || !pszReason)
		return;

	// A player standing in a gate repeats the same skip every command; one line per reason change or half second.
	const float flNow = SGL_CurTime();
	const bool bRepeat = pszReason == s_pszLastReason && flNow - s_flLastLog < 0.5f && flNow >= s_flLastLog;
	if (!bridge_slide_gate_trace.GetBool() && (s_nSkipLogs >= 64 || bRepeat))
		return;

	++s_nSkipLogs;
	s_pszLastReason = pszReason;
	s_flLastLog = flNow;
	Msg(eDLL_T::SERVER, "[SLIDEGATE] skip t=%.3f reason=%s debounceLeft=%.3f\n",
		flNow, pszReason, SGL_DebounceExpire(pPlayer) - flNow);
}

bool SlideGateLaunch_Launch(void* pCtx, void* pPlayer, const void* pTrigger)
{
	if (!pCtx || !pPlayer || !pTrigger)
		return false;
	if (SGL_IsPhaseShifted(pPlayer))
	{
		SlideGateLaunch_LogSkip(pPlayer, "phase");
		return false;
	}
	if (SGL_IsDebounced(pPlayer))
	{
		SlideGateLaunch_LogSkip(pPlayer, "debounce");
		return false;
	}

	const uintptr_t mv = *reinterpret_cast<uintptr_t*>(reinterpret_cast<uintptr_t>(pCtx) + SGL_CTX_OFF_MOVEDATA);
	if (!mv)
		return false;

	TriggerPass_GrappleDetach(pPlayer);
	Glide_StopOnLaunch(pPlayer);

	float* const vel = reinterpret_cast<float*>(mv + SGL_MV_OFF_VELOCITY);
	const float flSpeedIn = sqrtf(vel[0] * vel[0] + vel[1] * vel[1]);
	const bool bSlidingIn = static_cast<CPlayer*>(pPlayer)->IsSliding();
	float dirX = vel[0];
	float dirY = vel[1];
	if (dirX == 0.0f && dirY == 0.0f && vel[2] == 0.0f)
	{
		const float* const fwd = reinterpret_cast<const float*>(mv + SGL_MV_OFF_FORWARD2D);
		dirX = fwd[0];
		dirY = fwd[1];
	}
	else
	{
		// The client normalizes the full velocity first, then tests and uses its xy.
		const float flLen = sqrtf(dirX * dirX + dirY * dirY + vel[2] * vel[2]);
		dirX /= flLen;
		dirY /= flLen;
	}
	if (fmaxf(fabsf(dirX), fabsf(dirY)) <= SGL_MIN_DIRECTION)
	{
		SlideGateLaunch_LogSkip(pPlayer, "direction");
		return false;
	}

	const float flPower = *reinterpret_cast<const float*>(static_cast<const uint8_t*>(pTrigger) + SGL_TRIG_OFF_LAUNCHPOWER);

	// The client runs its gate enter callback at this point of the launch; the server
	// enter callback applies the boost status effect, settings mods and 3P effects.
	const bool bEnterCallback = v_CTriggerCylinderHeavy__RunEnterCallback != nullptr;
	if (bEnterCallback)
		v_CTriggerCylinderHeavy__RunEnterCallback(const_cast<void*>(pTrigger), pPlayer);

	const float flLen2D = sqrtf(dirX * dirX + dirY * dirY);
	vel[0] = dirX / flLen2D * flPower;
	vel[1] = dirY / flLen2D * flPower;
	vel[2] = 0.0f;

	TriggerPass_LaunchViewPunch(pPlayer, pTrigger);

	if (v_CGameMovement__TryBeginSlide)
	{
		const float* const pGroundNormal = reinterpret_cast<const float*>(
			reinterpret_cast<uintptr_t>(pPlayer) + SGL_PLAYER_OFF_PREV_GROUND_NORMAL);
		v_CGameMovement__TryBeginSlide(pCtx, pGroundNormal, 0);
	}

	PlayerExtend_SetF32(pPlayer, offsetof(PlayerExtendWire, m_slideGateDebounceExpireTime), SGL_CurTime() + SGL_DEBOUNCE);
	MarkEntityEdictDirty(pPlayer);

	// Default-on, capped: speed in/out and whether the slide began.
	static int s_nLaunchLogs = 0;
	if (s_nLaunchLogs < 64 || bridge_slide_gate_trace.GetBool())
	{
		++s_nLaunchLogs;
		const float* const pNormal = reinterpret_cast<const float*>(
			reinterpret_cast<uintptr_t>(pPlayer) + SGL_PLAYER_OFF_PREV_GROUND_NORMAL);
		Msg(eDLL_T::SERVER, "[SLIDEGATE] launch t=%.3f power=%.1f speed %.1f -> %.1f vz %.1f sliding %d -> %d normalZ %.3f enterCb %d\n",
			SGL_CurTime(), flPower, flSpeedIn, sqrtf(vel[0] * vel[0] + vel[1] * vel[1]), vel[2],
			bSlidingIn ? 1 : 0, static_cast<CPlayer*>(pPlayer)->IsSliding() ? 1 : 0, pNormal[2], bEnterCallback ? 1 : 0);
	}
	return true;
}

//-----------------------------------------------------------------------------
// Script: bool Player.CanSlideGateLaunch()
// False while an earlier Nitro Gate launch is inside its debounce window. The
// gate's enter callback can run after the movement launch of the same touch,
// which already armed the debounce; that launch does not count against it.
//-----------------------------------------------------------------------------
static SQRESULT Script_CanSlideGateLaunch(HSQUIRRELVM v)
{
	void* pPlayer = nullptr;
	if (!v_sq_getentity(v, reinterpret_cast<SQEntity*>(&pPlayer)) || !pPlayer)
		return SQ_ERROR;

	const float flNow = SGL_CurTime();
	const float flArmedAgo = flNow - (SGL_DebounceExpire(pPlayer) - SGL_DEBOUNCE);
	const bool bCan = !SGL_IsDebounced(pPlayer) || flArmedAgo <= SGL_SAME_TOUCH_WINDOW;

	static int s_nLogs = 0;
	if (s_nLogs < 32 || bridge_slide_gate_trace.GetBool())
	{
		++s_nLogs;
		Msg(eDLL_T::SERVER, "[SLIDEGATE] enter t=%.3f boost=%d launchedAgo=%.3f\n", flNow, bCan ? 1 : 0, flArmedAgo);
	}

	sq_pushbool(v, bCan);
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

void SlideGateLaunch_RegisterScriptFunctions(ScriptClassDescriptor_t* playerStruct)
{
	if (!playerStruct)
		return;

	playerStruct->AddFunction("CanSlideGateLaunch", "Script_CanSlideGateLaunch",
		"False while the previous Nitro Gate launch is inside its debounce window",
		"bool", "", false, Script_CanSlideGateLaunch);
}

void SlideGateLaunch_TryBeginSlide(void* ctx, const float* pGroundNormal)
{
	if (v_CGameMovement__TryBeginSlide)
		v_CGameMovement__TryBeginSlide(ctx, pGroundNormal, 0);
}

bool SlideGateLaunch_TraceEnabled(void)
{
	return bridge_slide_gate_trace.GetBool();
}

void VSlideGateLaunch::GetAdr(void) const
{
	LogFunAdr("CGameMovement::TryBeginSlide", v_CGameMovement__TryBeginSlide);
	LogFunAdr("CTriggerCylinderHeavy::RunEnterCallback", v_CTriggerCylinderHeavy__RunEnterCallback);
}

void VSlideGateLaunch::GetFun(void) const
{
	// Duck's slide-start call: add rdx, m_vPrevGroundNormal; xor r8d, r8d; mov rcx, rdi; call TryBeginSlide.
	// The movement class has a byte-identical client half, so the pattern anchors on the server-only
	// player offset in the add and follows the call.
	Module_FindPattern(g_GameDll, "48 81 C2 4C 72 00 00 45 33 C0 48 8B CF E8 ?? ?? ?? ??")
		.OffsetSelf(0xD)
		.FollowNearCallSelf()
		.GetPtr(v_CGameMovement__TryBeginSlide);

	if (!v_CGameMovement__TryBeginSlide)
		Warning(eDLL_T::SERVER, "[SLIDEGATE] CGameMovement::TryBeginSlide unresolved -- Nitro Gate launches without a slide\n");

	// Server half: the enter-callback handle at +0xCB8 is a server-only trigger offset (null handle 0x1000001).
	Module_FindPattern(g_GameDll, "48 89 74 24 10 57 48 83 EC 50 81 B9 B8 0C 00 00 01 00 00 01 48 8B F9 74")
		.GetPtr(v_CTriggerCylinderHeavy__RunEnterCallback);

	if (!v_CTriggerCylinderHeavy__RunEnterCallback)
		Warning(eDLL_T::SERVER, "[SLIDEGATE] CTriggerCylinderHeavy::RunEnterCallback unresolved -- Nitro Gate enter script never runs (no boost status effect)\n");
}
