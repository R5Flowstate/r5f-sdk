//=============================================================================//
//
// Purpose: dedi twin of the client melee lunge-boost probe.
//
// MeleeWalkMove accumulates m_melee.lungeBoost toward
//     maxSpd = <lunge no-target max speed> * (clamp(m_flForwardMove, 0, 1) * 0.5 + 0.5)
// and that clamp term is the one input that can make the two engines agree while
// standing and disagree while moving. m_flForwardMove is at mv+48 here too; the
// C_MoveData layouts only diverge later (velocity is mv+304 here, mv+292 on the
// client). Patterns are pinned to the SERVER half -- this binary carries a
// client-half twin of the same functions.
//
//=============================================================================//
#include "core/stdafx.h"
#include "tier1/cvar.h"
#include "melee_lunge_probe.h"
#include "engine/world_extent.h"
#include "entitylist.h"   // g_serverEntityList
#include "game/shared/edict_dirty.h"
#include "game/server/parallel_movement.h"
#include "baseentity.h"
#include "game/server/player.h"
#include "vscript_server_natives.h"
#include "game/server/game_globals.h"
#include "game/shared/activity_s3_to_s21.h"
#include "game/shared/sdk_entity_state.h"

static ConVar bridge_melee_lunge_probe("bridge_melee_lunge_probe", "0", FCVAR_DEVELOPMENTONLY,
	"[LUNGE-PROBE] log m_flForwardMove and the lungeBoost accumulation inside "
	"MeleeWalkMove. Compare against the client's lines. 0 = off (default).");

static constexpr ptrdiff_t kMoveDataForwardMove = 48;    // m_flForwardMove
static constexpr ptrdiff_t kMoveDataVelocity    = 304;   // m_vecVelocity (dedi layout)
static constexpr ptrdiff_t kPlayerLungeBoost    = 28392; // m_melee.lungeBoost
static constexpr ptrdiff_t kPlayerMoveSpeedScale = 24880; // m_playerMoveSpeedScale
static constexpr ptrdiff_t kPlayerCachedMoveScale = 24884; // m_cachedMoveScale

// This engine builds the weapon term from TWO different entities: it tests the
// fire mode of activeWeapons[0], and when that says "offhand" it multiplies that
// weapon's modifier by a SECOND one taken from the latest-primary array. The
// client half resolves the same handle twice instead, so log both entities.
static constexpr ptrdiff_t kPlayerActiveWeapons  = 5836;  // activeWeapons[slot]
static constexpr ptrdiff_t kPlayerLatestPrimary  = 5852;  // latest-primary array
static constexpr ptrdiff_t kWeaponMoveSpeedMod   = 6536;  // move_speed_modifier
static constexpr ptrdiff_t kWeaponMoveSpeedAdsP  = 6540;  // ..._ads_passive
static constexpr ptrdiff_t kWeaponFireMode       = 10064; // fireMode

static ConVar bridge_melee_press_probe("bridge_melee_press_probe", "0", FCVAR_DEVELOPMENTONLY,
	"[MELEE-PRESS]/[MELEE-HIT] log the melee press machine on every state change and "
	"every hit registration, in the same field order as the client, so press and hit "
	"events pair one-for-one across the two logs. 0 = off (default).");

static ConVar bridge_lunge_interp_rewind("bridge_lunge_interp_rewind", "0", FCVAR_RELEASE,
	"Melee lunge offsets. 0 = keep the ring's XY, take the start height from the live "
	"target (the client predicts against the target it was sent, not a lag-compensated "
	"one) and rebuild the end offset from it. 1 = stock lag-compensated offsets.");

static ConVar bridge_lunge_rewind_diag("bridge_lunge_rewind_diag", "0", FCVAR_DEVELOPMENTONLY,
	"[LUNGE-RW] log both backtrack vectors (latency-time and command-time) and the "
	"resulting lunge offsets on every lunge target set. 0 = off.");

// Networked lunge offset fields on the server player (post SetTargetEntity).
static constexpr ptrdiff_t kPlayerLungeStartOffset     = 0x6F0C; // m_lungeStartPositionOffset
static constexpr ptrdiff_t kPlayerLungeStartOffsetNoLC  = 0x6F18; // m_lungeStartPositionOffset_notLagCompensated
static constexpr ptrdiff_t kPlayerLungeEndOffset        = 0x6F24; // m_lungeEndPositionOffset
static constexpr ptrdiff_t kPlayerCurrentCommand        = 0x6578; // m_pCurrentCommand; cmd+0 number, cmd+8 command_time
static constexpr ptrdiff_t kEntityAbsOrigin             = 0x450;  // m_vecAbsOrigin, fresh after the setter

static thread_local bool s_bInLungeSetter = false;
static unsigned s_nLungeRwDiagCount = 0;

struct LungeRewindCapture_t
{
	float latVec[3];
	float cmdVec[3];
	bool bLatValid;
	bool bCmdValid;
};
static thread_local LungeRewindCapture_t s_lungeRewindCap = {};

// m_Local -- the press machine's whole state.
static constexpr ptrdiff_t kPlayerQueuedMeleePress   = 23660;
static constexpr ptrdiff_t kPlayerQueuedGrappleMelee = 23664;
static constexpr ptrdiff_t kPlayerDisableUntilRel    = 23669;
static constexpr ptrdiff_t kPlayerMeleePressTime     = 23672;
static constexpr ptrdiff_t kPlayerMeleeInputIndex    = 23680;
static constexpr ptrdiff_t kPlayerButtonsHeld        = 24796;
static constexpr ptrdiff_t kPlayerButtonsPressed     = 24800;
static constexpr ptrdiff_t kPlayerButtonsReleased    = 24804;

// m_melee (struct base 28352).
static constexpr ptrdiff_t kMeleeParity        = 28360;
static constexpr ptrdiff_t kMeleeAttackActive  = 28364;
static constexpr ptrdiff_t kMeleeAttackStart   = 28368;
static constexpr ptrdiff_t kMeleeHitEntity     = 28372;
static constexpr ptrdiff_t kMeleeHitTime       = 28376;
static constexpr ptrdiff_t kMeleeLastNonWorld  = 28380;
static constexpr ptrdiff_t kMeleeScriptedState = 28384;
static constexpr ptrdiff_t kMeleePendingPress  = 28388;

static bool s_bFirstFire = true;
static unsigned s_nMoveScaleProbeCount = 0;
static bool s_bPressFirstFire = true;

// CBaseHandle::Get has no implementation in this SDK -- same raw
// g_serverEntityList lookup the other server-side resolvers use.
static uintptr_t MeleeProbe_ResolveHandle(const unsigned nHandle)
{
	if (nHandle == INVALID_EHANDLE_INDEX || !g_serverEntityList)
		return 0;

	const CBaseHandle handle = CBaseHandle::UnsafeFromIndex(static_cast<int>(nHandle));
	return reinterpret_cast<uintptr_t>(g_serverEntityList->LookupEntity(handle));
}

struct MeleePressState_t
{
	float flQueued;
	float flQueuedGrapple;
	float flPressTime;
	int   nIndex;
	int   nParity;
	int   nState;
	unsigned char bDisableUntilRel;
	unsigned char bAttackActive;
	unsigned char bPendingPress;
};

static void MeleePress_Read(const uintptr_t pPlayer, MeleePressState_t& s)
{
	s.flQueued         = *reinterpret_cast<const float*>(pPlayer + kPlayerQueuedMeleePress);
	s.flQueuedGrapple  = *reinterpret_cast<const float*>(pPlayer + kPlayerQueuedGrappleMelee);
	s.flPressTime      = *reinterpret_cast<const float*>(pPlayer + kPlayerMeleePressTime);
	s.nIndex           = *reinterpret_cast<const int*>(pPlayer + kPlayerMeleeInputIndex);
	s.nParity          = *reinterpret_cast<const int*>(pPlayer + kMeleeParity);
	s.nState           = *reinterpret_cast<const int*>(pPlayer + kMeleeScriptedState);
	s.bDisableUntilRel = *reinterpret_cast<const unsigned char*>(pPlayer + kPlayerDisableUntilRel);
	s.bAttackActive    = *reinterpret_cast<const unsigned char*>(pPlayer + kMeleeAttackActive);
	s.bPendingPress    = *reinterpret_cast<const unsigned char*>(pPlayer + kMeleePendingPress);
}

static bool MeleePress_Differs(const MeleePressState_t& a, const MeleePressState_t& b)
{
	return a.flQueued != b.flQueued
		|| a.flQueuedGrapple != b.flQueuedGrapple
		|| a.flPressTime != b.flPressTime
		|| a.nIndex != b.nIndex
		|| a.nParity != b.nParity
		|| a.nState != b.nState
		|| a.bDisableUntilRel != b.bDisableUntilRel
		|| a.bAttackActive != b.bAttackActive
		|| a.bPendingPress != b.bPendingPress;
}

static void Hook_PlayerMelee_ItemPreFrame(void* player)
{
	const bool bProbe = bridge_melee_press_probe.GetBool() && player;
	const uintptr_t pPlayer = reinterpret_cast<uintptr_t>(player);

	MeleePressState_t before = {};
	unsigned nHeld = 0, nPressed = 0, nReleased = 0;

	if (bProbe)
	{
		MeleePress_Read(pPlayer, before);
		nHeld     = *reinterpret_cast<const unsigned*>(pPlayer + kPlayerButtonsHeld);
		nPressed  = *reinterpret_cast<const unsigned*>(pPlayer + kPlayerButtonsPressed);
		nReleased = *reinterpret_cast<const unsigned*>(pPlayer + kPlayerButtonsReleased);
	}

	PlayerMelee_ItemPreFrame(player);

	if (!bProbe)
		return;

	MeleePressState_t after = {};
	MeleePress_Read(pPlayer, after);

	if (!MeleePress_Differs(before, after) && !s_bPressFirstFire)
		return;

	if (s_bPressFirstFire)
	{
		Warning(eDLL_T::SERVER, "[MELEE-PRESS] FIRST FIRE -- dedi press machine probe live\n");
		s_bPressFirstFire = false;
	}

	const unsigned nWpn = *reinterpret_cast<const unsigned*>(pPlayer + kPlayerActiveWeapons);
	const uintptr_t pWeapon = MeleeProbe_ResolveHandle(nWpn);
	const int nFireMode = pWeapon ? *reinterpret_cast<const int*>(pWeapon + kWeaponFireMode) : -1;

	// launch is printed as -1 because this engine never reads a launch state here;
	// that missing gate is the thing the client's field is there to expose.
	Warning(eDLL_T::SERVER,
		"[MELEE-PRESS] dedi held=%08X pressed=%08X released=%08X launch=%d "
		"idx=%d->%d queued=%.4f->%.4f grapple=%.4f->%.4f pressT=%.4f->%.4f "
		"disableUntilRel=%d->%d active=%d->%d pend=%d->%d parity=%d->%d state=%d->%d "
		"wpn=%d:%d fm=%d\n",
		nHeld, nPressed, nReleased, -1,
		before.nIndex, after.nIndex,
		before.flQueued, after.flQueued,
		before.flQueuedGrapple, after.flQueuedGrapple,
		before.flPressTime, after.flPressTime,
		before.bDisableUntilRel, after.bDisableUntilRel,
		before.bAttackActive, after.bAttackActive,
		before.bPendingPress, after.bPendingPress,
		before.nParity, after.nParity,
		before.nState, after.nState,
		(nWpn == INVALID_EHANDLE_INDEX) ? -1 : static_cast<int>(nWpn & 0xFFFF),
		static_cast<int>(nWpn >> 16), nFireMode);
}

static int Hook_PlayerMelee_SetAttackHitEntity(void* player, void* ent)
{
	const bool bProbe = bridge_melee_press_probe.GetBool() && player;
	const uintptr_t pPlayer = reinterpret_cast<uintptr_t>(player);

	float flHitBefore = 0.0f, flNonWorldBefore = 0.0f;
	if (bProbe)
	{
		flHitBefore      = *reinterpret_cast<const float*>(pPlayer + kMeleeHitTime);
		flNonWorldBefore = *reinterpret_cast<const float*>(pPlayer + kMeleeLastNonWorld);
	}

	const int result = CPlayer__PlayerMelee_SetAttackHitEntity(player, ent);

	if (bProbe)
	{
		const unsigned nHit = *reinterpret_cast<const unsigned*>(pPlayer + kMeleeHitEntity);
		Warning(eDLL_T::SERVER,
			"[MELEE-HIT] dedi entPtr=%p hitEnt=%d:%d active=%d startT=%.4f "
			"hitT=%.4f->%.4f lastNonWorldT=%.4f->%.4f parity=%d state=%d\n",
			ent,
			(nHit == INVALID_EHANDLE_INDEX) ? -1 : static_cast<int>(nHit & 0xFFFF),
			static_cast<int>(nHit >> 16),
			*reinterpret_cast<const unsigned char*>(pPlayer + kMeleeAttackActive),
			*reinterpret_cast<const float*>(pPlayer + kMeleeAttackStart),
			flHitBefore, *reinterpret_cast<const float*>(pPlayer + kMeleeHitTime),
			flNonWorldBefore, *reinterpret_cast<const float*>(pPlayer + kMeleeLastNonWorld),
			*reinterpret_cast<const int*>(pPlayer + kMeleeParity),
			*reinterpret_cast<const int*>(pPlayer + kMeleeScriptedState));
	}

	return result;
}

static float* Hook_LungeLagCompBacktrack(void* a1, float* out, void* player)
{
	// Other lag-comp callers (non-lunge) stay on the natural path.
	if (!s_bInLungeSetter)
		return LungeLagCompBacktrack(a1, out, player);

	float tmpLat[3] = {};
	LungeLagCompBacktrack(a1, tmpLat, player);
	s_lungeRewindCap.latVec[0] = tmpLat[0];
	s_lungeRewindCap.latVec[1] = tmpLat[1];
	s_lungeRewindCap.latVec[2] = tmpLat[2];
	s_lungeRewindCap.bLatValid = true;

	// XY from the ring matches the client's head-relative offset. Z does not:
	// the client subtracts live origin height, and the ring's Z is off by ~0.03.
	const bool bFullRing = bridge_lunge_interp_rewind.GetBool();
	s_lungeRewindCap.cmdVec[0] = tmpLat[0];
	s_lungeRewindCap.cmdVec[1] = tmpLat[1];
	s_lungeRewindCap.cmdVec[2] = bFullRing ? tmpLat[2] : 0.0f;
	s_lungeRewindCap.bCmdValid = true;
	if (out)
	{
		out[0] = s_lungeRewindCap.cmdVec[0];
		out[1] = s_lungeRewindCap.cmdVec[1];
		out[2] = s_lungeRewindCap.cmdVec[2];
	}
	return out;
}

static ConVar bridge_lunge_move_probe("bridge_lunge_move_probe", "0", FCVAR_DEVELOPMENTONLY,
	"[LUNGE-MOVE] log the rewound and live lunge target and the resulting origin on "
	"every lunge move tick. Pairs with the client's line by cmd number. 0 = off.");

static ConVar bridge_lunge_hold_lagcomp("bridge_lunge_hold_lagcomp", "1", FCVAR_RELEASE,
	"Keep the lunge target at its rewound position for the whole lunge move, so the "
	"player collides with the target where the client predicts it. 0 = stock (the "
	"target goes back to its live position before the move traces).");

static ConVar bridge_lagcomp_wire_grid("bridge_lagcomp_wire_grid", "1", FCVAR_RELEASE,
	"1 = lag-comp records hold origins as the wire delivers them: full precision with "
	"the raised world extent, else a 1/32 grid truncated toward zero. 0 = stock "
	"(floored grid, live origin when the record is within 0.03 units).");

static ConVar bridge_contact_lagcomp("bridge_contact_lagcomp", "1", FCVAR_RELEASE,
	"Rewind the players and NPCs next to a moving player for the whole move, so the player "
	"collides with them where the client predicts it. 0 = only the lunge target.");

// Raw floats replace the coord encodings once the world extent is raised.
static bool LagComp_WireIsExact(void)
{
	return bridge_lagcomp_wire_grid.GetBool() && WorldExtent_IsRaised();
}

static bool LagComp_WireIsGrid(void)
{
	return bridge_lagcomp_wire_grid.GetBool() && !WorldExtent_IsRaised();
}

static constexpr ptrdiff_t kPlayerLungeTarget = 0x6EF8; // m_lungeTargetEntity
static constexpr ptrdiff_t kMoveDataOrigin    = 292;    // m_vecAbsOrigin (dedi layout)
static constexpr ptrdiff_t kEntityEFlags      = 560;    // bit 0x800 = abs position dirty
static constexpr ptrdiff_t kEntityLocalOrigin = 0x554;  // m_localOrigin
static constexpr ptrdiff_t kEntityVtIsPlayer  = 0x2E8;  // vtable slot: IsPlayer
static constexpr int       kLagCompLunge      = 10;     // lag-comp request type MeleeLungeMove uses
static constexpr float     kWireGridSteps     = 32.0f;  // COORD_MP fractional resolution

static thread_local uintptr_t s_pLungeMoveTarget = 0;
static thread_local float s_flLungeLagged[3] = {};
static thread_local bool s_bLungeLaggedValid = false;
// The lunge target stays rewound (lag-comp type 10, the lunge move's own request)
// from the start of the player move to its end, so every trace and ground check
// meets it where the client predicts it. Owner 1 = player move, 2 = lunge move.
static thread_local bool s_bTargetHeld = false;
static thread_local int  s_nHoldOwner = 0;
static thread_local uintptr_t s_pSnappedTarget = 0;
static thread_local float s_flSnappedLive[3] = {};

static const float* LungeProbe_Origin(const uintptr_t pEnt)
{
	if (*reinterpret_cast<const uint32_t*>(pEnt + kEntityEFlags) & 0x800)
		return reinterpret_cast<const float*>(pEnt + kEntityLocalOrigin);
	return reinterpret_cast<const float*>(pEnt + kEntityAbsOrigin);
}

static bool Entity_IsPlayer(const uintptr_t pEnt)
{
	using IsPlayerFn = bool (*)(uintptr_t);
	const uintptr_t vtbl = *reinterpret_cast<const uintptr_t*>(pEnt);
	return (*reinterpret_cast<const IsPlayerFn*>(vtbl + kEntityVtIsPlayer))(pEnt);
}

static float WireGrid(const float f)
{
	return truncf(f * kWireGridSteps) / kWireGridSteps;
}

static thread_local bool s_bWritingLagRecord = false;

static void Hook_Entity_WireGridOrigin(void* ent, float* origin)
{
	if (s_bWritingLagRecord && LagComp_WireIsExact())
		return;

	if (!bridge_lagcomp_wire_grid.GetBool() || !ent || !origin
		|| Entity_IsPlayer(reinterpret_cast<uintptr_t>(ent)))
	{
		Entity_WireGridOrigin(ent, origin);
		return;
	}

	origin[0] = WireGrid(origin[0]);
	origin[1] = WireGrid(origin[1]);
	origin[2] = WireGrid(origin[2]);
}

// Lag comp leaves an entity in place when its record is within 0.03 units, which
// a target standing between grid points always is.
static void Lunge_SnapHeldTarget(const uintptr_t pTarget, const float live[3])
{
	if (!LagComp_WireIsGrid() || !ServerNatives_SetAbsOriginResolved()
		|| Entity_IsPlayer(pTarget) || reinterpret_cast<const CBaseEntity*>(pTarget)->Diag_HasMoveParent())
		return;

	const float* const v = LungeProbe_Origin(pTarget);
	if (v[0] != live[0] || v[1] != live[1] || v[2] != live[2])
		return;

	const float grid[3] = { WireGrid(live[0]), WireGrid(live[1]), WireGrid(live[2]) };
	if (grid[0] == live[0] && grid[1] == live[1] && grid[2] == live[2])
		return;

	memcpy(s_flSnappedLive, live, sizeof(s_flSnappedLive));
	s_pSnappedTarget = pTarget;
	ServerNatives_SetAbsOrigin(reinterpret_cast<CBaseEntity*>(pTarget), grid);
}

static void Lunge_UnsnapHeldTarget(void)
{
	if (!s_pSnappedTarget)
		return;

	ServerNatives_SetAbsOrigin(reinterpret_cast<CBaseEntity*>(s_pSnappedTarget), s_flSnappedLive);
	s_pSnappedTarget = 0;
}

void MeleeLunge_OnLagCompStarted(void)
{
	const uintptr_t pTarget = s_pLungeMoveTarget;
	if (!pTarget)
		return;

	const float* const v = LungeProbe_Origin(pTarget);
	s_flLungeLagged[0] = v[0];
	s_flLungeLagged[1] = v[1];
	s_flLungeLagged[2] = v[2];
	s_bLungeLaggedValid = true;
}

bool MeleeLunge_HoldLagCompFinish(void)
{
	return s_bTargetHeld;
}

//-----------------------------------------------------------------------------
// Contact candidates: the players and NPCs that got a lag-comp record this tick.
// Written by the record pass, read by the player moves that follow it.
//-----------------------------------------------------------------------------
static constexpr int       CONTACT_MAX_CANDIDATES = 512;
static constexpr int       CONTACT_MAX_NEAR       = 8;
static constexpr float     CONTACT_NEAR_XY        = 192.0f;
static constexpr float     CONTACT_NEAR_Z         = 200.0f;
static constexpr ptrdiff_t kEntityVtCombatChar    = 0x188;  // vtable slot: this as a combat character, or null
static constexpr ptrdiff_t kPlayerLagCompEnabled  = 0x6104; // the lag-comp start refuses players without it
static constexpr ptrdiff_t kPlayerFlags           = 0x234;  // m_fFlags
static constexpr uint32_t  kPlayerFlagFakeClient  = 0x80;   // no lag comp for these
static constexpr ptrdiff_t kEntityLagStamp        = 0x5D8;  // last lag-comp pass that rewound the entity
static constexpr ptrdiff_t kLagRecordCount        = 20;     // records written; ring of 16
static constexpr ptrdiff_t kLagRecordFirst        = 280;
static constexpr ptrdiff_t kLagRecordSize         = 1504;
static constexpr ptrdiff_t kLagRecordOrigin       = 4;

struct ContactCandidate_t
{
	uint32_t  m_nEntity;
	uintptr_t m_pRecords;
	float     m_vecOrigin[3];
};
static ContactCandidate_t s_contactCandidates[CONTACT_MAX_CANDIDATES];
static int s_nContactCandidates = 0;
static float s_flContactTime = -1.0f;

struct ContactNear_t
{
	float     m_flTime = -1.0f;
	uint32_t  m_nPlayer = INVALID_EHANDLE_INDEX;
	int       m_nCount = 0;
	int       m_nIndex[CONTACT_MAX_NEAR] = {};
};
static ContactNear_t s_contactNear[MAX_PLAYERS];

static bool Entity_IsCombatCharacter(const uintptr_t pEnt)
{
	using CombatCharFn = void* (*)(uintptr_t);
	const uintptr_t vtbl = *reinterpret_cast<const uintptr_t*>(pEnt);
	return (*reinterpret_cast<const CombatCharFn*>(vtbl + kEntityVtCombatChar))(pEnt) != nullptr;
}

static void Hook_LagCompWriteRecord(int64_t a1, uintptr_t pEnt, uintptr_t pRecords)
{
	s_bWritingLagRecord = true;
	LagComp_WriteRecord(a1, pEnt, pRecords);
	s_bWritingLagRecord = false;

	if (!gpGlobals || !pEnt || !pRecords)
		return;
	if (s_flContactTime != gpGlobals->curTime)
	{
		s_flContactTime = gpGlobals->curTime;
		s_nContactCandidates = 0;
	}

	// A parented entity moves with its parent on the client.
	if (s_nContactCandidates >= CONTACT_MAX_CANDIDATES || !Entity_IsCombatCharacter(pEnt)
		|| reinterpret_cast<const CBaseEntity*>(pEnt)->Diag_HasMoveParent())
		return;

	const int nNewest = (*reinterpret_cast<const int*>(pRecords + kLagRecordCount) - 1) & 0xF;
	ContactCandidate_t& c = s_contactCandidates[s_nContactCandidates++];
	c.m_nEntity = SDKEntityState_GetHandle(reinterpret_cast<const void*>(pEnt)).m_Index;
	c.m_pRecords = pRecords;
	memcpy(c.m_vecOrigin, reinterpret_cast<const void*>(pRecords + kLagRecordFirst + nNewest * kLagRecordSize + kLagRecordOrigin), sizeof(c.m_vecOrigin));
}

static thread_local bool s_bContactTestBots = false;
static uintptr_t s_contactTestFrame[2] = {}; // stands in for a bot's client frame: +8 = its sent-entity bits

// The candidates around a player, picked once per tick.
static const ContactNear_t* Contact_NearPlayer(const uintptr_t pPlayer)
{
	if (!bridge_contact_lagcomp.GetBool() || (!s_bContactTestBots
		&& (!Bridge_ClientIsS30() || reinterpret_cast<const CPlayer*>(pPlayer)->IsBot())))
		return nullptr;
	const int nSlot = static_cast<int>(reinterpret_cast<const CPlayer*>(pPlayer)->GetEdict()) - 1;
	if (nSlot < 0 || nSlot >= MAX_PLAYERS)
		return nullptr;

	ContactNear_t& near_ = s_contactNear[nSlot];
	const uint32_t nPlayer = SDKEntityState_GetHandle(reinterpret_cast<const void*>(pPlayer)).m_Index;
	if (near_.m_flTime == s_flContactTime && near_.m_nPlayer == nPlayer)
		return &near_;

	near_.m_flTime = s_flContactTime;
	near_.m_nPlayer = nPlayer;
	near_.m_nCount = 0;
	const float* const pAt = LungeProbe_Origin(pPlayer);
	for (int i = 0; i < s_nContactCandidates && near_.m_nCount < CONTACT_MAX_NEAR; ++i)
	{
		const ContactCandidate_t& c = s_contactCandidates[i];
		if (c.m_nEntity != nPlayer && fabsf(c.m_vecOrigin[0] - pAt[0]) < CONTACT_NEAR_XY
			&& fabsf(c.m_vecOrigin[1] - pAt[1]) < CONTACT_NEAR_XY && fabsf(c.m_vecOrigin[2] - pAt[2]) < CONTACT_NEAR_Z)
			near_.m_nIndex[near_.m_nCount++] = i;
	}
	return &near_;
}

// Arguments of the running lag-comp pass, so more entities can join it.
struct LagCompPass_t
{
	int64_t m_pManager;
	int     m_nStamp;
	int64_t m_pTransmit;
	int     m_nSlot;
	bool    m_bValid;
};
static thread_local LagCompPass_t s_lagPass = {};
static thread_local uintptr_t s_heldTargets[CONTACT_MAX_NEAR + 1] = {};
static thread_local int s_nHeldTargets = 0;
static thread_local uintptr_t s_pHoldPlayer = 0;
static thread_local bool s_bHoldBusy = false;

static void Hook_LagCompRewindEntity(int64_t pManager, uintptr_t pEnt, uintptr_t pRecords, uintptr_t pPlayer, int nStamp, int64_t pTransmit, int nSlot)
{
	if (s_bContactTestBots)
		pTransmit = reinterpret_cast<int64_t>(s_contactTestFrame);
	s_lagPass = { pManager, nStamp, pTransmit, nSlot, true };
	LagComp_RewindEntity(pManager, pEnt, pRecords, pPlayer, nStamp, pTransmit, nSlot);
}

static bool Lunge_IsHeld(const uintptr_t pTarget)
{
	if (!s_bTargetHeld)
		return false;
	for (int i = 0; i < s_nHeldTargets; ++i)
	{
		if (s_heldTargets[i] == pTarget)
			return true;
	}
	return false;
}

static void Lunge_DropHeld(void)
{
	if (!s_bTargetHeld)
		return;

	const bool bOuter = s_bHoldBusy;
	s_bHoldBusy = true;
	s_bTargetHeld = false;
	s_nHeldTargets = 0;
	Lunge_UnsnapHeldTarget();
	LagComp_Finish();
	s_bHoldBusy = bOuter;
}

static bool Lunge_CanHold(const uintptr_t pTarget)
{
	// Another player's movement step is in this round and does not hold this lock.
	return pTarget && !(Entity_IsPlayer(pTarget) && ParallelMove_InWorkerStep());
}

// Rewinds the lunge target, if any, and the neighbours in one lag-comp pass.
static bool Lunge_HoldTarget(const uintptr_t pPlayer, uintptr_t pTarget, const int nOwner)
{
	if (s_bHoldBusy || !pPlayer || !bridge_lunge_hold_lagcomp.GetBool()
		|| !LagComp_StartForTarget || !LagComp_StartOuter || !LagComp_Finish)
		return false;
	// The player move keeps its hold; only a missing lunge target restarts it.
	if (s_nHoldOwner && (s_nHoldOwner != 1 || (s_bTargetHeld && (!pTarget || Lunge_IsHeld(pTarget)))))
		return false;

	if (!Lunge_CanHold(pTarget))
		pTarget = 0;
	const ContactNear_t* const pNear = LagComp_RewindEntity ? Contact_NearPlayer(pPlayer) : nullptr;
	if (!pTarget && (!pNear || !pNear->m_nCount))
		return false;

	if (!s_nHoldOwner)
	{
		ParallelMove_LockEnter();
		s_nHoldOwner = nOwner;
	}
	Lunge_DropHeld();
	s_pHoldPlayer = pPlayer;
	s_bHoldBusy = true;
	s_lagPass.m_bValid = false;
	s_nHeldTargets = 0;

	if (pTarget)
	{
		float live[3];
		memcpy(live, LungeProbe_Origin(pTarget), sizeof(live));
		LagComp_StartForTarget(0, pPlayer, kLagCompLunge, pTarget);
		s_heldTargets[s_nHeldTargets++] = pTarget;
		Lunge_SnapHeldTarget(pTarget, live);
	}

	for (int i = 0; pNear && i < pNear->m_nCount; ++i)
	{
		const ContactCandidate_t& c = s_contactCandidates[pNear->m_nIndex[i]];
		const uintptr_t pEnt = MeleeProbe_ResolveHandle(c.m_nEntity);
		if (pEnt == pTarget || !Lunge_CanHold(pEnt))
			continue;
		if (!s_lagPass.m_bValid)
			LagComp_StartForTarget(0, pPlayer, kLagCompLunge, pEnt);
		else if (*reinterpret_cast<const int*>(pEnt + kEntityLagStamp) != s_lagPass.m_nStamp)
			LagComp_RewindEntity(s_lagPass.m_pManager, pEnt, c.m_pRecords, pPlayer, s_lagPass.m_nStamp, s_lagPass.m_pTransmit, s_lagPass.m_nSlot);
		s_heldTargets[s_nHeldTargets++] = pEnt;
	}

	s_bHoldBusy = false;
	s_bTargetHeld = s_nHeldTargets > 0;
	return s_bTargetHeld;
}

static void Lunge_ReleaseTarget(const int nOwner)
{
	if (s_nHoldOwner != nOwner)
		return;

	s_nHoldOwner = 0;
	Lunge_DropHeld();
	s_pHoldPlayer = 0;
	ParallelMove_LockLeave();
}

void MeleeLunge_OnLagCompFinished(void)
{
	if (!s_bHoldBusy && s_nHoldOwner == 1 && !s_bTargetHeld)
		Lunge_HoldTarget(s_pHoldPlayer, MeleeProbe_ResolveHandle(*reinterpret_cast<const unsigned*>(s_pHoldPlayer + kPlayerLungeTarget)), 1);
}

// Target height the client subtracts: the rewound one when lag comp moved the
// target, else the live one as the wire delivers it.
static float Lunge_ClientTargetZ(const uintptr_t pTarget)
{
	const float flLive = LungeProbe_Origin(pTarget)[2];
	if (s_bLungeLaggedValid && s_flLungeLagged[2] != flLive)
		return s_flLungeLagged[2];

	if (!LagComp_WireIsGrid() || Entity_IsPlayer(pTarget))
		return flLive;

	return WireGrid(flLive);
}

// The setter subtracts the lag-compensated target height, which the client
// never sees. The end offset is rebuilt because its normalize sees Z.
// Returns the lag-compensated start height that was replaced.
static float Lunge_UseClientTargetHeight(const uintptr_t p, const float flTargetZ)
{
	float* const pStart = reinterpret_cast<float*>(p + kPlayerLungeStartOffset);
	float* const pEnd = reinterpret_cast<float*>(p + kPlayerLungeEndOffset);
	const float flNewZ = reinterpret_cast<const float*>(p + kEntityAbsOrigin)[2] - flTargetZ;

	const float ox = pStart[0];
	const float oy = pStart[1];
	const float oz = pStart[2];
	if (oz == flNewZ)
		return oz;

	const float flOldLen = sqrtf(ox * ox + oy * oy + oz * oz);
	const float flHoriz = sqrtf(ox * ox + oy * oy);
	const float flEndHoriz = sqrtf(pEnd[0] * pEnd[0] + pEnd[1] * pEnd[1]);
	pStart[2] = flNewZ;

	if (flOldLen > 1.0e-4f && flHoriz > 1.0e-4f)
	{
		const float flRadius = flEndHoriz * flOldLen / flHoriz;
		const float flNewLen = sqrtf(ox * ox + oy * oy + flNewZ * flNewZ);
		if (flNewLen > 1.0e-4f)
		{
			const float flInv = flRadius / flNewLen;
			pEnd[0] = ox * flInv;
			pEnd[1] = oy * flInv;
			pEnd[2] = 0.0f;
		}
	}

	MarkEntityEdictDirty(reinterpret_cast<void*>(p));
	return oz;
}

static char Hook_Lunge_SetTargetEntity(void* player, void* target)
{
	s_lungeRewindCap.bLatValid = false;
	s_lungeRewindCap.bCmdValid = false;

	s_bLungeLaggedValid = false;
	s_pLungeMoveTarget = reinterpret_cast<uintptr_t>(target);
	s_bInLungeSetter = true;
	const char result = CPlayer__Lunge_SetTargetEntity(player, target);
	s_bInLungeSetter = false;
	s_pLungeMoveTarget = 0;

	float flLagCompZ = -9999.0f;
	if (result && player && target && !bridge_lunge_interp_rewind.GetBool())
		flLagCompZ = Lunge_UseClientTargetHeight(reinterpret_cast<uintptr_t>(player),
			Lunge_ClientTargetZ(reinterpret_cast<uintptr_t>(target)));

	if (bridge_lunge_rewind_diag.GetBool() && player)
	{
		++s_nLungeRwDiagCount;
		if (s_nLungeRwDiagCount <= 256 || (s_nLungeRwDiagCount % 16) == 0)
		{
			const float lat0 = s_lungeRewindCap.bLatValid ? s_lungeRewindCap.latVec[0] : -9999.0f;
			const float lat1 = s_lungeRewindCap.bLatValid ? s_lungeRewindCap.latVec[1] : -9999.0f;
			const float lat2 = s_lungeRewindCap.bLatValid ? s_lungeRewindCap.latVec[2] : -9999.0f;
			const float cmd0 = s_lungeRewindCap.bCmdValid ? s_lungeRewindCap.cmdVec[0] : -9999.0f;
			const float cmd1 = s_lungeRewindCap.bCmdValid ? s_lungeRewindCap.cmdVec[1] : -9999.0f;
			const float cmd2 = s_lungeRewindCap.bCmdValid ? s_lungeRewindCap.cmdVec[2] : -9999.0f;

			float flMag = -9999.0f;
			if (s_lungeRewindCap.bLatValid && s_lungeRewindCap.bCmdValid)
			{
				const float dx = lat0 - cmd0;
				const float dy = lat1 - cmd1;
				const float dz = lat2 - cmd2;
				flMag = sqrtf(dx * dx + dy * dy + dz * dz);
			}

			const uintptr_t p = reinterpret_cast<uintptr_t>(player);
			const float* start = reinterpret_cast<const float*>(p + kPlayerLungeStartOffset);
			const float* startNoLC = reinterpret_cast<const float*>(p + kPlayerLungeStartOffsetNoLC);
			const float* end = reinterpret_cast<const float*>(p + kPlayerLungeEndOffset);

			Warning(eDLL_T::SERVER,
				"[LUNGE-RW] mode=%d lat=(%.3f %.3f %.3f) cmd=(%.3f %.3f %.3f) |d|=%.3f "
				"start=(%.3f %.3f %.3f) startNoLC=(%.3f %.3f %.3f) end=(%.3f %.3f %.3f) lcZ=%.4f\n",
				bridge_lunge_interp_rewind.GetInt(),
				lat0, lat1, lat2, cmd0, cmd1, cmd2, flMag,
				start[0], start[1], start[2],
				startNoLC[0], startNoLC[1], startNoLC[2],
				end[0], end[1], end[2], flLagCompZ);

			// Same field order as the client's [LUNGE-SET]; head/target are the lagged
			// sample (target.z from lcZ when the live height replaced it).
			const uint8_t* const pCmd = *reinterpret_cast<const uint8_t* const*>(p + kPlayerCurrentCommand);
			const float* const pAbs = reinterpret_cast<const float*>(p + kEntityAbsOrigin);
			const float flLagZ = (flLagCompZ != -9999.0f) ? flLagCompZ : start[2];
			Warning(eDLL_T::SERVER,
				"[LUNGE-SET] cmd=%d ct=%.4f player=(%.3f %.3f %.3f) lagHead=(%.3f %.3f) lagZ=%.3f "
				"liveHead=(%.3f %.3f) liveZ=%.3f ring=(%.3f %.3f %.3f)\n",
				pCmd ? *reinterpret_cast<const int*>(pCmd) : -1,
				pCmd ? *reinterpret_cast<const float*>(pCmd + 8) : -1.0f,
				pAbs[0], pAbs[1], pAbs[2],
				pAbs[0] - cmd0 - start[0], pAbs[1] - cmd1 - start[1], pAbs[2] - flLagZ,
				pAbs[0] - startNoLC[0], pAbs[1] - startNoLC[1], pAbs[2] - startNoLC[2],
				cmd0, cmd1, cmd2);
		}
	}

	return result;
}

static uintptr_t Lunge_TargetOf(const uintptr_t pPlayer)
{
	return pPlayer ? MeleeProbe_ResolveHandle(*reinterpret_cast<const unsigned*>(pPlayer + kPlayerLungeTarget)) : 0;
}

static void Hook_LagCompStartOuter(int64_t a1, int64_t player, int nType, void* a4, void* a5, int a6)
{
	if (s_bTargetHeld)
	{
		// The lunge move's own rewind: already in place for this command.
		const uintptr_t pTarget = nType == kLagCompLunge ? Lunge_TargetOf(static_cast<uintptr_t>(player)) : 0;
		if (pTarget && Lunge_IsHeld(pTarget))
			return;

		// Any other rewind replaces the restore list; put the targets back first.
		Lunge_DropHeld();
	}

	LagComp_StartOuter(a1, player, nType, a4, a5, a6);
}

static constexpr float LUNGE_HOLD_AFTER_SECONDS = 0.75f;

struct LungeRecentTarget_t
{
	uint32_t nPlayer = INVALID_EHANDLE_INDEX;
	uint32_t nTarget = INVALID_EHANDLE_INDEX;
	float flLastTime = 0.0f;
};
static LungeRecentTarget_t s_recentLunge[MAX_PLAYERS];

static uintptr_t Lunge_RecentTargetOf(const uintptr_t pPlayer)
{
	if (!pPlayer || !gpGlobals)
		return 0;
	const int nSlot = static_cast<int>(reinterpret_cast<const CPlayer*>(pPlayer)->GetEdict()) - 1;
	if (nSlot < 0 || nSlot >= MAX_PLAYERS)
		return 0;

	LungeRecentTarget_t& recent = s_recentLunge[nSlot];
	const uint32_t nPlayer = SDKEntityState_GetHandle(reinterpret_cast<const void*>(pPlayer)).m_Index;
	const uint32_t nTarget = *reinterpret_cast<const uint32_t*>(pPlayer + kPlayerLungeTarget);
	const float flNow = gpGlobals->curTime;
	if (nTarget != INVALID_EHANDLE_INDEX)
	{
		recent.nPlayer = nPlayer;
		recent.nTarget = nTarget;
		recent.flLastTime = flNow;
		return MeleeProbe_ResolveHandle(nTarget);
	}

	const float flSince = flNow - recent.flLastTime;
	if (recent.nPlayer != nPlayer || flSince < 0.0f || flSince > LUNGE_HOLD_AFTER_SECONDS)
		return 0;
	return MeleeProbe_ResolveHandle(recent.nTarget);
}

// Dev lunge: the setter only runs inside a move command, so it waits for the player's next one.
static uintptr_t s_pTestLungePlayer = 0;
static int s_nTestLungeTarget = 0;

static void LungeTest_f(const CCommand& args)
{
	if (args.ArgC() < 3 || !g_serverEntityList)
		return;
	s_pTestLungePlayer = reinterpret_cast<uintptr_t>(g_serverEntityList->LookupEntityByNetworkIndex(Clamp(atoi(args.Arg(1)), 1, MAX_PLAYERS)));
	s_nTestLungeTarget = Clamp(atoi(args.Arg(2)), 0, NUM_ENT_ENTRIES - 1);
}

static ConCommand sdk_lunge_test("sdk_lunge_test", LungeTest_f, "Lunge a player at an entity. Usage: sdk_lunge_test <player index> <target index>",
	FCVAR_GAMEDLL | FCVAR_CHEAT | FCVAR_DEVELOPMENTONLY | FCVAR_SERVER_FRAME_THREAD);

// Dev check: rewind an entity and its neighbours for a player 0.1 s back and compare with the records.
static void ContactHoldTest_f(const CCommand& args)
{
	if (args.ArgC() < 2 || !g_serverEntityList || !gpGlobals)
		return;
	const uintptr_t pPlayer = reinterpret_cast<uintptr_t>(g_serverEntityList->LookupEntityByNetworkIndex(Clamp(atoi(args.Arg(1)), 1, MAX_PLAYERS)));
	if (!pPlayer || !Entity_IsPlayer(pPlayer))
		return;

	static uint8_t s_fakeCmd[4096];
	static const vector<uint8_t> s_sentAll(0x80000, 0xFF);
	s_contactTestFrame[1] = reinterpret_cast<uintptr_t>(s_sentAll.data());
	const float flWhen = gpGlobals->curTime - 0.1f;
	*reinterpret_cast<float*>(s_fakeCmd + 8) = flWhen;
	uint8_t*& pCmd = *reinterpret_cast<uint8_t**>(pPlayer + kPlayerCurrentCommand);
	uint8_t& bLagComp = *reinterpret_cast<uint8_t*>(pPlayer + kPlayerLagCompEnabled);
	uint8_t* const pSavedCmd = pCmd;
	const uint8_t bSavedLagComp = bLagComp;
	pCmd = s_fakeCmd;
	bLagComp = 1;
	uint32_t& nFlags = *reinterpret_cast<uint32_t*>(pPlayer + kPlayerFlags);
	const uint32_t nSavedFlags = nFlags;
	nFlags &= ~kPlayerFlagFakeClient;
	s_bContactTestBots = true;

	const ContactNear_t* const pNear = Contact_NearPlayer(pPlayer);
	const int nNear = pNear ? pNear->m_nCount : 0;
	float live[CONTACT_MAX_NEAR][3] = {};
	for (int i = 0; i < nNear; ++i)
	{
		const uintptr_t pEnt = MeleeProbe_ResolveHandle(s_contactCandidates[pNear->m_nIndex[i]].m_nEntity);
		if (pEnt)
			memcpy(live[i], LungeProbe_Origin(pEnt), sizeof(live[i]));
	}

	const bool bHeld = Lunge_HoldTarget(pPlayer, 0, 1);
	float held[CONTACT_MAX_NEAR][3] = {};
	for (int i = 0; i < nNear; ++i)
	{
		const uintptr_t pEnt = MeleeProbe_ResolveHandle(s_contactCandidates[pNear->m_nIndex[i]].m_nEntity);
		if (pEnt)
			memcpy(held[i], LungeProbe_Origin(pEnt), sizeof(held[i]));
	}
	Lunge_ReleaseTarget(1);
	s_bContactTestBots = false;
	pCmd = pSavedCmd;
	bLagComp = bSavedLagComp;
	nFlags = nSavedFlags;

	Warning(eDLL_T::SERVER, "[CONTACT-HOLD] %d candidates, %d near, held=%d\n", s_nContactCandidates, nNear, bHeld);
	for (int i = 0; i < nNear; ++i)
	{
		const ContactCandidate_t& c = s_contactCandidates[pNear->m_nIndex[i]];
		const uintptr_t pEnt = MeleeProbe_ResolveHandle(c.m_nEntity);
		if (!pEnt)
			continue;

		// Newest record at or before the asked time, and the one after it.
		const int nCount = *reinterpret_cast<const int*>(c.m_pRecords + kLagRecordCount);
		float want[3] = {};
		for (int n = 1; n < 15 && n < nCount; ++n)
		{
			const uintptr_t pNew = c.m_pRecords + kLagRecordFirst + ((nCount - n) & 0xF) * kLagRecordSize;
			const uintptr_t pOld = c.m_pRecords + kLagRecordFirst + ((nCount - n - 1) & 0xF) * kLagRecordSize;
			const float flNew = *reinterpret_cast<const float*>(pNew + 88);
			const float flOld = *reinterpret_cast<const float*>(pOld + 88);
			if (flOld > flWhen || flNew <= flOld)
				continue;
			const float t = Clamp((flWhen - flOld) / (flNew - flOld), 0.0f, 1.0f);
			for (int k = 0; k < 3; ++k)
			{
				const float a = reinterpret_cast<const float*>(pOld + kLagRecordOrigin)[k];
				want[k] = a + (reinterpret_cast<const float*>(pNew + kLagRecordOrigin)[k] - a) * t;
			}
			break;
		}
		const float* const pNow = LungeProbe_Origin(pEnt);
		const float flOff = fmaxf(fmaxf(fabsf(held[i][0] - want[0]), fabsf(held[i][1] - want[1])), fabsf(held[i][2] - want[2]));
		Warning(eDLL_T::SERVER, "[CONTACT-HOLD] ent %d live (%.4f %.4f %.4f) held (%.4f %.4f %.4f) off the record by %.5f, %s\n",
			static_cast<int>(reinterpret_cast<const CBaseEntity*>(pEnt)->GetEdict()), live[i][0], live[i][1], live[i][2],
			held[i][0], held[i][1], held[i][2], flOff,
			memcmp(pNow, live[i], sizeof(live[i])) ? "NOT RESTORED" : "restored");
	}
}

static ConCommand sdk_contact_hold_test("sdk_contact_hold_test", ContactHoldTest_f,
	"Rewind the players and NPCs around a player 0.1 s back and compare with their records. Usage: sdk_contact_hold_test <player index>",
	FCVAR_GAMEDLL | FCVAR_CHEAT | FCVAR_DEVELOPMENTONLY | FCVAR_SERVER_FRAME_THREAD);

void MeleeLunge_OnPlayerMoveBegin(void* ctx)
{
	if (!ctx)
		return;

	const uintptr_t pPlayer = *reinterpret_cast<const uintptr_t*>(reinterpret_cast<uintptr_t>(ctx) + 8);
	if (s_pTestLungePlayer && s_pTestLungePlayer == pPlayer)
	{
		s_pTestLungePlayer = 0;
		void* const pTestTarget = g_serverEntityList->LookupEntityByNetworkIndex(s_nTestLungeTarget);
		if (pTestTarget)
			Warning(eDLL_T::SERVER, "[LUNGE-TEST] started %d\n", CPlayer__Lunge_SetTargetEntity(reinterpret_cast<void*>(pPlayer), pTestTarget));
	}
	Lunge_HoldTarget(pPlayer, Lunge_RecentTargetOf(pPlayer), 1);
}

//-----------------------------------------------------------------------------
// The S30 client picks its lunge target when it builds the command and predicts
// with that entity alone. The dedi searches its own cones first and can land on
// something the client did not pick, or pick when the client did not. Run the
// engine search, but let it return only the command's target: the range, angle
// and visibility checks stay the server's.
//-----------------------------------------------------------------------------
static constexpr ptrdiff_t kUserCmdMeleeTarget = 0x3C;
static constexpr int kMeleeCallbackAttackTarget = 34; // SHARED_CB_IS_VALID_MELEE_ATTACK_TARGET

typedef uintptr_t(__fastcall* MeleeLungeTargetSearch_t)(uintptr_t pPlayer, float flRange, int64_t nUnused, int nCallback);
typedef uintptr_t(__fastcall* MeleeConeSearch_t)(uintptr_t pPlayer, float flRange, int64_t nUnused, void* pCallback, float* pOrigin, float* pAngles);
static MeleeLungeTargetSearch_t Melee_LungeTargetSearch = nullptr;
static MeleeConeSearch_t Melee_ConeSearch = nullptr;
static thread_local uintptr_t s_pOnlyMeleeTarget = 0;

static uintptr_t __fastcall Hook_MeleeConeSearch(uintptr_t pPlayer, float flRange, int64_t nUnused, void* pCallback, float* pOrigin, float* pAngles)
{
	const uintptr_t pFound = Melee_ConeSearch(pPlayer, flRange, nUnused, pCallback, pOrigin, pAngles);
	return (!s_pOnlyMeleeTarget || pFound == s_pOnlyMeleeTarget) ? pFound : 0;
}

static uintptr_t __fastcall Hook_MeleeLungeTargetSearch(uintptr_t pPlayer, float flRange, int64_t nUnused, int nCallback)
{
	const uint8_t* const pCmd = (pPlayer && Bridge_ClientIsS30() && nCallback == kMeleeCallbackAttackTarget
		&& !reinterpret_cast<const CPlayer*>(pPlayer)->IsBot())
		? *reinterpret_cast<const uint8_t* const*>(pPlayer + kPlayerCurrentCommand) : nullptr;
	if (!pCmd)
		return Melee_LungeTargetSearch(pPlayer, flRange, nUnused, nCallback);

	const uintptr_t pTarget = MeleeProbe_ResolveHandle(*reinterpret_cast<const uint32_t*>(pCmd + kUserCmdMeleeTarget));
	uintptr_t pFound = 0;
	if (pTarget)
	{
		const uintptr_t pOuter = s_pOnlyMeleeTarget;
		s_pOnlyMeleeTarget = pTarget;
		pFound = Melee_LungeTargetSearch(pPlayer, flRange, nUnused, nCallback);
		s_pOnlyMeleeTarget = pOuter;
	}

	static volatile LONG s_nLogged = 0;
	if (pTarget != pFound && InterlockedIncrement(&s_nLogged) <= 32)
		Warning(eDLL_T::SERVER, "[LUNGE-TARGET] cmd=%d client target %d refused by the server search (range %.1f)\n",
			*reinterpret_cast<const int*>(pCmd), static_cast<int>(reinterpret_cast<const CBaseEntity*>(pTarget)->GetEdict()), flRange);
	return pFound;
}

static ConVar bridge_lunge_contact_probe("bridge_lunge_contact_probe", "0", FCVAR_DEVELOPMENTONLY,
	"[LUNGE-CONTACT] log player and target, per command, while the player is close to its last lunge target.");

static constexpr ptrdiff_t kEntityGroundEntity = 0x3C4;  // m_hGroundEntity
static constexpr ptrdiff_t kEntitySolidFlags   = 848;
static constexpr ptrdiff_t kEntitySolidType    = 852;
static constexpr ptrdiff_t kPlayerPushAway     = 0x77EC; // m_pushAwayFromTopAcceleration
static constexpr ptrdiff_t kEntityMins         = 824;    // m_Collision.m_vecMins, maxs follow
static constexpr LONG      kContactProbeLines  = 6000;
static constexpr float     kContactProbeSeconds = 20.0f;
static constexpr float     kContactProbeRange  = 100.0f;

// Runs before the held target goes back to its live position.
static void Lunge_LogContact(const uintptr_t pPlayer, const uintptr_t pMove)
{
	if (!bridge_lunge_contact_probe.GetBool() || !pPlayer || !pMove || !gpGlobals
		|| reinterpret_cast<const CPlayer*>(pPlayer)->IsBot())
		return;
	const int nSlot = static_cast<int>(reinterpret_cast<const CPlayer*>(pPlayer)->GetEdict()) - 1;
	if (nSlot < 0 || nSlot >= MAX_PLAYERS)
		return;
	const LungeRecentTarget_t& recent = s_recentLunge[nSlot];
	if (recent.nPlayer != SDKEntityState_GetHandle(reinterpret_cast<const void*>(pPlayer)).m_Index
		|| fabsf(gpGlobals->curTime - recent.flLastTime) > kContactProbeSeconds)
		return;
	const uintptr_t pTarget = MeleeProbe_ResolveHandle(recent.nTarget);
	if (!pTarget)
		return;

	const float* const pNear = LungeProbe_Origin(pTarget);
	const float* const pAt = reinterpret_cast<const float*>(pMove + kMoveDataOrigin);
	if (fabsf(pNear[0] - pAt[0]) > kContactProbeRange || fabsf(pNear[1] - pAt[1]) > kContactProbeRange)
		return;

	static volatile LONG s_nLines = 0;
	if (s_nLines >= kContactProbeLines)
		return;
	InterlockedIncrement(&s_nLines);

	const uint8_t* const pCmd = *reinterpret_cast<const uint8_t* const*>(pPlayer + kPlayerCurrentCommand);
	const float* const pOrg = reinterpret_cast<const float*>(pMove + kMoveDataOrigin);
	const float* const pVel = reinterpret_cast<const float*>(pMove + kMoveDataVelocity);
	const float* const pPush = reinterpret_cast<const float*>(pPlayer + kPlayerPushAway);
	const float* const pTgt = LungeProbe_Origin(pTarget);
	const float* const pMins = reinterpret_cast<const float*>(pTarget + kEntityMins);
	Warning(eDLL_T::SERVER,
		"[LUNGE-CONTACT] cmd=%u org=(%.4f %.4f %.4f) vel=(%.2f %.2f %.2f) ground=%08X push=(%.2f %.2f) "
		"target=%d held=%d at=(%.4f %.4f %.4f) hull=(%.3f %.3f %.3f)(%.3f %.3f %.3f) solid=%u flags=%X lunging=%d\n",
		pCmd ? *reinterpret_cast<const uint32_t*>(pCmd) : 0, pOrg[0], pOrg[1], pOrg[2], pVel[0], pVel[1], pVel[2],
		*reinterpret_cast<const uint32_t*>(pPlayer + kEntityGroundEntity), pPush[0], pPush[1],
		static_cast<int>(reinterpret_cast<const CBaseEntity*>(pTarget)->GetEdict()), Lunge_IsHeld(pTarget) ? 1 : 0,
		pTgt[0], pTgt[1], pTgt[2], pMins[0], pMins[1], pMins[2], pMins[3], pMins[4], pMins[5], *reinterpret_cast<const uint8_t*>(pTarget + kEntitySolidType),
		*reinterpret_cast<const uint16_t*>(pTarget + kEntitySolidFlags), Lunge_TargetOf(pPlayer) ? 1 : 0);
}

typedef void (*LungeTraceSetup_t)(uintptr_t pPlayer, void* pFilterEnt, void* pConfig);
typedef void (*LungeTraceSweep_t)(void* pConfig, const float* pStart, const float* pEnd, void* pTrace);
static LungeTraceSetup_t Lunge_TraceSetup = nullptr;
static LungeTraceSweep_t Lunge_TraceSweep = nullptr;

// Sweeps the player hull at a target from 16 sides with the lunge move's own trace.
static void ContactSweep_f(const CCommand& args)
{
	if (args.ArgC() < 3 || !Lunge_TraceSetup || !Lunge_TraceSweep || !g_serverEntityList)
	{
		Warning(eDLL_T::SERVER, "Usage: sdk_contact_sweep <player index> <target index>\n");
		return;
	}
	const uintptr_t pPlayer = reinterpret_cast<uintptr_t>(g_serverEntityList->LookupEntityByNetworkIndex(Clamp(atoi(args.Arg(1)), 0, NUM_ENT_ENTRIES - 1)));
	const uintptr_t pTarget = reinterpret_cast<uintptr_t>(g_serverEntityList->LookupEntityByNetworkIndex(Clamp(atoi(args.Arg(2)), 0, NUM_ENT_ENTRIES - 1)));
	if (!pPlayer || !pTarget || !Entity_IsPlayer(pPlayer))
		return;

	const float* const pAt = LungeProbe_Origin(pTarget);
	const float* const pMins = reinterpret_cast<const float*>(pTarget + kEntityMins);
	Warning(eDLL_T::SERVER, "[CONTACT-SWEEP] target %d at (%.3f %.3f %.3f) hull (%.2f %.2f %.2f)(%.2f %.2f %.2f) solid=%u\n",
		static_cast<int>(reinterpret_cast<const CBaseEntity*>(pTarget)->GetEdict()), pAt[0], pAt[1], pAt[2],
		pMins[0], pMins[1], pMins[2], pMins[3], pMins[4], pMins[5], *reinterpret_cast<const uint8_t*>(pTarget + kEntitySolidType));

	for (int i = 0; i < 16; ++i)
	{
		const float flAngle = static_cast<float>(i) * (6.2831853f / 16.0f);
		const float start[3] = { pAt[0] + 60.0f * cosf(flAngle), pAt[1] + 60.0f * sinf(flAngle), pAt[2] + 1.0f };
		const float end[3] = { pAt[0], pAt[1], pAt[2] + 1.0f };

		alignas(16) uint8_t config[128] = {};
		alignas(16) uint8_t trace[0x200] = {};
		Lunge_TraceSetup(pPlayer, nullptr, config);
		Lunge_TraceSweep(config, start, end, trace);

		// Trace result: end position +0x10, plane normal +0x20, fraction +0x30, entity +0x60.
		const float* const pEnd = reinterpret_cast<const float*>(trace + 0x10);
		const float* const pNormal = reinterpret_cast<const float*>(trace + 0x20);
		const uintptr_t pHit = *reinterpret_cast<const uintptr_t*>(trace + 0x60);
		Warning(eDLL_T::SERVER, "[CONTACT-SWEEP] %5.1f deg: dist %.3f (dx %.3f dy %.3f) frac %.4f normal (%.3f %.3f %.3f) hit %d\n",
			flAngle * 57.29578f, hypotf(pEnd[0] - pAt[0], pEnd[1] - pAt[1]), pEnd[0] - pAt[0], pEnd[1] - pAt[1],
			*reinterpret_cast<const float*>(trace + 0x30), pNormal[0], pNormal[1], pNormal[2],
			pHit ? static_cast<int>(reinterpret_cast<const CBaseEntity*>(pHit)->GetEdict()) : -1);
	}

	// Short sweeps that start outside the hull, checked against exact circle contact.
	const float flRadius = 16.0f + pMins[3] + 1.0f / 32.0f;
	int nRun = 0;
	int nWrong = 0;
	for (int nGap = 0; nGap < 6; ++nGap)
	{
		for (int nLen = 0; nLen < 4; ++nLen)
		{
			for (int nTurn = 0; nTurn < 8; ++nTurn)
			{
				const float flGap = 0.25f + nGap * 1.25f;
				const float flLen = 1.0f + nLen * 3.0f;
				const float flTurn = nTurn * 0.2f;
				const float start[3] = { pAt[0] - (flRadius + flGap), pAt[1], pAt[2] + 1.0f };
				const float end[3] = { start[0] + flLen * cosf(flTurn), start[1] + flLen * sinf(flTurn), start[2] };

				alignas(16) uint8_t config[128] = {};
				alignas(16) uint8_t trace[0x200] = {};
				Lunge_TraceSetup(pPlayer, nullptr, config);
				Lunge_TraceSweep(config, start, end, trace);

				const float sx = start[0] - pAt[0];
				const float dx = end[0] - start[0];
				const float dy = end[1] - start[1];
				const float b = sx * dx;
				const float disc = b * b - flLen * flLen * (sx * sx - flRadius * flRadius);
				float flExact = 1.0f;
				if (disc > 0.0f && b < 0.0f)
					flExact = fminf(1.0f, (-b - sqrtf(disc)) / (flLen * flLen));

				const float flGot = *reinterpret_cast<const float*>(trace + 0x30);
				++nRun;
				if (fabsf(flGot - flExact) * flLen < 0.02f)
					continue;
				if (++nWrong <= 40)
					Warning(eDLL_T::SERVER, "[CONTACT-SWEEP] gap %.2f len %.1f dir (%.3f %.3f): frac %.4f, exact %.4f\n",
						flGap, flLen, dx / flLen, dy / flLen, flGot, flExact);
			}
		}
	}
	Warning(eDLL_T::SERVER, "[CONTACT-SWEEP] %d of %d short sweeps wrong\n", nWrong, nRun);
}

static ConCommand sdk_contact_sweep("sdk_contact_sweep", ContactSweep_f,
	"Sweep a player hull at an entity from 16 sides. Usage: sdk_contact_sweep <player index> <target index>",
	FCVAR_GAMEDLL | FCVAR_CHEAT | FCVAR_DEVELOPMENTONLY | FCVAR_SERVER_FRAME_THREAD);

void MeleeLunge_OnPlayerMoveEnd(void* ctx)
{
	if (ctx)
		Lunge_LogContact(*reinterpret_cast<const uintptr_t*>(reinterpret_cast<uintptr_t>(ctx) + 8),
			*reinterpret_cast<const uintptr_t*>(reinterpret_cast<uintptr_t>(ctx) + 16));
	Lunge_ReleaseTarget(1);
}

static constexpr ptrdiff_t kPlayerLungeTraceHit    = 27884; // the lunge move's first sweep: entity hit, plane, end
static constexpr ptrdiff_t kPlayerLungeTraceNormal = 27888;
static constexpr ptrdiff_t kPlayerLungeTraceEnd    = 27900;

static void Hook_MeleeLungeMove(void* ctx)
{
	if (!ctx)
	{
		CGameMovement__MeleeLungeMove(ctx);
		return;
	}

	const uintptr_t pPlayer = *reinterpret_cast<const uintptr_t*>(reinterpret_cast<uintptr_t>(ctx) + 8);
	const uintptr_t pMove = *reinterpret_cast<const uintptr_t*>(reinterpret_cast<uintptr_t>(ctx) + 16);
	const uintptr_t pTarget = Lunge_TargetOf(pPlayer);

	float from[3] = {};
	if (pMove)
		memcpy(from, reinterpret_cast<const void*>(pMove + kMoveDataOrigin), sizeof(from));

	s_bLungeLaggedValid = false;
	s_pLungeMoveTarget = pTarget;
	if (pTarget && !Lunge_IsHeld(pTarget))
		Lunge_HoldTarget(pPlayer, pTarget, 2); // lunge set inside this player move
	if (Lunge_IsHeld(pTarget))
		MeleeLunge_OnLagCompStarted();

	CGameMovement__MeleeLungeMove(ctx);
	Lunge_ReleaseTarget(2);
	s_pLungeMoveTarget = 0;

	if (!bridge_lunge_move_probe.GetBool() || !pPlayer || !pMove)
		return;

	const uint8_t* const pCmd = *reinterpret_cast<const uint8_t* const*>(pPlayer + kPlayerCurrentCommand);
	const float* const pOrg = reinterpret_cast<const float*>(pMove + kMoveDataOrigin);
	const float* const pLive = pTarget ? LungeProbe_Origin(pTarget) : nullptr;
	const float* const pTraceNormal = reinterpret_cast<const float*>(pPlayer + kPlayerLungeTraceNormal);
	const float* const pTraceEnd = reinterpret_cast<const float*>(pPlayer + kPlayerLungeTraceEnd);
	Warning(eDLL_T::SERVER,
		"[LUNGE-MOVE] cmd=%d ct=%.4f org=(%.3f %.3f %.3f) lagTarget=(%.3f %.3f %.3f) liveTarget=(%.3f %.3f %.3f) "
		"from=(%.3f %.3f %.3f) trace end=(%.3f %.3f %.3f) normal=(%.3f %.3f %.3f) hit=%d\n",
		pCmd ? *reinterpret_cast<const int*>(pCmd) : -1,
		pCmd ? *reinterpret_cast<const float*>(pCmd + 8) : -1.0f,
		pOrg[0], pOrg[1], pOrg[2],
		s_bLungeLaggedValid ? s_flLungeLagged[0] : -9999.0f,
		s_bLungeLaggedValid ? s_flLungeLagged[1] : -9999.0f,
		s_bLungeLaggedValid ? s_flLungeLagged[2] : -9999.0f,
		pLive ? pLive[0] : -9999.0f, pLive ? pLive[1] : -9999.0f, pLive ? pLive[2] : -9999.0f,
		from[0], from[1], from[2], pTraceEnd[0], pTraceEnd[1], pTraceEnd[2], pTraceNormal[0], pTraceNormal[1], pTraceNormal[2],
		static_cast<int>(*reinterpret_cast<const uint32_t*>(pPlayer + kPlayerLungeTraceHit) & 0xFFFF));
}

static void Hook_MeleeWalkMove(void* ctx)
{
	const bool bProbe = bridge_melee_lunge_probe.GetBool() && ctx;

	uintptr_t pPlayer = 0, pMove = 0;
	float flFwd = 0.0f, boostBefore[3] = { 0.0f, 0.0f, 0.0f };

	if (bProbe)
	{
		pPlayer = *reinterpret_cast<uintptr_t*>(reinterpret_cast<uintptr_t>(ctx) + 8);
		pMove   = *reinterpret_cast<uintptr_t*>(reinterpret_cast<uintptr_t>(ctx) + 16);

		if (pPlayer && reinterpret_cast<const CPlayer*>(pPlayer)->IsBot())
			pPlayer = 0;
		if (pPlayer && pMove)
		{
			flFwd = *reinterpret_cast<const float*>(pMove + kMoveDataForwardMove);
			memcpy(boostBefore, reinterpret_cast<const void*>(pPlayer + kPlayerLungeBoost), sizeof(boostBefore));
		}
	}

	CGameMovement__MeleeWalkMove(ctx);

	if (bProbe && pPlayer && pMove)
	{
		const float* b = reinterpret_cast<const float*>(pPlayer + kPlayerLungeBoost);
		const float* v = reinterpret_cast<const float*>(pMove + kMoveDataVelocity);

		const bool bChanged = fabsf(b[0] - boostBefore[0]) > 1e-6f
			|| fabsf(b[1] - boostBefore[1]) > 1e-6f
			|| fabsf(b[2] - boostBefore[2]) > 1e-6f;

		if (bChanged || s_bFirstFire)
		{
			if (s_bFirstFire)
			{
				Warning(eDLL_T::SERVER, "[LUNGE-PROBE] FIRST FIRE -- dedi MeleeWalkMove probe live\n");
				s_bFirstFire = false;
			}

			const float flScale = (fminf(fmaxf(flFwd, 0.0f), 1.0f) * 0.5f) + 0.5f;

			const float flDur   = GetLungeDuration ? GetLungeDuration(reinterpret_cast<void*>(pPlayer)) : -1.0f;
			const float flRange = GetLungeNoTargetRange ? GetLungeNoTargetRange(reinterpret_cast<void*>(pPlayer)) : -1.0f;
			const float flMax   = (flDur > 0.0f) ? ((2.0f * flRange) / flDur) * flScale : -1.0f;

			const float flWalkMax = CPlayer__GetPlayerMoveMaxSpeed
				? CPlayer__GetPlayerMoveMaxSpeed(reinterpret_cast<void*>(pPlayer)) : -1.0f;

			// walkMax = m_cachedMoveScale * classSettings[pose][speed].
			const float flMoveScale = *reinterpret_cast<const float*>(pPlayer + kPlayerCachedMoveScale);
			const float flSetting   = (flMoveScale != 0.0f) ? (flWalkMax / flMoveScale) : -1.0f;

			Warning(eDLL_T::SERVER,
				"[LUNGE-PROBE] dedi fwdMove=%.4f scale=%.4f dur=%.4f range=%.4f maxSpd=%.3f "
				"walkMax=%.3f moveScale=%.4f setting=%.4f boost=(%.3f %.3f %.3f) vel=(%.3f %.3f %.3f) |vh|=%.3f\n",
				flFwd, flScale, flDur, flRange, flMax, flWalkMax, flMoveScale, flSetting,
				b[0], b[1], b[2], v[0], v[1], v[2], sqrtf(v[0] * v[0] + v[1] * v[1]));
		}

		// Decompose m_cachedMoveScale into its four multiplicative factors.
		// Print on lunge-boost change, first fire, or every 60th probed call.
		++s_nMoveScaleProbeCount;
		if (bChanged || s_nMoveScaleProbeCount == 1 || (s_nMoveScaleProbeCount % 60) == 0)
		{
			const float flMsss = *reinterpret_cast<const float*>(pPlayer + kPlayerMoveSpeedScale);
			const float flCached = *reinterpret_cast<const float*>(pPlayer + kPlayerCachedMoveScale);

			const float flSlow = GetStatusEffectSeverity_MoveSlow
				? GetStatusEffectSeverity_MoveSlow(reinterpret_cast<void*>(pPlayer)) : -1.0f;
			const float flLand = CPlayer__GetRecentLandingMoveSpeedScale
				? CPlayer__GetRecentLandingMoveSpeedScale(reinterpret_cast<void*>(pPlayer)) : -1.0f;

			float flSev = 0.0f;
			float flTime = 0.0f;
			float flBoost = -1.0f;
			if (GetStatusEffectSeverityAndTime && g_pStatusEffectTypeIndex_SpeedBoost)
			{
				GetStatusEffectSeverityAndTime(reinterpret_cast<void*>(pPlayer),
					*g_pStatusEffectTypeIndex_SpeedBoost, &flSev, &flTime, false);
				flBoost = 1.0f + 2.0f * flSev;
			}
			else
			{
				flSev = -1.0f;
			}

			// weaponChain is the residual: cached / (msss * (1-slow) * boost * land)
			const float flDenom = flMsss * (1.0f - flSlow) * flBoost * flLand;
			const float flWeap = (fabsf(flDenom) > 1e-6f) ? (flCached / flDenom) : -1.0f;

			const unsigned nWpn = *reinterpret_cast<const unsigned*>(pPlayer + kPlayerActiveWeapons);
			const unsigned nPri = *reinterpret_cast<const unsigned*>(pPlayer + kPlayerLatestPrimary);
			const uintptr_t pWeapon = MeleeProbe_ResolveHandle(nWpn);
			const uintptr_t pPrimary = MeleeProbe_ResolveHandle(nPri);

			int nFireMode = -1;
			float flMsm = -1.0f, flAdsp = -1.0f;
			if (pWeapon)
			{
				nFireMode = *reinterpret_cast<const int*>(pWeapon + kWeaponFireMode);
				flMsm     = *reinterpret_cast<const float*>(pWeapon + kWeaponMoveSpeedMod);
				flAdsp    = *reinterpret_cast<const float*>(pWeapon + kWeaponMoveSpeedAdsP);
			}

			float flPriMsm = -1.0f, flPriAdsp = -1.0f;
			if (pPrimary)
			{
				flPriMsm  = *reinterpret_cast<const float*>(pPrimary + kWeaponMoveSpeedMod);
				flPriAdsp = *reinterpret_cast<const float*>(pPrimary + kWeaponMoveSpeedAdsP);
			}

			Warning(eDLL_T::SERVER,
				"[MOVESCALE] dedi cached=%.4f msss=%.4f slow=%.4f boost=%.4f land=%.4f weap=%.4f sevRaw=%.4f "
				"wpn=%d:%d ptr=%p fm=%d msm=%.4f adsp=%.4f pri=%d:%d priMsm=%.4f priAdsp=%.4f\n",
				flCached, flMsss, flSlow, flBoost, flLand, flWeap, flSev,
				(nWpn == 0xFFFFFFFFu) ? -1 : static_cast<int>(nWpn & 0xFFFF),
				static_cast<int>(nWpn >> 16), reinterpret_cast<const void*>(pWeapon),
				nFireMode, flMsm, flAdsp,
				(nPri == 0xFFFFFFFFu) ? -1 : static_cast<int>(nPri & 0xFFFF),
				static_cast<int>(nPri >> 16), flPriMsm, flPriAdsp);
		}
	}
}

//-----------------------------------------------------------------------------
// IDetour implementation
//-----------------------------------------------------------------------------
static CMemory s_rewindThreshold;
static const vector<uint8_t> s_rewindThresholdOrig =
{
	0xF3, 0x45, 0x0F, 0x59, 0xDB, // mulss  xmm11, xmm11
	0xF3, 0x45, 0x0F, 0x59, 0xE4, // mulss  xmm12, xmm12
	0xF3, 0x41, 0x0F, 0x58, 0xF3, // addss  xmm6, xmm11
	0xF3, 0x41, 0x0F, 0x58, 0xF4, // addss  xmm6, xmm12
	0x41, 0x0F, 0x2F, 0xF1,       // comiss xmm6, xmm9
	0x76, 0x32,                   // jbe
};
// Packed forms save the bytes that zero xmm9; only the low lane is compared.
static const vector<uint8_t> s_rewindThresholdPatched =
{
	0x45, 0x0F, 0x59, 0xDB,       // mulps  xmm11, xmm11
	0x45, 0x0F, 0x59, 0xE4,       // mulps  xmm12, xmm12
	0x41, 0x0F, 0x58, 0xF3,       // addps  xmm6, xmm11
	0x41, 0x0F, 0x58, 0xF4,       // addps  xmm6, xmm12
	0x45, 0x0F, 0x57, 0xC9,       // xorps  xmm9, xmm9
	0x41, 0x0F, 0x2F, 0xF1,       // comiss xmm6, xmm9
	0x76, 0x32,                   // jbe
};

void VMeleeLungeProbeServer::GetFun(void) const
{
	Module_FindPattern(g_GameDll,
		"48 8B C4 48 89 70 10 48 89 78 18 55 48 8D 68 A1 48 81 EC 00 01 00 00 0F 29 78 D8 0F 28 F9 44 0F 29 48 B8 44 0F 28 CA 48 8B F9 41 83 F9 21 75 1F 48 8B 35 61 30 78 00")
		.GetPtr(Melee_LungeTargetSearch);
	if (Melee_LungeTargetSearch)
		Melee_ConeSearch = CMemory(reinterpret_cast<uintptr_t>(Melee_LungeTargetSearch) + 0x1CD).FollowNearCall().RCast<MeleeConeSearch_t>();
	if (!Melee_LungeTargetSearch || !Melee_ConeSearch)
	{
		Melee_LungeTargetSearch = nullptr;
		Warning(eDLL_T::SERVER, "[LUNGE-TARGET] melee target search unresolved -- the dedi can lunge at targets the client did not pick\n");
	}

	// CGameMovement::MeleeWalkMove (server half) -- unique.
	Module_FindPattern(g_GameDll,
		"48 89 5C 24 ? 56 48 81 EC ? ? ? ? 48 8B 51 ? 48 8B F1 80 BA ? ? ? ? ? 75 ? "
		"48 8D 9A ? ? ? ? 48 8B 43 ? 48 8D 4B ? 48 8B D3 FF 10")
		.GetPtr(CGameMovement__MeleeWalkMove);

	// GetLungeDuration -- unique.
	Module_FindPattern(g_GameDll,
		"48 89 74 24 ? 57 48 83 EC ? 8B 91 ? ? ? ? 48 8D 35 ? ? ? ? 48 89 5C 24 ? "
		"48 8B F9 83 FA ? 74 ? 0F B7 C2 C1 EA ? 4C 8D 04 40 4D 03 C0")
		.GetPtr(GetLungeDuration);

	// GetLungeNoTargetRange -- unique.
	Module_FindPattern(g_GameDll,
		"80 B9 ? ? ? ? ? 4C 8B C1 74 ? 8B 91 ? ? ? ? 83 FA ? 74 ? 0F B7 C2 "
		"48 8D 0D ? ? ? ? C1 EA ? 48 8D 04 40 48 C1 E0 ? 48 03 C1 8B 48")
		.GetPtr(GetLungeNoTargetRange);

	// CPlayer::GetPlayerMoveMaxSpeed, resolved from the rescale call inside the
	// melee-lunge overspeed clamp. The leading sprint-flag displacement stays
	// LITERAL -- it is what pins the server-half twin. unique.
	// The bool check is load-bearing -- see the client twin's note.
	const CMemory clampSite = Module_FindPattern(g_GameDll,
		"41 80 B9 24 6D 00 00 00 41 8B 81 ? ? ? ? 74 ? 85 C0 7F ? BA ? ? ? ? 49 8B C9 "
		"E8 ? ? ? ? EB ? 41 0F B6 91 ? ? ? ? 49 8B C9 D1 EA 83 E2 ? E8 ? ? ? ? EB ? "
		"85 C0 7F ? BA ? ? ? ? EB ? 41 0F B6 91 ? ? ? ? D1 EA 83 E2 ? 49 8B C9 "
		"E8 ? ? ? ? F3 0F 59 C0 0F 2F D8 76 ?");
	if (clampSite)
	{
		CPlayer__GetPlayerMoveMaxSpeed = clampSite.Offset(0x7C)
			.FollowNearCallSelf()
			.RCast<float(*)(void*)>();
	}
	else
	{
		Warning(eDLL_T::SERVER, "[LUNGE-PROBE] GetPlayerMoveMaxSpeed unresolved -- walkMax not logged\n");
	}

	// Tail of the inlined move-scale product in SetupMove. The trailing
	// 30 61 00 00 is m_playerMoveSpeedScale -- leave literal; it pins the
	// server-half twin (this binary also has a client-half copy).
	// unique.
	const CMemory moveScaleSite = Module_FindPattern(g_GameDll,
		"8B 15 ? ? ? ? 4C 8D 8C 24 ? ? ? ? 4C 8D 84 24 ? ? ? ? "
		"C7 84 24 ? ? ? ? 00 00 00 00 48 8B CF C7 84 24 ? ? ? ? 00 00 00 00 "
		"C6 44 24 ? 00 E8 ? ? ? ? 48 8B CF E8 ? ? ? ? 41 0F 28 F1 "
		"48 8B CF F3 0F 5C F0 E8 ? ? ? ? F3 0F 59 BF 30 61 00 00");
	if (moveScaleSite)
	{
		g_pStatusEffectTypeIndex_SpeedBoost = moveScaleSite
			.ResolveRelativeAddress(2, 6)
			.RCast<int*>();
		GetStatusEffectSeverityAndTime = moveScaleSite.Offset(0x34)
			.FollowNearCallSelf()
			.RCast<void(*)(void*, int, float*, float*, bool)>();
		GetStatusEffectSeverity_MoveSlow = moveScaleSite.Offset(0x3C)
			.FollowNearCallSelf()
			.RCast<float(*)(void*)>();
		CPlayer__GetRecentLandingMoveSpeedScale = moveScaleSite.Offset(0x4C)
			.FollowNearCallSelf()
			.RCast<float(*)(void*)>();
	}
	else
	{
		Warning(eDLL_T::SERVER, "[LUNGE-PROBE] move-scale factor site unresolved -- factors not logged\n");
	}

	// PlayerMelee_ItemPreFrame. The four literal displacements are m_nButtons
	// (0x60DC), m_afButtonReleased (0x60E4), m_queuedMeleePressTime (0x5C6C) and
	// m_queuedGrappleMeleeTime (0x5C70) -- all server-half, which is what keeps
	// this off the client-half twin. unique.
	Module_FindPattern(g_GameDll,
		"40 53 48 83 EC 70 0F 29 74 24 40 48 8B D9 E8 ? ? ? ? "
		"8B 93 DC 60 00 00 0F 57 F6 0B 93 E4 60 00 00 85 C2 75 ? "
		"0F 2F B3 6C 5C 00 00 76 ? 0F 2F B3 70 5C 00 00")
		.GetPtr(PlayerMelee_ItemPreFrame);

	if (!PlayerMelee_ItemPreFrame)
		Warning(eDLL_T::SERVER, "[MELEE-PRESS] ItemPreFrame pattern unresolved -- press events not logged\n");

	// CPlayer::PlayerMelee_SetAttackHitEntity. Pinned by m_pCurrentCommand
	// (0x6578) and m_melee.attackActive (0x6ECC), both server-half.
	// unique.
	Module_FindPattern(g_GameDll,
		"48 89 5C 24 10 57 48 83 EC 30 48 83 B9 78 65 00 00 00 48 8B FA 48 8B D9 "
		"75 ? 48 8D 0D ? ? ? ? 48 8B 5C 24 48 48 83 C4 30 5F E9 ? ? ? ? "
		"80 B9 CC 6E 00 00 00")
		.GetPtr(CPlayer__PlayerMelee_SetAttackHitEntity);

	if (!CPlayer__PlayerMelee_SetAttackHitEntity)
		Warning(eDLL_T::SERVER, "[MELEE-HIT] SetAttackHitEntity pattern unresolved -- hits not logged\n");

	// CPlayer::Lunge_SetTargetEntity (server half) -- finds the networked lunge
	// start/end offset writer. unique.
	Module_FindPattern(g_GameDll,
		"40 55 53 57 48 8D 6C 24 ? 48 81 EC ? ? ? ? 48 83 B9 ? ? ? ? ? 48 8B FA")
		.GetPtr(CPlayer__Lunge_SetTargetEntity);

	if (!CPlayer__Lunge_SetTargetEntity)
		Warning(eDLL_T::SERVER, "[LUNGE-RW] Lunge_SetTargetEntity pattern unresolved -- lever inert\n");

	// Lag-comp ring walk. The lunge setter is the caller this hook cares about;
	// other callers pass through. unique.
	Module_FindPattern(g_GameDll,
		"48 83 EC ? 48 8B 05 ? ? ? ? 48 8B 0D ? ? ? ? 66 0F 6E 40")
		.GetPtr(LungeLagCompBacktrack);

	if (!LungeLagCompBacktrack)
		Warning(eDLL_T::SERVER, "[LUNGE-RW] lag-comp ring walk pattern unresolved -- lever inert\n");

	// MeleeLungeMove, server half (reads the lunge block at +0x6EFC). unique.
	Module_FindPattern(g_GameDll,
		"48 8B C4 55 53 56 57 41 56 48 8D A8 F8 FC FF FF 48 81 EC E0 03 00 00 4C 8B 49 08 4C 8D 35")
		.GetPtr(CGameMovement__MeleeLungeMove);

	if (!CGameMovement__MeleeLungeMove)
		Warning(eDLL_T::SERVER, "[LUNGE-MOVE] MeleeLungeMove pattern unresolved -- move probe inert\n");
	else
	{
		// The first setup and sweep calls of the move; the sweep's own prologue matches both halves.
		const CMemory move(CGameMovement__MeleeLungeMove);
		const CMemory setup = move.Offset(0x627);
		const CMemory sweep = move.Offset(0x63F);
		if (setup.CheckOpCodes({ 0xE8 }) && sweep.CheckOpCodes({ 0xE8 }))
		{
			setup.FollowNearCall().GetPtr(Lunge_TraceSetup);
			sweep.FollowNearCall().GetPtr(Lunge_TraceSweep);
		}
		else
			Warning(eDLL_T::SERVER, "[CONTACT-SWEEP] trace calls unresolved -- sdk_contact_sweep off\n");
	}

	// Lag-comp start (outer, request type in r8d) and finish. The finish entry is
	// hooked by VBenchProbes, which defers to MeleeLunge_HoldLagCompFinish.
	Module_FindPattern(g_GameDll,
		"48 83 EC 58 48 C7 05 ?? ?? ?? ?? 00 00 00 00 45 8B D8 80 BA 04 61 00 00 00 4C 8B D2")
		.GetPtr(LagComp_StartOuter);
	Module_FindPattern(g_GameDll,
		"48 83 EC 48 4D 85 C9 74 0C 41 8B 41 08 89 05 ?? ?? ?? ?? EB 0A C7 05 ?? ?? ?? ?? FF FF FF FF 0F 57 C0")
		.GetPtr(LagComp_StartForTarget);
	Module_FindPattern(g_GameDll,
		"48 83 EC 38 48 89 5C 24 40 48 8B 1D ?? ?? ?? ?? 48 C7 05 ?? ?? ?? ?? FF FF FF FF 48 85 DB")
		.GetPtr(LagComp_Finish);

	if (!LagComp_StartOuter || !LagComp_StartForTarget || !LagComp_Finish)
		Warning(eDLL_T::SERVER, "[LUNGE-MOVE] lag-comp start/finish unresolved -- target collides at its live position\n");

	// Writes one entity's record for this tick. unique.
	Module_FindPattern(g_GameDll,
		"48 8B C4 53 56 57 41 57 48 83 EC 78 41 8B 48 14 49 8D B8 18 01 00 00 48 89 68 08 49 8B D8")
		.GetPtr(LagComp_WriteRecord);
	// Rewinds one entity inside a pass. unique.
	Module_FindPattern(g_GameDll,
		"40 55 56 57 41 55 41 56 48 83 EC 40 44 8B AC 24 90 00 00 00 4D 8B F1 44 89 AA D8 05 00 00")
		.GetPtr(LagComp_RewindEntity);
	if (!LagComp_WriteRecord || !LagComp_RewindEntity)
		Warning(eDLL_T::SERVER, "[CONTACT-HOLD] lag-comp record functions unresolved -- players and NPCs collide at their live position\n");

	// "squared origin change > 0.0009, else leave the entity where it is". unique.
	s_rewindThreshold = Module_FindPattern(g_GameDll,
		"F3 45 0F 59 DB F3 45 0F 59 E4 F3 41 0F 58 F3 F3 41 0F 58 F4 41 0F 2F F1 76 32");
	if (!s_rewindThreshold)
		Warning(eDLL_T::SERVER, "[CONTACT-HOLD] rewind threshold unresolved -- changes under 0.03 units are not rewound\n");

	// Network-grid origin quantizer (IsPlayer picks 1/8 or 1/32, then floors). unique.
	Module_FindPattern(g_GameDll,
		"40 53 48 83 EC 40 48 8B 01 48 8B DA 0F 29 74 24 30 0F 29 7C 24 20 FF 90 E8 02 00 00 "
		"84 C0 74 12 F3 0F 10 3D ?? ?? ?? ?? F3 0F 10 35 ?? ?? ?? ?? EB 10 F3 0F 10 3D")
		.GetPtr(Entity_WireGridOrigin);

	if (!Entity_WireGridOrigin)
		Warning(eDLL_T::SERVER, "[LUNGE-MOVE] wire-grid quantizer unresolved -- lag-comp records stay floored\n");
}

///////////////////////////////////////////////////////////////////////////////
void VMeleeLungeProbeServer::Detour(const bool bAttach) const
{
	if (CGameMovement__MeleeWalkMove)
	{
		DetourSetup(&CGameMovement__MeleeWalkMove, &Hook_MeleeWalkMove, bAttach);
	}
	else if (bAttach)
	{
		Warning(eDLL_T::SERVER, "[LUNGE-PROBE] disabled: MeleeWalkMove pattern unresolved\n");
	}

	if (PlayerMelee_ItemPreFrame)
		DetourSetup(&PlayerMelee_ItemPreFrame, &Hook_PlayerMelee_ItemPreFrame, bAttach);

	if (CPlayer__PlayerMelee_SetAttackHitEntity)
		DetourSetup(&CPlayer__PlayerMelee_SetAttackHitEntity, &Hook_PlayerMelee_SetAttackHitEntity, bAttach);

	if (CPlayer__Lunge_SetTargetEntity)
		DetourSetup(&CPlayer__Lunge_SetTargetEntity, &Hook_Lunge_SetTargetEntity, bAttach);

	if (LungeLagCompBacktrack)
		DetourSetup(&LungeLagCompBacktrack, &Hook_LungeLagCompBacktrack, bAttach);

	if (CGameMovement__MeleeLungeMove)
		DetourSetup(&CGameMovement__MeleeLungeMove, &Hook_MeleeLungeMove, bAttach);

	if (Melee_LungeTargetSearch && Melee_ConeSearch)
	{
		DetourSetup(&Melee_LungeTargetSearch, &Hook_MeleeLungeTargetSearch, bAttach);
		DetourSetup(&Melee_ConeSearch, &Hook_MeleeConeSearch, bAttach);
	}

	if (LagComp_StartOuter)
		DetourSetup(&LagComp_StartOuter, &Hook_LagCompStartOuter, bAttach);

	if (LagComp_WriteRecord && LagComp_RewindEntity)
	{
		DetourSetup(&LagComp_WriteRecord, &Hook_LagCompWriteRecord, bAttach);
		DetourSetup(&LagComp_RewindEntity, &Hook_LagCompRewindEntity, bAttach);
	}

	if (s_rewindThreshold)
		s_rewindThreshold.Patch(bAttach ? s_rewindThresholdPatched : s_rewindThresholdOrig);

	if (Entity_WireGridOrigin)
		DetourSetup(&Entity_WireGridOrigin, &Hook_Entity_WireGridOrigin, bAttach);
}
///////////////////////////////////////////////////////////////////////////////
