//=============================================================================//
//
// Purpose: server score for recoil practice (see recoil_practice.h).
//
//=============================================================================//
#include "core/stdafx.h"
#include "tier0/memaddr.h"
#include "tier1/cvar.h"
#include "mathlib/vector.h"
#include "public/cmodel.h"
#include "public/bspflags.h"
#include "public/gametrace.h"
#include "public/engine/IEngineTrace.h"
#include "public/edict.h"
#include "engine/enginetrace.h"
#include "game/server/baseentity.h"
#include "game/server/game_globals.h"
#include "game/shared/usercmd.h"
#include "game/shared/util_shared.h"
#include "game/shared/sdk_entity_state.h"
#include "game/shared/vscript_gamedll_defs.h"
#include "vscript/languages/squirrel_re/include/sqvm.h"
#include "vscript/languages/squirrel_re/vsquirrel.h"
#include "vscript/languages/squirrel_re/include/squirrel.h"
#include "slop/aimtrainer/shared/recoil_practice_math.h"
#include "slop/aimtrainer/server/recoil_practice.h"
#include <cmath>
#include <cstring>

static ConVar sv_recoil_practice("sv_recoil_practice", "1", FCVAR_RELEASE,
	"Score the sprays of players a script enabled recoil practice for. 0 = off.",
	true, 0.f, true, 1.f);

static ConVar sv_recoil_practice_hitbox_radius("sv_recoil_practice_hitbox_radius", "7", FCVAR_RELEASE,
	"Radius in inches of the target zone a shot must land in to count as on target.",
	true, 1.f, true, 48.f);

static ConVar sv_recoil_practice_log("sv_recoil_practice_log", "0", FCVAR_DEVELOPMENTONLY,
	"[RCL-SPRAY] per finished server spray, same shape as the client line.");

// CWeaponX (server half).
static constexpr ptrdiff_t WEAP_OFF_OWNER           = 4592;   // m_weaponOwner EHandle
static constexpr ptrdiff_t WEAP_OFF_LAST_ATTACK     = 4596;   // stamp the kick decay counts from
static constexpr ptrdiff_t WEAP_OFF_ATTACK_CLOCK    = 4608;   // m_attackTimeThisFrame
static constexpr ptrdiff_t WEAP_OFF_ACCUM           = 4740;   // m_kickPatternScaleBase, before decay
static constexpr ptrdiff_t WEAP_OFF_BURST_COUNT     = 6164;
static constexpr ptrdiff_t WEAP_OFF_IS_SEMI_AUTO    = 6497;
static constexpr ptrdiff_t WEAP_OFF_PATTERN_INDEX   = 7700;
static constexpr ptrdiff_t WEAP_OFF_VALUE_PER_SHOT  = 7808;
static constexpr ptrdiff_t WEAP_OFF_DECAY_DELAY     = 7828;
static constexpr ptrdiff_t WEAP_OFF_DECAY_RATE      = 7832;
static constexpr ptrdiff_t WEAP_OFF_FIRE_MODE       = 10064;
static constexpr ptrdiff_t WEAP_OFF_ACTIVELY_FIRING = 10684;

static constexpr ptrdiff_t PLAYER_OFF_CURRENT_COMMAND = 25976;
static constexpr ptrdiff_t GLOBALS_OFF_KICK_CLOCK     = 0x28;   // the clock the fire path decays the kick against

static constexpr size_t    PATTERN_STRIDE    = 1068;
static constexpr int       PATTERN_MAX       = 32;
static constexpr int       PATTERN_MAX_ROWS  = 64;
static constexpr ptrdiff_t PATTERN_OFF_COUNT = 32;

static constexpr float RP_ANCHOR_RANGE = 8000.0f;

enum RpSessionStat_t
{
	RP_SESSION_SPRAYS = 0,
	RP_SESSION_CONTROL,
	RP_SESSION_ON_TARGET,
	RP_SESSION_SHOTS,
	RP_SESSION_CONTROL_POOLED,     // control over every scored spray, weighted by its kick
	RP_SESSION_PULL_PITCH,         // 1 exact, below 1 under-pull, above 1 over-pull; -1 unscored
	RP_SESSION_PULL_YAW,
	RP_SESSION_CONTROL_PITCH,
	RP_SESSION_CONTROL_YAW,
	RP_SESSION_JITTER,             // degrees, per scored shot
	RP_SESSION_LAG,                // shots the mouse trails the kick, per spray
	RP_SESSION_PARTIAL_RESETS,     // sprays started before the kick had reset
	RP_SESSION_FULL_SPRAYS,        // sprays covering most of the weapon's pattern
	RP_SESSION_FULL_CONTROL,
	RP_SESSION_ON_TARGET_POOLED,   // per scored shot
	RP_SESSION_LOOP_TAILS,         // segments fired after the pattern ran out
	RP_SESSION_RING_COUNT,         // sprays RecoilPractice_GetSpray can return
	RP_SESSION_COUNT
};

enum RpSprayField_t
{
	RP_SPRAY_PATTERN = 0,
	RP_SPRAY_SHOTS,
	RP_SPRAY_CONTROL,
	RP_SPRAY_CONTROL_PITCH,
	RP_SPRAY_CONTROL_YAW,
	RP_SPRAY_PULL_PITCH,
	RP_SPRAY_PULL_YAW,
	RP_SPRAY_ON_TARGET,
	RP_SPRAY_JITTER,
	RP_SPRAY_LAG,
	RP_SPRAY_PARTIAL,
	RP_SPRAY_FULL,
	RP_SPRAY_TAIL,
	RP_SPRAY_FIELD_COUNT
};

static constexpr int RP_SPRAY_RING = 32;
// A spray covering this share of its pattern is a full spray.
static constexpr float RP_FULL_SPRAY_SHARE = 0.6f;

struct RpSprayRec_t
{
	float m_flField[RP_SPRAY_FIELD_COUNT];
};

struct RpServerState_t
{
	bool            m_bEnabled = false;
	bool            m_bOpen = false;
	int             m_nSprayId = 0;
	int             m_nPattern = -1;
	int             m_nShots = 0;
	RpShot_t        m_shots[RP_MAX_SHOTS] = {};
	RpAnchor_t      m_anchor = {};
	SDKEntityHandle m_anchorEnt;
	int             m_nSprays = 0;
	int             m_nScoredShots = 0;
	float           m_flControlSum = 0.0f;
	float           m_flOnTargetSum = 0.0f;

	// The open segment: pattern rows, a loop tail after the pattern ran out, a partial reset start.
	int             m_nRows = 0;
	bool            m_bTail = false;
	bool            m_bPartial = false;

	double          m_flCross[2] = {};
	double          m_flRecoilSq[2] = {};
	double          m_flFullCross = 0.0;
	double          m_flFullRecoilSq = 0.0;
	double          m_flJitterSum = 0.0;
	double          m_flOnShots = 0.0;
	int             m_nLagSum = 0;
	int             m_nPartial = 0;
	int             m_nFull = 0;
	int             m_nTails = 0;
	int             m_nRingHead = 0;
	int             m_nRingCount = 0;
	RpSprayRec_t    m_ring[RP_SPRAY_RING] = {};
};

static SDKEntityMap<RpServerState_t> s_state(ESide::Server, "RecoilPractice");

template <typename T>
static inline T Read(const void* pBase, ptrdiff_t nOff)
{
	return *reinterpret_cast<const T*>(reinterpret_cast<uintptr_t>(pBase) + nOff);
}

static int PatternRows(int nIndex)
{
	if (!g_pRecoilPatternsServer || !g_pRecoilPatternCountServer || nIndex < 0
		|| nIndex >= *g_pRecoilPatternCountServer || nIndex >= PATTERN_MAX)
		return 0;
	const int n = *reinterpret_cast<const int*>(g_pRecoilPatternsServer + PATTERN_STRIDE * nIndex + PATTERN_OFF_COUNT);
	return n < 0 ? 0 : (n > PATTERN_MAX_ROWS ? PATTERN_MAX_ROWS : n);
}

static int RowFromAccum(const void* pWeapon, int nRows, float flAccum)
{
	const float flPerShot = Read<float>(pWeapon, WEAP_OFF_VALUE_PER_SHOT);
	if (nRows <= 0 || flPerShot <= 0.0f)
		return 0;
	int nRow = static_cast<int>(flAccum / flPerShot);
	return nRow < 0 ? 0 : (nRow > nRows - 1 ? nRows - 1 : nRow);
}

// Mirrors the fire path's decay: full-auto and burst fire decay against the
// weapon's attack clock while the trigger is held, everything else against globals.
static float KickClock(const void* pWeapon)
{
	const bool bAttackClock = (Read<int>(pWeapon, WEAP_OFF_BURST_COUNT) > 0
			|| (!Read<int>(pWeapon, WEAP_OFF_FIRE_MODE) && !Read<unsigned char>(pWeapon, WEAP_OFF_IS_SEMI_AUTO)))
		&& Read<int>(pWeapon, WEAP_OFF_ACTIVELY_FIRING) > 0;
	if (bAttackClock)
		return Read<float>(pWeapon, WEAP_OFF_ATTACK_CLOCK);
	return *reinterpret_cast<const float*>(reinterpret_cast<uintptr_t>(gpGlobals) + GLOBALS_OFF_KICK_CLOCK);
}

static float DecayedAccum(const void* pWeapon, float flRaw)
{
	if (flRaw < 0.00000011920929f)
		return 0.0f;
	const float dt = KickClock(pWeapon) - Read<float>(pWeapon, WEAP_OFF_LAST_ATTACK) - Read<float>(pWeapon, WEAP_OFF_DECAY_DELAY);
	if (dt <= 0.0f)
		return flRaw;
	const float f = flRaw - dt * Read<float>(pWeapon, WEAP_OFF_DECAY_RATE);
	return f > 0.0f ? f : 0.0f;
}

static bool EntityOrigin(SDKEntityHandle h, float out[3])
{
	const CBaseEntity* const pEnt = static_cast<const CBaseEntity*>(SDKEntityState_Resolve(h, ESide::Server));
	if (!pEnt)
		return false;
	const Vector3D& o = pEnt->Diag_AbsOrigin();
	out[0] = o.x;
	out[1] = o.y;
	out[2] = o.z;
	return true;
}

static void Spray_Close(RpServerState_t& st)
{
	if (!st.m_bOpen)
		return;
	st.m_bOpen = false;

	RpStats_t stats;
	RP_Evaluate(st.m_shots, st.m_nShots, st.m_anchor, sv_recoil_practice_hitbox_radius.GetFloat(), &stats);
	if (stats.m_nShots < RP_MIN_SCORED_SHOTS)
		return;

	if (stats.m_flControl < 0.0f)
		return;

	st.m_nSprays++;
	st.m_nScoredShots += stats.m_nShots;
	st.m_flControlSum += stats.m_flControl;
	st.m_flOnTargetSum += stats.m_flOnTarget;

	const bool bFull = !st.m_bTail && st.m_nRows > 0
		&& static_cast<float>(stats.m_nShots + 1) >= RP_FULL_SPRAY_SHARE * static_cast<float>(st.m_nRows);
	for (int a = 0; a < 2; a++)
	{
		st.m_flCross[a] += stats.m_flCross[a];
		st.m_flRecoilSq[a] += stats.m_flRecoilSq[a];
	}
	if (bFull)
	{
		st.m_nFull++;
		st.m_flFullCross += stats.m_flCross[0] + stats.m_flCross[1];
		st.m_flFullRecoilSq += stats.m_flRecoilSq[0] + stats.m_flRecoilSq[1];
	}
	st.m_flJitterSum += static_cast<double>(stats.m_flJitter) * stats.m_nShots;
	st.m_flOnShots += static_cast<double>(stats.m_flOnTarget) * stats.m_nShots;
	st.m_nLagSum += stats.m_nLagShots;
	if (st.m_bPartial)
		st.m_nPartial++;
	if (st.m_bTail)
		st.m_nTails++;

	RpSprayRec_t& rec = st.m_ring[st.m_nRingHead];
	rec.m_flField[RP_SPRAY_PATTERN] = static_cast<float>(st.m_nPattern);
	rec.m_flField[RP_SPRAY_SHOTS] = static_cast<float>(stats.m_nShots + 1);
	rec.m_flField[RP_SPRAY_CONTROL] = stats.m_flControl;
	rec.m_flField[RP_SPRAY_CONTROL_PITCH] = stats.m_flControlPitch;
	rec.m_flField[RP_SPRAY_CONTROL_YAW] = stats.m_flControlYaw;
	rec.m_flField[RP_SPRAY_PULL_PITCH] = stats.m_flPullPitch;
	rec.m_flField[RP_SPRAY_PULL_YAW] = stats.m_flPullYaw;
	rec.m_flField[RP_SPRAY_ON_TARGET] = stats.m_flOnTarget;
	rec.m_flField[RP_SPRAY_JITTER] = stats.m_flJitter;
	rec.m_flField[RP_SPRAY_LAG] = static_cast<float>(stats.m_nLagShots);
	rec.m_flField[RP_SPRAY_PARTIAL] = st.m_bPartial ? 1.0f : 0.0f;
	rec.m_flField[RP_SPRAY_FULL] = bFull ? 1.0f : 0.0f;
	rec.m_flField[RP_SPRAY_TAIL] = st.m_bTail ? 1.0f : 0.0f;
	st.m_nRingHead = (st.m_nRingHead + 1) % RP_SPRAY_RING;
	if (st.m_nRingCount < RP_SPRAY_RING)
		st.m_nRingCount++;

	if (sv_recoil_practice_log.GetBool())
	{
		Msg(eDLL_T::SERVER, "[RCL-SPRAY] id=%d pattern=%d n=%d start=%d ctrl=%.3f v=%.3f h=%.3f pullV=%.3f pullH=%.3f on=%.3f biasV=%.3f biasH=%.3f lag=%d jit=%.3f recV=%.2f recH=%.2f dist=%.0f\n",
			st.m_nSprayId, st.m_nPattern, stats.m_nShots, st.m_shots[0].m_nRow, stats.m_flControl, stats.m_flControlPitch,
			stats.m_flControlYaw, stats.m_flPullPitch, stats.m_flPullYaw, stats.m_flOnTarget, stats.m_flBiasPitch, stats.m_flBiasYaw, stats.m_nLagShots,
			stats.m_flJitter, stats.m_flRecoilPitch, stats.m_flRecoilYaw, stats.m_flDistance);
	}
}

static void Spray_Anchor(RpServerState_t& st, void* pPlayer, const RpShot_t& first, const float* pDir)
{
	st.m_anchor = RpAnchor_t{};
	st.m_anchorEnt = SDKEntityHandle();
	if (!g_pEngineTraceServer)
		return;

	const Vector3D start(first.m_flOrigin[0], first.m_flOrigin[1], first.m_flOrigin[2]);
	const Vector3D end(start.x + pDir[0] * RP_ANCHOR_RANGE, start.y + pDir[1] * RP_ANCHOR_RANGE, start.z + pDir[2] * RP_ANCHOR_RANGE);
	Ray_t ray(start, end);
	CTraceFilterSimple filter(static_cast<const IHandleEntity*>(pPlayer), 0);
	trace_t tr;
	memset(&tr, 0, sizeof(tr));
	tr.fraction = 1.0f;
	tr.endpos = end;
	g_pEngineTraceServer->TraceRayFiltered(ray, TRACE_MASK_SHOT, &filter, &tr);

	RpAnchor_t& a = st.m_anchor;
	a.m_bValid = true;
	a.m_flPoint[0] = tr.endpos.x;
	a.m_flPoint[1] = tr.endpos.y;
	a.m_flPoint[2] = tr.endpos.z;

	// Entity index 0 is the world; anything else carries the anchor with it.
	const SDKEntityHandle hHit = tr.hit_entity ? SDKEntityState_GetHandle(tr.hit_entity) : SDKEntityHandle();
	float flOrigin[3];
	if (hHit.IsValid() && (hHit.Raw() & 0xFFFF) != 0 && EntityOrigin(hHit, flOrigin))
	{
		a.m_bEntity = true;
		st.m_anchorEnt = hHit;
		for (int k = 0; k < 3; k++)
			a.m_flPoint[k] -= flOrigin[k];
	}
}

void RecoilPracticeServer_OnShot(void* pWeapon, const float* pPos, const float* pDir, int nProjectileIndex)
{
	if (!sv_recoil_practice.GetBool() || !pWeapon || !pPos || !pDir || nProjectileIndex != 0)
		return;

	void* const pPlayer = SDKEntityState_Resolve(SDKEntityHandle(Read<uint32_t>(pWeapon, WEAP_OFF_OWNER)), ESide::Server);
	if (!pPlayer)
		return;
	RpServerState_t* const pState = s_state.Find(pPlayer);
	if (!pState || !pState->m_bEnabled)
		return;
	RpServerState_t& st = *pState;

	const CUserCmd* const pCmd = Read<const CUserCmd*>(pPlayer, PLAYER_OFF_CURRENT_COMMAND);
	if (!pCmd)
		return;

	const int nPattern = Read<int>(pWeapon, WEAP_OFF_PATTERN_INDEX);
	const int nRows = PatternRows(nPattern);
	const float flRaw = Read<float>(pWeapon, WEAP_OFF_ACCUM);
	const float flDecayed = DecayedAccum(pWeapon, flRaw);
	const int nRowRaw = RowFromAccum(pWeapon, nRows, flRaw);
	const int nRowDec = RowFromAccum(pWeapon, nRows, flDecayed);
	const float flPerShot = Read<float>(pWeapon, WEAP_OFF_VALUE_PER_SHOT);
	const int nPass = flPerShot > 0.0f ? static_cast<int>(flDecayed / flPerShot) : 0;

	RpShot_t shot = {};
	for (int k = 0; k < 3; k++)
		shot.m_flOrigin[k] = pPos[k];
	RP_DirToAngles(pDir, &shot.m_flAim[0], &shot.m_flAim[1]);
	shot.m_flCmd[0] = pCmd->viewangles.x;
	shot.m_flCmd[1] = pCmd->viewangles.y;
	shot.m_nRow = nRowDec;
	if (nRows <= 0)
		shot.m_nFlags |= RP_SHOT_NO_PATTERN;

	// Same boundary as the client: the engine's pattern position fell back, the
	// pattern changed, or a pattern-less kick settled past its decay delay.
	bool bNewSpray = !st.m_bOpen || nPattern != st.m_nPattern;
	if (!bNewSpray && nRows > 0)
		bNewSpray = nRowDec < nRowRaw || (flDecayed <= 0.0f && flRaw > 0.0f);
	else if (!bNewSpray)
		bNewSpray = KickClock(pWeapon) - Read<float>(pWeapon, WEAP_OFF_LAST_ATTACK) > Read<float>(pWeapon, WEAP_OFF_DECAY_DELAY);

	// One pass of the pattern is one spray; shots after it ran out (an endless
	// magazine) score as loop tails so they never dilute or overflow the pass.
	bool bSplit = false;
	if (!bNewSpray && st.m_bOpen)
		bSplit = (nRows > 0 && !st.m_bTail && nPass >= nRows) || st.m_nShots >= RP_MAX_SHOTS;

	if (bNewSpray || bSplit)
	{
		Spray_Close(st);
		st.m_bOpen = true;
		st.m_nSprayId++;
		st.m_nPattern = nPattern;
		st.m_nShots = 0;
		st.m_nRows = nRows;
		st.m_bTail = bSplit;
		st.m_bPartial = bNewSpray && nRowDec > 0;
		if (st.m_bPartial)
			shot.m_nFlags |= RP_SHOT_PARTIAL_RESET;
		Spray_Anchor(st, pPlayer, shot, pDir);
	}

	if (st.m_anchor.m_bEntity && EntityOrigin(st.m_anchorEnt, shot.m_flTarget))
		shot.m_nFlags |= RP_SHOT_HAS_TARGET;

	if (st.m_nShots < RP_MAX_SHOTS)
		st.m_shots[st.m_nShots++] = shot;
}

//-----------------------------------------------------------------------------
// Script: player methods
//-----------------------------------------------------------------------------
static void* RP_ScriptThis(HSQUIRRELVM v)
{
	void* pEntity = nullptr;
	if (!v_sq_getentity(v, reinterpret_cast<SQEntity*>(&pEntity)))
		return nullptr;
	return pEntity;
}

// player.RecoilPractice_SetEnabled( bool on ): on starts a fresh session.
static SQRESULT Script_RecoilPractice_SetEnabled(HSQUIRRELVM v)
{
	void* const pPlayer = RP_ScriptThis(v);
	if (!pPlayer)
		return SQ_ERROR;
	SQBool bOn = SQFalse;
	sq_getbool(v, 2, &bOn);

	RpServerState_t& st = s_state[pPlayer];
	Spray_Close(st);
	st = RpServerState_t{};
	st.m_bEnabled = bOn != SQFalse;
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

// player.RecoilPractice_GetSessionStat( int stat ): see RpSessionStat_t. 0 sprays, 1 mean control,
// 2 mean on-target, 3 scored shots. Scores the open spray first.
static SQRESULT Script_RecoilPractice_GetSessionStat(HSQUIRRELVM v)
{
	void* const pPlayer = RP_ScriptThis(v);
	if (!pPlayer)
		return SQ_ERROR;
	SQInteger nStat = -1;
	sq_getinteger(v, 2, &nStat);

	float flOut = 0.0f;
	RpServerState_t* const pState = s_state.Find(pPlayer);
	if (pState)
	{
		Spray_Close(*pState);
		const float n = static_cast<float>(pState->m_nSprays);
		switch (nStat)
		{
		case RP_SESSION_SPRAYS:    flOut = n; break;
		case RP_SESSION_CONTROL:   flOut = n > 0.0f ? pState->m_flControlSum / n : 0.0f; break;
		case RP_SESSION_ON_TARGET: flOut = n > 0.0f ? pState->m_flOnTargetSum / n : 0.0f; break;
		case RP_SESSION_SHOTS:     flOut = static_cast<float>(pState->m_nScoredShots); break;
		case RP_SESSION_CONTROL_POOLED:
		{
			const double rr = pState->m_flRecoilSq[0] + pState->m_flRecoilSq[1];
			flOut = rr > 0.0 ? RP_Clamp01(1.0f - fabsf(1.0f - static_cast<float>((pState->m_flCross[0] + pState->m_flCross[1]) / rr))) : 0.0f;
			break;
		}
		case RP_SESSION_PULL_PITCH:
		case RP_SESSION_PULL_YAW:
		{
			const int a = nStat == RP_SESSION_PULL_PITCH ? 0 : 1;
			flOut = pState->m_flRecoilSq[a] > 0.0 ? static_cast<float>(pState->m_flCross[a] / pState->m_flRecoilSq[a]) : -1.0f;
			break;
		}
		case RP_SESSION_CONTROL_PITCH:
		case RP_SESSION_CONTROL_YAW:
		{
			const int a = nStat == RP_SESSION_CONTROL_PITCH ? 0 : 1;
			flOut = pState->m_flRecoilSq[a] > 0.0
				? RP_Clamp01(1.0f - fabsf(1.0f - static_cast<float>(pState->m_flCross[a] / pState->m_flRecoilSq[a]))) : -1.0f;
			break;
		}
		case RP_SESSION_JITTER:          flOut = pState->m_nScoredShots > 0 ? static_cast<float>(pState->m_flJitterSum / pState->m_nScoredShots) : 0.0f; break;
		case RP_SESSION_LAG:             flOut = n > 0.0f ? static_cast<float>(pState->m_nLagSum) / n : 0.0f; break;
		case RP_SESSION_PARTIAL_RESETS:  flOut = static_cast<float>(pState->m_nPartial); break;
		case RP_SESSION_FULL_SPRAYS:     flOut = static_cast<float>(pState->m_nFull); break;
		case RP_SESSION_FULL_CONTROL:
			flOut = pState->m_flFullRecoilSq > 0.0
				? RP_Clamp01(1.0f - fabsf(1.0f - static_cast<float>(pState->m_flFullCross / pState->m_flFullRecoilSq))) : 0.0f;
			break;
		case RP_SESSION_ON_TARGET_POOLED: flOut = pState->m_nScoredShots > 0 ? static_cast<float>(pState->m_flOnShots / pState->m_nScoredShots) : 0.0f; break;
		case RP_SESSION_LOOP_TAILS:      flOut = static_cast<float>(pState->m_nTails); break;
		case RP_SESSION_RING_COUNT:      flOut = static_cast<float>(pState->m_nRingCount); break;
		default: break;
		}
	}
	sq_pushfloat(v, flOut);
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

// player.RecoilPractice_GetSpray( int i, int field ): i 0 is the newest scored spray. See RpSprayField_t.
static SQRESULT Script_RecoilPractice_GetSpray(HSQUIRRELVM v)
{
	void* const pPlayer = RP_ScriptThis(v);
	if (!pPlayer)
		return SQ_ERROR;
	SQInteger nIndex = -1, nField = -1;
	sq_getinteger(v, 2, &nIndex);
	sq_getinteger(v, 3, &nField);

	float flOut = 0.0f;
	RpServerState_t* const pState = s_state.Find(pPlayer);
	if (pState && nIndex >= 0 && nIndex < pState->m_nRingCount && nField >= 0 && nField < RP_SPRAY_FIELD_COUNT)
	{
		const int i = (pState->m_nRingHead - 1 - static_cast<int>(nIndex) + RP_SPRAY_RING) % RP_SPRAY_RING;
		flOut = pState->m_ring[i].m_flField[nField];
	}
	sq_pushfloat(v, flOut);
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

void RecoilPractice_RegisterScriptFunctions(ScriptClassDescriptor_t* pPlayerStruct)
{
	if (!pPlayerStruct)
		return;
	pPlayerStruct->AddFunction("RecoilPractice_SetEnabled", "Script_RecoilPractice_SetEnabled",
		"Scores this player's sprays for recoil practice; enabling starts a fresh session", "void", "bool enabled",
		false, Script_RecoilPractice_SetEnabled);
	pPlayerStruct->AddFunction("RecoilPractice_GetSessionStat", "Script_RecoilPractice_GetSessionStat",
		"Recoil practice session: 0 sprays, 1 mean control, 2 mean on target, 3 scored shots, 4 pooled control, "
		"5/6 pull pitch/yaw, 7/8 control pitch/yaw, 9 jitter, 10 lag, 11 partial resets, 12 full sprays, "
		"13 full-spray control, 14 pooled on target, 15 loop tails, 16 recent sprays", "float", "int stat",
		false, Script_RecoilPractice_GetSessionStat);
	pPlayerStruct->AddFunction("RecoilPractice_GetSpray", "Script_RecoilPractice_GetSpray",
		"One field of a recent scored spray, 0 the newest: 0 pattern, 1 shots, 2 control, 3/4 control pitch/yaw, "
		"5/6 pull pitch/yaw, 7 on target, 8 jitter, 9 lag, 10 partial reset, 11 full spray, 12 loop tail", "float", "int index, int field",
		false, Script_RecoilPractice_GetSpray);
}

//-----------------------------------------------------------------------------
// Pattern table, read where the fire path advances the kick accumulator.
//-----------------------------------------------------------------------------
void VRecoilPracticeServer::GetVar(void) const
{
	const CMemory site = Module_FindPattern(g_GameDll,
		"48 63 87 14 1E 00 00 83 F8 FF 0F 84 ?? ?? ?? ?? 85 C0 79 0A BA 24 00 00 00 8D 42 FC EB 2E "
		"3B 05 ?? ?? ?? ?? 7C 0A BA 24 00 00 00 8D 42 FC EB 1C 48 69 C8 2C 04 00 00 48 8D 05");
	if (site)
	{
		g_pRecoilPatternCountServer = site.Offset(30).ResolveRelativeAddress(2, 6).RCast<int*>();
		g_pRecoilPatternsServer = site.Offset(55).ResolveRelativeAddress(3, 7).RCast<unsigned char*>();
	}
	if (!g_pRecoilPatternsServer || !g_pRecoilPatternCountServer)
		Warning(eDLL_T::SERVER, "[RCL] viewkick pattern table unresolved; server recoil scoring treats every weapon as pattern-less\n");
}
