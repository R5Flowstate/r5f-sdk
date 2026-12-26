//=============================================================================//
//
// Purpose: Tactical and ultimate ability use for server-driven bots.
//
// Each legend has a handler. Most use two windows: aggressive (engaged with
// the aim on target and the trigger released) and passive (well out of
// combat). Placed abilities equip first and are placed with attack.
//
//=============================================================================//
#include "core/stdafx.h"
#include "tier0/dbg.h"
#include "tier1/cvar.h"
#include "mathlib/mathlib.h"
#include "common/protocol.h"
#include "public/game/shared/in_buttons.h"
#include "game/server/player.h"
#include "game/server/util_server.h"
#include "game/server/bot_cmd.h"
#include "game/server/bot_buttons.h"
#include "game/server/headglitch_detect.h"
#include "bot_tunable.h"
#include "bot_aim.h"
#include "bot_combat.h"
#include "bot_abilities.h"

static ConVar bot_abilities("bot_abilities", "1", FCVAR_RELEASE,
	"Autoplayers use their legend's tactical and ultimate abilities.");
static ConVar bot_ability_log("bot_ability_log", "0", FCVAR_DEVELOPMENTONLY,
	"Log [BOT-ABIL] ability presses, at most one line per autoplayer per second.");
static ConVar bot_crypto_drone("bot_crypto_drone", "1", FCVAR_RELEASE,
	"Crypto autoplayers fly their drone out of combat and fire the EMP from it.");
static BotTunable s_tun_bot_abilities(bot_abilities);
static BotTunable s_tun_bot_crypto_drone(bot_crypto_drone);


static constexpr float BOTABIL_TAC_RETRY = 2.0f;
static constexpr float BOTABIL_ULT_RETRY = 30.0f;
static constexpr float BOTABIL_APPLY_TIME = 1.5f;
static constexpr float BOTABIL_PLACE_START = 0.3f;
static constexpr float BOTABIL_OUT_OF_COMBAT = 7.0f;
static constexpr float BOTABIL_TARGET_LOST = 3.0f;
static constexpr float BOTABIL_PURSUE_DELAY = 3.0f;
static constexpr float BOTABIL_FEET_TIME = 0.5f;
static constexpr float BOTABIL_SMOKE_FAR = 984.25244f;     // 25 m
static constexpr float BOTABIL_ULT_NEAR = 787.40198f;      // 20 m
static constexpr float BOTABIL_ULT_FAR = 1968.5049f;       // 50 m
static constexpr float BOTABIL_LOBA_MIN = 393.70099f;      // 10 m
static constexpr float BOTABIL_SKY_HEIGHT = 3937.0098f;    // 100 m
static constexpr float BOTABIL_SELF_HEAL_BELOW = 0.95f;
static constexpr float BOTABIL_LIFELINE_CHECK = 5.0f;
static constexpr float BOTABIL_WATTSON_COOLDOWN = 20.0f;
static constexpr float BOTABIL_WATTSON_PLACE = 2.0f;
static constexpr float BOTABIL_LOG_INTERVAL = 1.0f;
static constexpr float BOTABIL_DRONE_FLIGHT = 20.0f;
static constexpr float BOTABIL_DRONE_COOLDOWN = 300.0f;
static constexpr float BOTABIL_DRONE_EMP_AFTER = 3.0f;
static constexpr float BOTABIL_DRONE_EMP_RANGE = 1181.1029f;   // 30 m around the bot
static constexpr int   BOTABIL_DRONE_THREATS = 4;

// Ability flags: passive window instead of aggressive, placed with attack,
// needs open sky (ultimate only).
static constexpr int BOTABIL_PASSIVE = 1;
static constexpr int BOTABIL_PLACED = 2;
static constexpr int BOTABIL_SKY = 4;
// Movement tactical: in a fight only while the gun cannot shoot, never in the gap between bursts.
static constexpr int BOTABIL_WEAPON_DOWN = 8;

enum BotLegendKind_t
{
	BOTLEG_NONE = 0,
	BOTLEG_GENERIC,
	BOTLEG_GIBRALTAR,
	BOTLEG_BLOODHOUND,
	BOTLEG_BANGALORE,
	BOTLEG_LIFELINE,
	BOTLEG_LOBA,
	BOTLEG_OCTANE,
	BOTLEG_WATTSON,
	BOTLEG_CRYPTO
};

struct BotLegendDef_s
{
	const char* m_pszRef;
	int         m_nKind;
	int         m_nTacFlags;
	int         m_nUltFlags;
};

// Keyed by the player setfile name, which is named for the kit, not the legend.
static const BotLegendDef_s s_legends[] =
{
	{ "firesupport",     BOTLEG_BANGALORE,  0, BOTABIL_PASSIVE },
	{ "tracker",         BOTLEG_BLOODHOUND, 0, 0 },
	{ "gas",             BOTLEG_GENERIC,    BOTABIL_PASSIVE, BOTABIL_PLACED },
	{ "crypto",          BOTLEG_CRYPTO,     0, 0 },
	{ "gunner",          BOTLEG_GIBRALTAR,  0, 0 },
	{ "medic",           BOTLEG_LIFELINE,   BOTABIL_PASSIVE, BOTABIL_PASSIVE | BOTABIL_PLACED | BOTABIL_SKY },
	{ "medic_rework",    BOTLEG_LIFELINE,   BOTABIL_PASSIVE, BOTABIL_PASSIVE | BOTABIL_PLACED | BOTABIL_SKY },
	{ "holopilot",       BOTLEG_GENERIC,    0, 0 },
	{ "stim",            BOTLEG_OCTANE,     0, BOTABIL_PASSIVE },
	// Grapple only in a fight: fired out of combat it pulled bots off island edges.
	{ "grapple",         BOTLEG_GENERIC,    BOTABIL_WEAPON_DOWN, BOTABIL_PASSIVE | BOTABIL_PLACED },
	{ "closer",          BOTLEG_GENERIC,    0, BOTABIL_PASSIVE },
	{ "barricade",       BOTLEG_WATTSON,    BOTABIL_PASSIVE | BOTABIL_PLACED, BOTABIL_PASSIVE | BOTABIL_PLACED },
	{ "revenant",        BOTLEG_GENERIC,    0, 0 },
	{ "revenant_rework", BOTLEG_GENERIC,    0, 0 },
	{ "loba",            BOTLEG_LOBA,       0, BOTABIL_PASSIVE | BOTABIL_PLACED },
	{ "rampart",         BOTLEG_GENERIC,    BOTABIL_PASSIVE | BOTABIL_PLACED, 0 },
	{ "nova",            BOTLEG_GENERIC,    0, BOTABIL_PLACED },
	{ "fuse",            BOTLEG_GENERIC,    0, BOTABIL_PLACED },
	{ "fuse_medium",     BOTLEG_GENERIC,    0, BOTABIL_PLACED },
	{ "valk",            BOTLEG_GENERIC,    0, BOTABIL_PASSIVE | BOTABIL_PLACED },
	{ "seer",            BOTLEG_GENERIC,    0, BOTABIL_PLACED },
	{ "ash",             BOTLEG_GENERIC,    0, BOTABIL_PLACED },
	{ "maggie",          BOTLEG_GENERIC,    0, 0 },
	{ "newcastle",       BOTLEG_GENERIC,    0, BOTABIL_PLACED },
	{ "sniper",          BOTLEG_GENERIC,    0, 0 },
	{ "catalyst",        BOTLEG_GENERIC,    0, BOTABIL_PLACED },
	{ "ballistic",       BOTLEG_GENERIC,    0, 0 },
	{ "alter",           BOTLEG_GENERIC,    BOTABIL_PASSIVE | BOTABIL_PLACED, BOTABIL_PASSIVE | BOTABIL_PLACED },
};

enum BotApply_t
{
	BOTAPPLY_NONE = 0,
	BOTAPPLY_TAC,
	BOTAPPLY_ULT
};

struct BotAbilState_s
{
	bool  m_bDisabled;
	bool  m_bKnown;
	bool  m_bTacReady;
	bool  m_bUltReady;
	bool  m_bSafeZone;
	bool  m_bWeaponDown;
	bool  m_bMateHurt;
	bool  m_bPlaceAttack;
	bool  m_bAttackToggle;
	bool  m_bPursueTimer;
	bool  m_bFeetTimer;
	bool  m_bDroneOut;
	bool  m_bDroneEmp;
	bool  m_bDroneRecall;
	int   m_nKind;
	int   m_nTacFlags;
	int   m_nUltFlags;
	int   m_nApplying;
	float m_flShield;
	float m_flHealth;
	float m_flTacRetryFrom;
	float m_flUltRetryFrom;
	float m_flApplyStart;
	float m_flApplyEnd;
	float m_flPursueSince;
	float m_flFeetStart;
	float m_flNextLifelineCheck;
	float m_flWattsonNext;
	float m_flDroneStart;
	float m_flDroneNext;
	float m_flNextLog;
	char  m_szLegend[96];
};

static BotAbilState_s s_abil[MAX_PLAYERS];

static int BotAbilities_SlotOf(const CPlayer* pPlayer)
{
	if (!pPlayer)
		return -1;
	const int nSlot = static_cast<int>(pPlayer->GetEdict()) - 1;
	return (nSlot >= 0 && nSlot < MAX_PLAYERS) ? nSlot : -1;
}

void BotAbilities_Reset(const int nSlot)
{
	if (nSlot < 0 || nSlot >= MAX_PLAYERS)
		return;
	memset(&s_abil[nSlot], 0, sizeof(s_abil[nSlot]));
	if (gpGlobals)
	{
		s_abil[nSlot].m_flTacRetryFrom = gpGlobals->curTime;
		s_abil[nSlot].m_flUltRetryFrom = gpGlobals->curTime;
	}
}

void BotAbilities_ResetAll(void)
{
	memset(s_abil, 0, sizeof(s_abil));
}

void BotAbilities_OnDamaged(CPlayer* pPlayer)
{
	const int nSlot = BotAbilities_SlotOf(pPlayer);
	if (nSlot >= 0 && s_abil[nSlot].m_bDroneOut)
		s_abil[nSlot].m_bDroneRecall = true;
}

void BotAbilities_OnDeath(const int nSlot)
{
	if (nSlot < 0 || nSlot >= MAX_PLAYERS)
		return;
	s_abil[nSlot].m_bDroneOut = false;
	s_abil[nSlot].m_bDroneRecall = false;
	s_abil[nSlot].m_nApplying = BOTAPPLY_NONE;
}

bool BotAbilities_HoldsBody(const int nSlot)
{
	return nSlot >= 0 && nSlot < MAX_PLAYERS && s_abil[nSlot].m_bDroneOut;
}

static void BotAbilities_Log(const int nSlot, BotAbilState_s& st, const char* const pszEvent)
{
	if (!bot_ability_log.GetBool() || !gpGlobals || gpGlobals->curTime < st.m_flNextLog)
		return;
	st.m_flNextLog = gpGlobals->curTime + BOTABIL_LOG_INTERVAL;
	Msg(eDLL_T::SERVER, "[BOT-ABIL] slot=%d legend=%s %s\n", nSlot, st.m_szLegend, pszEvent);
}

void BotAbilities_SetState(CPlayer* pPlayer, const char* pszLegend, const bool bTacReady, const bool bUltReady,
	const float flShieldFrac, const float flHealthFrac, const bool bSafeZone, const bool bHumanMateHurt)
{
	const int nSlot = BotAbilities_SlotOf(pPlayer);
	if (nSlot < 0 || !pszLegend || !IsFinite(flShieldFrac) || !IsFinite(flHealthFrac))
		return;

	BotAbilState_s& st = s_abil[nSlot];
	if (!st.m_bKnown || V_strcmp(st.m_szLegend, pszLegend) != 0)
	{
		V_strncpy(st.m_szLegend, pszLegend, sizeof(st.m_szLegend));

		// "settings/player/mp/pilot_survival_<kit>.rpak" -> "<kit>"
		char szKit[48];
		const char* pszKit = V_strstr(pszLegend, "pilot_survival_");
		V_strncpy(szKit, pszKit ? pszKit + 15 : pszLegend, sizeof(szKit));
		char* const pszDot = V_strstr(szKit, ".");
		if (pszDot)
			*pszDot = '\0';

		st.m_nKind = V_strstr(pszLegend, "spectator") ? BOTLEG_NONE : BOTLEG_GENERIC;
		st.m_nTacFlags = 0;
		st.m_nUltFlags = 0;
		for (int i = 0; i < static_cast<int>(V_ARRAYSIZE(s_legends)); ++i)
		{
			if (V_stricmp(szKit, s_legends[i].m_pszRef) != 0)
				continue;
			st.m_nKind = s_legends[i].m_nKind;
			st.m_nTacFlags = s_legends[i].m_nTacFlags;
			st.m_nUltFlags = s_legends[i].m_nUltFlags;
			break;
		}
		st.m_bKnown = true;
		st.m_nApplying = BOTAPPLY_NONE;
	}

	st.m_bTacReady = bTacReady;
	st.m_bUltReady = bUltReady;
	st.m_flShield = Clamp(flShieldFrac, 0.0f, 1.0f);
	st.m_flHealth = Clamp(flHealthFrac, 0.0f, 1.0f);
	st.m_bSafeZone = bSafeZone;
	st.m_bMateHurt = bHumanMateHurt;
}

void BotAbilities_SetEnabled(CPlayer* pPlayer, const bool bOn)
{
	const int nSlot = BotAbilities_SlotOf(pPlayer);
	if (nSlot < 0)
		return;
	s_abil[nSlot].m_bDisabled = !bOn;
	if (!bOn)
		s_abil[nSlot].m_nApplying = BOTAPPLY_NONE;
}

static bool BotAbilities_SkyClear(const Vector3D& pos)
{
	if (!IsFinite(pos.x) || !IsFinite(pos.y) || !IsFinite(pos.z))
		return false;
	const Vector3D from(pos.x, pos.y, pos.z + 72.0f);
	const Vector3D to(pos.x, pos.y, pos.z + BOTABIL_SKY_HEIGHT);
	return Trace_CoverLineClear(from, to);
}

static void BotAbilities_Begin(CPlayer* pPlayer, const int nSlot, BotAbilState_s& st, const int nWhich,
	const bool bPlaceAttack, const float flLength, const char* const pszEvent)
{
	const float flNow = gpGlobals->curTime;
	BotCmd_DrivePressButtons(pPlayer, nWhich == BOTAPPLY_ULT ? BOTBTN_OFFHAND4 : BOTBTN_OFFHAND1);
	st.m_nApplying = nWhich;
	st.m_flApplyStart = flNow;
	st.m_flApplyEnd = flNow + flLength;
	st.m_bPlaceAttack = bPlaceAttack;
	st.m_bAttackToggle = false;
	BotAbilities_Log(nSlot, st, pszEvent);
}

static void BotAbilities_Finish(BotAbilState_s& st)
{
	const float flNow = gpGlobals->curTime;
	if (st.m_nApplying == BOTAPPLY_ULT)
		st.m_flUltRetryFrom = flNow;
	else
		st.m_flTacRetryFrom = flNow;
	st.m_nApplying = BOTAPPLY_NONE;
}

static void BotAbilities_RunApply(CPlayer* pPlayer, BotAbilState_s& st)
{
	const float flNow = gpGlobals->curTime;
	if (flNow >= st.m_flApplyEnd)
	{
		BotAbilities_Finish(st);
		return;
	}
	if (!st.m_bPlaceAttack || (flNow - st.m_flApplyStart) < BOTABIL_PLACE_START)
		return;
	// Press and release on alternate thinks so each press is a fresh edge.
	st.m_bAttackToggle = !st.m_bAttackToggle;
	if (st.m_bAttackToggle)
		BotCmd_DrivePressButtons(pPlayer, IN_ATTACK);
}

static bool BotAbilities_WindowOpen(const int nFlags, const bool bAggressive, const bool bPassive)
{
	return (nFlags & BOTABIL_PASSIVE) ? bPassive : bAggressive;
}

static void BotAbilities_TryGenericTac(CPlayer* pPlayer, const int nSlot, BotAbilState_s& st,
	const bool bAggressive, const bool bPassive)
{
	if (!st.m_bTacReady || !BotAbilities_WindowOpen(st.m_nTacFlags, bAggressive, bPassive))
		return;
	if ((st.m_nTacFlags & BOTABIL_WEAPON_DOWN) && !bPassive && !st.m_bWeaponDown)
		return;
	const bool bAttack = !(st.m_nTacFlags & BOTABIL_PASSIVE) || (st.m_nTacFlags & BOTABIL_PLACED);
	BotAbilities_Begin(pPlayer, nSlot, st, BOTAPPLY_TAC, bAttack, BOTABIL_APPLY_TIME, "tactical");
}

static void BotAbilities_TryGenericUlt(CPlayer* pPlayer, const int nSlot, BotAbilState_s& st,
	const bool bAggressive, const bool bPassive)
{
	if (!st.m_bUltReady || !BotAbilities_WindowOpen(st.m_nUltFlags, bAggressive, bPassive))
		return;
	if ((st.m_nUltFlags & BOTABIL_SKY) && !BotAbilities_SkyClear(pPlayer->Diag_AbsOrigin()))
		return;
	const bool bAttack = !(st.m_nUltFlags & BOTABIL_PASSIVE) || (st.m_nUltFlags & BOTABIL_PLACED);
	BotAbilities_Begin(pPlayer, nSlot, st, BOTAPPLY_ULT, bAttack, BOTABIL_APPLY_TIME, "ultimate");
}

static bool BotAbilities_TargetInUltBand(const BotCombatFacts_s& f)
{
	return f.m_bHasTarget && f.m_flTargetDist > BOTABIL_ULT_NEAR && f.m_flTargetDist < BOTABIL_ULT_FAR;
}

static void BotAbilities_Tactical(CPlayer* pPlayer, const int nSlot, BotAbilState_s& st, const BotCombatFacts_s& f,
	const bool bAggressive, const bool bPassive)
{
	const float flNow = gpGlobals->curTime;
	switch (st.m_nKind)
	{
	case BOTLEG_GIBRALTAR:
		if (st.m_flShield <= 0.0f)
			BotAbilities_TryGenericTac(pPlayer, nSlot, st, bAggressive, bPassive);
		return;

	case BOTLEG_BLOODHOUND:
		if (!f.m_bPursuing)
		{
			st.m_bPursueTimer = false;
			return;
		}
		if (!st.m_bPursueTimer)
		{
			st.m_bPursueTimer = true;
			st.m_flPursueSince = flNow;
			return;
		}
		if ((flNow - st.m_flPursueSince) > BOTABIL_PURSUE_DELAY && st.m_bTacReady)
		{
			st.m_bPursueTimer = false;
			BotAbilities_Begin(pPlayer, nSlot, st, BOTAPPLY_TAC, false, BOTABIL_APPLY_TIME, "tactical scan");
		}
		return;

	case BOTLEG_BANGALORE:
		if (!st.m_bTacReady || !f.m_bInFight || !f.m_bHasTarget || st.m_flShield > 0.0f)
			return;
		if (f.m_flTargetDist >= BOTABIL_SMOKE_FAR)
		{
			// Far away: smoke at her own feet to break line of sight.
			QAngle down;
			pPlayer->EyeAngles(&down);
			down.x = 89.0f;
			BotCmd_DriveLookOverride(pPlayer, down, BOTABIL_FEET_TIME + 0.2f);
			if (!st.m_bFeetTimer)
			{
				st.m_bFeetTimer = true;
				st.m_flFeetStart = flNow;
				return;
			}
			if ((flNow - st.m_flFeetStart) < BOTABIL_FEET_TIME)
				return;
			st.m_bFeetTimer = false;
		}
		else if (!BotAim_IsAimGoodEnough(nSlot))
			return;
		BotAbilities_Begin(pPlayer, nSlot, st, BOTAPPLY_TAC, true, BOTABIL_APPLY_TIME, "tactical smoke");
		return;

	case BOTLEG_LIFELINE:
		if (!st.m_bTacReady || !st.m_bSafeZone || flNow < st.m_flNextLifelineCheck)
			return;
		st.m_flNextLifelineCheck = flNow + BOTABIL_LIFELINE_CHECK;
		if (st.m_bMateHurt || st.m_flHealth < BOTABIL_SELF_HEAL_BELOW)
			BotAbilities_Begin(pPlayer, nSlot, st, BOTAPPLY_TAC, false, BOTABIL_APPLY_TIME, "tactical heal drone");
		return;

	case BOTLEG_LOBA:
		if (!st.m_bTacReady || !f.m_bHasTarget || f.m_bHoldingFire || !f.m_bShortRangeWeapon)
			return;
		if (BotAim_IsAimGoodEnough(nSlot) && f.m_flTargetDist > BOTABIL_LOBA_MIN)
			BotAbilities_Begin(pPlayer, nSlot, st, BOTAPPLY_TAC, false, BOTABIL_APPLY_TIME, "tactical translocate");
		return;

	case BOTLEG_OCTANE:
		if (st.m_bTacReady && bPassive && st.m_flHealth >= 1.0f)
			BotAbilities_Begin(pPlayer, nSlot, st, BOTAPPLY_TAC, false, BOTABIL_APPLY_TIME, "tactical stim");
		return;

	case BOTLEG_WATTSON:
		if (!st.m_bTacReady || f.m_bInFight || f.m_bHasTarget || flNow < st.m_flWattsonNext)
			return;
		st.m_flWattsonNext = flNow + BOTABIL_WATTSON_COOLDOWN;
		BotAbilities_Begin(pPlayer, nSlot, st, BOTAPPLY_TAC, true, BOTABIL_WATTSON_PLACE * 2.0f, "tactical fence");
		return;

	case BOTLEG_CRYPTO:
		// The drone goes up well out of combat, scouts, and comes back.
		if (!s_tun_bot_crypto_drone.GetBool() || !st.m_bTacReady || !bPassive || !st.m_bSafeZone || flNow < st.m_flDroneNext)
			return;
		st.m_flDroneNext = flNow + BOTABIL_DRONE_COOLDOWN;
		st.m_bDroneOut = true;
		st.m_bDroneEmp = false;
		st.m_bDroneRecall = false;
		st.m_flDroneStart = flNow;
		BotAbilities_Begin(pPlayer, nSlot, st, BOTAPPLY_TAC, false, BOTABIL_APPLY_TIME, "tactical drone");
		return;

	case BOTLEG_GENERIC:
		BotAbilities_TryGenericTac(pPlayer, nSlot, st, bAggressive, bPassive);
		return;

	default:
		return;
	}
}

// Crypto in the drone: the EMP fires from the drone when an enemy the bot knows
// about is close; the tactical button takes it back to its body.
static void BotAbilities_RunDrone(CPlayer* pPlayer, const int nSlot, BotAbilState_s& st)
{
	const float flNow = gpGlobals->curTime;
	if (st.m_bDroneRecall || (flNow - st.m_flDroneStart) >= BOTABIL_DRONE_FLIGHT)
	{
		BotCmd_DrivePressButtons(pPlayer, BOTBTN_OFFHAND1);
		st.m_bDroneOut = false;
		st.m_bDroneRecall = false;
		st.m_flTacRetryFrom = flNow;
		BotAbilities_Log(nSlot, st, "tactical drone back");
		return;
	}
	if (st.m_bDroneEmp || !st.m_bUltReady || (flNow - st.m_flDroneStart) < BOTABIL_DRONE_EMP_AFTER)
		return;
	Vector3D threats[BOTABIL_DRONE_THREATS];
	if (BotCombat_GetThreats(nSlot, threats, BOTABIL_DRONE_THREATS, BOTABIL_DRONE_EMP_RANGE) <= 0)
		return;
	BotCmd_DrivePressButtons(pPlayer, BOTBTN_OFFHAND4);
	st.m_bDroneEmp = true;
	st.m_flUltRetryFrom = flNow;
	BotAbilities_Log(nSlot, st, "ultimate drone emp");
}

static void BotAbilities_Ultimate(CPlayer* pPlayer, const int nSlot, BotAbilState_s& st, const BotCombatFacts_s& f,
	const bool bAggressive, const bool bPassive)
{
	switch (st.m_nKind)
	{
	case BOTLEG_GIBRALTAR:
		if (f.m_bPursuing && BotAbilities_TargetInUltBand(f))
			BotAbilities_TryGenericUlt(pPlayer, nSlot, st, bAggressive, bPassive);
		return;

	case BOTLEG_BANGALORE:
	{
		if (!st.m_bUltReady || !bAggressive || !BotAbilities_TargetInUltBand(f))
			return;
		CPlayer* const pTarget = BotCombat_GetTarget(pPlayer);
		if (!pTarget || !BotAbilities_SkyClear(pTarget->Diag_AbsOrigin()))
			return;
		BotAbilities_Begin(pPlayer, nSlot, st, BOTAPPLY_ULT, true, BOTABIL_APPLY_TIME, "ultimate bombardment");
		return;
	}

	case BOTLEG_NONE:
	case BOTLEG_CRYPTO:
		return;

	default:
		BotAbilities_TryGenericUlt(pPlayer, nSlot, st, bAggressive, bPassive);
		return;
	}
}

void BotAbilities_Think(CPlayer* pPlayer)
{
	if (!pPlayer || !gpGlobals)
		return;

	const int nSlot = BotAbilities_SlotOf(pPlayer);
	if (nSlot < 0)
		return;

	BotAbilState_s& st = s_abil[nSlot];
	// A drone in flight always comes back, even if abilities were switched off.
	if (st.m_bDroneOut && st.m_nApplying == BOTAPPLY_NONE && (st.m_bDisabled || !s_tun_bot_abilities.GetBool()))
		st.m_bDroneRecall = true;
	if (!st.m_bDroneOut && (!s_tun_bot_abilities.GetBool() || st.m_bDisabled || !st.m_bKnown || st.m_nKind == BOTLEG_NONE))
		return;

	if (st.m_nApplying != BOTAPPLY_NONE)
	{
		BotAbilities_RunApply(pPlayer, st);
		return;
	}
	if (st.m_bDroneOut)
	{
		BotAbilities_RunDrone(pPlayer, nSlot, st);
		return;
	}

	BotCombatFacts_s f;
	if (!BotCombat_GetFacts(pPlayer, f))
		return;

	const bool bAggressive = f.m_bHasTarget && BotAim_IsAimGoodEnough(nSlot) && !f.m_bHoldingFire;
	const bool bPassive = !f.m_bHasTarget && !f.m_bPursuing
		&& f.m_flSinceTarget > BOTABIL_OUT_OF_COMBAT && f.m_flSinceTarget >= BOTABIL_TARGET_LOST;

	st.m_bWeaponDown = f.m_bWeaponDown;
	const float flNow = gpGlobals->curTime;
	if ((flNow - st.m_flUltRetryFrom) >= BOTABIL_ULT_RETRY)
	{
		BotAbilities_Ultimate(pPlayer, nSlot, st, f, bAggressive, bPassive);
		if (st.m_nApplying != BOTAPPLY_NONE)
			return;
	}
	if ((flNow - st.m_flTacRetryFrom) >= BOTABIL_TAC_RETRY)
		BotAbilities_Tactical(pPlayer, nSlot, st, f, bAggressive, bPassive);
}
