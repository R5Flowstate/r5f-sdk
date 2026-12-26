//=============================================================================//
//
// Purpose: Aim point, hit chance and view turning for server-driven bots.
//
// Each aim update rolls whether the next shots hit. A miss aims at a point on
// an arc beside or over the target, so missed shots pass close by.
//
//=============================================================================//
#include "core/stdafx.h"
#include "tier0/dbg.h"
#include "tier1/cvar.h"
#include "mathlib/mathlib.h"
#include "common/protocol.h"
#include "game/server/player.h"
#include "game/server/util_server.h"
#include "bot_tunable.h"
#include "bot_aim.h"

static ConVar bot_hit_model("bot_hit_model", "1", FCVAR_RELEASE,
	"How autoplayers decide a hit: 1 = flat chance by target state (15-20 %), 2 = chance from skill and distance, 0 = chance from aim distance and range (human targets need a squad attack ticket).",
	true, 0.f, true, 2.f);
static ConVar bot_hit_near_pct_min("bot_hit_near_pct_min", "45", FCVAR_RELEASE,
	"Model 2: percent hit chance up close for the weakest skill.", true, 0.f, true, 100.f);
static ConVar bot_hit_near_pct_max("bot_hit_near_pct_max", "90", FCVAR_RELEASE,
	"Model 2: percent hit chance up close for the strongest skill.", true, 0.f, true, 100.f);
static ConVar bot_hit_far_pct_min("bot_hit_far_pct_min", "10", FCVAR_RELEASE,
	"Model 2: percent hit chance at weapon range for the weakest skill.", true, 0.f, true, 100.f);
static ConVar bot_hit_far_pct_max("bot_hit_far_pct_max", "35", FCVAR_RELEASE,
	"Model 2: percent hit chance at weapon range for the strongest skill.", true, 0.f, true, 100.f);
static ConVar bot_hit_near_dist("bot_hit_near_dist", "314.96", FCVAR_RELEASE,
	"Model 2: distance (units) inside which the up-close chance applies (8 m).", true, 1.f, true, 10000.f);
static ConVar bot_hit_settle_time("bot_hit_settle_time", "0.6", FCVAR_RELEASE,
	"Model 2: seconds on a new target at half chance.", true, 0.f, true, 10.f);
static ConVar bot_hit_acquire_time("bot_hit_acquire_time", "2.0", FCVAR_RELEASE,
	"Seconds on a new target before an autoplayer leaves the acquiring hit chance.", true, 0.f, true, 30.f);
static ConVar bot_hit_acquire_pct("bot_hit_acquire_pct", "10", FCVAR_RELEASE,
	"Percent hit chance while still acquiring a target.", true, 0.f, true, 100.f);
static ConVar bot_hit_stationary_pct("bot_hit_stationary_pct", "20", FCVAR_RELEASE,
	"Percent hit chance against a target that is standing still.", true, 0.f, true, 100.f);
static ConVar bot_hit_moving_pct("bot_hit_moving_pct", "15", FCVAR_RELEASE,
	"Percent hit chance against a target moving at constant speed.", true, 0.f, true, 100.f);
static ConVar bot_hit_reacquire_pct("bot_hit_reacquire_pct", "15", FCVAR_RELEASE,
	"Percent hit chance against a target that is speeding up or slowing down.", true, 0.f, true, 100.f);
static ConVar bot_aim_offset_distance("bot_aim_offset_distance", "29.52757263", FCVAR_RELEASE,
	"Closest a missed aim point gets to the target (0.75 m).", true, 1.f, true, 512.f);
static ConVar bot_aim_outer_factor("bot_aim_outer_factor", "4.0", FCVAR_RELEASE,
	"Farthest miss as a multiple of bot_aim_offset_distance; also the shoot tolerance.", true, 1.f, true, 16.f);
static ConVar bot_aim_far_factor("bot_aim_far_factor", "0.7", FCVAR_RELEASE,
	"How much accuracy drops toward the edge of weapon range.", true, 0.f, true, 1.f);
static ConVar bot_aim_lateral_offset("bot_aim_lateral_offset", "20.0", FCVAR_RELEASE,
	"Degrees a missed aim point may slide around the target per update.", true, 0.f, true, 180.f);
static ConVar bot_aim_new_angle_time("bot_aim_new_angle_time", "4.0", FCVAR_RELEASE,
	"Seconds before a missed aim point jumps to a new side of the target.", true, 0.1f, true, 60.f);
static ConVar bot_aim_approach("bot_aim_approach", "0.2", FCVAR_RELEASE,
	"How fast missed shots walk in toward the target (0 to 1).", true, 0.f, true, 1.f);
static ConVar bot_aim_backoff("bot_aim_backoff", "0.4", FCVAR_RELEASE,
	"How fast missed shots drift back out, relative to bot_aim_approach (0 to 1).", true, 0.f, true, 1.f);
static ConVar bot_aim_overhead_strength("bot_aim_overhead_strength", "0.5", FCVAR_RELEASE,
	"Push of missed aim points away from straight over the target's head.", true, 0.f, true, 4.f);
static ConVar bot_aim_overhead_width("bot_aim_overhead_width", "0.5", FCVAR_RELEASE,
	"Width in radians of the overhead push.", true, 0.01f, true, 4.f);
static ConVar bot_bodyaim_ratio("bot_bodyaim_ratio", "0.92", FCVAR_RELEASE,
	"Where autoplayers aim between the target's feet (0) and eyes (1).", true, 0.f, true, 1.f);
static ConVar bot_aim_lead_time("bot_aim_lead_time", "0", FCVAR_RELEASE,
	"Seconds of target movement autoplayers lead their aim by.", true, 0.f, true, 1.f);
static ConVar bot_aim_close_slowdown("bot_aim_close_slowdown", "0", FCVAR_RELEASE,
	"Shrink the view input once the remaining error is under a thousandth of full deflection, so the crosshair settles instead of stepping over the target.");
static ConVar bot_aim_overshoot_downscale("bot_aim_overshoot_downscale", "0", FCVAR_RELEASE,
	"Collapse the turn speed while an autoplayer overshoots a target, so it lags a strafing target and settles late.");
static ConVar bot_aim_speed("bot_aim_speed", "0.3", FCVAR_RELEASE,
	"Fraction of the remaining look error an autoplayer turns each 20 Hz step.", true, 0.01f, true, 1.f);
static ConVar bot_attack_tickets("bot_attack_tickets", "3", FCVAR_RELEASE,
	"Bots of one squad that may land hits on the same human at once (bot_hit_model 0).", true, 1.f, true, 8.f);
static ConVar bot_ticket_time("bot_ticket_time", "5.0", FCVAR_RELEASE,
	"Seconds before an unused squad attack ticket is released.", true, 0.5f, true, 60.f);
static ConVar bot_aim_log("bot_aim_log", "0", FCVAR_DEVELOPMENTONLY,
	"Log [BOT-AIM] hit rolls once every 2 seconds per firing autoplayer.");
static BotTunable s_tun_bot_hit_model(bot_hit_model);
static BotTunable s_tun_bot_hit_near_pct_min(bot_hit_near_pct_min);
static BotTunable s_tun_bot_hit_near_pct_max(bot_hit_near_pct_max);
static BotTunable s_tun_bot_hit_far_pct_min(bot_hit_far_pct_min);
static BotTunable s_tun_bot_hit_far_pct_max(bot_hit_far_pct_max);
static BotTunable s_tun_bot_hit_near_dist(bot_hit_near_dist);
static BotTunable s_tun_bot_hit_settle_time(bot_hit_settle_time);
static BotTunable s_tun_bot_hit_acquire_time(bot_hit_acquire_time);
static BotTunable s_tun_bot_hit_acquire_pct(bot_hit_acquire_pct);
static BotTunable s_tun_bot_hit_stationary_pct(bot_hit_stationary_pct);
static BotTunable s_tun_bot_hit_moving_pct(bot_hit_moving_pct);
static BotTunable s_tun_bot_hit_reacquire_pct(bot_hit_reacquire_pct);
static BotTunable s_tun_bot_aim_offset_distance(bot_aim_offset_distance);
static BotTunable s_tun_bot_aim_outer_factor(bot_aim_outer_factor);
static BotTunable s_tun_bot_aim_far_factor(bot_aim_far_factor);
static BotTunable s_tun_bot_aim_lateral_offset(bot_aim_lateral_offset);
static BotTunable s_tun_bot_aim_new_angle_time(bot_aim_new_angle_time);
static BotTunable s_tun_bot_aim_approach(bot_aim_approach);
static BotTunable s_tun_bot_aim_backoff(bot_aim_backoff);
static BotTunable s_tun_bot_aim_overhead_strength(bot_aim_overhead_strength);
static BotTunable s_tun_bot_aim_overhead_width(bot_aim_overhead_width);
static BotTunable s_tun_bot_bodyaim_ratio(bot_bodyaim_ratio);
static BotTunable s_tun_bot_aim_lead_time(bot_aim_lead_time);
static BotTunable s_tun_bot_aim_close_slowdown(bot_aim_close_slowdown);
static BotTunable s_tun_bot_aim_overshoot_downscale(bot_aim_overshoot_downscale);
static BotTunable s_tun_bot_aim_speed(bot_aim_speed);
static BotTunable s_tun_bot_attack_tickets(bot_attack_tickets);
static BotTunable s_tun_bot_ticket_time(bot_ticket_time);


static constexpr float BOTAIM_STEP = 0.05f;          // retail servers tick at 20 Hz
static constexpr float BOTAIM_SAMPLE = 0.2f;         // target tracker refresh
static constexpr float BOTAIM_ANGLE_MIN = -0.52359879f; // -30 deg: never below the target
static constexpr float BOTAIM_ANGLE_MAX = 3.6651914f;   // 210 deg
static constexpr float BOTAIM_CLOSE_SLOWDOWN = 0.001f;
static constexpr float BOTAIM_OVERSHOOT_GROW = 2.0f;
static constexpr float BOTAIM_OVERSHOOT_SHRINK = 0.05f;
static constexpr float BOTAIM_OVERSHOOT_MIN = 0.001f;
static constexpr float BOTAIM_LOG_INTERVAL = 2.0f;
static constexpr int   BOTAIM_TEAM_SLOTS = 128;
static constexpr int   BOTAIM_MAX_TICKETS = 8;

struct BotAimState_s
{
	bool     m_bEnabled;
	bool     m_bHoldHits;
	bool     m_bPursuingLost;
	bool     m_bWasPursuingLost;
	bool     m_bAngleTimer;
	bool     m_bAimGood;
	int      m_nPhase;
	int      m_nTarget;
	int      m_nSamples;
	float    m_flDifficulty;
	float    m_flShootRange;
	float    m_flOnTargetSince;
	float    m_flNextSample;
	float    m_flNextRoll;
	float    m_flAngleStart;
	float    m_flAngleTimeout;
	float    m_flAimDistance;
	float    m_flLastChance;
	float    m_flTurnAccum;
	float    m_flOvershoot;
	float    m_flLastInputYaw;
	float    m_flLastInputPitch;
	float    m_flNextLog;
	int      m_nRolls;
	int      m_nHits;
	Vector3D m_vecSample[2];
	float    m_flSampleTime[2];
	float    m_flSampleSpeed[2];
	Vector3D m_vecMissNoise;
	Vector3D m_vecHitNoise;
};

struct BotAimTicket_s
{
	int   m_nOwner;
	int   m_nTarget;
	float m_flExpire;
};

static BotAimState_s s_aim[MAX_PLAYERS];
static BotAimTicket_s s_tickets[BOTAIM_TEAM_SLOTS][BOTAIM_MAX_TICKETS];

static bool BotAim_SlotOk(const int nSlot)
{
	return nSlot >= 0 && nSlot < MAX_PLAYERS;
}

static float BotAim_Rand(const float lo, const float hi)
{
	return lo + (hi - lo) * (static_cast<float>(rand() % 10001) / 10000.0f);
}

static float BotAim_Sign(const float f)
{
	if (f > 0.0f)
		return 1.0f;
	if (f < 0.0f)
		return -1.0f;
	return 0.0f;
}

static bool BotAim_VecOk(const Vector3D& v)
{
	return IsFinite(v.x) && IsFinite(v.y) && IsFinite(v.z);
}

static void BotAim_ClearTicketsOf(const int nSlot)
{
	for (int t = 0; t < BOTAIM_TEAM_SLOTS; ++t)
	{
		for (int i = 0; i < BOTAIM_MAX_TICKETS; ++i)
		{
			if (s_tickets[t][i].m_nOwner == nSlot)
				s_tickets[t][i].m_flExpire = 0.0f;
		}
	}
}

void BotAim_Reset(const int nSlot)
{
	if (!BotAim_SlotOk(nSlot))
		return;
	memset(&s_aim[nSlot], 0, sizeof(s_aim[nSlot]));
	s_aim[nSlot].m_nTarget = -1;
	s_aim[nSlot].m_flOvershoot = 1.0f;
	BotAim_ClearTicketsOf(nSlot);
}

void BotAim_ResetAll(void)
{
	memset(s_aim, 0, sizeof(s_aim));
	memset(s_tickets, 0, sizeof(s_tickets));
	for (int i = 0; i < MAX_PLAYERS; ++i)
	{
		s_aim[i].m_nTarget = -1;
		s_aim[i].m_flOvershoot = 1.0f;
	}
}

void BotAim_SetParams(const int nSlot, const float flDifficulty, const float flShootRange, const bool bPursuingLost)
{
	if (!BotAim_SlotOk(nSlot) || !IsFinite(flDifficulty) || !IsFinite(flShootRange))
		return;
	BotAimState_s& st = s_aim[nSlot];
	st.m_flDifficulty = Clamp(flDifficulty, 0.0f, 1.0f);
	st.m_flShootRange = Clamp(flShootRange, 1.0f, 60000.0f);
	if (bPursuingLost)
		st.m_bWasPursuingLost = true;
	st.m_bPursuingLost = bPursuingLost;
}

void BotAim_SetHoldHits(const int nSlot, const bool bOn)
{
	if (BotAim_SlotOk(nSlot))
		s_aim[nSlot].m_bHoldHits = bOn;
}

void BotAim_SetEnabled(const int nSlot, const bool bOn)
{
	if (!BotAim_SlotOk(nSlot))
		return;
	s_aim[nSlot].m_bEnabled = bOn;
}

bool BotAim_IsEnabled(const int nSlot)
{
	return BotAim_SlotOk(nSlot) && s_aim[nSlot].m_bEnabled;
}

float BotAim_GetAimDistance(const int nSlot)
{
	return BotAim_SlotOk(nSlot) ? s_aim[nSlot].m_flAimDistance : 0.0f;
}

bool BotAim_IsAimGoodEnough(const int nSlot)
{
	return BotAim_SlotOk(nSlot) && s_aim[nSlot].m_bEnabled && s_aim[nSlot].m_bAimGood;
}

// 1 at point blank, falling toward 1 - far at the edge of the weapon's range.
static float BotAim_DistAccuracy(const BotAimState_s& st, const float flDistSq)
{
	const float flD = st.m_flDifficulty;
	const float flFar = (1.0f - flD) * s_tun_bot_aim_far_factor.GetFloat();
	const float flRangeSq = Max(st.m_flShootRange * st.m_flShootRange, 1.0f);
	const float flFall = Clamp(1.0f - (flDistSq / flRangeSq) * (1.0f - flD), 0.0f, 1.0f);
	return Min((1.0f - flFar) * flFall + flFar, 1.0f);
}

static bool BotAim_TeamHasHuman(const int nTeam, const int nSelf)
{
	for (int i = 0; i < MAX_PLAYERS; ++i)
	{
		if (i == nSelf)
			continue;
		CPlayer* const p = UTIL_PlayerByIndex(i + 1);
		if (p && !p->IsBot() && p->GetTeamNum() == nTeam)
			return true;
	}
	return false;
}

// Squad attack tickets: at most N bots of one squad can be in their hit phase
// against the same human. A squad with a human in it is never limited.
static bool BotAim_TakeTicket(const int nSlot, const int nTeam, const int nTarget, const float flNow)
{
	if (nTeam < 0 || nTeam >= BOTAIM_TEAM_SLOTS)
		return true;
	if (BotAim_TeamHasHuman(nTeam, nSlot))
		return true;

	BotAimTicket_s* const pTickets = s_tickets[nTeam];
	const int nCap = Clamp(s_tun_bot_attack_tickets.GetInt(), 1, BOTAIM_MAX_TICKETS);
	for (int i = 0; i < nCap; ++i)
	{
		if (pTickets[i].m_flExpire > flNow && pTickets[i].m_nOwner == nSlot && pTickets[i].m_nTarget == nTarget)
		{
			pTickets[i].m_flExpire = flNow + s_tun_bot_ticket_time.GetFloat();
			return true;
		}
	}
	for (int i = 0; i < nCap; ++i)
	{
		if (pTickets[i].m_flExpire > flNow)
			continue;
		pTickets[i].m_nOwner = nSlot;
		pTickets[i].m_nTarget = nTarget;
		pTickets[i].m_flExpire = flNow + s_tun_bot_ticket_time.GetFloat();
		return true;
	}
	return false;
}

static void BotAim_ReleaseTicket(const int nSlot, const int nTeam, const int nTarget)
{
	if (nTeam < 0 || nTeam >= BOTAIM_TEAM_SLOTS)
		return;
	for (int i = 0; i < BOTAIM_MAX_TICKETS; ++i)
	{
		BotAimTicket_s& t = s_tickets[nTeam][i];
		if (t.m_nOwner == nSlot && t.m_nTarget == nTarget)
			t.m_flExpire = 0.0f;
	}
}

static void BotAim_Basis(const QAngle& look, Vector3D& left, Vector3D& up)
{
	const float flYaw = DEG2RAD(look.y);
	left.Init(-sinf(flYaw), cosf(flYaw), 0.0f);
	up.Init(0.0f, 0.0f, 1.0f);
}

static void BotAim_RefreshMissNoise(BotAimState_s& st, const QAngle& look, const float flDistSq, const float flNow)
{
	Vector3D left, up;
	BotAim_Basis(look, left, up);

	const float flInner = s_tun_bot_aim_offset_distance.GetFloat();
	const float flSlack = (s_tun_bot_aim_far_factor.GetFloat() + 1.0f) - BotAim_DistAccuracy(st, flDistSq);
	const float flLateral = DEG2RAD(s_tun_bot_aim_lateral_offset.GetFloat()) * flSlack;
	const float flOuter = Max(flSlack * s_tun_bot_aim_outer_factor.GetFloat(), 1.0f) * flInner;

	const float flCurAngle = atan2f(st.m_vecMissNoise.Dot(up), st.m_vecMissNoise.Dot(left));
	const float flStart = BotAim_Rand(flCurAngle - flLateral, flCurAngle + flLateral);

	float flAngle;
	if (!st.m_bAngleTimer || (flNow - st.m_flAngleStart) >= st.m_flAngleTimeout)
	{
		st.m_bAngleTimer = true;
		st.m_flAngleStart = flNow;
		st.m_flAngleTimeout = s_tun_bot_aim_new_angle_time.GetFloat();
		flAngle = BotAim_Rand(BOTAIM_ANGLE_MIN, BOTAIM_ANGLE_MAX);
	}
	else
	{
		const float flFromTop = flStart - M_PI_F * 0.5f;
		const float flPush = expf(-fabsf(flFromTop) / s_tun_bot_aim_overhead_width.GetFloat())
			* s_tun_bot_aim_overhead_strength.GetFloat() * flLateral;
		const float flNudge = (flFromTop < 0.0f) ? BotAim_Rand(-flPush, 0.0f) : BotAim_Rand(0.0f, flPush);
		flAngle = Clamp(flStart + flNudge, BOTAIM_ANGLE_MIN, BOTAIM_ANGLE_MAX);
	}

	float flRadius;
	const float flSpan = Max(flOuter - flInner, 0.001f);
	if (st.m_bWasPursuingLost)
	{
		st.m_bWasPursuingLost = false;
		flRadius = flSpan * 0.5f + flInner;
	}
	else
	{
		const float flT = Clamp((st.m_flAimDistance - flInner) / flSpan, 0.0f, 1.0f) * 0.5f + 0.5f;
		const float flIn = flSpan * s_tun_bot_aim_approach.GetFloat();
		const float flLo = -flIn * flT;
		const float flHi = flIn * s_tun_bot_aim_backoff.GetFloat() * (1.0f - flT);
		flRadius = Clamp(st.m_flAimDistance + BotAim_Rand(flLo, flHi), flInner, flOuter);
	}

	st.m_vecMissNoise = left * (cosf(flAngle) * flRadius) + up * (sinf(flAngle) * flRadius);
}

// Spread inside the body: a random point in the half disc below the aim point.
static void BotAim_RefreshHitNoise(BotAimState_s& st, const QAngle& look, const float flDistSq)
{
	Vector3D left, up;
	BotAim_Basis(look, left, up);

	const float flSlack = (s_tun_bot_aim_far_factor.GetFloat() + 1.0f) - BotAim_DistAccuracy(st, flDistSq);
	const float flMax = flSlack * (1.0f - st.m_flDifficulty) * s_tun_bot_aim_offset_distance.GetFloat();
	const float flRadius = BotAim_Rand(0.0f, Max(flMax, 0.0f));
	const float flAngle = BotAim_Rand(0.0f, M_PI_F);
	st.m_vecHitNoise = left * (cosf(flAngle) * flRadius) - up * (sinf(flAngle) * flRadius);
}

static void BotAim_Sample(BotAimState_s& st, const Vector3D& org, const float flNow)
{
	if (flNow < st.m_flNextSample)
		return;
	st.m_flNextSample = flNow + BOTAIM_SAMPLE;

	st.m_vecSample[1] = st.m_vecSample[0];
	st.m_flSampleTime[1] = st.m_flSampleTime[0];
	st.m_flSampleSpeed[1] = st.m_flSampleSpeed[0];

	float flSpeed = 0.0f;
	if (st.m_nSamples > 0)
	{
		const float dt = flNow - st.m_flSampleTime[1];
		if (dt >= 1e-6f)
			flSpeed = (org - st.m_vecSample[1]).Length() / dt;
	}
	st.m_vecSample[0] = org;
	st.m_flSampleTime[0] = flNow;
	st.m_flSampleSpeed[0] = flSpeed;
	st.m_nSamples = Min(st.m_nSamples + 1, 3);
}

static Vector3D BotAim_SampleVelocity(const BotAimState_s& st)
{
	if (st.m_nSamples < 2)
		return Vector3D(0.0f, 0.0f, 0.0f);
	const float dt = st.m_flSampleTime[0] - st.m_flSampleTime[1];
	if (dt < 1e-6f)
		return Vector3D(0.0f, 0.0f, 0.0f);
	return (st.m_vecSample[0] - st.m_vecSample[1]) * (1.0f / dt);
}

static float BotAim_FlatChance(const BotAimState_s& st, const float flNow)
{
	if (st.m_bPursuingLost)
		return 0.0f;
	if ((flNow - st.m_flOnTargetSince) < s_tun_bot_hit_acquire_time.GetFloat())
		return s_tun_bot_hit_acquire_pct.GetFloat();

	const float flSpeed = st.m_nSamples >= 2 ? st.m_flSampleSpeed[0] : 0.0f;
	float flAccel = 0.0f;
	if (st.m_nSamples >= 3)
	{
		const float dt = st.m_flSampleTime[0] - st.m_flSampleTime[1];
		if (dt >= 1e-6f)
			flAccel = fabsf((st.m_flSampleSpeed[0] - st.m_flSampleSpeed[1]) / dt);
	}

	if (flAccel != 0.0f)
		return s_tun_bot_hit_reacquire_pct.GetFloat();
	if (flSpeed != 0.0f)
		return s_tun_bot_hit_moving_pct.GetFloat();
	return s_tun_bot_hit_stationary_pct.GetFloat();
}

// Model 2: up close a bot lands most of its shots (45 to 90 % by skill), at
// weapon range few (10 to 35 %), linear in between; a moving target costs 15 %,
// a speeding-up or slowing one 25 %, and the first moments on a new target
// half. The flat retail chance (15-20 % at any range) left bots unable to
// finish each other at a few metres.
static float BotAim_SkillDistChance(const BotAimState_s& st, const float flDistSq, const float flNow)
{
	if (st.m_bPursuingLost)
		return 0.0f;
	const float flSkill = Clamp(st.m_flDifficulty, 0.0f, 1.0f);
	const float flNearPct = s_tun_bot_hit_near_pct_min.GetFloat()
		+ (s_tun_bot_hit_near_pct_max.GetFloat() - s_tun_bot_hit_near_pct_min.GetFloat()) * flSkill;
	const float flFarPct = s_tun_bot_hit_far_pct_min.GetFloat()
		+ (s_tun_bot_hit_far_pct_max.GetFloat() - s_tun_bot_hit_far_pct_min.GetFloat()) * flSkill;
	const float flNear = s_tun_bot_hit_near_dist.GetFloat();
	const float flFar = Max(st.m_flShootRange, flNear + 1.0f);
	const float t = Clamp((sqrtf(flDistSq) - flNear) / (flFar - flNear), 0.0f, 1.0f);
	float flPct = flNearPct + (flFarPct - flNearPct) * t;

	const float flSpeed = st.m_nSamples >= 2 ? st.m_flSampleSpeed[0] : 0.0f;
	float flAccel = 0.0f;
	if (st.m_nSamples >= 3)
	{
		const float dt = st.m_flSampleTime[0] - st.m_flSampleTime[1];
		if (dt >= 1e-6f)
			flAccel = fabsf((st.m_flSampleSpeed[0] - st.m_flSampleSpeed[1]) / dt);
	}
	if (flAccel > 50.0f)
		flPct *= 0.75f;
	else if (flSpeed > 20.0f)
		flPct *= 0.85f;

	if ((flNow - st.m_flOnTargetSince) < s_tun_bot_hit_settle_time.GetFloat())
		flPct *= 0.5f;
	return flPct;
}

static void BotAim_Roll(CPlayer* pBot, const int nSlot, CPlayer* pTarget, BotAimState_s& st,
	const QAngle& look, const float flDistSq, const float flNow)
{
	bool bHit;
	if (s_tun_bot_hit_model.GetInt() == 2)
	{
		const float flChance = BotAim_SkillDistChance(st, flDistSq, flNow);
		st.m_flLastChance = flChance * 0.01f;
		bHit = !(flChance < BotAim_Rand(0.0f, 100.0f));
	}
	else if (s_tun_bot_hit_model.GetInt() == 1)
	{
		const float flChance = BotAim_FlatChance(st, flNow);
		st.m_flLastChance = flChance * 0.01f;
		bHit = !(flChance < BotAim_Rand(0.0f, 100.0f));
	}
	else
	{
		const int nTeam = pBot->GetTeamNum();
		const bool bHuman = !pTarget->IsBot();
		if (bHuman && !BotAim_TakeTicket(nSlot, nTeam, st.m_nTarget, flNow))
		{
			st.m_flLastChance = 0.0f;
			bHit = false;
		}
		else
		{
			float flChance = 0.0f;
			if (!st.m_bPursuingLost)
			{
				const float flInner = s_tun_bot_aim_offset_distance.GetFloat();
				const float flSpan = Max(flInner * s_tun_bot_aim_outer_factor.GetFloat() - flInner, 0.001f);
				const float flAimFactor = 1.0f - Max(st.m_flAimDistance - flInner, 0.0f) / flSpan;
				flChance = Max(flAimFactor * BotAim_DistAccuracy(st, flDistSq) * 0.3f, 0.0f);
			}
			st.m_flLastChance = flChance;
			bHit = flChance >= BotAim_Rand(0.0f, 1.0f);
			if (!bHit && bHuman)
				BotAim_ReleaseTicket(nSlot, nTeam, st.m_nTarget);
		}
	}

	if (st.m_bHoldHits)
	{
		bHit = false;
		st.m_flLastChance = 0.0f;
	}

	++st.m_nRolls;
	if (bHit)
	{
		++st.m_nHits;
		st.m_nPhase = 1;
	}
	else
	{
		BotAim_RefreshMissNoise(st, look, flDistSq, flNow);
		st.m_nPhase = 0;
	}
}

static void BotAim_LookAt(const Vector3D& eye, const Vector3D& pos, QAngle& out)
{
	const float dx = pos.x - eye.x;
	const float dy = pos.y - eye.y;
	const float dz = pos.z - eye.z;
	const float flDist2D = sqrtf(dx * dx + dy * dy);
	out.y = RAD2DEG(atan2f(dy, dx));
	out.x = -RAD2DEG(atan2f(dz, Max(flDist2D, 1.0f)));
	out.z = 0.0f;
}

// Distance from the point to the line of sight at the point's range.
static float BotAim_RayDistance(const Vector3D& eye, const QAngle& look, const Vector3D& pos)
{
	Vector3D fwd;
	AngleVectors(look, &fwd);
	const Vector3D d = pos - eye;
	const float flAlong = d.Dot(fwd);
	if (flAlong <= 0.0f)
		return d.Length();
	return (d - fwd * flAlong).Length();
}

void BotAim_Turn(const int nSlot, const QAngle& want, const float dt, QAngle& ioLook)
{
	if (!BotAim_SlotOk(nSlot) || !IsFinite(want.x) || !IsFinite(want.y) || !IsFinite(dt))
		return;

	BotAimState_s& st = s_aim[nSlot];
	const float flErrYaw = AngleDiff(want.y, ioLook.y);
	const float flErrPitch = AngleDiff(want.x, ioLook.x);

	float flInYaw = (flErrYaw / 180.0f) * 0.5f;
	float flInPitch = (flErrPitch / 180.0f) * 0.5f;
	if (s_tun_bot_aim_close_slowdown.GetBool())
	{
		if (fabsf(flInYaw) < BOTAIM_CLOSE_SLOWDOWN)
			flInYaw *= fabsf(flInYaw) / BOTAIM_CLOSE_SLOWDOWN;
		if (fabsf(flInPitch) < BOTAIM_CLOSE_SLOWDOWN)
			flInPitch *= fabsf(flInPitch) / BOTAIM_CLOSE_SLOWDOWN;
	}

	// Holding the turn direction grows the turn speed back to full; the collapse
	// on a direction flip is bot_aim_overshoot_downscale.
	st.m_flTurnAccum += Max(dt, 0.0f);
	if (st.m_flTurnAccum >= BOTAIM_STEP)
	{
		st.m_flTurnAccum = fmodf(st.m_flTurnAccum, BOTAIM_STEP);
		if (st.m_flOvershoot <= 0.0f)
			st.m_flOvershoot = 1.0f;
		const bool bSame = BotAim_Sign(st.m_flLastInputYaw) == BotAim_Sign(flInYaw)
			&& BotAim_Sign(st.m_flLastInputPitch) == BotAim_Sign(flInPitch);
		if (bSame)
			st.m_flOvershoot = Min(st.m_flOvershoot * BOTAIM_OVERSHOOT_GROW, 1.0f);
		else if (s_tun_bot_aim_overshoot_downscale.GetBool())
			st.m_flOvershoot = Max(st.m_flOvershoot * BOTAIM_OVERSHOOT_SHRINK, BOTAIM_OVERSHOOT_MIN);
		st.m_flLastInputYaw = Clamp(flInYaw * st.m_flOvershoot, -1.0f, 1.0f);
		st.m_flLastInputPitch = Clamp(flInPitch * st.m_flOvershoot, -1.0f, 1.0f);
	}

	const float flFrac = 1.0f - powf(1.0f - s_tun_bot_aim_speed.GetFloat() * Max(st.m_flOvershoot, BOTAIM_OVERSHOOT_MIN),
		Max(dt, 0.0f) / BOTAIM_STEP);
	const float flYawStep = Clamp(flInYaw, -1.0f, 1.0f) * 360.0f * flFrac;
	const float flPitchStep = Clamp(flInPitch, -1.0f, 1.0f) * 360.0f * flFrac;

	ioLook.y = AngleNormalize(ioLook.y + flYawStep);
	ioLook.x = Clamp(ioLook.x + flPitchStep, -89.0f, 89.0f);
	ioLook.z = 0.0f;
}

bool BotAim_Frame(CPlayer* pBot, const int nSlot, CPlayer* pTarget, const bool bHoldingFire, const float dt, QAngle& ioLook)
{
	if (!pBot || !pTarget || !BotAim_SlotOk(nSlot) || !gpGlobals)
		return false;

	BotAimState_s& st = s_aim[nSlot];
	if (!st.m_bEnabled)
		return false;

	const int nTarget = static_cast<int>(pTarget->GetEdict()) - 1;
	const float flNow = gpGlobals->curTime;
	if (nTarget != st.m_nTarget)
	{
		st.m_nTarget = nTarget;
		st.m_flOnTargetSince = flNow;
		st.m_nSamples = 0;
		st.m_flNextSample = 0.0f;
		st.m_nPhase = 0;
		st.m_bAngleTimer = false;
		st.m_flNextRoll = 0.0f;
		st.m_vecHitNoise.Init();
	}

	Vector3D vecEye, vecTgtEye;
	if (!pBot->EyePosition(&vecEye) || !pTarget->EyePosition(&vecTgtEye))
		return false;
	const Vector3D& vecFeet = pTarget->Diag_AbsOrigin();
	if (!BotAim_VecOk(vecEye) || !BotAim_VecOk(vecTgtEye) || !BotAim_VecOk(vecFeet))
		return false;

	BotAim_Sample(st, vecFeet, flNow);

	Vector3D vecBody = vecFeet + (vecTgtEye - vecFeet) * s_tun_bot_bodyaim_ratio.GetFloat();
	const float flLead = s_tun_bot_aim_lead_time.GetFloat();
	if (flLead > 0.0f)
		vecBody += BotAim_SampleVelocity(st) * flLead;

	const float flDistSq = (vecBody - vecEye).LengthSqr();
	st.m_flAimDistance = BotAim_RayDistance(vecEye, ioLook, vecBody);

	if (bHoldingFire && flNow >= st.m_flNextRoll)
	{
		st.m_flNextRoll = flNow + BOTAIM_STEP;
		BotAim_Roll(pBot, nSlot, pTarget, st, ioLook, flDistSq, flNow);
		if (st.m_nPhase == 1)
			BotAim_RefreshHitNoise(st, ioLook, flDistSq);
	}

	const Vector3D vecAim = vecBody + ((st.m_nPhase == 1) ? st.m_vecHitNoise : st.m_vecMissNoise);

	QAngle want;
	BotAim_LookAt(vecEye, vecAim, want);
	BotAim_Turn(nSlot, want, dt, ioLook);

	st.m_flAimDistance = BotAim_RayDistance(vecEye, ioLook, vecBody);
	const float flTolerance = s_tun_bot_aim_outer_factor.GetFloat() * s_tun_bot_aim_offset_distance.GetFloat();
	st.m_bAimGood = st.m_flAimDistance < flTolerance;

	if (bot_aim_log.GetBool() && bHoldingFire && flNow >= st.m_flNextLog)
	{
		st.m_flNextLog = flNow + BOTAIM_LOG_INTERVAL;
		Msg(eDLL_T::SERVER, "[BOT-AIM] slot=%d target=%d phase=%d chance=%.2f hits=%d/%d aimDist=%.1f diff=%.2f\n",
			nSlot, nTarget, st.m_nPhase, st.m_flLastChance, st.m_nHits, st.m_nRolls, st.m_flAimDistance, st.m_flDifficulty);
		st.m_nRolls = 0;
		st.m_nHits = 0;
	}
	return st.m_bAimGood;
}
