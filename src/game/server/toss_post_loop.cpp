//=============================================================================//
//
// Purpose: toss_has_post_loop on the dedicated server. See toss_post_loop.h.
//
// The S30 client branches into the loop inside the toss release event, so it
// never reaches the end-of-toss switch-back. The dedi engine has no such branch:
// it stays in the toss state and, when that state's timer runs out, switches
// back and lowers the tactical with fast holster.
//
//=============================================================================//
#include "core/stdafx.h"
#include "tier1/cvar.h"
#include "game/shared/activity.h"
#include "game/shared/activity_s3_to_s21.h"
#include "game/shared/dt_extend.h"
#include "game/shared/edict_dirty.h"
#include "game/server/trigger_cannon.h"
#include "game/server/weapon_kv_s21_ext.h"
#include "toss_post_loop.h"
#include "offhand_jump_toggle.h"

// Server CWeaponX.
static constexpr ptrdiff_t TPL_WEAPON_OFF_SEQUENCE       = 0xFE0;  // playing sequence: a transition sequence when the model routes through one
static constexpr ptrdiff_t TPL_WEAPON_OFF_IDEALSEQUENCE  = 0x1214; // written by SetIdealActivity
static constexpr ptrdiff_t TPL_WEAPON_OFF_WEAPACTIVITY   = 0x121C; // 6 while a transition sequence plays
static constexpr ptrdiff_t TPL_WEAPON_OFF_IDEALACTIVITY  = 0x1218; // m_IdealActivity
static constexpr ptrdiff_t TPL_WEAPON_OFF_NEXTREADY      = 0x11F8; // m_nextReadyTime
static constexpr ptrdiff_t TPL_WEAPON_OFF_NEXTPRIMARY    = 0x11FC; // m_nextPrimaryAttackTime
static constexpr ptrdiff_t TPL_WEAPON_OFF_TIMEIDLE       = 0x1230; // m_flTimeWeaponIdle
static constexpr ptrdiff_t TPL_WEAPON_OFF_WEAPSTATE      = 0x1234; // m_weapState
static constexpr ptrdiff_t TPL_WEAPON_OFF_CLASSNAME      = 0x15B0;

static constexpr const char* TPL_ACTIVITY_NAME = "ACT_VM_POST_TOSS_LOOP";

static ConVar bridge_toss_post_loop("bridge_toss_post_loop", "1", FCVAR_RELEASE,
	"Run toss_has_post_loop on the server for S30 clients: stay in the post-toss loop after the toss release "
	"instead of lowering the tactical. 0 = engine behaviour (lower with fast holster).");

static ConVar bridge_toss_post_loop_trace("bridge_toss_post_loop_trace", "0", FCVAR_DEVELOPMENTONLY,
	"[POST-TOSS] log every loop entry and replay (the first 32 of each are always logged).");

static int64_t (__fastcall* v_WeaponX_SetWeaponState)(void* pWeapon, unsigned int nState) = nullptr;
static char (__fastcall* v_WeaponX_SetIdealActivity)(void* pWeapon, int nActivity) = nullptr;
static float (__fastcall* v_WeaponX_SequenceDuration)(void* pWeapon, int nSequence) = nullptr;
static void (__fastcall* v_WeaponX_OffhandIdleThink)(void* pWeapon) = nullptr;

static int s_nLoopActivity = -1;
static int s_nLoopActivityGeneration = -1;

static int TossPostLoop_Activity(void)
{
	const int nGeneration = ActivityList_Generation();
	if (s_nLoopActivityGeneration != nGeneration)
	{
		s_nLoopActivityGeneration = nGeneration;
		s_nLoopActivity = FindActivityByName(TPL_ACTIVITY_NAME);
		if (s_nLoopActivity < 0)
			Warning(eDLL_T::SERVER, "[POST-TOSS] %s is not registered (scripts/activity_types.txt) -- the loop sends no activity\n",
				TPL_ACTIVITY_NAME);
	}
	return s_nLoopActivity;
}

static inline float& TossPostLoop_F(void* pWeapon, const ptrdiff_t off)
{
	return *reinterpret_cast<float*>(static_cast<uint8_t*>(pWeapon) + off);
}

// Plays the loop activity and arms the three weapon times to the end of the
// sequence it started. Entering from the toss, the model routes through its
// fire-to-loop transition first, so that is the clock, not the loop itself.
static void TossPostLoop_PlayLoop(void* pWeapon, const float flNow, const char* const pszWhy)
{
	const uint8_t* const pBytes = static_cast<const uint8_t*>(pWeapon);
	const int nActivity = TossPostLoop_Activity();
	float flDuration = 0.0f;
	int nSequence = -1;
	if (nActivity >= 0 && v_WeaponX_SetIdealActivity(pWeapon, nActivity))
	{
		nSequence = *reinterpret_cast<const int*>(pBytes + TPL_WEAPON_OFF_SEQUENCE);
		if (nSequence >= 0)
			flDuration = v_WeaponX_SequenceDuration(pWeapon, nSequence);
	}
	else if (nActivity >= 0)
	{
		// No loop sequence on the dedi model: the client plays its own, it only needs the activity.
		static bool s_bWarned = false;
		if (!s_bWarned)
		{
			s_bWarned = true;
			Warning(eDLL_T::SERVER, "[POST-TOSS] '%.64s' has no %s sequence on the dedi model -- activity sent, clocks unchanged\n",
				reinterpret_cast<const char*>(pBytes + TPL_WEAPON_OFF_CLASSNAME), TPL_ACTIVITY_NAME);
		}
		*reinterpret_cast<int*>(static_cast<uint8_t*>(pWeapon) + TPL_WEAPON_OFF_IDEALACTIVITY) = nActivity;
	}

	static int s_nLog = 0;
	if (s_nLog < 32 || bridge_toss_post_loop_trace.GetBool())
	{
		++s_nLog;
		Msg(eDLL_T::SERVER, "[POST-TOSS] %s '%.64s' at %.3f: seq %d (ideal %d, weapon activity %d) dur %.3f -> next %.3f\n",
			pszWhy, reinterpret_cast<const char*>(pBytes + TPL_WEAPON_OFF_CLASSNAME), flNow, nSequence,
			*reinterpret_cast<const int*>(pBytes + TPL_WEAPON_OFF_IDEALSEQUENCE),
			*reinterpret_cast<const int*>(pBytes + TPL_WEAPON_OFF_WEAPACTIVITY),
			flDuration, flNow + flDuration);
	}

	if (!isfinite(flDuration) || flDuration <= 0.0f)
		return;

	const float flEnd = flNow + flDuration;
	MarkEntityEdictDirty(pWeapon);
	TossPostLoop_F(pWeapon, TPL_WEAPON_OFF_TIMEIDLE) = flEnd;
	TossPostLoop_F(pWeapon, TPL_WEAPON_OFF_NEXTREADY) = flEnd;
	float& flPrimary = TossPostLoop_F(pWeapon, TPL_WEAPON_OFF_NEXTPRIMARY);
	flPrimary = fmaxf(flPrimary, flEnd);
}

// The client takes the loop on every toss release of a toss_has_post_loop
// weapon; charge and heat play no part in it.
void TossPostLoop_OnTossRelease(void* pWeapon)
{
	if (!pWeapon || !v_WeaponX_SetWeaponState || !bridge_toss_post_loop.GetBool() || !Bridge_ClientIsS30())
		return;
	const char* const pszWeapon = reinterpret_cast<const char*>(static_cast<const uint8_t*>(pWeapon) + TPL_WEAPON_OFF_CLASSNAME);
	if (!WeaponKVS21Ext_Get(pszWeapon).bTossHasPostLoop)
		return;

	const int nStateIn = *reinterpret_cast<const int*>(static_cast<const uint8_t*>(pWeapon) + TPL_WEAPON_OFF_WEAPSTATE);
	v_WeaponX_SetWeaponState(pWeapon, TOSS_POST_LOOP_STATE);
	TossPostLoop_PlayLoop(pWeapon, TriggerPass_MovementTime(), nStateIn == TOSS_POST_LOOP_STATE ? "re-enter" : "enter");
}

// The loop state does nothing but replay its activity once the sequence ends
// (the client tests the un-maxed ready time); lowering, deploy or a weapon
// switch leave it through the engine's own paths.
static void __fastcall Hook_WeaponX_OffhandIdleThink(void* pWeapon)
{
	if (OffhandJumpToggle_OnOffhandThink(pWeapon))
		return;
	if (!pWeapon || *reinterpret_cast<const int*>(static_cast<const uint8_t*>(pWeapon) + TPL_WEAPON_OFF_WEAPSTATE) != TOSS_POST_LOOP_STATE)
		return v_WeaponX_OffhandIdleThink(pWeapon);

	const float flNow = TriggerPass_MovementTime();
	if (flNow < TossPostLoop_F(pWeapon, TPL_WEAPON_OFF_NEXTREADY))
		return;
	TossPostLoop_PlayLoop(pWeapon, flNow, "replay");
}

void VTossPostLoop::GetAdr(void) const
{
	LogFunAdr("WeaponX_SetWeaponState", v_WeaponX_SetWeaponState);
	LogFunAdr("WeaponX_SetIdealActivity", v_WeaponX_SetIdealActivity);
	LogFunAdr("WeaponX_SequenceDuration", v_WeaponX_SequenceDuration);
	LogFunAdr("WeaponX_OffhandIdleThink", v_WeaponX_OffhandIdleThink);
}

void VTossPostLoop::GetFun(void) const
{
	// Server half: m_weapState at +0x1234.
	Module_FindPattern(g_GameDll,
		"48 89 5C 24 20 55 48 83 EC 20 8B 81 34 12 00 00 8B EA 48 8B D9 3B C2 0F 84 ?? ?? ?? ?? 83 F8 15")
		.GetPtr(v_WeaponX_SetWeaponState);
	// Server half: studio header at +0xFD8, model index at +0xDE.
	Module_FindPattern(g_GameDll,
		"48 89 5C 24 08 48 89 7C 24 10 55 48 8B EC 48 83 EC 70 48 83 B9 D8 0F 00 00 00 8B FA 48 8B D9 75 ?? 0F BF 91 DE 00 00 00")
		.GetPtr(v_WeaponX_SetIdealActivity);
	Module_FindPattern(g_GameDll,
		"48 89 5C 24 18 56 48 83 EC 60 48 63 F2 48 8B D9 E8 ?? ?? ?? ?? 48 85 C0 0F 84 ?? ?? ?? ?? 85 F6 0F 88")
		.GetPtr(v_WeaponX_SequenceDuration);
	// Offhand state think, called from the weapon post frame; reads the owner handle at +0x11F0.
	Module_FindPattern(g_GameDll,
		"41 55 41 56 41 57 48 81 EC A0 00 00 00 4C 8B F1 4C 8D 2D ?? ?? ?? ?? 8B 89 F0 11 00 00 83 F9 FF 74")
		.GetPtr(v_WeaponX_OffhandIdleThink);

	if (!v_WeaponX_SetWeaponState || !v_WeaponX_SetIdealActivity || !v_WeaponX_SequenceDuration || !v_WeaponX_OffhandIdleThink)
	{
		Warning(eDLL_T::SERVER, "[POST-TOSS] patterns unresolved (state %p act %p dur %p think %p) -- toss_has_post_loop off\n",
			v_WeaponX_SetWeaponState, v_WeaponX_SetIdealActivity, v_WeaponX_SequenceDuration, v_WeaponX_OffhandIdleThink);
		v_WeaponX_SetWeaponState = nullptr;
		v_WeaponX_OffhandIdleThink = nullptr;
	}
}

void VTossPostLoop::Detour(const bool bAttach) const
{
	if (v_WeaponX_OffhandIdleThink)
		DetourSetup(&v_WeaponX_OffhandIdleThink, &Hook_WeaponX_OffhandIdleThink, bAttach);
}
