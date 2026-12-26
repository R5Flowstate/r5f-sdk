//=============================================================================//
//
// Purpose: Jump-pad parity on the dedi. The dedi launch pass is reshaped into
// the S21 launch the client predicts: per-command swept touch, air launch, one
// launch per pass, relaunch debounce, ducked vertical scale, the pad's launch
// line, and the launch state the pad scripts set (slow-mo,
// relaunch ground reset, double-jump grant) moved onto the command it happens
// on. The client half is game/client/jumppad_predict.cpp.
//
//=============================================================================//
#include "core/stdafx.h"
#include "game/server/parallel_movement.h"


#include "jumppad_parity.h"
#include "trigger_cannon.h"
#include "trigger_gravity.h"
#include "trigger_updraft.h"
#include "glide.h"
#include "slide_gate_launch.h"
#include "realm_adopt.h"
#include "entitylist.h" // g_serverEntityList
#include "slip_touch_wire.h"
#include "trigger_slip_diag.h"
#include "util_server.h"
#include "player.h"
#include "engine/enginetrace.h"
#include "engine/host_state.h"
#include "engine/server/server.h"
#include "engine/client/client.h"
#include "engine/server/snapshot_diag.h"
#include "engine/server/snapshot_send.h"
#include "public/cmodel.h"
#include "public/engine/IEngineTrace.h"
#include "baseentity.h"
#include "vscript_server_natives.h"
#include "game/shared/player_extend_sidecar.h"
#include "game/shared/edict_dirty.h"
#include "game/shared/sdk_entity_state.h"
#include "game/shared/dt_extend.h"
#include "mathlib/mathlib.h"
#include "public/tier0/memory_patch.h"
#include "vscript/languages/squirrel_re/include/sqvm.h"
#include "vscript/languages/squirrel_re/vsquirrel.h"
#include "vscript/languages/squirrel_re/include/squirrel.h"
#include <cfloat>
#include <cmath>
#include <vector>

//-----------------------------------------------------------------------------
// Raw layout -- movement ctx, player, trigger.
//-----------------------------------------------------------------------------
static constexpr ptrdiff_t JP_CTX_OFF_PLAYER = 8; // CPlayer*
static constexpr ptrdiff_t JP_CTX_OFF_MOVEDATA = 16; // CMoveData*

static constexpr ptrdiff_t JP_PLAYER_OFF_DUCKSTATE     = 26096; // int m_duckState
static constexpr ptrdiff_t JP_PLAYER_OFF_TOUCHED_TRIG  = 27096; // EHANDLE array start
static constexpr ptrdiff_t JP_PLAYER_OFF_TOUCHED_COUNT = 27160; // int64 live entry count
static constexpr ptrdiff_t JP_PLAYER_OFF_LAUNCHCOUNT   = 27172; // int m_launchCount
static constexpr ptrdiff_t JP_PLAYER_OFF_SLOWMO        = 0x67C4; // bool m_slowMoEnabled
static constexpr ptrdiff_t JP_PLAYER_OFF_HAS_JUMPED    = 0x6230; // bool m_bHasJumpedSinceTouchedGround
static constexpr ptrdiff_t JP_PLAYER_OFF_LAST_GROUNDED = 0x6214; // float m_flTimeLastTouchedGround, stamped before the move

static constexpr ptrdiff_t JP_TRIG_OFF_VERTOVERRIDE = 3364; // float m_vertOverride
static constexpr ptrdiff_t JP_TRIG_OFF_TRIGGERTYPE  = 3384; // int m_triggerType; 1 = jump pad
static constexpr ptrdiff_t JP_TRIG_OFF_LAUNCHDIR    = 3416; // float[3] m_launchDir

static constexpr ptrdiff_t JP_TRIG_OFF_RADIUS      = 3344; // float m_radius
static constexpr ptrdiff_t JP_TRIG_OFF_ABOVEHEIGHT = 3348; // float m_aboveHeight

static constexpr int JP_TOUCHED_CAP = 16;
static constexpr int JP_TRIGGER_TYPE_JUMPPAD = 1;
static constexpr int JP_TRIGGER_TYPE_GRAVITY_LIFT = 4;

// The client multiplies a ducking or ducked player's pad m_vertOverride by its
// jumppad_vert_override_ducked_scalar, which its boot cfg sets to 0.5.
static ConVar bridge_jumppad_ducked_vert_scalar(
	"bridge_jumppad_ducked_vert_scalar", "0.5", FCVAR_RELEASE,
	"Scalar applied to jump-pad m_vertOverride when the launching player is ducked. "
	"Must match the client's jumppad_vert_override_ducked_scalar.");

// Same name and default as the S21 engine's: delay from a pad launch to the double-jump grant.
static ConVar superjump_jumppad_enable_time(
	"superjump_jumppad_enable_time", "0.1", FCVAR_RELEASE,
	"Seconds after a jump pad launch before the pad's double jump is granted.");

// One restore loop for every mutation kind.
struct JumpPadMutation_t
{
	void* pEnt;
	float flVertOriginal;
	int   nTypeOriginal;
	float vDirOriginal[3];
	bool  bScaledVert;
	bool  bSuppressedType;
	bool  bWorldDir;
};

// The client takes a pad's m_launchDir as world space once SetLaunchTargetLocation
// has solved a flight time, and as pad-local otherwise; this engine always rotates
// it by the pad's angles. Same threshold as the client's test.
static constexpr float JP_SOLVED_FLIGHT_MIN = 0.001f;
static int s_nLaunchFlightTimeOff = 0;

static constexpr ptrdiff_t JP_ENT_OFF_EDICT            = 0x58; // uint16 edict index
static constexpr ptrdiff_t JP_ENT_OFF_ABS_ORIGIN       = 1104; // float[3]
static constexpr ptrdiff_t JP_ENT_OFF_ABS_ANGLES       = 1116; // QAngle, what the launch pass rotates m_launchDir by
static constexpr int       JP_VIDX_STARTTOUCH          = 129;
static constexpr int       JP_VIDX_WORLDSPACECENTER    = 168; // Vector WorldSpaceCenter() const, returned via out pointer
// Past either limit the previous command's origin is not a sweep start (teleport, idle).
static constexpr float     JP_SWEEP_MAX_DIST           = 256.0f;
static constexpr float     JP_SWEEP_MAX_AGE            = 0.5f;
// Well past any pad cylinder plus one command's sweep; farther players skip the sweep.
static constexpr float     JP_PAD_NEAR_DIST            = 1024.0f;
// Margin around a lift column (radius, base to aboveHeight) inside which the sweep runs.
static constexpr float     JP_LIFT_NEAR_MARGIN         = 512.0f;

static void* s_pfnTriggerHeavyStartTouch = nullptr;
static void* s_pfnEntityWorldSpaceCenter = nullptr; // CBaseEntity's; the pad trigger does not override it

// The launch pass's 'call <on ground or grappled>; test al, al; jz skip'. S21 launches
// a touching player in the air too, so the call is replaced with 'mov al, 1'.
static constexpr ptrdiff_t JP_PASS_OFF_GROUNDGATE = 0x45;
static uint8_t* s_pGroundGate = nullptr;
static uint8_t s_groundGateOrig[5];
static bool s_bGroundGateLifted = false;
// Rebuilt before every frame's snapshots (JumpPad_RegisterPads).
static std::vector<uint32_t> s_padHandles;
static std::vector<uint32_t> s_liftHandles;

// Slip triggers are static map volumes; cache edict + origin so the per-command
// sweep can mark a fast pass through them (the client predicts that touch).
struct JumpPadSlip_t
{
	uint16_t nEdict;
	uint32_t hEntity;
	float vOrigin[3];
};
static std::vector<JumpPadSlip_t> s_slipTouches;
static constexpr int JP_SLIP_NEAR_CAP = 32;

// Engine solid-moved pieces: the touch-link enumerator builds the mover's swept capsule
// and clips it against each trigger in the partition, exactly as the client's does.
static constexpr size_t    JP_TOUCHLINKS_SIZE      = 0x76E0;
static constexpr ptrdiff_t JP_TOUCHLINKS_OFF_RAY   = 0x1C70;
static constexpr ptrdiff_t JP_TOUCHLINKS_OFF_COUNT = 0x36CC; // uint32 hits
static constexpr ptrdiff_t JP_TOUCHLINKS_OFF_HITS  = 0x36D0; // uint16 edict[]
static constexpr uint32_t  JP_TOUCHLINKS_MAX_HITS  = 0x2000;
static constexpr uint16_t  JP_PARTITION_TRIGGERS   = 2;

static void* (*v_TouchLinks_Init)(void* pLinks, int nMoverEdict, const float* pPrevAbsOrigin) = nullptr;
static void (*v_Partition_EnumerateAlongRay)(void* pPartition, uint16_t nListMask, void** ppRay, int nFlags, void* pEnum) = nullptr;
static void* s_pServerPartition = nullptr;
static void** s_ppServerGameEnts = nullptr; // vtable +0x20 = MarkEntitiesAsTouching(edict, edict)

struct JumpPadSweep_t
{
	float vStart[3];
	float flTime;
	bool bValid;
};
static SDKEntityMap<JumpPadSweep_t> s_sweepMap(ESide::Server, "jumppad.sweep");

// Last pad whose m_airControlMoveSpeed > 0 launched this player.
static SDKEntityMap<uint32_t> s_airControlPad(ESide::Server, "jumppad.aircontrol");
static constexpr ptrdiff_t JP_MV_OFF_VELOCITY = 304;
static constexpr ptrdiff_t JP_MV_OFF_MOVEDIR2D = 120;

//-----------------------------------------------------------------------------
// Purpose: a launch off a pad with m_enableDoubleJump schedules the double-jump
// grant; the client predicts the same time from the same networked field.
//-----------------------------------------------------------------------------
static void JumpPad_ArmDoubleJump(void* pPlayer, const void* pPad)
{
	if (!gpGlobals || !TriggerCannon_GetEnableDoubleJump(pPad))
		return;

	PlayerExtend_SetF32(pPlayer, offsetof(PlayerExtendWire, m_timeShouldTryGivePlayerDoubleJump),
		gpGlobals->curTime + superjump_jumppad_enable_time.GetFloat());
	MarkEntityEdictDirty(pPlayer);
}

// Snapshot tick that first carried each pad's trigger.
static SDKEntityMap<int> s_padFirstTick(ESide::Server, "jumppad.firsttick");
// Players in flight off a pad their client had not received yet.
static SDKEntityMap<bool> s_unseenLaunch(ESide::Server, "jumppad.unseenlaunch");
static constexpr ptrdiff_t JP_PLAYER_OFF_LANDINGTYPE = 26560; // int m_landingType; 1 = jump pad
static int s_nLaunchSeenLogs = 32;

// A pad launches from the frame it is planted, a round trip before its owner's client has it.
// The command's own base snapshot decides: the client's newest ack can already cover the pad
// while commands made before it arrived are still being run.
static bool JumpPad_ClientHasPad(const void* pPlayer, void* pPad)
{
	const int nSlot = static_cast<int>(static_cast<const CBaseEntity*>(pPlayer)->GetEdict()) - 1;
	if (nSlot < 0 || nSlot >= MAX_PLAYERS)
		return true;
	const CClient* const pClient = g_pServer->GetClient(nSlot);
	if (!pClient || pClient->IsFakeClient())
		return true;

	const int* const pFirstTick = s_padFirstTick.Find(pPad);
	const CUserCmd* const pCmd = static_cast<const CPlayer*>(pPlayer)->GetCurrentUserCommand();
	const int nBase = pCmd ? pCmd->tick_count : pClient->GetDeltaTick();
	const bool bHas = pFirstTick && nBase >= *pFirstTick;
	if (s_nLaunchSeenLogs > 0)
	{
		--s_nLaunchSeenLogs;
		Warning(eDLL_T::SERVER, "[JP-SEEN] cmd=%d slot=%d client has the pad=%d: base=%d ack=%d first=%d now=%d\n",
			pCmd ? pCmd->command_number : -1, nSlot, bHas ? 1 : 0, nBase, pClient->GetDeltaTick(),
			pFirstTick ? *pFirstTick : -1, Bridge_GetWireSnapshotTick());
	}
	return bHas;
}

static void JumpPad_ArmLaunchState(void* pPlayer)
{
	if (!pPlayer || !g_serverEntityList)
		return;

	uint8_t* const pPlayerBytes = static_cast<uint8_t*>(pPlayer);
	int64_t nCount = *reinterpret_cast<int64_t*>(pPlayerBytes + JP_PLAYER_OFF_TOUCHED_COUNT);
	if (nCount < 0)
		nCount = 0;
	if (nCount > JP_TOUCHED_CAP)
		nCount = JP_TOUCHED_CAP;

	for (int i = 0; i < static_cast<int>(nCount); ++i)
	{
		const uint32_t rawHandle = *reinterpret_cast<uint32_t*>(
			pPlayerBytes + JP_PLAYER_OFF_TOUCHED_TRIG + 4 * i);
		if (rawHandle == 0xFFFFFFFFu)
			continue;

		const CBaseHandle handle = CBaseHandle::UnsafeFromIndex(static_cast<int>(rawHandle));
		void* const pEnt = g_serverEntityList->LookupEntity(handle);
		if (!pEnt)
			continue;

		const int nType = *reinterpret_cast<const int*>(
			static_cast<uint8_t*>(pEnt) + JP_TRIG_OFF_TRIGGERTYPE);
		if (nType != JP_TRIGGER_TYPE_JUMPPAD)
			continue;

		TriggerCannon_OnJumpPadLaunched(pPlayer, pEnt);
		s_unseenLaunch[pPlayer] = !JumpPad_ClientHasPad(pPlayer, pEnt);
		JumpPad_ArmDoubleJump(pPlayer, pEnt);

		// Retail's ApplyJumpPadLaunch raises the launcher air-control flag for any
		// pad carrying m_airControlMoveSpeed > 0 (the FULL-air-control pads).
		float flAirSpeed = 0.0f;
		float flAirAccel = 0.0f;
		if (TriggerCannon_GetAirControlParams(pEnt, &flAirSpeed, &flAirAccel)
			&& std::isfinite(flAirSpeed) && flAirSpeed > 0.0f)
		{
			PlayerExtend_SetI32(pPlayer, offsetof(PlayerExtendWire, m_launcherAirControlActive), 1);
			s_airControlPad[pPlayer] = SDKEntityState_GetHandle(pEnt).Raw();
			MarkEntityEdictDirty(pPlayer);
		}
	}
}

//-----------------------------------------------------------------------------
// Purpose: launcher flight slow-mo. The scripts set it from a server-only enter
// callback and clear it a frame after landing, neither of which the client can
// predict; both engines instead set it on the launch command and clear it on the
// landing command, and the scripts' calls find it already in that state.
//-----------------------------------------------------------------------------
static void JumpPad_SetSlowMo(void* pPlayer, const bool bEnabled)
{
	uint8_t* const pField = static_cast<uint8_t*>(pPlayer) + JP_PLAYER_OFF_SLOWMO;
	if ((*pField != 0) == bEnabled)
		return;

	*pField = bEnabled ? 1 : 0;
	MarkEntityEdictDirty(pPlayer);
}

void JumpPad_OnLauncherLaunched(void* pPlayer)
{
	if (pPlayer)
		JumpPad_SetSlowMo(pPlayer, true);
}

// The S21 launch writes m_jumpPadDebounceExpireTime = now + this, so the previous
// launch's time is the old value minus it.
static constexpr float JP_LAUNCH_DEBOUNCE_WINDOW = 1.0f;
// Covers the float error of (now + window) - window; a pad flight cannot land this soon.
static constexpr float JP_RELAUNCH_GROUND_EPS = 0.01f;

// The entry, not a trampoline: a call passes through its detours as the script's does.
static void (*v_Player_TouchGround)(void* pPlayer) = nullptr;

//-----------------------------------------------------------------------------
// Purpose: a pad launch ends the previous flight's double-jump thread, whose end
// calls the server-only player.TouchGround() in mid-air. Run that reset on every
// launch that follows the previous one without a ground touch in between, the
// test the client makes from the same two predicted fields.
//-----------------------------------------------------------------------------
static void JumpPad_ResetAirStateOnRelaunch(void* pPlayer, const float flDebounceBefore, const float flLastGrounded)
{
	if (!v_Player_TouchGround || !(flDebounceBefore > 0.0f))
		return;

	if (flLastGrounded > flDebounceBefore - JP_LAUNCH_DEBOUNCE_WINDOW + JP_RELAUNCH_GROUND_EPS)
		return;

	v_Player_TouchGround(pPlayer);
	MarkEntityEdictDirty(pPlayer);
}

// Replicated pad fields go back before anything else reads them.
static void JumpPad_RestoreMutations(const JumpPadMutation_t* pMut, const int nMut)
{
	for (int i = 0; i < nMut; ++i)
	{
		uint8_t* const pEntBytes = static_cast<uint8_t*>(pMut[i].pEnt);
		if (pMut[i].bScaledVert)
			*reinterpret_cast<float*>(pEntBytes + JP_TRIG_OFF_VERTOVERRIDE) = pMut[i].flVertOriginal;
		if (pMut[i].bSuppressedType)
			*reinterpret_cast<int*>(pEntBytes + JP_TRIG_OFF_TRIGGERTYPE) = pMut[i].nTypeOriginal;
		if (pMut[i].bWorldDir)
		{
			float* const pDir = reinterpret_cast<float*>(pEntBytes + JP_TRIG_OFF_LAUNCHDIR);
			pDir[0] = pMut[i].vDirOriginal[0];
			pDir[1] = pMut[i].vDirOriginal[1];
			pDir[2] = pMut[i].vDirOriginal[2];
		}
	}
}

//-----------------------------------------------------------------------------
// Purpose: a pad whose launch was solved to a landing point keeps its direction
// in world space. Pre-rotate it by the inverse of the pad's angles for this pass
// so the engine's own rotation lands on the solved direction.
//-----------------------------------------------------------------------------
static bool JumpPad_PrepareWorldDir(void* pEnt, JumpPadMutation_t* pMut)
{
	if (s_nLaunchFlightTimeOff == 0)
	{
		const int nOff = DTExtend_GetOffset("DT_TriggerCylinderHeavy", "m_launchFlightTime");
		s_nLaunchFlightTimeOff = nOff > 0 ? nOff : -1;
		if (nOff <= 0)
			Warning(eDLL_T::SERVER, "[JUMPPAD] m_launchFlightTime offset unresolved -- "
				"target-solved pads launch along the pad-rotated direction\n");
	}
	if (s_nLaunchFlightTimeOff <= 0)
		return false;

	uint8_t* const pEntBytes = static_cast<uint8_t*>(pEnt);
	const float flFlight = *reinterpret_cast<const float*>(pEntBytes + s_nLaunchFlightTimeOff);
	if (!std::isfinite(flFlight) || flFlight <= JP_SOLVED_FLIGHT_MIN)
		return false;

	float* const pDir = reinterpret_cast<float*>(pEntBytes + JP_TRIG_OFF_LAUNCHDIR);
	if (!std::isfinite(pDir[0]) || !std::isfinite(pDir[1]) || !std::isfinite(pDir[2]))
		return false;

	// The engine refreshes the abs transform before it rotates; match the angles it will read.
	TriggerPass_EnsureAbsOrigin(pEnt);
	const float* const pAbsAngles = reinterpret_cast<const float*>(pEntBytes + JP_ENT_OFF_ABS_ANGLES);
	const QAngle angles(pAbsAngles[0], pAbsAngles[1], pAbsAngles[2]);
	matrix3x4_t mat;
	AngleMatrix(angles, mat);

	const Vector3D vWorld(pDir[0], pDir[1], pDir[2]);
	Vector3D vLocal;
	VectorIRotate(vWorld, mat, vLocal);
	if (!std::isfinite(vLocal.x) || !std::isfinite(vLocal.y) || !std::isfinite(vLocal.z))
		return false;

	pMut->pEnt = pEnt;
	pMut->flVertOriginal = 0.0f;
	pMut->nTypeOriginal = 0;
	pMut->vDirOriginal[0] = pDir[0];
	pMut->vDirOriginal[1] = pDir[1];
	pMut->vDirOriginal[2] = pDir[2];
	pMut->bScaledVert = false;
	pMut->bSuppressedType = false;
	pMut->bWorldDir = true;

	pDir[0] = vLocal.x;
	pDir[1] = vLocal.y;
	pDir[2] = vLocal.z;
	return true;
}

static int64_t JumpPad_OrigAndArm(void* pCtx, void* pPlayer,
	const JumpPadMutation_t* pMut = nullptr, const int nMut = 0)
{
	if (!pPlayer)
	{
		const int64_t nResult = JumpPad__ApplyLaunchPass(pCtx);
		JumpPad_RestoreMutations(pMut, nMut);
		return nResult;
	}

	uint8_t* const pPlayerBytes = static_cast<uint8_t*>(pPlayer);
	const int nBefore = *reinterpret_cast<int*>(pPlayerBytes + JP_PLAYER_OFF_LAUNCHCOUNT);
	const float flDebounceBefore = PlayerExtend_GetF32(pPlayer, offsetof(PlayerExtendWire, m_jumpPadDebounceExpireTime));
	const float flLastGrounded = *reinterpret_cast<const float*>(pPlayerBytes + JP_PLAYER_OFF_LAST_GROUNDED);

	const int64_t nResult = JumpPad__ApplyLaunchPass(pCtx);
	JumpPad_RestoreMutations(pMut, nMut);

	if (*reinterpret_cast<int*>(pPlayerBytes + JP_PLAYER_OFF_LAUNCHCOUNT) > nBefore)
	{
		JumpPad_ResetAirStateOnRelaunch(pPlayer, flDebounceBefore, flLastGrounded);
		// The S21 launch counts as a jump, so the air jump that follows is a
		// double jump rather than a grace-period ground jump.
		*reinterpret_cast<uint8_t*>(pPlayerBytes + JP_PLAYER_OFF_HAS_JUMPED) = 1;
		Glide_StopOnLaunch(pPlayer);
		JumpPad_OnLauncherLaunched(pPlayer);
		JumpPad_ArmLaunchState(pPlayer);
	}

	return nResult;
}

static void* JumpPad_Resolve(const uint32_t rawHandle)
{
	if (rawHandle == 0xFFFFFFFFu || !g_serverEntityList)
		return nullptr;
	return g_serverEntityList->LookupEntity(CBaseHandle::UnsafeFromIndex(static_cast<int>(rawHandle)));
}

// Jump pads and slide gates: predicted launchers that get the per-command touch, wire grid and live tick.
static bool JumpPad_IsPad(const void* pEnt)
{
	const void* const* const vtbl = *reinterpret_cast<const void* const* const*>(pEnt);
	if (!vtbl || vtbl[JP_VIDX_STARTTOUCH] != s_pfnTriggerHeavyStartTouch)
		return false;
	const int nType = *reinterpret_cast<const int*>(static_cast<const uint8_t*>(pEnt) + JP_TRIG_OFF_TRIGGERTYPE);
	return nType == JP_TRIGGER_TYPE_JUMPPAD || nType == TRIGGER_TYPE_SLIDE_GATE;
}

static bool JumpPad_IsLift(const void* pEnt)
{
	const void* const* const vtbl = *reinterpret_cast<const void* const* const*>(pEnt);
	if (!vtbl || vtbl[JP_VIDX_STARTTOUCH] != s_pfnTriggerHeavyStartTouch)
		return false;
	return *reinterpret_cast<const int*>(static_cast<const uint8_t*>(pEnt) + JP_TRIG_OFF_TRIGGERTYPE) == JP_TRIGGER_TYPE_GRAVITY_LIFT;
}

//-----------------------------------------------------------------------------
// Purpose: the client places a pad from wire origins, which carry 1/32-unit
// precision; a pad between grid points sits up to 1/32 unit apart on the two
// sides, enough for a slow (crouched) approach to touch it a command apart.
// Put the pad prop and its trigger on the grid so both test the same cylinder.
//-----------------------------------------------------------------------------
class CJumpPadAccess : public CBaseEntity
{
public:
	using CBaseEntity::m_hMoveParent;
	using CBaseEntity::m_hOwnerEntity;
};

static constexpr float JP_WIRE_COORD_STEPS = 32.0f; // COORD_MP fractional resolution

static bool JumpPad_OnWireGrid(const Vector3D& v)
{
	for (int i = 0; i < 3; ++i)
	{
		const float flScaled = v[i] * JP_WIRE_COORD_STEPS;
		if (flScaled != std::round(flScaled))
			return false;
	}
	return true;
}

static void JumpPad_SnapEntityToWireGrid(CBaseEntity* pEnt)
{
	const Vector3D& v = pEnt->Diag_AbsOrigin();
	if (JumpPad_OnWireGrid(v))
		return;
	const float snapped[3] =
	{
		std::round(v[0] * JP_WIRE_COORD_STEPS) / JP_WIRE_COORD_STEPS,
		std::round(v[1] * JP_WIRE_COORD_STEPS) / JP_WIRE_COORD_STEPS,
		std::round(v[2] * JP_WIRE_COORD_STEPS) / JP_WIRE_COORD_STEPS,
	};
	ServerNatives_SetAbsOrigin(pEnt, snapped);
}

static void JumpPad_SnapPadToWireGrid(void* pTrigger)
{
	if (!ServerNatives_SetAbsOriginResolved())
		return;

	CBaseEntity* const pTrig = static_cast<CBaseEntity*>(pTrigger);
	CBaseEntity* pPad = nullptr;
	if (pTrig->Diag_HasMoveParent())
	{
		const uint32_t hParent = static_cast<uint32_t>(static_cast<CJumpPadAccess*>(pTrig)->m_hMoveParent.ToInt());
		pPad = static_cast<CBaseEntity*>(JumpPad_Resolve(hParent));
		// A pad riding a mover keeps its own origin; snapping it would fight the mover.
		if (!pPad || pPad->Diag_HasMoveParent())
			return;
	}

	if (pPad)
		JumpPad_SnapEntityToWireGrid(pPad);
	JumpPad_SnapEntityToWireGrid(pTrig);
}

//-----------------------------------------------------------------------------
// Purpose: runs just before each frame's snapshots, so a pad created this frame
// leaves in its first snapshot already on the wire grid.
//-----------------------------------------------------------------------------

// Ticks left to rescan the whole entity list after a trigger-cylinder spawn; the
// spawning script may set the pad trigger type a moment after DispatchSpawn.
static constexpr float JP_RESCAN_SECONDS = 1.0f;
static int s_nPadRescanTicks = 0;
static bool s_bPadRescanAll = true;

void JumpPad_OnEntitySpawned(void* pEnt)
{
	if (!pEnt || !s_pfnTriggerHeavyStartTouch)
		return;
	const void* const* const vtbl = *reinterpret_cast<const void* const* const*>(pEnt);
	if (vtbl && vtbl[JP_VIDX_STARTTOUCH] == s_pfnTriggerHeavyStartTouch)
		s_bPadRescanAll = true;
}

static void JumpPad_RegisterPads(void)
{
	if (!g_serverEntityList || !gpGlobals || !s_pfnTriggerHeavyStartTouch)
		return;

	if (s_bPadRescanAll)
	{
		s_bPadRescanAll = false;
		s_nPadRescanTicks = Max(1, static_cast<int>(JP_RESCAN_SECONDS / gpGlobals->tickInterval));
	}

	// A full pass over a big map's entity list every tick is the cost being avoided:
	// between pad spawns only the pads already found are serviced.
	if (s_nPadRescanTicks > 0)
	{
		--s_nPadRescanTicks;
		s_padHandles.clear();
		s_liftHandles.clear();
		s_slipTouches.clear();
		for (const CEntInfo* pInfo = g_serverEntityList->FirstEntInfo(); pInfo; pInfo = pInfo->m_pNext)
		{
			void* const pEnt = pInfo->m_pEntity;
			if (!pEnt)
				continue;

			if (SlipTouchWire_IsSlipTriggerEntity(pEnt))
			{
				JumpPadSlip_t slip;
				slip.nEdict = *reinterpret_cast<const uint16_t*>(static_cast<uint8_t*>(pEnt) + JP_ENT_OFF_EDICT);
				slip.hEntity = SDKEntityState_GetHandle(pEnt).Raw();
				TriggerPass_EnsureAbsOrigin(pEnt);
				const float* const pSlipOrigin = reinterpret_cast<const float*>(
					static_cast<uint8_t*>(pEnt) + JP_ENT_OFF_ABS_ORIGIN);
				slip.vOrigin[0] = pSlipOrigin[0];
				slip.vOrigin[1] = pSlipOrigin[1];
				slip.vOrigin[2] = pSlipOrigin[2];
				s_slipTouches.push_back(slip);
				continue;
			}

			if (JumpPad_IsLift(pEnt))
			{
				s_liftHandles.push_back(SDKEntityState_GetHandle(pEnt).Raw());
				continue;
			}
			if (!JumpPad_IsPad(pEnt))
				continue;

			s_padHandles.push_back(SDKEntityState_GetHandle(pEnt).Raw());
			if (!s_padFirstTick.Find(pEnt))
				s_padFirstTick[pEnt] = Bridge_GetWireSnapshotTick();
			JumpPad_SnapPadToWireGrid(pEnt);
		}
		if (s_nPadRescanTicks == 0)
		{
			Msg(eDLL_T::SERVER, "[JP-PARITY] rescan done pads=%zu lifts=%zu slips=%zu\n",
				s_padHandles.size(), s_liftHandles.size(), s_slipTouches.size());
		}
		return;
	}

	size_t nKept = 0;
	for (const uint32_t hPad : s_padHandles)
	{
		void* const pEnt = JumpPad_Resolve(hPad);
		if (!pEnt || !JumpPad_IsPad(pEnt))
			continue;
		s_padHandles[nKept++] = hPad;
		JumpPad_SnapPadToWireGrid(pEnt);
	}
	s_padHandles.resize(nKept);
}

// Solid, window, grate, physics clip, moveable, monster.
static constexpr unsigned int JP_LAUNCH_LINE_MASK = 0x200420B;
static constexpr unsigned int JP_SLIDE_GATE_LINE_MASK = 0x200400B;
static constexpr int JP_TRACE_DETAIL_HIGH = 2;

static Vector3D JumpPad_WorldSpaceCenter(void* pEnt)
{
	using WorldSpaceCenterFn_t = Vector3D* (__fastcall*)(void*, Vector3D*);
	Vector3D vCenter;
	(*reinterpret_cast<WorldSpaceCenterFn_t* const*>(pEnt))[JP_VIDX_WORLDSPACECENTER](pEnt, &vCenter);
	return vCenter;
}

//-----------------------------------------------------------------------------
// Purpose: the client's launch first traces world and static props from the
// pad (its owner prop's center, else the trigger origin) to the player's center
// and launches only on a clear line. Run the same trace before the dedi's.
//-----------------------------------------------------------------------------
static bool JumpPad_LaunchLineClear(void* pPlayer, void* pPad)
{
	if (!g_pEngineTraceServer || !s_pfnEntityWorldSpaceCenter)
		return true;

	if ((*reinterpret_cast<void* const* const*>(pPad))[JP_VIDX_WORLDSPACECENTER] != s_pfnEntityWorldSpaceCenter)
	{
		static bool s_bWarned = false;
		if (!s_bWarned)
		{
			s_bWarned = true;
			Warning(eDLL_T::SERVER, "[JP-PARITY] WorldSpaceCenter vtable slot mismatch -- pad launch line test "
				"disabled; launches through walls the client refuses mispredict\n");
		}
		return true;
	}

	Vector3D vStart;
	void* const pOwner = JumpPad_Resolve(static_cast<uint32_t>(static_cast<CJumpPadAccess*>(pPad)->m_hOwnerEntity.ToInt()));
	if (pOwner)
		vStart = JumpPad_WorldSpaceCenter(pOwner);
	else
	{
		TriggerPass_EnsureAbsOrigin(pPad);
		vStart = static_cast<CBaseEntity*>(pPad)->Diag_AbsOrigin();
	}
	const Vector3D vEnd = JumpPad_WorldSpaceCenter(pPlayer);

	Ray_t ray(vStart, vEnd);
	ray.m_nDetailLevel = JP_TRACE_DETAIL_HIGH;
	trace_t tr;
	g_pEngineTraceServer->TraceRay(ray, JP_LAUNCH_LINE_MASK, &tr);
	return tr.fraction >= 1.0f;
}

static inline uint16_t JumpPad_Edict(const void* pEnt)
{
	return *reinterpret_cast<const uint16_t*>(static_cast<const uint8_t*>(pEnt) + JP_ENT_OFF_EDICT);
}

static constexpr ptrdiff_t JP_ENT_OFF_UP_X = 1032; // matrix3x4 third column
static constexpr ptrdiff_t JP_ENT_OFF_UP_Y = 1048;
static constexpr ptrdiff_t JP_ENT_OFF_UP_Z = 1064;

// Inside the lift column (radius around the up axis, base to aboveHeight) plus a margin.
static bool JumpPad_NearLift(void* pLift, const float* pOrigin)
{
	TriggerPass_EnsureAbsOrigin(pLift);
	const uint8_t* const p = static_cast<const uint8_t*>(pLift);
	const float* const pBase = reinterpret_cast<const float*>(p + JP_ENT_OFF_ABS_ORIGIN);
	const float up[3] = {
		*reinterpret_cast<const float*>(p + JP_ENT_OFF_UP_X),
		*reinterpret_cast<const float*>(p + JP_ENT_OFF_UP_Y),
		*reinterpret_cast<const float*>(p + JP_ENT_OFF_UP_Z) };
	const float flRadius = *reinterpret_cast<const float*>(p + JP_TRIG_OFF_RADIUS);
	const float flAbove = *reinterpret_cast<const float*>(p + JP_TRIG_OFF_ABOVEHEIGHT);
	if (!std::isfinite(flRadius) || !std::isfinite(flAbove))
		return false;

	const float d[3] = { pOrigin[0] - pBase[0], pOrigin[1] - pBase[1], pOrigin[2] - pBase[2] };
	const float h = d[0] * up[0] + d[1] * up[1] + d[2] * up[2];
	if (h < -JP_LIFT_NEAR_MARGIN || h > flAbove + JP_LIFT_NEAR_MARGIN)
		return false;
	const float r[3] = { d[0] - up[0] * h, d[1] - up[1] * h, d[2] - up[2] * h };
	const float flReach = flRadius + JP_LIFT_NEAR_MARGIN;
	return r[0] * r[0] + r[1] * r[1] + r[2] * r[2] <= flReach * flReach;
}

static bool JumpPad_PlayerTouches(const void* pPlayer, const uint32_t hTrigger)
{
	const uint8_t* const p = static_cast<const uint8_t*>(pPlayer);
	int64_t nCount = *reinterpret_cast<const int64_t*>(p + JP_PLAYER_OFF_TOUCHED_COUNT);
	if (nCount > JP_TOUCHED_CAP)
		nCount = JP_TOUCHED_CAP;
	for (int i = 0; i < static_cast<int>(nCount); ++i)
	{
		if (*reinterpret_cast<const uint32_t*>(p + JP_PLAYER_OFF_TOUCHED_TRIG + 4 * i) == hTrigger)
			return true;
	}
	return false;
}

static int s_nLiftSweepLogs = 0;
static constexpr int JP_LIFT_SWEEP_LOG_CAP = 32;
static float s_flSlipLogTime = -10.0f;
static float s_flSlipLinkLogTime = -10.0f;

//-----------------------------------------------------------------------------
// Purpose: the client touches triggers after every command by sweeping the
// player's capsule from the command's start origin to its end. The dedi only
// touches from a once-per-frame player think with a static capsule, so a pad
// was entered up to a frame late, or missed when the sweep crossed it. Run the
// engine's own sweep for the previous command here, ahead of this command's
// launch pass (the client runs its pass right after the same touch). Jump pads
// it hits are linked; gravity lifts follow the sweep both ways, since the lift
// pass reads leaving the column as the eject. Every other trigger keeps its
// frame touch.
//-----------------------------------------------------------------------------
static void JumpPad_CmdTouch(void* pPlayer)
{
	if (!v_TouchLinks_Init || !g_serverEntityList || !gpGlobals)
		return;

	TriggerPass_EnsureAbsOrigin(pPlayer);
	const float* const pOrigin = reinterpret_cast<const float*>(static_cast<uint8_t*>(pPlayer) + JP_ENT_OFF_ABS_ORIGIN);
	const float flNow = gpGlobals->curTime;

	JumpPadSweep_t& st = s_sweepMap[pPlayer];
	const float* pStart = nullptr;
	if (st.bValid && flNow >= st.flTime && flNow - st.flTime <= JP_SWEEP_MAX_AGE)
	{
		const float dx = pOrigin[0] - st.vStart[0];
		const float dy = pOrigin[1] - st.vStart[1];
		const float dz = pOrigin[2] - st.vStart[2];
		if (dx * dx + dy * dy + dz * dz <= JP_SWEEP_MAX_DIST * JP_SWEEP_MAX_DIST)
			pStart = st.vStart;
	}

	float vSweepStart[3];
	if (pStart)
		memcpy(vSweepStart, pStart, sizeof(vSweepStart));

	memcpy(st.vStart, pOrigin, sizeof(st.vStart));
	st.flTime = flNow;
	st.bValid = true;

	bool bNearPad = false;
	for (const uint32_t hPad : s_padHandles)
	{
		void* const pPad = JumpPad_Resolve(hPad);
		if (!pPad)
			continue;
		const float* const pPadOrigin = reinterpret_cast<const float*>(static_cast<uint8_t*>(pPad) + JP_ENT_OFF_ABS_ORIGIN);
		const float dx = pOrigin[0] - pPadOrigin[0];
		const float dy = pOrigin[1] - pPadOrigin[1];
		const float dz = pOrigin[2] - pPadOrigin[2];
		if (dx * dx + dy * dy + dz * dz <= JP_PAD_NEAR_DIST * JP_PAD_NEAR_DIST)
		{
			bNearPad = true;
			break;
		}
	}

	bool bNearLift = false;
	for (const uint32_t hLift : s_liftHandles)
	{
		void* const pLift = JumpPad_Resolve(hLift);
		if (pLift && (JumpPad_PlayerTouches(pPlayer, hLift) || JumpPad_NearLift(pLift, pOrigin)))
		{
			bNearLift = true;
			break;
		}
	}

	int vNearSlipIdx[JP_SLIP_NEAR_CAP];
	int nNearSlips = 0;
	// Slip volumes only need the swept touch on a fast airborne pass; a grounded
	// player is covered by the engine's frame touch.
	if (!(reinterpret_cast<CBaseEntity*>(pPlayer)->GetFlags() & FL_ONGROUND))
	{
		for (int i = 0; i < static_cast<int>(s_slipTouches.size()); ++i)
		{
			if (nNearSlips >= JP_SLIP_NEAR_CAP)
				break;
			const JumpPadSlip_t& slip = s_slipTouches[i];
			const float dx = pOrigin[0] - slip.vOrigin[0];
			const float dy = pOrigin[1] - slip.vOrigin[1];
			const float dz = pOrigin[2] - slip.vOrigin[2];
			if (dx * dx + dy * dy + dz * dz <= JP_PAD_NEAR_DIST * JP_PAD_NEAR_DIST)
				vNearSlipIdx[nNearSlips++] = i;
		}
	}
	const bool bNearSlip = nNearSlips > 0;

	if (!bNearPad && !bNearLift && !bNearSlip)
		return;

	const uint16_t nPlayerEdict = JumpPad_Edict(pPlayer);
	if (nPlayerEdict == 0xFFFF)
		return;

	alignas(16) uint8_t links[JP_TOUCHLINKS_SIZE];
	v_TouchLinks_Init(links, nPlayerEdict, pStart ? vSweepStart : nullptr);
	void* pRay = links + JP_TOUCHLINKS_OFF_RAY;
	v_Partition_EnumerateAlongRay(s_pServerPartition, JP_PARTITION_TRIGGERS, &pRay, 0, links);

	uint32_t nHits = *reinterpret_cast<const uint32_t*>(links + JP_TOUCHLINKS_OFF_COUNT);
	if (nHits > JP_TOUCHLINKS_MAX_HITS)
		nHits = JP_TOUCHLINKS_MAX_HITS;
	const uint16_t* const pHits = reinterpret_cast<const uint16_t*>(links + JP_TOUCHLINKS_OFF_HITS);

	void* const pEnts = *s_ppServerGameEnts;
	if (!pEnts)
		return;
	using MarkTouchingFn_t = void(__fastcall*)(void*, int, int);
	const MarkTouchingFn_t fnMarkTouching = reinterpret_cast<MarkTouchingFn_t>((*reinterpret_cast<void***>(pEnts))[4]);

	for (const uint32_t hPad : s_padHandles)
	{
		void* const pPad = JumpPad_Resolve(hPad);
		if (!pPad || !JumpPad_IsPad(pPad))
			continue;

		const uint16_t nPadEdict = JumpPad_Edict(pPad);
		bool bHit = false;
		for (uint32_t i = 0; i < nHits && !bHit; ++i)
			bHit = pHits[i] == nPadEdict;
		if (bHit)
			fnMarkTouching(pEnts, nPadEdict, nPlayerEdict);
	}

	if (bNearSlip)
	{
		if (gpGlobals->curTime - s_flSlipLogTime >= 1.0f)
		{
			s_flSlipLogTime = gpGlobals->curTime;
			Msg(eDLL_T::SERVER, "[SLIP-SWEEP] near=%d hits=%u t=%.3f\n",
				nNearSlips, nHits, gpGlobals->curTime);
		}

		for (int s = 0; s < nNearSlips; ++s)
		{
			// Resolve first: a recycled edict in the cache must never be marked.
			void* const pSlip = JumpPad_Resolve(s_slipTouches[vNearSlipIdx[s]].hEntity);
			if (!pSlip || !SlipTouchWire_IsSlipTriggerEntity(pSlip))
				continue;

			const uint16_t nSlipEdict = JumpPad_Edict(pSlip);
			bool bHit = false;
			for (uint32_t i = 0; i < nHits && !bHit; ++i)
				bHit = pHits[i] == nSlipEdict;
			if (!bHit)
				continue;

			fnMarkTouching(pEnts, nSlipEdict, nPlayerEdict);

			// MarkTouching only flags the link; the slip array is filled by StartTouch,
			// which would otherwise dispatch after the fast pass has left the volume.
			TriggerSlip_StartTouchNow(pSlip, pPlayer);

			if (gpGlobals->curTime - s_flSlipLinkLogTime >= 1.0f)
			{
				s_flSlipLinkLogTime = gpGlobals->curTime;
				Msg(eDLL_T::SERVER, "[SLIP-SWEEP] link edict=%d t=%.3f\n",
					static_cast<int>(nSlipEdict), gpGlobals->curTime);
			}
		}
	}

	if (!bNearLift)
		return;

	// StartTouch and EndTouch are called directly: an engine touch link left from
	// the frame touch would make MarkTouching skip StartTouch after a sweep unlink.
	using StartTouchFn_t = void(__fastcall*)(void*, void*);
	const StartTouchFn_t fnStartTouch = reinterpret_cast<StartTouchFn_t>(s_pfnTriggerHeavyStartTouch);

	for (const uint32_t hLift : s_liftHandles)
	{
		void* const pLift = JumpPad_Resolve(hLift);
		if (!pLift || !JumpPad_IsLift(pLift))
			continue;

		const uint16_t nLiftEdict = JumpPad_Edict(pLift);
		bool bHit = false;
		for (uint32_t i = 0; i < nHits && !bHit; ++i)
			bHit = pHits[i] == nLiftEdict;
		const bool bTouching = JumpPad_PlayerTouches(pPlayer, hLift);
		if (bHit == bTouching)
			continue;

		if (bHit)
			fnStartTouch(pLift, pPlayer);
		else
			TriggerPass_CylinderEndTouch(pLift, pPlayer);

		if (s_nLiftSweepLogs < JP_LIFT_SWEEP_LOG_CAP)
		{
			++s_nLiftSweepLogs;
			Msg(eDLL_T::SERVER, "[TRIG-GRAV] sweep %s edict=%d t=%.3f listed=%d\n", bHit ? "link" : "unlink",
				static_cast<int>(nLiftEdict), gpGlobals->curTime, JumpPad_PlayerTouches(pPlayer, hLift) ? 1 : 0);
		}
	}
}

bool JumpPad_IsHeavyCylinder(const void* pEnt)
{
	if (!pEnt || !s_pfnTriggerHeavyStartTouch)
		return false;
	const void* const* const vtbl = *reinterpret_cast<const void* const* const*>(pEnt);
	return vtbl && vtbl[JP_VIDX_STARTTOUCH] == s_pfnTriggerHeavyStartTouch;
}

int JumpPad_OverlappedTriggers(void* pMover, uint16_t* pOut, const int nMax)
{
	if (!pMover || !pOut || nMax <= 0 || !v_TouchLinks_Init)
		return -1;

	const uint16_t nEdict = JumpPad_Edict(pMover);
	if (nEdict == 0xFFFF)
		return -1;

	alignas(16) uint8_t links[JP_TOUCHLINKS_SIZE];
	v_TouchLinks_Init(links, nEdict, nullptr);
	void* pRay = links + JP_TOUCHLINKS_OFF_RAY;
	v_Partition_EnumerateAlongRay(s_pServerPartition, JP_PARTITION_TRIGGERS, &pRay, 0, links);

	uint32_t nHits = *reinterpret_cast<const uint32_t*>(links + JP_TOUCHLINKS_OFF_COUNT);
	if (nHits > JP_TOUCHLINKS_MAX_HITS)
		nHits = JP_TOUCHLINKS_MAX_HITS;
	if (nHits > static_cast<uint32_t>(nMax))
		nHits = static_cast<uint32_t>(nMax);
	memcpy(pOut, links + JP_TOUCHLINKS_OFF_HITS, nHits * sizeof(uint16_t));
	return static_cast<int>(nHits);
}

static void JumpPad_LiftGroundGate(const bool bLift)
{
	if (!s_pGroundGate || bLift == s_bGroundGateLifted)
		return;

	static const uint8_t kAlwaysOn[5] = { 0xB0, 0x01, 0x90, 0x90, 0x90 }; // mov al, 1
	if (Mem_PatchCode(s_pGroundGate, bLift ? kAlwaysOn : s_groundGateOrig, sizeof(kAlwaysOn)))
		s_bGroundGateLifted = bLift;
}

//-----------------------------------------------------------------------------
// Purpose: JumpPad launch pass -- relaunch debounce, one launch per pass, the
// pad's launch line, and the ducked vert scale. The S21 launch
// arms the debounce, which turns away every later pad in the same pass; the dedi
// pass launches off each touched pad in turn.
//-----------------------------------------------------------------------------
static int64_t JumpPad_ApplyLaunchPassInner(void* pCtx, void* pPlayer)
{
	if (!pPlayer || !g_serverEntityList || !gpGlobals)
		return JumpPad_OrigAndArm(pCtx, pPlayer);

	uint8_t* const pPlayerBytes = static_cast<uint8_t*>(pPlayer);
	const bool bDebounced = gpGlobals->curTime <= PlayerExtend_GetF32(pPlayer,
		offsetof(PlayerExtendWire, m_jumpPadDebounceExpireTime));

	// The client scales the vertical override at m_duckState 1 and 2.
	const int nDuckState = *reinterpret_cast<const int*>(pPlayerBytes + JP_PLAYER_OFF_DUCKSTATE);
	const float flDuckScalar = bridge_jumppad_ducked_vert_scalar.GetFloat();
	const bool bDuckScale = static_cast<unsigned>(nDuckState - 1) <= 1u
		&& std::isfinite(flDuckScalar) && flDuckScalar > 0.0f && flDuckScalar != 1.0f;

	JumpPadMutation_t mut[JP_TOUCHED_CAP];
	int nMut = 0;
	bool bPadTaken = false;

	// With nothing touched the engine pass skips its trigger loop and pokes no pad.
	if (*reinterpret_cast<const int64_t*>(pPlayerBytes + JP_PLAYER_OFF_TOUCHED_COUNT) <= 0)
		return JumpPad_OrigAndArm(pCtx, pPlayer);

	// Pads are shared entities poked for this pass only; no other player may run meanwhile.
	ParallelMove_LockEnter();

	int64_t nCount = *reinterpret_cast<int64_t*>(pPlayerBytes + JP_PLAYER_OFF_TOUCHED_COUNT);
	if (nCount < 0)
		nCount = 0;
	if (nCount > JP_TOUCHED_CAP)
		nCount = JP_TOUCHED_CAP;

	for (int i = 0; i < static_cast<int>(nCount); ++i)
	{
		const uint32_t rawHandle = *reinterpret_cast<uint32_t*>(
			pPlayerBytes + JP_PLAYER_OFF_TOUCHED_TRIG + 4 * i);
		if (rawHandle == 0xFFFFFFFFu)
			continue;

		const CBaseHandle handle = CBaseHandle::UnsafeFromIndex(static_cast<int>(rawHandle));
		void* const pEnt = g_serverEntityList->LookupEntity(handle);
		if (!pEnt)
			continue;

		uint8_t* const pEntBytes = static_cast<uint8_t*>(pEnt);
		int* const pType = reinterpret_cast<int*>(pEntBytes + JP_TRIG_OFF_TRIGGERTYPE);
		if (*pType != JP_TRIGGER_TYPE_JUMPPAD)
			continue;

		// Poke the type so the engine skips this pad; restored after the pass.
		if (bDebounced || bPadTaken || !JumpPad_LaunchLineClear(pPlayer, pEnt))
		{
			mut[nMut].pEnt = pEnt;
			mut[nMut].flVertOriginal = 0.0f;
			mut[nMut].nTypeOriginal = *pType;
			mut[nMut].bScaledVert = false;
			mut[nMut].bSuppressedType = true;
			mut[nMut].bWorldDir = false;
			++nMut;

			*pType = 0;
			continue;
		}

		bPadTaken = true;

		// Engine only takes the vert-override path when launch dir is unset.
		const float* const pLaunchDir = reinterpret_cast<const float*>(
			pEntBytes + JP_TRIG_OFF_LAUNCHDIR);
		if (pLaunchDir[0] != 0.0f || pLaunchDir[1] != 0.0f || pLaunchDir[2] != 0.0f)
		{
			if (JumpPad_PrepareWorldDir(pEnt, &mut[nMut]))
				++nMut;
			continue;
		}

		if (!bDuckScale)
			continue;

		float* const pVert = reinterpret_cast<float*>(pEntBytes + JP_TRIG_OFF_VERTOVERRIDE);

		mut[nMut].pEnt = pEnt;
		mut[nMut].flVertOriginal = *pVert;
		mut[nMut].nTypeOriginal = 0;
		mut[nMut].bScaledVert = true;
		mut[nMut].bSuppressedType = false;
		mut[nMut].bWorldDir = false;
		++nMut;

		*pVert *= flDuckScalar;
	}

	const int nLaunchBefore = *reinterpret_cast<int*>(pPlayerBytes + JP_PLAYER_OFF_LAUNCHCOUNT);

	// Restores the pads right after the engine pass, before the launch arming reads them.
	const int64_t nResult = JumpPad_OrigAndArm(pCtx, pPlayer, mut, nMut);
	ParallelMove_LockLeave();

	if (*reinterpret_cast<int*>(pPlayerBytes + JP_PLAYER_OFF_LAUNCHCOUNT) > nLaunchBefore)
	{
		PlayerExtend_SetF32(pPlayer, offsetof(PlayerExtendWire, m_jumpPadDebounceExpireTime),
			gpGlobals->curTime + JP_LAUNCH_DEBOUNCE_WINDOW);
		MarkEntityEdictDirty(pPlayer);
	}

	return nResult;
}

// The launch pass's own entry gate (same test on both engines).
static constexpr ptrdiff_t JP_PLAYER_OFF_PASS_SKIP_BYTE   = 0x499;
static constexpr ptrdiff_t JP_PLAYER_OFF_PASS_BLOCK_START = 0x15B4;
static constexpr ptrdiff_t JP_PLAYER_OFF_PASS_BLOCK_END   = 0x15B8;

// The engine pass reads its window against the command clock at gpGlobals+0x28.
static constexpr ptrdiff_t JP_GLOBALS_OFF_CMD_TIME = 0x28;

static bool JumpPad_PassOpen(const void* pPlayer)
{
	const uint8_t* const p = static_cast<const uint8_t*>(pPlayer);
	const float flNow = *reinterpret_cast<const float*>(reinterpret_cast<const uint8_t*>(gpGlobals) + JP_GLOBALS_OFF_CMD_TIME);
	return p[JP_PLAYER_OFF_PASS_SKIP_BYTE]
		|| flNow < *reinterpret_cast<const float*>(p + JP_PLAYER_OFF_PASS_BLOCK_START)
		|| *reinterpret_cast<const float*>(p + JP_PLAYER_OFF_PASS_BLOCK_END) < flNow;
}

// The client traces from the gate trigger's origin to the player's center.
static bool JumpPad_SlideGateLineClear(void* pPlayer, void* pTrigger)
{
	if (!g_pEngineTraceServer || !s_pfnEntityWorldSpaceCenter)
		return true;

	TriggerPass_EnsureAbsOrigin(pTrigger);
	const Vector3D vStart = static_cast<CBaseEntity*>(pTrigger)->Diag_AbsOrigin();
	const Vector3D vEnd = JumpPad_WorldSpaceCenter(pPlayer);

	Ray_t ray(vStart, vEnd);
	ray.m_nDetailLevel = JP_TRACE_DETAIL_HIGH;
	trace_t tr;
	g_pEngineTraceServer->TraceRay(ray, JP_SLIDE_GATE_LINE_MASK, &tr);
	return tr.fraction >= 1.0f;
}

//-----------------------------------------------------------------------------
// Purpose: slide gates (TT_SLIDE_GATE), which the engine pass has no case for.
// Each touched gate the player shares a realm with launches once the line from
// it is clear; the launch arms the debounce that turns away the rest.
//-----------------------------------------------------------------------------
static void JumpPad_ApplySlideGates(void* pCtx, void* pPlayer)
{
	if (!pPlayer || !g_serverEntityList || !gpGlobals || !JumpPad_PassOpen(pPlayer))
		return;

	uint8_t* const pPlayerBytes = static_cast<uint8_t*>(pPlayer);
	int64_t nCount = *reinterpret_cast<int64_t*>(pPlayerBytes + JP_PLAYER_OFF_TOUCHED_COUNT);
	if (nCount > JP_TOUCHED_CAP)
		nCount = JP_TOUCHED_CAP;

	for (int i = 0; i < static_cast<int>(nCount); ++i)
	{
		const uint32_t rawHandle = *reinterpret_cast<uint32_t*>(pPlayerBytes + JP_PLAYER_OFF_TOUCHED_TRIG + 4 * i);
		if (rawHandle == 0xFFFFFFFFu)
			continue;
		void* const pEnt = g_serverEntityList->LookupEntity(CBaseHandle::UnsafeFromIndex(static_cast<int>(rawHandle)));
		if (!pEnt || *reinterpret_cast<const int*>(static_cast<uint8_t*>(pEnt) + JP_TRIG_OFF_TRIGGERTYPE) != TRIGGER_TYPE_SLIDE_GATE)
			continue;
		if (!(RealmAdopt_GetRealmsBitMask(pPlayer) & RealmAdopt_GetRealmsBitMask(pEnt)))
			continue;
		if (!JumpPad_SlideGateLineClear(pPlayer, pEnt))
			continue;
		SlideGateLaunch_Launch(pCtx, pPlayer, pEnt);
	}
}

// The player in PlayerMove right now and whether it began the command airborne.
static thread_local void* s_pMovePlayer = nullptr;
static thread_local bool s_bMoveStartedAirborne = false;

// The pad landing state holds the climb reference height at the launch apex. A client that
// never predicted the launch lacks the state and lowers the height every command, so between
// moves the server drops it too; the move itself still sees it, for the landing effect.
static void JumpPad_ShowLandingType(void* pPlayer, const bool bInMove)
{
	bool* const pUnseen = pPlayer ? s_unseenLaunch.Find(pPlayer) : nullptr;
	if (!pUnseen || !*pUnseen)
		return;

	int* const pLandingType = reinterpret_cast<int*>(static_cast<uint8_t*>(pPlayer) + JP_PLAYER_OFF_LANDINGTYPE);
	if (bInMove)
		*pLandingType = 1;
	else if (*pLandingType == 1)
		*pLandingType = 0;
	else
		*pUnseen = false;
}

void JumpPad_OnPlayerMoveBegin(void* pCtx)
{
	s_pMovePlayer = pCtx ? *reinterpret_cast<void**>(static_cast<uint8_t*>(pCtx) + JP_CTX_OFF_PLAYER) : nullptr;
	s_bMoveStartedAirborne = s_pMovePlayer
		&& !(reinterpret_cast<CBaseEntity*>(s_pMovePlayer)->GetFlags() & FL_ONGROUND);
	JumpPad_ShowLandingType(s_pMovePlayer, true);
}

//-----------------------------------------------------------------------------
// Purpose: retail PostLaunchAirControl. While a FULL-air-control pad launch is
// active and the player is airborne, steer the horizontal velocity toward the
// input at the trigger's authored air-control speed/accel. Mirrors the S30
// client's predicted tick so the dedi does not correct the authored steering.
//-----------------------------------------------------------------------------
static void JumpPad_PostLaunchAirControl(void* pCtx, void* pPlayer)
{
	if (!pCtx || !pPlayer || !gpGlobals)
		return;

	if (PlayerExtend_GetI32(pPlayer, offsetof(PlayerExtendWire, m_launcherAirControlActive)) == 0)
		return;

	if (reinterpret_cast<CBaseEntity*>(pPlayer)->GetFlags() & FL_ONGROUND)
	{
		PlayerExtend_SetI32(pPlayer, offsetof(PlayerExtendWire, m_launcherAirControlActive), 0);
		MarkEntityEdictDirty(pPlayer);
		return;
	}

	uint8_t* const pPlayerBytes = static_cast<uint8_t*>(pPlayer);
	const float flLastGround = *reinterpret_cast<const float*>(pPlayerBytes + JP_PLAYER_OFF_LAST_GROUNDED);
	if (flLastGround + superjump_jumppad_enable_time.GetFloat() > gpGlobals->curTime)
		return;

	void* const pPad = JumpPad_Resolve(s_airControlPad[pPlayer]);
	if (!pPad || *reinterpret_cast<const int*>(static_cast<uint8_t*>(pPad) + JP_TRIG_OFF_TRIGGERTYPE) != JP_TRIGGER_TYPE_JUMPPAD)
	{
		PlayerExtend_SetI32(pPlayer, offsetof(PlayerExtendWire, m_launcherAirControlActive), 0);
		MarkEntityEdictDirty(pPlayer);
		return;
	}

	float flSpeed = 0.0f;
	float flAccel = 0.0f;
	if (!TriggerCannon_GetAirControlParams(pPad, &flSpeed, &flAccel)
		|| !std::isfinite(flSpeed) || !std::isfinite(flAccel) || flSpeed <= 0.0f)
	{
		PlayerExtend_SetI32(pPlayer, offsetof(PlayerExtendWire, m_launcherAirControlActive), 0);
		MarkEntityEdictDirty(pPlayer);
		return;
	}

	uint8_t* const pMove = *reinterpret_cast<uint8_t**>(static_cast<uint8_t*>(pCtx) + JP_CTX_OFF_MOVEDATA);
	if (!pMove)
		return;

	float* const pVel = reinterpret_cast<float*>(pMove + JP_MV_OFF_VELOCITY);
	const float* const pDir = reinterpret_cast<const float*>(pMove + JP_MV_OFF_MOVEDIR2D);
	const float flFrame = gpGlobals->frameTime;
	const float flCurX = pVel[0];
	const float flCurY = pVel[1];
	const float flCurZ = pVel[2];

	const float flDirLenSq = pDir[0] * pDir[0] + pDir[1] * pDir[1] + pDir[2] * pDir[2];
	float flDesiredX = 0.0f;
	float flDesiredY = 0.0f;
	float flDesiredZ = 0.0f;
	if (flDirLenSq > 0.0f)
	{
		const float flHori = std::sqrt(flCurX * flCurX + flCurY * flCurY);
		const float flWant = flHori > flSpeed ? flHori : flSpeed;
		const float flLen = std::sqrt(flDirLenSq);
		const float flInv = 1.0f / (flLen > FLT_MIN ? flLen : FLT_MIN);
		flDesiredX = pDir[0] * flInv * flWant;
		flDesiredY = pDir[1] * flInv * flWant;
		flDesiredZ = pDir[2] * flInv * flWant;
	}

	if (flAccel > 0.0f)
	{
		const float flDesiredLenSq = flDesiredX * flDesiredX + flDesiredY * flDesiredY + flDesiredZ * flDesiredZ;
		const float flHoriSq = flCurX * flCurX + flCurY * flCurY;
		const float flClampSq = flHoriSq > flDesiredLenSq ? flHoriSq : flDesiredLenSq;
		const float flDesiredLen = std::sqrt(flDesiredLenSq);
		const float flStep = flDesiredLen > FLT_MIN ? flFrame * flAccel / flDesiredLen : 0.0f;

		float flNewX = flCurX + flDesiredX * flStep;
		float flNewY = flCurY + flDesiredY * flStep;
		float flNewZ = flDesiredZ * flStep;
		const float flNewLenSq = flNewX * flNewX + flNewY * flNewY + flNewZ * flNewZ;
		if (flNewLenSq > flClampSq && flNewLenSq > 0.0f)
		{
			const float flScale = std::sqrt(flClampSq / flNewLenSq);
			flNewX *= flScale;
			flNewY *= flScale;
			flNewZ *= flScale;
		}

		pVel[0] = flNewX;
		pVel[1] = flNewY;
		pVel[2] = flCurZ + flNewZ;
	}
	else
	{
		pVel[0] = flDesiredX;
		pVel[1] = flDesiredY;
		pVel[2] = flCurZ + flDesiredZ;
	}
}

//-----------------------------------------------------------------------------
// Purpose: this detour owns the only entry into the predicted-trigger pass, so
// the trigger types the engine has no case for are applied here rather than
// through a second hook on the same function.
//-----------------------------------------------------------------------------
static int64_t Hook_JumpPad_ApplyLaunchPass(void* pCtx)
{
	void* const pPlayer = pCtx ? *reinterpret_cast<void**>(static_cast<uint8_t*>(pCtx) + JP_CTX_OFF_PLAYER) : nullptr;
	if (pPlayer)
		JumpPad_CmdTouch(pPlayer);

	const int64_t nResult = JumpPad_ApplyLaunchPassInner(pCtx, pPlayer);
	JumpPad_PostLaunchAirControl(pCtx, pPlayer);
	JumpPad_ApplySlideGates(pCtx, pPlayer);
	TriggerCannon_ApplyPass(pCtx);
	TriggerGravity_ApplyPass(pCtx);
	UpdraftBridge_ApplyPass(pCtx);
	return nResult;
}

// An uncaught error in the grant callback schedules a host shutdown; undo it.
static void JumpPad_CancelHostShutdown(const HostStates_t iStateBefore, const HostStates_t iNextBefore)
{
	if (!g_pHostState)
		return;
	if (iStateBefore == HostStates_t::HS_GAME_SHUTDOWN || iNextBefore == HostStates_t::HS_GAME_SHUTDOWN)
		return;
	if (g_pHostState->m_iCurrentState != HostStates_t::HS_GAME_SHUTDOWN
		&& g_pHostState->m_iNextState != HostStates_t::HS_GAME_SHUTDOWN)
		return;

	g_pHostState->m_iCurrentState = iStateBefore;
	g_pHostState->m_iNextState = iNextBefore;
	Warning(eDLL_T::SERVER, "[JP-DJUMP] cancelled host shutdown scheduled by CodeCallback_GivePlayerDoubleJump\n");
}

//-----------------------------------------------------------------------------
// Purpose: end of the player's movement for a command, where the client makes
// the same two checks: landing ends launcher slow-mo, and once the double-jump
// grant time passes it is cleared and the script code callback hands it out.
//-----------------------------------------------------------------------------
void JumpPad_OnPlayerMoveEnd(void* pCtx)
{
	if (!pCtx)
		return;

	void* const pPlayer = *reinterpret_cast<void**>(static_cast<uint8_t*>(pCtx) + JP_CTX_OFF_PLAYER);
	if (!pPlayer)
		return;

	const bool bLanded = pPlayer == s_pMovePlayer && s_bMoveStartedAirborne
		&& (reinterpret_cast<CBaseEntity*>(pPlayer)->GetFlags() & FL_ONGROUND);
	s_pMovePlayer = nullptr;
	JumpPad_ShowLandingType(pPlayer, false);
	if (bLanded)
	{
		JumpPad_SetSlowMo(pPlayer, false);
		if (PlayerExtend_GetI32(pPlayer, offsetof(PlayerExtendWire, m_launcherAirControlActive)) != 0)
		{
			PlayerExtend_SetI32(pPlayer, offsetof(PlayerExtendWire, m_launcherAirControlActive), 0);
			MarkEntityEdictDirty(pPlayer);
		}
	}

	if (!gpGlobals || !g_pServerScript)
		return;

	// A player without a sidecar slot reads every field as 0, which would grant every command.
	PlayerExtendBundle bundle;
	if (!PlayerExtend_GetBundle(pPlayer, &bundle))
		return;
	if (!(gpGlobals->curTime >= bundle.player.m_timeShouldTryGivePlayerDoubleJump))
		return;

	PlayerExtend_SetF32(pPlayer, offsetof(PlayerExtendWire, m_timeShouldTryGivePlayerDoubleJump), FLT_MAX);
	MarkEntityEdictDirty(pPlayer);

	const HSCRIPT hPlayer = reinterpret_cast<CBaseEntity*>(pPlayer)->GetScriptInstance();
	const HSCRIPT hFunc = g_pServerScript->FindFunction("CodeCallback_GivePlayerDoubleJump", nullptr, nullptr);
	if (!hPlayer || !hFunc)
		return;

	const HostStates_t iStateBefore = g_pHostState ? g_pHostState->m_iCurrentState : HostStates_t::HS_RUN;
	const HostStates_t iNextBefore = g_pHostState ? g_pHostState->m_iNextState : HostStates_t::HS_RUN;

	ScriptVariant_t arg;
	arg = hPlayer;
	if (g_pServerScript->ExecuteFunction(hFunc, &arg, 1, nullptr, nullptr) == SCRIPT_ERROR)
	{
		Warning(eDLL_T::SERVER, "[JP-DJUMP] CodeCallback_GivePlayerDoubleJump SCRIPT_ERROR player=%p\n", pPlayer);
		JumpPad_CancelHostShutdown(iStateBefore, iNextBefore);
	}
}

void VJumpPadParity::GetFun(void) const
{
	Module_FindPattern(g_GameDll,
		"40 55 57 48 8D 6C 24 D8 48 81 EC 28 01 00 00 48 8B F9 48 8B 49 08 80 B9 99 04 00 00 00 75 ?? 48 8B 05 ?? ?? ?? ?? F3 0F 10 48 28 0F 2F 89 B4 15 00 00")
		.GetPtr(JumpPad__ApplyLaunchPass);

	if (!JumpPad__ApplyLaunchPass)
		Warning(eDLL_T::SERVER,
			"[JP-PARITY] JumpPad::ApplyLaunchPass pattern unresolved -- "
			"jump pads keep the stock launch and mispredict\n");

	if (JumpPad__ApplyLaunchPass)
	{
		uint8_t* const pSite = reinterpret_cast<uint8_t*>(JumpPad__ApplyLaunchPass) + JP_PASS_OFF_GROUNDGATE;
		static const uint8_t kAfter[] = { 0x84, 0xC0, 0x0F, 0x84 };
		if (pSite[0] == 0xE8 && !memcmp(pSite + 5, kAfter, sizeof(kAfter)))
		{
			s_pGroundGate = pSite;
			memcpy(s_groundGateOrig, pSite, sizeof(s_groundGateOrig));
		}
		else
			Warning(eDLL_T::SERVER, "[JP-PARITY] launch pass ground gate not at +0x45 -- pads launch only from the ground\n");
	}

	// Server half: the 0xD38 trigger-type and 0x5A4 player mask immediates are server-only.
	Module_FindPattern(g_GameDll,
		"40 56 57 48 83 EC 28 8B 82 A4 05 00 00 48 8B F2 48 8B F9 85 81 38 0D 00 00 0F 85")
		.GetPtr(s_pfnTriggerHeavyStartTouch);
	if (!s_pfnTriggerHeavyStartTouch)
		Warning(eDLL_T::SERVER,
			"[JP-PARITY] CTriggerCylinderHeavy::StartTouch pattern unresolved -- "
			"jump pads keep the once-per-frame touch and launch late\n");

	// Engine solid-moved (server): builds the touch-link sweep at +0x1B, enumerates the
	// partition at +0x45/+0x51, marks touching through the server game-ents at +0x70.
	const CMemory solidMoved = Module_FindPattern(g_GameDll,
		"48 89 54 24 10 53 B8 00 77 00 00 E8 ?? ?? ?? ?? 48 2B E0 0F B7 D1 48 8D 4C 24 30 "
		"E8 ?? ?? ?? ?? 48 8D 84 24 A0 1C 00 00 BA 02 00 00 00");
	if (solidMoved)
	{
		solidMoved.Offset(0x1B).FollowNearCall().GetPtr(v_TouchLinks_Init);
		solidMoved.Offset(0x51).FollowNearCall().GetPtr(v_Partition_EnumerateAlongRay);
		s_pServerPartition = solidMoved.Offset(0x45).ResolveRelativeAddress(3, 7).RCast<void*>();
		s_ppServerGameEnts = solidMoved.Offset(0x70).ResolveRelativeAddress(3, 7).RCast<void**>();
	}
	if (!v_TouchLinks_Init || !v_Partition_EnumerateAlongRay || !s_pServerPartition || !s_ppServerGameEnts)
	{
		v_TouchLinks_Init = nullptr;
		Warning(eDLL_T::SERVER,
			"[JP-PARITY] engine solid-moved pattern unresolved -- "
			"jump pads keep the once-per-frame touch and launch late\n");
	}

	// CBaseEntity WorldSpaceCenter, server half: the collision property at +0x328 is a server-only offset.
	Module_FindPattern(g_GameDll,
		"40 53 48 83 EC 20 48 81 C1 28 03 00 00 48 8B DA E8 ?? ?? ?? ?? 48 8B C3 48 83 C4 20 5B C3")
		.GetPtr(s_pfnEntityWorldSpaceCenter);
	if (!s_pfnEntityWorldSpaceCenter)
		Warning(eDLL_T::SERVER,
			"[JP-PARITY] WorldSpaceCenter pattern unresolved -- pad launch line test disabled; launches "
			"through walls the client refuses mispredict\n");

	// Player TouchGround, server half: the +0x662C wall normal is a server-only offset.
	Module_FindPattern(g_GameDll,
		"48 89 5C 24 08 48 89 74 24 10 57 48 83 EC 30 F2 0F 10 89 2C 66 00 00 0F 57 DB 8B 81 34 66 00 00")
		.GetPtr(v_Player_TouchGround);
	if (!v_Player_TouchGround)
		Warning(eDLL_T::SERVER,
			"[JP-PARITY] Player TouchGround pattern unresolved -- an air relaunch keeps the "
			"previous flight's double jump spent while the client resets it\n");
}

void VJumpPadParity::Detour(const bool bAttach) const
{
	g_pfnSnapshotSend_BeforeClientSnapshots = bAttach ? &JumpPad_RegisterPads : nullptr;
	JumpPad_LiftGroundGate(bAttach);

	if (JumpPad__ApplyLaunchPass)
		DetourSetup(&JumpPad__ApplyLaunchPass, &Hook_JumpPad_ApplyLaunchPass, bAttach);
}

