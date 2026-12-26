//=============================================================================//
//
// Purpose: Server-authoritative updraft. See header.
// Twelve player fields live in SDKEntityMap and ship as DT_LocalPlayerExclusive.
//
//=============================================================================//
#include "core/stdafx.h"


#include "trigger_updraft.h"
#include "skydive.h"
#include "skyward.h"
#include "jetdrive.h"
#include "player.h"
#include "baseentity.h"
#include "basecombatcharacter.h"
#include "entitylist.h"
#include "trigger_cannon.h"
#include "trigger_gravity.h"
#include "armored_leap.h"
#include "game/shared/dt_extend.h"
#include "script_error_guard.h"
#include "game/shared/edict_dirty.h"
#include "game/shared/sdk_entity_state.h"
#include "vscript/languages/squirrel_re/include/sqvm.h"
#include "game/shared/vscript_gamedll_defs.h"
#include "vscript/languages/squirrel_re/vsquirrel.h"
#include "vscript/languages/squirrel_re/include/squirrel.h"
#include <cmath>
#include <cstring>

// gpGlobals is defined in the game module; declare locally -- same pattern
// as jetdrive.cpp.
#include "game/server/game_globals.h"

//-----------------------------------------------------------------------------
// Raw layout -- movement ctx, CMoveData, player.
//-----------------------------------------------------------------------------
static constexpr ptrdiff_t UD_CTX_OFF_PLAYER   = 8;   // CPlayer*
static constexpr ptrdiff_t UD_CTX_OFF_MOVEDATA = 16;  // CMoveData*

// dedi CMoveData: origin at 292, velocity at 304 (not client 292 for vel).
static constexpr ptrdiff_t UD_MV_OFF_ORIGIN   = 292; // float[3]
static constexpr ptrdiff_t UD_MV_OFF_VELOCITY = 304; // float[3]

// m_freefallState -- dedi name for the field the wire renames to m_skydiveState.
static constexpr ptrdiff_t UD_PLAYER_OFF_FREEFALLSTATE = 0x7B60; // 0 = none
// push-away-from-top acceleration, float[3]. AirMove adds dt*this after AvoidPushaway.
static constexpr ptrdiff_t UD_PLAYER_OFF_PUSHTOP = 0x77EC;

// Phase-shift window. Server m_phaseShiftTimeStart @ 0x15B4, end @ 0x15B8. Inclusive vs movement clock.
static constexpr uintptr_t UD_PHASESHIFT_TIMESTART_OFFSET_SERVER = 0x15B4;
static constexpr uintptr_t UD_PHASESHIFT_TIMEEND_OFFSET_SERVER   = 0x15B8;

// Protected CBaseEntity members re-exported with no layout change.
class UpdraftBridge_EntityFieldAccess : public CBaseEntity
{
public:
	using CBaseEntity::m_hMoveParent;
	using CBaseEntity::m_iClassname;
};

// CBaseEntity::IsPlayer is vtable slot 93 (offset 744) -- StartTouch uses it.
// Ground truth: the slot returns `xor al,al` on CBaseEntity/CBaseTrigger and
// `mov al,1` on CPlayer.
static constexpr int UD_VTBL_SLOT_ISPLAYER = 93;

// CPlayer::m_classSettings + 16 -- the resolved settings-block pointer the
// engine's own pose-speed accessor dereferences. Null before a class is
// assigned, so it has to be checked before calling in.
static constexpr ptrdiff_t UD_PLAYER_OFF_SETTINGSBLOCK = 0x5F08;

// PlayerPose. Values read off the Squirrel constant registrar, not assumed:
// STANDING 0, CROUCHING 1, DEAD 2, OBSERVING 3.
static constexpr int UD_PLAYERPOSE_STANDING = 0;

// Raw EHANDLE dword at entity+8 (IHandleEntity).
static constexpr uint32_t  UD_INVALID_EHANDLE    = 0xFFFFFFFFu;

//-----------------------------------------------------------------------------
// ConVars.
//-----------------------------------------------------------------------------
// Boot-time read: dt_extend decides whether to append at SendTable_Init.
static ConVar bridge_updraft_wire(
	"bridge_updraft_wire", "1",
	FCVAR_RELEASE | FCVAR_GAMEDLL | FCVAR_ACCESSIBLE_FROM_THREADS,
	"Replicate the 12 updraft fields to the S21 client. Off must mean not on "
	"the wire at all -- an appended zero still ships every snapshot. "
	"Set it as a launch arg, not in-console.");

// Registers trigger_updraft as a CTriggerMultiple factory alias and drives
// the updraft touch callbacks. Off leaves the map entities dropped.
static ConVar bridge_updraft_entity(
	"bridge_updraft_entity", "1", FCVAR_RELEASE,
	"Install the trigger_updraft entity factory (CTriggerMultiple alias) and "
	"fire CodeCallback_PlayerEnter/LeaveUpdraftTrigger on touch. Off drops "
	"the map's updraft brush entities at spawn.");

static ConVar bridge_updraft_diag(
	"bridge_updraft_diag", "0", FCVAR_DEVELOPMENTONLY,
	"Log the updraft movement pass every Nth tick (0 = off). Also gates "
	"[UPDRAFT-WIRE] proxy hits and enter/leave/stage lines.");

// The S21 client suppresses gravity for BOTH of these; one gate, two terms.
static ConVar bridge_movement_gravity_gate(
	"bridge_movement_gravity_gate", "1", FCVAR_RELEASE,
	"Skip the movement pass's half-gravity while an updraft is lifting the player "
	"or a gravity lift is carrying them, as the S21 client does. Off leaves a "
	"downward bias the client never predicts, which mismatches every tick.");

static ConVar bridge_updraft_skydive_handoff(
	"bridge_updraft_skydive_handoff", "0", FCVAR_RELEASE,
	"Start a dive at the last trigger leave when the map did not ask for one. "
	"Off leaves that start to the map script.");

static ConVar bridge_updraft_airmove_slot(
	"bridge_updraft_airmove_slot", "1", FCVAR_RELEASE,
	"Apply the updraft air-move block after AvoidPushawayProps (1) instead of "
	"the launch-pass slot (0).");

static ConVar bridge_updraft_categorize_airborne(
	"bridge_updraft_categorize_airborne", "1", FCVAR_RELEASE,
	"Force CategorizePosition airborne while the player is inside an updraft.");

static ConVar bridge_updraft_anticipate_latch(
	"bridge_updraft_anticipate_latch", "1", FCVAR_RELEASE,
	"Hold the landing-anticipation pose for the whole of an updraft dive. S21 "
	"skips its anticipation predicate entirely while the dive came from an updraft; "
	"0 lets this engine's predicate clear the pose from ground proximity instead.");

static ConVar bridge_updraft_lift_callback(
	"bridge_updraft_lift_callback", "1", FCVAR_RELEASE,
	"Fire CodeCallback_OnPlayerUpdraftLift when the ride reaches its activation "
	"height, as S21 does -- the map script then gives the updraft mod and starts "
	"the dive that carries the rest of the climb. 0 leaves the bridge's own "
	"last-trigger handoff as the only author.");

static constexpr int UD_DIAG_CAP = 64;
static int s_nDiagCount = 0;
static int s_nMoveDiagTick = 0;
// Single-player carry tracking for the move diag -- deliberately not per-player;
// it exists to characterise the move pass, not to drive behaviour.
static float s_flLastVzOut = 0.0f;
static bool  s_bHaveLastVzOut = false;

// Lift callback re-entrancy -- the map script starts a whole skydive.
static thread_local bool s_bInLiftCallback = false;
// One fissure_updraft probe report per level.
static bool s_bModProbeReported = false;

bool UpdraftBridge_DiagEnabled(void)
{
	return bridge_updraft_diag.GetInt() > 0;
}

bool UpdraftBridge_SkydiveHandoffEnabled(void)
{
	return bridge_updraft_skydive_handoff.GetBool();
}

bool UpdraftBridge_AnticipateLatchEnabled(void)
{
	return bridge_updraft_anticipate_latch.GetBool();
}

bool UpdraftBridge_CategorizeAirborneEnabled(void)
{
	return bridge_updraft_categorize_airborne.GetBool();
}

int UpdraftBridge_DiagRate(void)
{
	return bridge_updraft_diag.GetInt();
}

static __int64 (*v_CGameMovement__AvoidPushawayProps)(void* pPlayer, float* pVel) = nullptr;

static thread_local void* s_pAirMoveCtx = nullptr;
static thread_local float s_flAirMoveDt = 0.0f;
static thread_local void* s_pAirMoveCtxPrev = nullptr;
static thread_local float s_flAirMoveDtPrev = 0.0f;

void UpdraftBridge_AirMoveBegin(void* pCtx, float flFrameTime)
{
	s_pAirMoveCtxPrev = s_pAirMoveCtx;
	s_flAirMoveDtPrev = s_flAirMoveDt;
	s_pAirMoveCtx = pCtx;
	s_flAirMoveDt = flFrameTime;
}

void UpdraftBridge_AirMoveEnd(void)
{
	s_pAirMoveCtx = s_pAirMoveCtxPrev;
	s_flAirMoveDt = s_flAirMoveDtPrev;
	s_pAirMoveCtxPrev = nullptr;
	s_flAirMoveDtPrev = 0.0f;
}

static bool UpdraftBridge_UseAirMoveSlot(void)
{
	return bridge_updraft_airmove_slot.GetBool() && v_CGameMovement__AvoidPushawayProps != nullptr;
}

//-----------------------------------------------------------------------------
// Entity factory anchors -- resolved in GetFun.
//-----------------------------------------------------------------------------
static void* (*v_EntityFactoryDictionary)(void) = nullptr;
static void* g_pTriggerMultipleFactory = nullptr;

// GetPoseSpeed_Normal: poseSettings[pose].speed * m_cachedMoveScale. Use the engine accessor.
static float (*v_CPlayer__GetPoseSpeed_Normal)(void* pPlayer, int pose) = nullptr;

// The move driver's half-gravity step. Runs up to three times per command, all of
// which have to be gated, which is why this is hooked instead of the effect being
// cancelled out inside the updraft pass.
static void* (*v_ApplyHalfGravity)(void* pCtx, float flFrameTime) = nullptr;

//-----------------------------------------------------------------------------
// Per-player state. No entity memory for any of the twelve fields.
//-----------------------------------------------------------------------------
static SDKEntityMap<UpdraftState> s_updraftMap(ESide::Server, "updraft.srv");

bool UpdraftBridge_IsLifting(const void* pPlayer)
{
	if (!pPlayer)
		return false;

	const UpdraftState* const pState = s_updraftMap.Find(pPlayer);
	if (!pState || pState->m_updraftStage != UPDRAFT_STAGE_LIFTING)
		return false;

	return pState->m_updraftCount > 0;
}

// Gravity gated while lifting or gravity-lift active.
static void* Hook_ApplyHalfGravity(void* pCtx, float flFrameTime)
{
	ArmoredLeap_NoteHalfGravity(pCtx, flFrameTime);

	if (pCtx && bridge_movement_gravity_gate.GetBool())
	{
		void* const pPlayer = *reinterpret_cast<void**>(
			static_cast<uint8_t*>(pCtx) + UD_CTX_OFF_PLAYER);

		const bool bUpdraft = UpdraftBridge_IsLifting(pPlayer);
		const bool bLift = !bUpdraft && TriggerGravity_IsLiftActive(pPlayer);
		const bool bSkyward = !bUpdraft && !bLift && SkywardBridge_IsActive(pPlayer);

		if (bUpdraft || bLift || bSkyward)
		{
			static int s_nGateDiag[3] = {};
			const int nWhich = bUpdraft ? 0 : (bLift ? 1 : 2);
			if (bridge_updraft_diag.GetInt() > 0 && s_nGateDiag[nWhich] < 8)
			{
				++s_nGateDiag[nWhich];
				Warning(eDLL_T::SERVER,
					"[GRAV-GATE] suppressed half-gravity #%d src=%s player=%p dt=%.4f\n",
					s_nGateDiag[nWhich], bUpdraft ? "updraft" : (bLift ? "gravitylift" : "skyward"),
					pPlayer, flFrameTime);
			}
			return nullptr;
		}
	}

	return v_ApplyHalfGravity(pCtx, flFrameTime);
}

//-----------------------------------------------------------------------------
// Wire sidecar -- seqlock. Snapshot pack runs on worker threads; the game
// thread mutates the SDKEntityMap. Same shape as JetDrive's wire.
//-----------------------------------------------------------------------------
struct UpdraftWireSlot
{
	volatile uint64_t handleKey; // 0 = free
	volatile LONG     seq;       // even = stable, odd = publish in progress
	UpdraftState      wire;
};

static UpdraftWireSlot s_updraftWireSlots[64];
static LONG s_updraftWireCursor = 0;
static volatile LONG s_updraftWireUsed = 0;

static inline uint64_t UpdraftWire_PackHandle(const SDKEntityHandle& h)
{
	return h.IsValid() ? static_cast<uint64_t>(h.Raw()) : 0;
}

static UpdraftWireSlot* UpdraftWire_FindSlot(uint64_t key)
{
	if (!key || !s_updraftWireUsed)
		return nullptr;

	for (UpdraftWireSlot& slot : s_updraftWireSlots)
	{
		if (slot.handleKey == key)
			return &slot;
	}
	return nullptr;
}

static void UpdraftWire_OnEntityDestroy(SDKEntityHandle h, void* /*pEnt*/, ESide /*side*/, void* /*userData*/)
{
	if (!h.IsValid())
		return;

	UpdraftWireSlot* const slot = UpdraftWire_FindSlot(UpdraftWire_PackHandle(h));
	if (!slot)
		return;

	InterlockedIncrement(&slot->seq);
	slot->handleKey = 0;
	InterlockedIncrement(&slot->seq);
	InterlockedDecrement(&s_updraftWireUsed);
}

static EntityDestroySubscription* const s_updraftWireDestroySub =
	SDKEntityState_SubscribeDestroy(&UpdraftWire_OnEntityDestroy, nullptr, ESide::Server);

static void UpdraftWire_Publish(void* pPlayer, const UpdraftState& s)
{
	const uint64_t key = UpdraftWire_PackHandle(SDKEntityState_GetHandle(pPlayer));
	if (!key)
		return;

	UpdraftWireSlot* slot = UpdraftWire_FindSlot(key);
	if (!slot)
	{
		for (UpdraftWireSlot& cand : s_updraftWireSlots)
		{
			if (cand.handleKey == 0)
			{
				slot = &cand;
				break;
			}
		}
		if (!slot)
			return;

		InterlockedIncrement(&s_updraftWireUsed);
		slot->handleKey = 0;
	}

	InterlockedIncrement(&slot->seq);
	slot->wire = s;
	InterlockedIncrement(&slot->seq);
	slot->handleKey = key;

	if (!bridge_updraft_diag.GetInt())
		return;

	static volatile LONG s_pubN = 0;
	const LONG n = InterlockedIncrement(&s_pubN);
	if (n <= 8)
		Warning(eDLL_T::SERVER,
			"[UPDRAFT] wire publish #%d player=%p key=0x%llX count=%d stage=%d\n",
			static_cast<int>(n), pPlayer, static_cast<unsigned long long>(key),
			s.m_updraftCount, s.m_updraftStage);
}

static void UpdraftBridge_Mirror(void* pPlayer, const UpdraftState& s)
{
	if (!pPlayer)
		return;

	UpdraftWire_Publish(pPlayer, s);
	MarkEntityEdictDirty(pPlayer);
}

bool UpdraftBridge_WireEnabled(void)
{
	return bridge_updraft_wire.GetBool();
}

bool UpdraftBridge_GetWire(const void* pPlayer, UpdraftState* pOut)
{
	if (!pPlayer || !pOut || !bridge_updraft_wire.GetBool())
		return false;

	const uint64_t key = UpdraftWire_PackHandle(SDKEntityState_GetHandle(pPlayer));
	UpdraftWireSlot* const slot = UpdraftWire_FindSlot(key);
	if (!slot)
		return false;

	for (int attempt = 0; attempt < 8; ++attempt)
	{
		const LONG before = slot->seq;
		if (before & 1)
			continue;
		const UpdraftState copy = slot->wire;
		MemoryBarrier();
		if (slot->seq == before && slot->handleKey == key)
		{
			*pOut = copy;
			return true;
		}
	}

	static volatile LONG s_tornN = 0;
	if (InterlockedIncrement(&s_tornN) <= 8)
		Warning(eDLL_T::SERVER,
			"[UPDRAFT] wire seqlock contended out on player=%p -- zeros this snapshot\n",
			pPlayer);
	return false;
}

void UpdraftBridge_Wire_LevelShutdown(void)
{
	(void)s_updraftWireDestroySub;
	InterlockedExchange(&s_updraftWireUsed, 0);
	memset(s_updraftWireSlots, 0, sizeof(s_updraftWireSlots));
	InterlockedExchange(&s_updraftWireCursor, 0);
	s_nDiagCount = 0;
	s_bHaveLastVzOut = false;
	s_bModProbeReported = false;

	// The per-player state holds up to six trigger EHANDLEs. Indices and
	// serials are reissued on the next map, so a surviving handle would either
	// dedupe away a real enter or leave m_updraftCount stuck above zero.
	s_updraftMap.Clear();
}

//-----------------------------------------------------------------------------
// Entity factory: alias trigger_updraft onto CTriggerMultiple.
// Dictionary vtable: slot0 InstallFactory, slot3 FindFactory.
//-----------------------------------------------------------------------------
void UpdraftBridge_InstallEntityFactory(void)
{
	if (!v_EntityFactoryDictionary)
	{
		static bool s_bWarned = false;
		if (!s_bWarned)
		{
			s_bWarned = true;
			Warning(eDLL_T::SERVER,
				"[UPDRAFT] EntityFactoryDictionary unresolved -- "
				"trigger_updraft factory not installed\n");
		}
		return;
	}

	void* const pDict = v_EntityFactoryDictionary();
	if (!pDict)
	{
		static bool s_bWarned = false;
		if (!s_bWarned)
		{
			s_bWarned = true;
			Warning(eDLL_T::SERVER,
				"[UPDRAFT] EntityFactoryDictionary() returned null -- "
				"trigger_updraft factory not installed\n");
		}
		return;
	}

	void** const pVtbl = *reinterpret_cast<void***>(pDict);
	if (!pVtbl)
		return;

	using PFN_FindFactory = void* (__fastcall*)(void* pDict, const char* pszName);
	using PFN_InstallFactory = void (__fastcall*)(void* pDict, void* pFactory,
		const char* pszClassName, const char* pszDebugName);

	const PFN_FindFactory pfnFind =
		reinterpret_cast<PFN_FindFactory>(pVtbl[3]);
	const PFN_InstallFactory pfnInstall =
		reinterpret_cast<PFN_InstallFactory>(pVtbl[0]);
	if (!pfnFind || !pfnInstall)
	{
		static bool s_bWarned = false;
		if (!s_bWarned)
		{
			s_bWarned = true;
			Warning(eDLL_T::SERVER,
				"[UPDRAFT] dictionary FindFactory/InstallFactory null -- "
				"trigger_updraft factory not installed\n");
		}
		return;
	}

	// Combat range dummy spawn points: a class the S3 dedi lacks, so every one was
	// dropped at map load. A spectre spawn point is the same keyvalue-only point.
	if (!pfnFind(pDict, "info_spawnpoint_combatrange_target"))
	{
		void* const pSpawnFactory = pfnFind(pDict, "info_spawnpoint_spectre");
		if (pSpawnFactory)
		{
			pfnInstall(pDict, pSpawnFactory, "info_spawnpoint_combatrange_target", "CSpawnPoint");
			Msg(eDLL_T::SERVER, "[ENTFACTORY] installed info_spawnpoint_combatrange_target -> info_spawnpoint_spectre\n");
		}
		else
			Warning(eDLL_T::SERVER, "[ENTFACTORY] info_spawnpoint_spectre factory not found -- combat range dummies have no spawn points\n");
	}

	if (!bridge_updraft_entity.GetBool())
		return;

	// Already installed -- process-lifetime dictionary entry.
	if (pfnFind(pDict, "trigger_updraft"))
		return;

	// Prefer a live lookup of trigger_multiple; fall back to the pattern ptr.
	void* pFactory = pfnFind(pDict, "trigger_multiple");
	if (!pFactory)
		pFactory = g_pTriggerMultipleFactory;
	if (!pFactory)
	{
		static bool s_bWarned = false;
		if (!s_bWarned)
		{
			s_bWarned = true;
			Warning(eDLL_T::SERVER,
				"[UPDRAFT] CTriggerMultiple factory not found -- "
				"trigger_updraft not installed\n");
		}
		return;
	}

	pfnInstall(pDict, pFactory, "trigger_updraft", "CTriggerMultiple");
	Msg(eDLL_T::SERVER,
		"[UPDRAFT] installed trigger_updraft factory alias -> CTriggerMultiple\n");
}

//-----------------------------------------------------------------------------
// Touch helpers.
//-----------------------------------------------------------------------------
static bool UpdraftBridge_IsPlayer(void* pEntity)
{
	if (!pEntity)
		return false;

	void** const pVtbl = *reinterpret_cast<void***>(pEntity);
	if (!pVtbl)
		return false;

	using PFN_IsPlayer = bool (__fastcall*)(void* pThis);
	const PFN_IsPlayer pfn =
		reinterpret_cast<PFN_IsPlayer>(pVtbl[UD_VTBL_SLOT_ISPLAYER]);
	return pfn ? pfn(pEntity) : false;
}

static bool UpdraftBridge_IsUpdraftTrigger(void* pTrigger)
{
	if (!pTrigger)
		return false;

	const auto* const pAccess =
		reinterpret_cast<const UpdraftBridge_EntityFieldAccess*>(pTrigger);
	const char* const pszClass = STRING(pAccess->m_iClassname);
	return pszClass && strcmp(pszClass, "trigger_updraft") == 0;
}

// CodeCallback_PlayerEnter/LeaveUpdraftTrigger(trigger, player). Missing
// script function is a silent no-op after one Warning (same shape as gravity
// enter-cb / jetdrive callbacks).
static void UpdraftBridge_FireTouchCallback(const char* pszName,
	void* pTrigger, void* pPlayer)
{
	if (!g_pServerScript || !pTrigger || !pPlayer)
		return;

	const HSCRIPT hFunc = g_pServerScript->FindFunction(pszName, nullptr, nullptr);
	if (!hFunc)
	{
		static bool s_bWarnedEnter = false;
		static bool s_bWarnedLeave = false;
		bool* pWarned = (pszName && strstr(pszName, "Leave"))
			? &s_bWarnedLeave : &s_bWarnedEnter;
		if (!*pWarned)
		{
			*pWarned = true;
			Warning(eDLL_T::SERVER,
				"[UPDRAFT] %s not found in server VM -- touch callback skipped\n",
				pszName ? pszName : "?");
		}
		return;
	}

	CBaseEntity* const pTrigEnt = reinterpret_cast<CBaseEntity*>(pTrigger);
	CBaseEntity* const pPlayerEnt = reinterpret_cast<CBaseEntity*>(pPlayer);
	const HSCRIPT hTrigger = pTrigEnt->GetScriptInstance();
	const HSCRIPT hPlayer = pPlayerEnt->GetScriptInstance();
	if (!hTrigger || !hPlayer)
		return;

	// Order: (trigger, player).
	ScriptVariant_t args[2];
	args[0] = hTrigger;
	args[1] = hPlayer;
	ScriptErrorGuard_s guard;
	ScriptErrorGuard_Begin(guard);
	const bool bStatusError = g_pServerScript->ExecuteFunction(hFunc, args, 2, nullptr, nullptr) == SCRIPT_ERROR;
	const bool bPendingCleared = ScriptErrorGuard_End(guard);
	if (bStatusError || bPendingCleared)
		Warning(eDLL_T::SERVER, "[UPDRAFT] %s SCRIPT_ERROR\n", pszName ? pszName : "?");
}

// CodeCallback_OnPlayerUpdraftLift(player) -- one argument. Map scripts start
// the dive here; fire only after the pass has finished writing velocity.
static void UpdraftBridge_FireLiftCallback(void* pPlayer)
{
	if (!g_pServerScript || !pPlayer)
		return;

	if (s_bInLiftCallback)
	{
		static bool s_bWarned = false;
		if (!s_bWarned)
		{
			s_bWarned = true;
			Warning(eDLL_T::SERVER,
				"[UPDRAFT] CodeCallback_OnPlayerUpdraftLift re-entered -- refused\n");
		}
		return;
	}

	const HSCRIPT hFunc = g_pServerScript->FindFunction(
		"CodeCallback_OnPlayerUpdraftLift", nullptr, nullptr);
	if (!hFunc)
	{
		static bool s_bWarned = false;
		if (!s_bWarned)
		{
			s_bWarned = true;
			Warning(eDLL_T::SERVER,
				"[UPDRAFT] CodeCallback_OnPlayerUpdraftLift not found in server VM -- "
				"lift callback skipped; last-trigger handoff remains as fallback\n");
		}
		return;
	}

	CBaseEntity* const pPlayerEnt = reinterpret_cast<CBaseEntity*>(pPlayer);
	const HSCRIPT hPlayer = pPlayerEnt->GetScriptInstance();
	if (!hPlayer)
		return;

	s_bInLiftCallback = true;
	ScriptVariant_t args[1];
	args[0] = hPlayer;
	ScriptErrorGuard_s guard;
	ScriptErrorGuard_Begin(guard);
	const bool bStatusError = g_pServerScript->ExecuteFunction(hFunc, args, 1, nullptr, nullptr) == SCRIPT_ERROR;
	const bool bPendingCleared = ScriptErrorGuard_End(guard);
	s_bInLiftCallback = false;
	if (bStatusError || bPendingCleared)
		Warning(eDLL_T::SERVER, "[UPDRAFT] CodeCallback_OnPlayerUpdraftLift SCRIPT_ERROR\n");
}

void UpdraftBridge_OnTriggerStartTouch(void* pTrigger, void* pOther)
{
	if (!bridge_updraft_entity.GetBool())
		return;
	if (!pTrigger || !pOther)
		return;
	if (!UpdraftBridge_IsUpdraftTrigger(pTrigger))
		return;
	if (!UpdraftBridge_IsPlayer(pOther))
		return;

	const uint32_t nTrigHandle = SDKEntityState_GetHandle(pTrigger).Raw();
	if (nTrigHandle == UD_INVALID_EHANDLE)
		return;

	UpdraftState& s = s_updraftMap[pOther];

	// Dedupe: already listed -> no callback, no refcount.
	for (int i = 0; i < s.m_touchingUpdraftTriggersCount
		&& i < UPDRAFT_MAX_TOUCHING_TRIGGERS; ++i)
	{
		if (s.m_touchingUpdraftTriggers[i] == nTrigHandle)
			return;
	}

	if (s.m_touchingUpdraftTriggersCount >= UPDRAFT_MAX_TOUCHING_TRIGGERS)
	{
		TriggerPass_EnsureAbsOrigin(pOther);
		const Vector3D& origin =
			reinterpret_cast<CBaseEntity*>(pOther)->Diag_AbsOrigin();
		const char* pszName = reinterpret_cast<CPlayer*>(pOther)->GetNetName();
		if (!pszName || !pszName[0])
			pszName = "?";
		Warning(eDLL_T::SERVER,
			"[UPDRAFT] Player %s at (%.1f, %.1f, %.1f) is in too many updraft "
			"triggers at once (%d)\n",
			pszName, origin.x, origin.y, origin.z, UPDRAFT_MAX_TOUCHING_TRIGGERS);
		return;
	}

	s.m_touchingUpdraftTriggers[s.m_touchingUpdraftTriggersCount++] = nTrigHandle;
	UpdraftBridge_FireTouchCallback(
		"CodeCallback_PlayerEnterUpdraftTrigger", pTrigger, pOther);
}

void UpdraftBridge_OnTriggerEndTouch(void* pTrigger, void* pOther)
{
	if (!bridge_updraft_entity.GetBool())
		return;
	if (!pTrigger || !pOther)
		return;
	if (!UpdraftBridge_IsUpdraftTrigger(pTrigger))
		return;
	if (!UpdraftBridge_IsPlayer(pOther))
		return;

	const uint32_t nTrigHandle = SDKEntityState_GetHandle(pTrigger).Raw();

	UpdraftState* const pState = s_updraftMap.Find(pOther);
	if (pState && nTrigHandle != UD_INVALID_EHANDLE)
	{
		// Swap-remove if present. Leave callback fires either way.
		for (int i = 0; i < pState->m_touchingUpdraftTriggersCount
			&& i < UPDRAFT_MAX_TOUCHING_TRIGGERS; ++i)
		{
			if (pState->m_touchingUpdraftTriggers[i] != nTrigHandle)
				continue;

			const int nLast = pState->m_touchingUpdraftTriggersCount - 1;
			pState->m_touchingUpdraftTriggers[i] =
				pState->m_touchingUpdraftTriggers[nLast];
			pState->m_touchingUpdraftTriggers[nLast] = UD_INVALID_EHANDLE;
			--pState->m_touchingUpdraftTriggersCount;
			break;
		}
	}

	// Leave is outside the enter-side dedupe -- always fire.
	UpdraftBridge_FireTouchCallback(
		"CodeCallback_PlayerLeaveUpdraftTrigger", pTrigger, pOther);
}

//-----------------------------------------------------------------------------
// Phase / parent and pose-speed helpers.
//-----------------------------------------------------------------------------
float UpdraftBridge_GetPoseSpeedNormal(const void* pPlayer)
{
	if (!pPlayer)
		return 0.0f;

	if (!v_CPlayer__GetPoseSpeed_Normal)
	{
		static bool s_bWarned = false;
		if (!s_bWarned)
		{
			s_bWarned = true;
			Warning(eDLL_T::SERVER,
				"[UPDRAFT] GetPoseSpeed_Normal unresolved -- FALLING horizontal "
				"bleed stays off (prediction will diverge horizontally)\n");
		}
		return 0.0f;
	}

	// The accessor indexes straight off this pointer with no null check.
	const void* const pSettings = *reinterpret_cast<void* const*>(
		reinterpret_cast<uintptr_t>(pPlayer) + UD_PLAYER_OFF_SETTINGSBLOCK);
	if (!pSettings)
		return 0.0f;

	const float flSpeed = v_CPlayer__GetPoseSpeed_Normal(
		const_cast<void*>(pPlayer), UD_PLAYERPOSE_STANDING);

	// A settings block mid-reload can hand back garbage; the bleed divides by
	// the horizontal magnitude, so only a finite positive target is usable.
	if (!isfinite(flSpeed) || flSpeed <= 0.0f)
		return 0.0f;

	return flSpeed;
}

bool UpdraftBridge_IsPhaseShiftedAndParented(const void* pPlayer)
{
	if (!pPlayer)
		return false;

	// Movement clock, inclusive at both ends -- same window the move driver uses.
	const float flStart = *reinterpret_cast<const float*>(
		reinterpret_cast<uintptr_t>(pPlayer) + UD_PHASESHIFT_TIMESTART_OFFSET_SERVER);
	const float flEnd = *reinterpret_cast<const float*>(
		reinterpret_cast<uintptr_t>(pPlayer) + UD_PHASESHIFT_TIMEEND_OFFSET_SERVER);
	const float flNow = TriggerPass_MovementTime();

	if (!std::isfinite(flStart) || !std::isfinite(flEnd))
		return false;
	if (!(flNow >= flStart && flNow <= flEnd))
		return false;

	// m_hMoveParent is protected on CBaseEntity -- re-export via zero-size subclass.
	const auto* const pAccess = reinterpret_cast<const UpdraftBridge_EntityFieldAccess*>(pPlayer);
	if (!pAccess->m_hMoveParent.IsValid())
		return false;

	if (!g_serverEntityList)
		return false;

	const CBaseHandle handle = CBaseHandle::UnsafeFromIndex(
		static_cast<int>(pAccess->m_hMoveParent.ToInt()));
	return g_serverEntityList->LookupEntity(handle) != nullptr;
}

//-----------------------------------------------------------------------------
// Script natives.
// params[6] = { minShake, maxShake, liftActivationHeight,
//               liftSpeed, liftAcceleration, liftExitDuration }
//-----------------------------------------------------------------------------
bool UpdraftBridge_EnterUpdraft(void* pPlayer, const float params[6])
{
	if (!pPlayer || !params)
	{
		Warning(eDLL_T::SERVER, "[UPDRAFT] EnterUpdraft rejected null player/params\n");
		return false;
	}
	if (!UpdraftBridge_IsPlayer(pPlayer))
	{
		Warning(eDLL_T::SERVER, "[UPDRAFT] EnterUpdraft rejected non-player\n");
		return false;
	}

	// Script-callable, so every parameter is attacker-controlled. The engine only
	// range-checks the last three; a NaN passes `< 0` and would reach the
	// velocity write and the wire, so it is rejected here too.
	for (int i = 0; i < 6; ++i)
	{
		if (!isfinite(params[i]))
		{
			Warning(eDLL_T::SERVER,
				"[UPDRAFT] EnterUpdraft rejected non-finite param[%d]\n", i);
			return false;
		}
	}

	// Only these three are range-checked; the heights are free-form world Z.
	if (params[3] < 0.0f)
	{
		Warning(eDLL_T::SERVER,
			"[UPDRAFT] EnterUpdraft rejected liftSpeed=%f (must be non-negative)\n",
			params[3]);
		return false;
	}
	if (params[4] < 0.0f)
	{
		Warning(eDLL_T::SERVER,
			"[UPDRAFT] EnterUpdraft rejected liftAcceleration=%f (must be non-negative)\n",
			params[4]);
		return false;
	}
	if (params[5] < 0.0f)
	{
		Warning(eDLL_T::SERVER,
			"[UPDRAFT] EnterUpdraft rejected liftExitDuration=%f (must be non-negative)\n",
			params[5]);
		return false;
	}

	UpdraftState& s = s_updraftMap[pPlayer];

	// Only the FIRST overlapping trigger writes parameters and stage.
	if (++s.m_updraftCount != 1)
	{
		UpdraftBridge_Mirror(pPlayer, s);
		return true;
	}

	s.m_updraftMinShakeActivationHeight = params[0];
	s.m_updraftMaxShakeActivationHeight = params[1];
	s.m_updraftLiftActivationHeight     = params[2];
	s.m_updraftLiftSpeed                = params[3];
	s.m_updraftLiftAcceleration         = params[4];
	s.m_updraftLiftExitDuration         = params[5];
	s.m_updraftSlowTime                 = 0.0f;

	// Re-entering while SKYDIVE does not reset to FALLING.
	if (s.m_updraftStage != UPDRAFT_STAGE_SKYDIVE)
	{
		s.m_updraftStage = UPDRAFT_STAGE_FALLING;
		// Gates Skydive_IsFromUpdraft -- a stale 1 would claim every later freefall.
		s.m_skydiveFromUpdraft = 0;
		// Enter stamps GetTimeBase, leave stamps curtime -- different clocks.
		s.m_updraftEnterTime = reinterpret_cast<CPlayer*>(pPlayer)->GetTimeBase();
	}

	if (bridge_updraft_diag.GetInt() > 0 && s_nDiagCount < UD_DIAG_CAP)
	{
		++s_nDiagCount;
		Warning(eDLL_T::SERVER,
			"[UPDRAFT] enter player=%p count=%d stage=%d actZ=%.1f speed=%.1f "
			"accel=%.1f poseSpeed=%.1f\n",
			pPlayer, s.m_updraftCount, s.m_updraftStage,
			s.m_updraftLiftActivationHeight, s.m_updraftLiftSpeed,
			s.m_updraftLiftAcceleration, UpdraftBridge_GetPoseSpeedNormal(pPlayer));
	}

	UpdraftBridge_Mirror(pPlayer, s);
	return true;
}

// Last trigger left and lift done: call Player_BeginSkydive with current velocity.
static void UpdraftBridge_BeginSkydiveHandoff(void* pPlayer, UpdraftState& s)
{
	if (!bridge_updraft_skydive_handoff.GetBool())
		return;

	// A dive already in flight is not ours to restart, and the engine asserts on it.
	if (SkydiveBridge_IsFreefalling(pPlayer))
		return;

	// The lift callback is the intended author -- the map script starts the dive at
	// the activation height and the movement step carries it from there. Reaching
	// here with no dive in flight means that never happened.
	if (bridge_updraft_lift_callback.GetBool())
	{
		static bool s_bWarned = false;
		if (!s_bWarned)
		{
			s_bWarned = true;
			Warning(eDLL_T::SERVER,
				"[UPDRAFT] no dive was running at the last trigger leave -- the map's "
				"CodeCallback_OnPlayerUpdraftLift did not start one; falling back to the "
				"bridge handoff\n");
		}
	}

	const Vector3D& vecVelocity =
		reinterpret_cast<CBaseEntity*>(pPlayer)->Diag_AbsVelocity();

	if (!SkydiveBridge_BeginFreefall(pPlayer, vecVelocity))
	{
		// Left at 1 it would suppress EndFreefallAnticipate for an unrelated dive.
		s.m_skydiveFromUpdraft = 0;
		return;
	}

	if (s.m_bFissureUpdraftMod)
		SkydiveBridge_BeginFreefallAnticipate(pPlayer);

	if (bridge_updraft_diag.GetInt() > 0 && s_nDiagCount < UD_DIAG_CAP)
	{
		++s_nDiagCount;
		Warning(eDLL_T::SERVER,
			"[UPDRAFT] skydive handoff player=%p vel=(%.1f, %.1f, %.1f) state=%d\n",
			pPlayer, vecVelocity.x, vecVelocity.y, vecVelocity.z,
			SkydiveBridge_GetFreefallState(pPlayer));
	}
}

bool UpdraftBridge_LeaveUpdraft(void* pPlayer)
{
	if (!pPlayer)
	{
		Warning(eDLL_T::SERVER, "[UPDRAFT] LeaveUpdraft rejected null player\n");
		return false;
	}
	if (!UpdraftBridge_IsPlayer(pPlayer))
	{
		Warning(eDLL_T::SERVER, "[UPDRAFT] LeaveUpdraft rejected non-player\n");
		return false;
	}

	UpdraftState* const pState = s_updraftMap.Find(pPlayer);
	if (!pState || pState->m_updraftCount == 0)
		return true;

	UpdraftState& s = *pState;
	if (--s.m_updraftCount != 0)
	{
		UpdraftBridge_Mirror(pPlayer, s);
		return true;
	}

	// Hands the ride to the skydive system here, exempting a
	// phase-shifted parented player. m_skydiveFromUpdraft is set before the
	// handoff call because the anticipate latch reads it from the first command.
	if (s.m_updraftStage == UPDRAFT_STAGE_LIFTING
		&& !UpdraftBridge_IsPhaseShiftedAndParented(pPlayer))
	{
		s.m_updraftStage = UPDRAFT_STAGE_SKYDIVE;
		s.m_skydiveFromUpdraft = 1;

		UpdraftBridge_BeginSkydiveHandoff(pPlayer, s);
	}

	// Leave stamps curtime, NOT GetTimeBase.
	s.m_updraftLeaveTime = gpGlobals ? gpGlobals->curTime : 0.0f;

	if (bridge_updraft_diag.GetInt() > 0 && s_nDiagCount < UD_DIAG_CAP)
	{
		++s_nDiagCount;
		Warning(eDLL_T::SERVER,
			"[UPDRAFT] leave player=%p stage=%d leaveT=%.3f fromUpdraft=%d\n",
			pPlayer, s.m_updraftStage, s.m_updraftLeaveTime, s.m_skydiveFromUpdraft);
	}

	UpdraftBridge_Mirror(pPlayer, s);
	return true;
}

void UpdraftBridge_OnFreefallEnded(void* pPlayer)
{
	UpdraftState* const pState = s_updraftMap.Find(pPlayer);
	if (!pState)
		return;

	bool bChanged = false;

	if (pState->m_updraftStage != UPDRAFT_STAGE_FALLING)
	{
		pState->m_updraftStage = UPDRAFT_STAGE_FALLING;
		bChanged = true;
	}

	if (pState->m_updraftSlowTime != 0.0f)
	{
		pState->m_updraftSlowTime = 0.0f;
		bChanged = true;
	}

	if (pState->m_bFissureUpdraftMod != 0)
	{
		pState->m_bFissureUpdraftMod = 0;
		bChanged = true;
	}

	if (bChanged)
		UpdraftBridge_Mirror(pPlayer, *pState);
}

bool UpdraftBridge_GetLiftParams(const void* pPlayer, float* pflSpeed, float* pflAccel)
{
	if (!pPlayer || !pflSpeed || !pflAccel)
		return false;

	const UpdraftState* const pState = s_updraftMap.Find(pPlayer);
	if (!pState)
		return false;

	const float flSpeed = pState->m_updraftLiftSpeed;
	const float flAccel = pState->m_updraftLiftAcceleration;
	if (!std::isfinite(flSpeed) || flSpeed < 0.0f
		|| !std::isfinite(flAccel) || flAccel < 0.0f)
		return false;

	*pflSpeed = flSpeed;
	*pflAccel = flAccel;
	return true;
}

void UpdraftBridge_SetSkydiveFromUpdraft(void* pPlayer, bool bFromUpdraft)
{
	if (!pPlayer)
		return;

	if (!bFromUpdraft)
	{
		UpdraftState* const pState = s_updraftMap.Find(pPlayer);
		if (!pState || pState->m_skydiveFromUpdraft == 0)
			return;

		pState->m_skydiveFromUpdraft = 0;
		UpdraftBridge_Mirror(pPlayer, *pState);
		return;
	}

	UpdraftState& s = s_updraftMap[pPlayer];
	if (s.m_skydiveFromUpdraft == 1)
		return;

	s.m_skydiveFromUpdraft = 1;
	UpdraftBridge_Mirror(pPlayer, s);
}

void UpdraftBridge_OnSkydiveStartedFromUpdraft(void* pPlayer)
{
	if (!pPlayer)
		return;

	UpdraftState& s = s_updraftMap[pPlayer];
	bool bChanged = false;

	const int nMod = SkydiveBridge_IsClassModActive(pPlayer, "fissure_updraft") ? 1 : 0;
	if (s.m_bFissureUpdraftMod != nMod)
	{
		s.m_bFissureUpdraftMod = nMod;
		bChanged = true;
	}

	if (!s_bModProbeReported)
	{
		s_bModProbeReported = true;
		if (s.m_bFissureUpdraftMod)
			Msg(eDLL_T::SERVER,
				"[UPDRAFT-MOD] fissure_updraft resolves on this server -- the descent "
				"settings the mod overrides are live\n");
		else
			Warning(eDLL_T::SERVER,
				"[UPDRAFT-MOD] fissure_updraft did NOT resolve for this player's class "
				"settings -- the two descent speed overrides are inert and the exit will "
				"plummet instead of float; the anticipation pose is still held\n");
	}

	if (bChanged)
		UpdraftBridge_Mirror(pPlayer, s);
}

bool UpdraftBridge_HasForceAnticipationMod(const void* pPlayer)
{
	if (!pPlayer)
		return false;

	const UpdraftState* const pState = s_updraftMap.Find(pPlayer);
	return pState && pState->m_bFissureUpdraftMod != 0;
}

void UpdraftBridge_SetSlowTime(void* pPlayer, float flTime)
{
	UpdraftState* const pState = s_updraftMap.Find(pPlayer);
	if (!pState)
		return;

	if (pState->m_updraftSlowTime == flTime)
		return;

	pState->m_updraftSlowTime = flTime;
	UpdraftBridge_Mirror(pPlayer, *pState);
}

void UpdraftBridge_UpdateSlowTime(void* pPlayer, float flActualUpSpeed, float flNow)
{
	UpdraftState* const pState = s_updraftMap.Find(pPlayer);
	if (!pState)
		return;

	const float flThreshold = pState->m_updraftLiftSpeed * 0.1f;
	const float flOld = pState->m_updraftSlowTime;

	// Latch the moment the realised climb rate falls below a tenth of the lift
	// speed; clear it the moment it recovers.
	if (pState->m_updraftSlowTime == 0.0f)
	{
		if (flThreshold > flActualUpSpeed)
			pState->m_updraftSlowTime = flNow;
	}
	else if (flActualUpSpeed >= flThreshold)
	{
		pState->m_updraftSlowTime = 0.0f;
	}

	if (pState->m_updraftSlowTime != flOld)
		UpdraftBridge_Mirror(pPlayer, *pState);
}

bool UpdraftBridge_IsStalled(const void* pPlayer, float flNow)
{
	if (!pPlayer)
		return false;

	const UpdraftState* const pState = s_updraftMap.Find(pPlayer);
	if (!pState || pState->m_updraftSlowTime == 0.0f)
		return false;

	// Stalled for more than two seconds.
	return (flNow - pState->m_updraftSlowTime) > 2.0f;
}

bool UpdraftBridge_IsInsideUpdraftTrigger(const void* pPlayer)
{
	if (!pPlayer)
		return false;

	const UpdraftState* const pState = s_updraftMap.Find(pPlayer);
	return pState && pState->m_updraftCount > 0;
}

bool UpdraftBridge_IsSkydiveFromUpdraft(const void* pPlayer)
{
	if (!pPlayer)
		return false;
	if (!UpdraftBridge_IsPlayer(const_cast<void*>(pPlayer)))
		return false;

	const UpdraftState* const pState = s_updraftMap.Find(pPlayer);
	if (!pState || !pState->m_skydiveFromUpdraft)
		return false;

	const int nFreefall = *reinterpret_cast<const int*>(
		static_cast<const uint8_t*>(pPlayer) + UD_PLAYER_OFF_FREEFALLSTATE);
	return nFreefall != 0;
}

bool UpdraftBridge_IsSkydivingOutUpdraftTrigger(const void* pPlayer)
{
	if (!pPlayer)
		return false;

	const UpdraftState* const pState = s_updraftMap.Find(pPlayer);
	if (!pState)
		return false;

	const int nFreefall = *reinterpret_cast<const int*>(
		static_cast<const uint8_t*>(pPlayer) + UD_PLAYER_OFF_FREEFALLSTATE);
	if (nFreefall == PLAYER_FREEFALL_STATE_NONE
		|| !pState->m_skydiveFromUpdraft
		|| pState->m_updraftStage != UPDRAFT_STAGE_SKYDIVE)
		return false;

	const float flNow = gpGlobals ? gpGlobals->curTime : 0.0f;
	return fmaxf(0.0f, flNow - pState->m_updraftLeaveTime) <= pState->m_updraftLiftExitDuration;
}

//-----------------------------------------------------------------------------
// Stage machine on a working velocity. SKYDIVE is a no-op.
//-----------------------------------------------------------------------------
static bool UpdraftBridge_RunStageBlock(void* pPlayer, UpdraftState& s,
	float* pVel, const float* pOrigin, void* pMoveData, float dt, bool bResyncOrigin)
{
	if (!pPlayer || !pVel || !pOrigin)
		return false;
	if (dt <= 0.0f || !std::isfinite(dt))
		return false;
	if (!std::isfinite(pVel[0]) || !std::isfinite(pVel[1]) || !std::isfinite(pVel[2]))
		return false;
	if (!std::isfinite(pOrigin[0]) || !std::isfinite(pOrigin[1]) || !std::isfinite(pOrigin[2]))
		return false;

	if (s.m_updraftStage == UPDRAFT_STAGE_SKYDIVE)
		return true;

	if (s.m_updraftCount <= 0)
		return false;

	if (reinterpret_cast<CBaseEntity*>(pPlayer)->Diag_LifeState() == 0
		&& UpdraftBridge_IsPhaseShiftedAndParented(pPlayer))
		return false;

	if (JetDrive_IsActive(reinterpret_cast<CPlayer*>(pPlayer)))
		return false;

	float vx = pVel[0];
	float vy = pVel[1];
	float vz = pVel[2];
	const float vzIn = vz;

	bool bDirty = false;
	bool bFireLiftCallback = false;
	const float originZ = pOrigin[2];

	if (s.m_updraftStage == UPDRAFT_STAGE_FALLING)
	{
		const float activationZ = s.m_updraftLiftActivationHeight;

		if (vz < -1.0f)
		{
			const float distanceToActivationHeight = fmaxf(1.0f, originZ - activationZ);
			const float timeToActivationHeight = distanceToActivationHeight / -vz;
			const float verticalDeceleration = (-1.0f - vz) / timeToActivationHeight;

			vz = fminf(-1.0f, vz + verticalDeceleration * dt);

			const float target = UpdraftBridge_GetPoseSpeedNormal(pPlayer);
			const float h2 = vx * vx + vy * vy;
			if (target > 0.0f && h2 > target * target)
			{
				const float h = sqrtf(h2);
				const float nx = vx / h;
				const float ny = vy / h;
				const float ns = fmaxf(target,
					h + (fminf(0.0f, target - h) / timeToActivationHeight) * dt);
				vx = ns * nx;
				vy = ns * ny;
			}
		}

		if (activationZ >= originZ)
		{
			s.m_updraftStage = UPDRAFT_STAGE_LIFTING;
			bDirty = true;
			bFireLiftCallback = true;

			if (bridge_updraft_diag.GetInt() > 0 && s_nDiagCount < UD_DIAG_CAP)
			{
				++s_nDiagCount;
				Warning(eDLL_T::SERVER,
					"[UPDRAFT] stage FALLING->LIFTING player=%p z=%.1f actZ=%.1f velZ=%.1f\n",
					pPlayer, originZ, activationZ, vz);
			}
		}
	}
	else if (s.m_updraftStage == UPDRAFT_STAGE_LIFTING)
	{
		const float liftSpeed = s.m_updraftLiftSpeed;
		if (liftSpeed > vz)
			vz = fminf(liftSpeed, vz + dt * s.m_updraftLiftAcceleration);
	}

	if (!std::isfinite(vx) || !std::isfinite(vy) || !std::isfinite(vz))
		return false;

	pVel[0] = vx;
	pVel[1] = vy;
	pVel[2] = vz;

	const int nEvery = bridge_updraft_diag.GetInt();
	const bool bActive = (s.m_updraftCount > 0
		|| s.m_updraftStage != UPDRAFT_STAGE_FALLING);

	const float flCarry = (s_bHaveLastVzOut && bActive) ? (vzIn - s_flLastVzOut) : 0.0f;
	s_flLastVzOut = vz;
	s_bHaveLastVzOut = bActive;

	if (nEvery > 0 && bActive && (++s_nMoveDiagTick % nEvery) == 0)
	{
		Warning(eDLL_T::SERVER,
			"[UPDRAFT-MOVE] stage=%d dt=%.4f vzIn=%.1f vzOut=%.1f carry=%.2f "
			"poseSpeed=%.1f originZ=%.1f activationZ=%.1f count=%d\n",
			s.m_updraftStage, dt, vzIn, vz, flCarry,
			UpdraftBridge_GetPoseSpeedNormal(pPlayer),
			pOrigin[2], s.m_updraftLiftActivationHeight, s.m_updraftCount);
	}

	if (bDirty)
		UpdraftBridge_Mirror(pPlayer, s);

	if (bFireLiftCallback && bridge_updraft_lift_callback.GetBool())
		UpdraftBridge_FireLiftCallback(pPlayer);

	if (bResyncOrigin && pMoveData && bFireLiftCallback)
	{
		TriggerPass_EnsureAbsOrigin(pPlayer);
		const Vector3D& abs = reinterpret_cast<CBaseEntity*>(pPlayer)->Diag_AbsOrigin();
		if (std::isfinite(abs.x) && std::isfinite(abs.y) && std::isfinite(abs.z))
		{
			float* const pMvOrigin = reinterpret_cast<float*>(
				static_cast<uint8_t*>(pMoveData) + UD_MV_OFF_ORIGIN);
			pMvOrigin[0] = abs.x;
			pMvOrigin[1] = abs.y;
			pMvOrigin[2] = abs.z;
		}
	}

	return true;
}

void UpdraftBridge_ApplyPass(void* pCtx)
{
	if (!pCtx || UpdraftBridge_UseAirMoveSlot())
		return;

	void* const pPlayer = *reinterpret_cast<void**>(
		static_cast<uint8_t*>(pCtx) + UD_CTX_OFF_PLAYER);
	void* const pMoveData = *reinterpret_cast<void**>(
		static_cast<uint8_t*>(pCtx) + UD_CTX_OFF_MOVEDATA);
	if (!pPlayer || !pMoveData)
		return;

	UpdraftState* const pState = s_updraftMap.Find(pPlayer);
	if (!pState)
		return;

	if (pState->m_updraftStage == UPDRAFT_STAGE_SKYDIVE)
		return;

	if (pState->m_updraftCount <= 0
		&& pState->m_updraftStage == UPDRAFT_STAGE_FALLING)
		return;

	if (pState->m_updraftCount > 0 && !bridge_updraft_categorize_airborne.GetBool())
		TriggerPass_SetGroundEntityNull(pPlayer);

	float* const pVel = reinterpret_cast<float*>(
		static_cast<uint8_t*>(pMoveData) + UD_MV_OFF_VELOCITY);
	const float* const pOrigin = reinterpret_cast<const float*>(
		static_cast<const uint8_t*>(pMoveData) + UD_MV_OFF_ORIGIN);

	UpdraftBridge_RunStageBlock(pPlayer, *pState, pVel, pOrigin, pMoveData,
		TriggerPass_FrameTime(), false);
}

static void UpdraftBridge_ApplyAirMove(void* pCtx, void* pPlayer, float* pVel, float dt)
{
	if (!UpdraftBridge_UseAirMoveSlot())
		return;
	if (!pCtx || !pPlayer || !pVel)
		return;
	if (dt <= 0.0f || !std::isfinite(dt))
		return;
	if (!std::isfinite(pVel[0]) || !std::isfinite(pVel[1]) || !std::isfinite(pVel[2]))
		return;

	UpdraftState* const pState = s_updraftMap.Find(pPlayer);
	if (!pState || pState->m_updraftCount <= 0)
		return;

	void* const pMoveData = *reinterpret_cast<void**>(
		static_cast<uint8_t*>(pCtx) + UD_CTX_OFF_MOVEDATA);
	if (!pMoveData)
		return;

	const float* const pOrigin = reinterpret_cast<const float*>(
		static_cast<const uint8_t*>(pMoveData) + UD_MV_OFF_ORIGIN);
	const float* const pPushTop = reinterpret_cast<const float*>(
		static_cast<const uint8_t*>(pPlayer) + UD_PLAYER_OFF_PUSHTOP);
	if (!std::isfinite(pPushTop[0]) || !std::isfinite(pPushTop[1]) || !std::isfinite(pPushTop[2]))
		return;

	const float p[3] = { dt * pPushTop[0], dt * pPushTop[1], dt * pPushTop[2] };
	if (!std::isfinite(p[0]) || !std::isfinite(p[1]) || !std::isfinite(p[2]))
		return;

	float w[3] = { pVel[0] + p[0], pVel[1] + p[1], pVel[2] + p[2] };
	if (!std::isfinite(w[0]) || !std::isfinite(w[1]) || !std::isfinite(w[2]))
		return;

	if (!UpdraftBridge_RunStageBlock(pPlayer, *pState, w, pOrigin, pMoveData, dt, true))
		return;

	const float out0 = w[0] - p[0];
	const float out1 = w[1] - p[1];
	const float out2 = w[2] - p[2];
	if (!std::isfinite(out0) || !std::isfinite(out1) || !std::isfinite(out2))
		return;

	pVel[0] = out0;
	pVel[1] = out1;
	pVel[2] = out2;

	static int s_nAirMoveDiag = 0;
	const int nEvery = bridge_updraft_diag.GetInt();
	if (nEvery > 0)
	{
		++s_nAirMoveDiag;
		if (s_nAirMoveDiag <= UD_DIAG_CAP || (s_nAirMoveDiag % nEvery) == 0)
			Warning(eDLL_T::SERVER,
				"[UPDRAFT-AIRMOVE] player=%p dt=%.4f w=(%.1f, %.1f, %.1f) count=%d stage=%d\n",
				pPlayer, dt, w[0], w[1], w[2], pState->m_updraftCount, pState->m_updraftStage);
	}
}

static __int64 Hook_CGameMovement_AvoidPushawayProps(void* pPlayer, float* pVel)
{
	static bool s_bFirstCall = false;
	if (!s_bFirstCall)
	{
		s_bFirstCall = true;
		Msg(eDLL_T::SERVER, "[UPDRAFT-AIRMOVE] first call player=%p vel=%p\n", pPlayer, pVel);
	}

	const __int64 nResult = v_CGameMovement__AvoidPushawayProps
		? v_CGameMovement__AvoidPushawayProps(pPlayer, pVel) : 0;

	if (s_pAirMoveCtx && pPlayer && pVel)
	{
		void* const pCtxPlayer = *reinterpret_cast<void**>(
			static_cast<uint8_t*>(s_pAirMoveCtx) + UD_CTX_OFF_PLAYER);
		if (pCtxPlayer == pPlayer)
			UpdraftBridge_ApplyAirMove(s_pAirMoveCtx, pPlayer, pVel, s_flAirMoveDt);
	}

	return nResult;
}

//-----------------------------------------------------------------------------
// Squirrel bindings -- SERVER VM only. Client already has all four natively.
//-----------------------------------------------------------------------------
static SQRESULT Script_Player_EnterUpdraft(HSQUIRRELVM v)
{
	void* pEntity = nullptr;
	if (!v_sq_getentity(v, reinterpret_cast<SQEntity*>(&pEntity)) || !pEntity)
		return SQ_ERROR;

	float params[6] = {};
	for (int i = 0; i < 6; ++i)
	{
		SQFloat fl = 0.0f;
		sq_getfloat(v, 2 + i, &fl);
		params[i] = static_cast<float>(fl);
	}

	UpdraftBridge_EnterUpdraft(pEntity, params);
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT Script_Player_LeaveUpdraft(HSQUIRRELVM v)
{
	void* pEntity = nullptr;
	if (!v_sq_getentity(v, reinterpret_cast<SQEntity*>(&pEntity)) || !pEntity)
		return SQ_ERROR;

	UpdraftBridge_LeaveUpdraft(pEntity);
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT Script_Player_IsInsideUpdraftTrigger(HSQUIRRELVM v)
{
	void* pEntity = nullptr;
	if (!v_sq_getentity(v, reinterpret_cast<SQEntity*>(&pEntity)) || !pEntity)
		return SQ_ERROR;

	sq_pushbool(v, UpdraftBridge_IsInsideUpdraftTrigger(pEntity));
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT Script_Skydive_IsFromUpdraft(HSQUIRRELVM v)
{
	void* pEntity = nullptr;
	if (!v_sq_getentity(v, reinterpret_cast<SQEntity*>(&pEntity)) || !pEntity)
		return SQ_ERROR;
	if (!UpdraftBridge_IsPlayer(pEntity))
	{
		Warning(eDLL_T::SERVER, "[UPDRAFT] Skydive_IsFromUpdraft rejected non-player\n");
		sq_pushbool(v, SQFalse);
		SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
	}

	sq_pushbool(v, UpdraftBridge_IsSkydiveFromUpdraft(pEntity));
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

void UpdraftBridge_RegisterScriptFunctions(ScriptClassDescriptor_t* playerStruct)
{
	if (!playerStruct)
		return;

	playerStruct->AddFunction(
		"Player_EnterUpdraft",
		"Script_Player_EnterUpdraft",
		"Enter an updraft: six lift parameters from script (first trigger only)",
		"void",
		"float minShakeActivationHeight, float maxShakeActivationHeight, "
		"float liftActivationHeight, float liftSpeed, float liftAcceleration, "
		"float liftExitDuration",
		false,
		Script_Player_EnterUpdraft);

	playerStruct->AddFunction(
		"Player_LeaveUpdraft",
		"Script_Player_LeaveUpdraft",
		"Leave an updraft trigger (refcount; last leave may hand off to skydive)",
		"void",
		"",
		false,
		Script_Player_LeaveUpdraft);

	playerStruct->AddFunction(
		"Player_IsInsideUpdraftTrigger",
		"Script_Player_IsInsideUpdraftTrigger",
		"True while the player is inside one or more updraft triggers",
		"bool",
		"",
		false,
		Script_Player_IsInsideUpdraftTrigger);

	playerStruct->AddFunction(
		"Skydive_IsFromUpdraft",
		"Script_Skydive_IsFromUpdraft",
		"True when the current skydive was handed off from an updraft",
		"bool",
		"",
		false,
		Script_Skydive_IsFromUpdraft);
}

//-----------------------------------------------------------------------------
// IDetour -- factory anchors + half-gravity gate.
//-----------------------------------------------------------------------------
void VTriggerUpdraftBridge::GetAdr(void) const
{
	LogFunAdr("UpdraftBridge_ApplyPass", reinterpret_cast<void*>(&UpdraftBridge_ApplyPass));
	LogFunAdr("UpdraftBridge_GetWire", reinterpret_cast<void*>(&UpdraftBridge_GetWire));
	LogFunAdr("UpdraftBridge_EnterUpdraft", reinterpret_cast<void*>(&UpdraftBridge_EnterUpdraft));
	LogFunAdr("UpdraftBridge_LeaveUpdraft", reinterpret_cast<void*>(&UpdraftBridge_LeaveUpdraft));
	LogFunAdr("CPlayer::GetPoseSpeed_Normal", reinterpret_cast<void*>(v_CPlayer__GetPoseSpeed_Normal));
	LogFunAdr("ApplyHalfGravity", reinterpret_cast<void*>(v_ApplyHalfGravity));
	LogFunAdr("CGameMovement::AvoidPushawayProps", reinterpret_cast<void*>(v_CGameMovement__AvoidPushawayProps));
	LogFunAdr("EntityFactoryDictionary", reinterpret_cast<void*>(v_EntityFactoryDictionary));
	LogVarAdr("g_pTriggerMultipleFactory", g_pTriggerMultipleFactory);
}

void VTriggerUpdraftBridge::GetFun(void) const
{
	// trigger_multiple factory-registration call site. The literal displacement
	// to the "trigger_multiple" string is what makes it unique -- do not wildcard.
	CMemory site = Module_FindPattern(g_GameDll,
		"E8 ?? ?? ?? ?? 4C 8D 0D ?? ?? ?? ?? 48 8B C8 4C 8D 05 E4 AC 83 00 "
		"48 8D 15 ?? ?? ?? ?? 4C 8B 10 41 FF 12");

	if (!site)
	{
		Warning(eDLL_T::SERVER,
			"[UPDRAFT] trigger_multiple factory-registration pattern unresolved -- "
			"trigger_updraft entity support disabled\n");
		// Still resolve the half-gravity pattern below -- factory failure must not
		// leave the gravity gate unhooked.
	}
	else
	{
		// Offset 0: call EntityFactoryDictionary().
		// FollowNearCallSelf mutates site to the callee; stash the call-site first.
		const CMemory callSite = site;
		site.FollowNearCallSelf().GetPtr(v_EntityFactoryDictionary);

		// Offset 22: lea rdx, [CTriggerMultiple factory object].
		g_pTriggerMultipleFactory = callSite.Offset(22)
			.ResolveRelativeAddress(3, 7)
			.RCast<void*>();
	}

	// GetPoseSpeed_Normal. Server +0x6134 / +0x5F08; client twin +0x2CB8 / +0x2240.
	Module_FindPattern(g_GameDll,
		"F3 0F 10 81 34 61 00 00 4C 8B C1 8B 0D ?? ?? ?? ?? 85 C9 79 2D "
		"4D 8B 80 08 5F 00 00 8B C1 0F BA F0 1F 42 8B 4C 00 04 "
		"8B 05 ?? ?? ?? ?? 49 03 C8 0F AF C2 48 03 C1 8B 0D DC 08 79 01")
		.GetPtr(v_CPlayer__GetPoseSpeed_Normal);

	if (!v_CPlayer__GetPoseSpeed_Normal)
		Warning(eDLL_T::SERVER,
			"[UPDRAFT] CPlayer::GetPoseSpeed_Normal pattern unresolved -- the "
			"FALLING horizontal bleed is disabled and predicted horizontal "
			"velocity will diverge from the client\n");

	// Half-gravity. Server +0x5B8 / +0x5F08; client twin +0x3C8 / +0x2240.
	Module_FindPattern(g_GameDll,
		"40 53 48 81 EC 80 00 00 00 48 8B 51 08 48 8B D9 0F 29 74 24 70 "
		"F3 0F 10 35 ?? ?? ?? ?? 0F 29 7C 24 60 0F 57 FF "
		"F3 0F 10 92 B8 05 00 00 0F 2E D7 44 0F 29 44 24 50 44 0F 29 4C 24 40 "
		"44 0F 29 54 24 30 44 0F 28 D1 7A 07 75 05 0F 28 CE EB 03 0F 28 CA "
		"8B 0D ?? ?? ?? ?? 48 8B 82 08 5F 00 00")
		.GetPtr(v_ApplyHalfGravity);

	if (!v_ApplyHalfGravity)
		Warning(eDLL_T::SERVER,
			"[UPDRAFT] ApplyHalfGravity pattern unresolved -- gravity is not "
			"suppressed during lift and the client will mispredict every tick "
			"of the ride\n");

	if (!v_EntityFactoryDictionary)
		Warning(eDLL_T::SERVER,
			"[UPDRAFT] EntityFactoryDictionary unresolved -- "
			"trigger_updraft entity support disabled\n");
	if (!g_pTriggerMultipleFactory)
		Warning(eDLL_T::SERVER,
			"[UPDRAFT] CTriggerMultiple factory pointer unresolved -- "
			"will try live FindFactory(\"trigger_multiple\") at install time\n");

	Module_FindPattern(g_GameDll,
		"41 56 41 57 B8 28 11 00 00 E8 ?? ?? ?? ?? 48 2B E0 48 8B 05 ?? ?? ?? ?? 4C 8B F2 "
		"44 0F 29 A4 24 A0 10 00 00 4C 8B F9 44 0F 29 AC 24 90 10 00 00 45 0F 57 ED "
		"F3 44 0F 10 60 68 48 8B 05 ?? ?? ?? ?? 44 0F 2F 68 68 0F 83 ?? ?? ?? ?? "
		"48 89 9C 24 40 11 00 00 48 8D 54 24 70 48 89 BC 24 20 11 00 00 41 0F 28 DC "
		"41 B8 00 02 00 00 4C 89 A4 24 18 11 00 00 E8 ?? ?? ?? ?? 48 8D 54 24 40 "
		"48 63 F8 49 8B CF E8 ?? ?? ?? ?? 49 8B 9F 08 5F 00 00")
		.GetPtr(v_CGameMovement__AvoidPushawayProps);

	if (!v_CGameMovement__AvoidPushawayProps)
		Warning(eDLL_T::SERVER,
			"[UPDRAFT] CGameMovement::AvoidPushawayProps pattern unresolved -- "
			"the air-move slot is off and the launch-pass slot stays in use\n");
}

void VTriggerUpdraftBridge::Detour(const bool bAttach) const
{
	if (v_ApplyHalfGravity)
		DetourSetup(&v_ApplyHalfGravity, &Hook_ApplyHalfGravity, bAttach);
	if (v_CGameMovement__AvoidPushawayProps)
		DetourSetup(&v_CGameMovement__AvoidPushawayProps, &Hook_CGameMovement_AvoidPushawayProps, bAttach);
}

