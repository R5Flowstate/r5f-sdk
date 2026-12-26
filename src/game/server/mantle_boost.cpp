//=============================================================================//
//
// Purpose: mantle-exit boost on TraversalMove. Hook TraversalMove, not
// TraversalFinished -- its caller overwrites origin and exit velocity after
// return. Client twin must match ConVar defaults by hand.
//
// S30.1 client: its native C_GameMovement::TraversalMove (0xB12580)
// predicts the boost only when the player settings say canMantleBoost, which every
// S30 legend gets from the class mod "enable_mantle_boost" alone (base false); the
// mod also sets mantleBoostJumpHeight 56 and mantleBoostSprintSpeedMultiplier 1.5.
// The defaults below and the class-mod gate follow that.
//
//=============================================================================//
#include "core/stdafx.h"


#include "mantle_boost.h"
#include "mantle_boost_vm_probe.h"
#include "engine/server/snapshot_diag.h"
#include "player.h"
#include "baseentity.h"
#include "game/shared/in_buttons.h"
#include "mathlib/mathlib.h"
#include "vscript/languages/squirrel_re/include/sqvm.h"
#include "vscript/languages/squirrel_re/vsquirrel.h"
#include "vscript/languages/squirrel_re/include/squirrel.h"
#include "game/shared/vscript_gamedll_defs.h"
#include "public/edict.h"
#include "engine/server/vengineserver_impl.h"
#include "game/shared/dt_extend.h"
#include "game/shared/player_extend_sidecar.h"
#include "game/shared/titan_gate.h"
#include "game/shared/sdk_entity_state.h"
#include "game/server/zipline_disconnect.h"
#include "game/server/script_error_guard.h"
#include "datacache/anim_s30_store.h"
#include "game/shared/edict_dirty.h"
#include "game/server/entitylist.h"
#include "game/shared/scriptremotefunctions_shared.h"
#include "common/netmessages.h"
#include "engine/server/server.h"
#include "vscript_server.h"
#include "tier1/cmd.h"
#include "game/server/melee_lunge_probe.h"   // GetStatusEffectSeverityAndTime
#include <cmath>
#include <cstdlib>
#include <cstring>

// gpGlobals is defined in the game module; declare locally.
#include "game/server/game_globals.h"
#include "pred_watch.h"

//-----------------------------------------------------------------------------
// TraversalMove/Jump layout offsets for dedi CGameMovement ctx, CMoveData, player.
//-----------------------------------------------------------------------------
static constexpr ptrdiff_t MB_CTX_OFF_PLAYER   = 8;    // CPlayer*
static constexpr ptrdiff_t MB_CTX_OFF_MOVEDATA = 16;   // CMoveData*

// m_vecAbsViewAngles at mv+0x0C on both engines; m_nButtons at 0x24.
static constexpr ptrdiff_t MB_MV_OFF_VIEWANGLES      = 12;   // QAngle m_vecAbsViewAngles
static constexpr ptrdiff_t MB_MV_OFF_BUTTONS_PRESSED = 40;   // m_nOldButtons
static constexpr ptrdiff_t MB_MV_OFF_BUTTONS_HELD    = 44;   // m_nButtonsPressed; Jump inject uses this
static constexpr ptrdiff_t MB_MV_OFF_BUTTONS_HELD_TRUE = 36; // m_nButtons held (mv+0x24); Duck uses this
static constexpr ptrdiff_t MB_MV_OFF_MOVEDIR_GRAVITY = 180;  // float[3] m_moveDirGravity
static constexpr ptrdiff_t MB_PLAYER_OFF_GROUND_HANDLE = 964; // m_hGroundEntity: the ledge entity while climbing
static constexpr ptrdiff_t MB_MV_OFF_MOVE_INPUT      = 132;  // float[3] move input TraversalMove tests against the ledge forward
static constexpr ptrdiff_t MB_MV_OFF_VELOCITY        = 304;  // float[3] velocity (+304/308/312)

// CPlayer raw fields (no SDK mirror/accessor exists for these)
static constexpr ptrdiff_t MB_PLAYER_OFF_SKIP_TIMESTAMP   = 25116;  // anti-bhop skip-window timestamp (native Jump)
static constexpr ptrdiff_t MB_PLAYER_OFF_DANGLE_DISMOUNT  = 26388;  // dangle-dismount timestamp; ==0.0 for trigger
static constexpr ptrdiff_t MB_PLAYER_OFF_DANGLE_FORCEFALL = 26393;  // m_wallDangleForceFallOff analog; ==0 for trigger
static constexpr ptrdiff_t MB_PLAYER_OFF_TRAVERSAL_TYPE   = 26276;  // m_traversalType (0=mantle, nonzero=window vault)
static constexpr ptrdiff_t MB_PLAYER_OFF_TRAVERSAL_STATE  = 26280;  // m_traversalState (11=idle/hang, 12=jump-off)
static constexpr ptrdiff_t MB_PLAYER_OFF_MOVE_SCALE       = 24884;  // m_cachedMoveScale -- GetPoseSpeed_Sprint multiplier
static constexpr ptrdiff_t MB_PLAYER_OFF_MOVE_SPEED_SCALE = 24880;  // m_playerMoveSpeedScale
static constexpr ptrdiff_t MB_PLAYER_OFF_TIMELASTLANDED   = 25116;  // last-landing timestamp (same field as SKIP_TIMESTAMP)
static constexpr ptrdiff_t MB_PLAYER_OFF_SETTINGS         = 0x5DF0; // player settings asset handle (entity_script_ext.cpp)
static constexpr ptrdiff_t MB_PLAYER_OFF_CLASSMODS        = 0x5EF8; // m_classModsActive (entity_script_ext.cpp)
static constexpr uint64_t  MB_CLASSMOD_COUNT              = 64;     // m_classModsActive bits
static constexpr ptrdiff_t MB_PLAYER_OFF_SLIDING           = 26565;   // m_sliding
static constexpr ptrdiff_t MB_PLAYER_OFF_DUCK_STATE        = 26096;   // m_duckState (0 standing)

//-----------------------------------------------------------------------------
// Engine function pointers.
//-----------------------------------------------------------------------------
static char (*v_CGameMovement__TraversalMove)(void* ctx, char justStarted) = nullptr;
static char (*v_CGameMovement__Jump)(void* ctx) = nullptr;
static char (*v_CGameMovement__Duck)(void* ctx) = nullptr;
static void (*v_CGameMovement__FinishGravity)(void* ctx, float flFrameTime) = nullptr;
static float (*v_CPlayer__GetPoseSpeed_Sprint)(CPlayer* player, int nPose) = nullptr;
static bool (*v_PlayerSettings_FindModIndex)(uint64_t hSettings, const char* pszMod, uint64_t* pIndex) = nullptr;
static float* (*v_CPlayer__GetTraversalForwardWorld)(CPlayer* player, float* pOut) = nullptr;
static int (*v_MB_StatusEffect_LookupType)(const char* pszName) = nullptr;

//-----------------------------------------------------------------------------
// Tunables. Client twin must register the same names and defaults.
//-----------------------------------------------------------------------------
static constexpr ptrdiff_t MB_PLAYER_OFF_STORED_EYE = 0x6B1C; // m_currentFramePlayer.m_angEyeAngles.x
static constexpr int MB_PREV_PROBE_LINES_PER_CLIMB = 40;

static ConVar mantle_boost_enabled("mantle_boost_enabled", "1", FCVAR_RELEASE,
	"[MANTLE-BOOST] Master enable for the mantle-exit boost bridge (S21 mantle_boost enable). "
	"Must match the client-side default.");
static ConVar bridge_mantle_boost_button_mask("bridge_mantle_boost_button_mask", "268435456", FCVAR_RELEASE,
	"[MANTLE-BOOST] Held-button bitmask when mantle_boost_input_setting=3 (Movement Ability). "
	"Default 268435456 (bit 28 / +dodge). 4 is remapped to bit 28.");
// Per-client preference; client twin is FCVAR_USERINFO. This ConVar is the fallback.
static ConVar mantle_boost_input_setting("mantle_boost_input_setting", "1", FCVAR_RELEASE,
	"[MANTLE-BOOST] Activation input FALLBACK default (per-client value comes from the client's "
	"FCVAR_USERINFO copy): 0=Off, 1=Jump (S21 default), 2=Crouch, 3=Movement Ability/custom "
	"(bridge_mantle_boost_button_mask). Must match the client-side default for lockstep prediction.");
static ConVar bridge_mantle_boost_sweet_spot_angle("bridge_mantle_boost_sweet_spot_angle", "1.5", FCVAR_RELEASE,
	"[MANTLE-BOOST] trigger: max |animViewPitch - eyePitch| (degrees) that still counts as the sweet spot; "
	"1.5 opens about the last 0.10-0.13 s of a mantle. Also sizes the timing ring. Must match the client-side default.");
static ConVar mantle_boost_require_increasing_view_angle("mantle_boost_require_increasing_view_angle", "0", FCVAR_RELEASE,
	"[MANTLE-BOOST] tweak (default 0): require |delta| still opening (moving away from zero). Must match client.");
static ConVar mantle_boost_require_decreasing_view_angle("mantle_boost_require_decreasing_view_angle", "1", FCVAR_RELEASE,
	"[MANTLE-BOOST] tweak (default 1): require |delta| past apex and settling toward zero, either sign. Must match client.");
static ConVar mantle_boost_min_valid_traversal_frac("mantle_boost_min_valid_traversal_frac", "0.5", FCVAR_RELEASE,
	"[MANTLE-BOOST] tweak (default 0.5): the traversal must have progressed past this fraction at the"
	"press for the superglide to be valid -- final decision-cascade step (at/below -> FAILED (3), above -> BOOST (4)). "
	"Must match the client-side default.");
static ConVar bridge_mantle_boost_exit_speed("bridge_mantle_boost_exit_speed", "260", FCVAR_RELEASE,
	"[MANTLE-BOOST] Base horizontal exit speed (u/s). State 4 multiplies by sprint_mult.");
static ConVar bridge_mantle_boost_sprint_mult("bridge_mantle_boost_sprint_mult", "1.5", FCVAR_RELEASE,
	"[MANTLE-BOOST] Exit-speed multiplier on full boost (state 4). S30: mantleBoostSprintSpeedMultiplier "
	"of the enable_mantle_boost class mod (1.5, every legend).");
static ConVar bridge_mantle_boost_jump_height("bridge_mantle_boost_jump_height", "56", FCVAR_RELEASE,
	"[MANTLE-BOOST] Jump height (u) for state-4 forced Jump (sqrt(2*gravity*height)). S30: mantleBoostJumpHeight "
	"of the enable_mantle_boost class mod (56, every legend). State 3 keeps player_jumpHeight (56).");
static ConVar mantle_boost_require_class_mod("mantle_boost_require_class_mod", "1", FCVAR_RELEASE,
	"[MANTLE-BOOST] Boost only players whose m_classModsActive holds bridge_mantle_boost_class_mod, as the S30 "
	"client's canMantleBoost (set by that mod alone). 0 = every player (S21 behaviour).");
static ConVar bridge_mantle_boost_class_mod("bridge_mantle_boost_class_mod", "enable_mantle_boost", FCVAR_RELEASE,
	"[MANTLE-BOOST] Player settings class mod that grants the boost (mantle_boost_require_class_mod).");
static ConVar bridge_mantle_boost_status_severity("bridge_mantle_boost_status_severity", "0", FCVAR_RELEASE | FCVAR_CHEAT,
	"Floor for the boost_mantle_boost status-effect severity (0-1). A full boost's exit speed and "
	"jump height scale by 2*severity+1. Must match the client.", true, 0.0f, true, 1.0f);
static ConVar bridge_mantle_boost_gravity("bridge_mantle_boost_gravity", "750", FCVAR_RELEASE,
	"[MANTLE-BOOST] Fallback gravity for the state-4 vz solve, used only if sv_gravity fails to resolve. "
	"Real Jump reads sv_gravity directly ( JumpHeightToVelocity) -- this is a safety net, not the primary source.");
static ConVar bridge_mantle_boost_apply_log("bridge_mantle_boost_apply_log", "0", FCVAR_DEVELOPMENTONLY,
	"[MB] log every boost finish apply: state, dir, pose, scale, speed, final velocity. Same name on the client.");
static ConVar bridge_mantle_boost_trig_log("bridge_mantle_boost_trig_log", "0", FCVAR_DEVELOPMENTONLY,
	"[MB] log every activation press-edge (the first 64 always log): travState, raw/anim frac, delta, latch. Same name on the client.");
static ConVar bridge_mantle_cam_exact_cycle("bridge_mantle_cam_exact_cycle", "1", FCVAR_RELEASE,
	"Pose the first-person proxy at exactly the traversal anim progress when sampling the mantle camera, "
	"as the S30 client does.");

//-----------------------------------------------------------------------------
// After a state-4 boost, suppress tap-strafe until the next traversal or landing.
//-----------------------------------------------------------------------------
static ConVar mantle_boost_disables_tap_strafes("mantle_boost_disables_tap_strafes", "1", FCVAR_RELEASE,
	"[MANTLE-BOOST] ship-named master enable (S21 default \"1\") for the post-boost lurch/tap-strafe "
	"restriction. Must match the client-side default for lockstep prediction.");

static int MantleBoost_MaskFromSetting(const int setting)
{
	switch (setting)
	{
	case 1:  return IN_JUMP;
	case 2:  return 0x04000004;   // IN_DUCK | controller duck-toggle
	case 3:
	{
		const int mask = bridge_mantle_boost_button_mask.GetInt();
		return mask == 4 ? 0x10000000 : mask;
	}
	default: return 0;
	}
}

// Protected CBaseEntity::m_entIndex; player entindex == client index.
class MB_PlayerEntIndexAccess : public CBaseEntity
{
public:
	using CBaseEntity::m_entIndex;
};

//-----------------------------------------------------------------------------
// Per-player activation mask. Input setting is FCVAR_USERINFO; this ConVar is the fallback.
//-----------------------------------------------------------------------------
static int MantleBoost_GetClientConVarInt(const CPlayer* const player, const char* const pszName, const int nFallback)
{
	if (player && g_pEngineServer)
	{
		const int clientIndex = static_cast<const MB_PlayerEntIndexAccess*>(
			reinterpret_cast<const CBaseEntity*>(player))->m_entIndex;
		const char* const v = g_pEngineServer->GetClientConVarValue(clientIndex, pszName);
		if (v && v[0])
			return static_cast<int>(strtol(v, nullptr, 10));
	}
	return nFallback;
}

static int MantleBoost_GetInputSetting(const CPlayer* const player)
{
	return MantleBoost_GetClientConVarInt(player, "mantle_boost_input_setting",
		mantle_boost_input_setting.GetInt());
}

static int MantleBoost_ActivationButtonMask(const CPlayer* const player)
{
	const int setting = MantleBoost_GetInputSetting(player);
	if (setting == 3)
		return MantleBoost_GetClientConVarInt(player, "bridge_mantle_boost_button_mask",
			bridge_mantle_boost_button_mask.GetInt());
	return MantleBoost_MaskFromSetting(setting);
}

//-----------------------------------------------------------------------------
// S30 canMantleBoost: the player's settings carry the boost class mod. A class
// whose settings do not define the mod cannot boost (S30 base value false).
//-----------------------------------------------------------------------------
static bool MantleBoost_HasClassMod(const CPlayer* const player)
{
	if (!mantle_boost_require_class_mod.GetBool())
		return true;
	if (!v_PlayerSettings_FindModIndex)
	{
		static bool s_bWarned = false;
		if (!s_bWarned)
		{
			s_bWarned = true;
			Warning(eDLL_T::SERVER, "[MANTLE-BOOST] PlayerSettings_FindModIndex unresolved -- class-mod gate off, "
				"every player can boost\n");
		}
		return true;
	}
	const uint8_t* const p = reinterpret_cast<const uint8_t*>(player);
	const uint64_t hSettings = *reinterpret_cast<const uint64_t*>(p + MB_PLAYER_OFF_SETTINGS);
	if (!hSettings)
		return false;

	// One settings asset at a time per lookup; the mod list is a string search.
	static uint64_t s_hCached = 0;
	static uint64_t s_nCachedIndex = MB_CLASSMOD_COUNT;
	if (hSettings != s_hCached)
	{
		uint64_t nIndex = MB_CLASSMOD_COUNT;
		if (!v_PlayerSettings_FindModIndex(hSettings, bridge_mantle_boost_class_mod.GetString(), &nIndex))
			nIndex = MB_CLASSMOD_COUNT;
		s_hCached = hSettings;
		s_nCachedIndex = nIndex;
	}
	if (s_nCachedIndex >= MB_CLASSMOD_COUNT)
		return false;
	const uint64_t nMods = *reinterpret_cast<const uint64_t*>(p + MB_PLAYER_OFF_CLASSMODS);
	return (nMods & (1ull << s_nCachedIndex)) != 0;
}

//-----------------------------------------------------------------------------
// Per-player FSM state, indexed by edict-1 (player slot = GetEdict-1).
//-----------------------------------------------------------------------------
struct MantleBoostSlot_t
{
	int             m_nState;                   // 0 idle, 1 INVALID (hang), 3 FAILED-armed, 4 BOOST-armed
	float           m_flPrevDelta;              // previous evaluated tick's delta (apex bookkeeping)
	int             m_nTraversalSeq;            // climb counter, wraps at 16
	const char*     m_pszDecisionGate;
	float           m_flDecisionDelta;
	float           m_flDecisionAnim;
	int             m_nPublishedState;          // last state written to the replicated prop (change gate)
	float           m_flFinishTime;             // curtime of this climb's finish apply, 0 while climbing
	float           m_flLastBoostTime;          // curtime of the last forced exit jump
	bool            m_bWasGrounded;             // walking on the ground after the previous command
	uint32_t        m_nOwner;                   // entity handle of the player this slot belongs to
};
static MantleBoostSlot_t s_mantleBoost[MAX_PLAYERS];

// A slot outlives its player: a new player in the same edict starts from a clean slot.
static void MantleBoost_ClaimSlot(const CPlayer* const player, MantleBoostSlot_t& s)
{
	const uint32_t nOwner = SDKEntityState_GetHandle(player).Raw();
	if (s.m_nOwner == nOwner)
		return;
	s = MantleBoostSlot_t{};
	s.m_nOwner = nOwner;
}

void MantleBoost_LevelReset(void)
{
	memset(s_mantleBoost, 0, sizeof(s_mantleBoost));
}

// Per-class boost shape relative to the shared tuning (1 = everyone's).
struct MantleBoostProfile_t
{
	float m_flHeightScale = 1.0f;
	float m_flSprintScale = 1.0f;
};
static SDKEntityMap<MantleBoostProfile_t> s_mantleBoostProfile(ESide::Server, "mantleBoostProfile.srv");

static MantleBoostProfile_t MantleBoost_GetProfile(const CPlayer* const player)
{
	const MantleBoostProfile_t* const p = s_mantleBoostProfile.Find(player);
	return p ? *p : MantleBoostProfile_t();
}

//-----------------------------------------------------------------------------
// Packed wire value: bits 0..2 state, 3..6 traversal seq, 7..13 edict. Change-gated.
//-----------------------------------------------------------------------------
// The client predicts the climb exit from the raw state and the last view delta,
// and its tap-strafe and landing rules read the boost time.
static void MantleBoost_PublishState(CPlayer* const player, MantleBoostSlot_t& s)
{
	// The client stamps this on every forced exit jump, failed climbs included.
	const float flBoostTime = s.m_flLastBoostTime;
	if (s.m_nState == s.m_nPublishedState
		&& PlayerExtend_GetF32(player, offsetof(PlayerExtendWire, m_prevMantleAngleOffset)) == s.m_flPrevDelta
		&& PlayerExtend_GetF32(player, offsetof(PlayerExtendWire, m_lastMantleBoostTime)) == flBoostTime)
		return;

	PlayerExtend_SetI32(player, offsetof(PlayerExtendWire, m_mantleBoostState), s.m_nState);
	PlayerExtend_SetF32(player, offsetof(PlayerExtendWire, m_prevMantleAngleOffset), s.m_flPrevDelta);
	PlayerExtend_SetF32(player, offsetof(PlayerExtendWire, m_lastMantleBoostTime), flBoostTime);
	MarkEntityEdictDirty(player);
	s.m_nPublishedState = s.m_nState;
}

static void MantleBoost_FireCallback(CPlayer* const player)
{
	if (!g_pServerScript)
		return;

	const HSCRIPT hPlayerScript = player->GetScriptInstance();
	if (!hPlayerScript)
		return;

	const HSCRIPT hFunc = g_pServerScript->FindFunction("CodeCallback_OnPlayerMantleBoosted", nullptr, nullptr);
	if (!hFunc)
	{
		static bool s_bWarnedMissingCallback = false;
		if (!s_bWarnedMissingCallback)
		{
			s_bWarnedMissingCallback = true;
			Warning(eDLL_T::SERVER,
				"[MANTLE-BOOST] CodeCallback_OnPlayerMantleBoosted not found in server VM -- "
				"boost still applies, script callback skipped\n");
		}
		return;
	}

	ScriptVariant_t args[1];
	args[0] = hPlayerScript;
	ScriptErrorGuard_Execute(hFunc, args, 1, nullptr, "CodeCallback_OnPlayerMantleBoosted");
}

//-----------------------------------------------------------------------------
// CPredictedFirstPersonProxy. TraversalMove resets its sequence to the traversal
// activity on every state change and feeds it the anim progress as its cycle.
//-----------------------------------------------------------------------------
static constexpr ptrdiff_t MB_PLAYER_OFF_PROXY_HANDLE  = 25404;  // EHANDLE of the player's first-person proxy
static constexpr ptrdiff_t MB_PLAYER_OFF_ANIM_PROGRESS = 27412;  // the value TraversalMove hands the proxy as its cycle
static constexpr ptrdiff_t MB_PROXY_OFF_ATTACH_REF     = 4608;   // attachment ids cached by the proxy's OnModelChanged
static constexpr ptrdiff_t MB_PROXY_OFF_ATTACH_CAMERA  = 4612;
static constexpr ptrdiff_t MB_PROXY_OFF_ATTACH_CAMBASE = 4616;
static constexpr ptrdiff_t MB_ANIM_OFF_STUDIOHDR       = 4056;   // CStudioHdr*; +8 is the studiohdr_t
static constexpr ptrdiff_t MB_ENT_OFF_EFLAGS           = 560;
static constexpr ptrdiff_t MB_ANIM_OFF_SEQUENCE        = 4064;   // m_animSequence
static constexpr ptrdiff_t MB_ENT_OFF_ABS_ANGLES       = 1116;   // the frame GetAttachment builds bones in
static constexpr ptrdiff_t MB_VTBL_OFF_GETATTACHMENT   = 2336;   // bool GetAttachment(int id, matrix3x4_t* out), world space
static constexpr uint32_t  MB_EFL_BONECACHE_DIRTY      = 0x10000000;  // bone cache is reused within a tick unless set

typedef bool (*MantleBoost_GetAttachmentFn_t)(void* pEntity, int nIndex, matrix3x4_t* pOut);

static CBaseEntity* MantleBoost_ResolveProxy(CPlayer* const player)
{
	const uint32_t rawHandle = *reinterpret_cast<const uint32_t*>(
		reinterpret_cast<uintptr_t>(player) + MB_PLAYER_OFF_PROXY_HANDLE);
	if (rawHandle == INVALID_EHANDLE_INDEX || !g_serverEntityList)
		return nullptr;
	return reinterpret_cast<CBaseEntity*>(g_serverEntityList->LookupEntity(
		CBaseHandle::UnsafeFromIndex(static_cast<int>(rawHandle))));
}

// The ledge forward is stored in the space of the entity being climbed; the client
// rotates it to world before every use. The getter needs a live ledge entity.
static Vector3D MantleBoost_WorldForward(CPlayer* const player)
{
	const uint32_t hLedge = *reinterpret_cast<const uint32_t*>(
		reinterpret_cast<uintptr_t>(player) + MB_PLAYER_OFF_GROUND_HANDLE);
	if (!v_CPlayer__GetTraversalForwardWorld || !g_serverEntityList || hLedge == INVALID_EHANDLE_INDEX
		|| !g_serverEntityList->LookupEntity(CBaseHandle::UnsafeFromIndex(static_cast<int>(hLedge))))
		return player->Diag_TraversalForwardDir();

	float fwd[3] = { 0.0f, 0.0f, 0.0f };
	v_CPlayer__GetTraversalForwardWorld(player, fwd);
	return Vector3D(fwd[0], fwd[1], fwd[2]);
}

// Attachment rotation with the model scale taken out of its axes.
static void MantleBoost_AttachmentRotation(const matrix3x4_t& in, matrix3x4_t& out)
{
	for (int c = 0; c < 3; ++c)
	{
		const float flLen = sqrtf(in[0][c] * in[0][c] + in[1][c] * in[1][c] + in[2][c] * in[2][c]);
		const float flInv = flLen > 1e-6f ? 1.0f / flLen : 0.0f;
		for (int r = 0; r < 3; ++r)
			out[r][c] = in[r][c] * flInv;
	}
	for (int r = 0; r < 3; ++r)
		out[r][3] = 0.0f;
}

//-----------------------------------------------------------------------------
// Traversal camera pitch minus eye pitch, sampled off the proxy's own REF /
// CAMERA / CAMERA_BASE attachments at the proxy's current pose. This is
// GetTraversalViewPosition's angle path with the proxy pinned to the ledge
// basis: SA * inv(ref) * cam * inv(base) * SA^T * eye, all model-space.
//-----------------------------------------------------------------------------
static bool MantleBoost_SampleCameraDelta(CPlayer* const player,
	const QAngle& eyeAngles, float* const pflDelta)
{
	const Vector3D vecFwd = MantleBoost_WorldForward(player);
	if (vecFwd.LengthSqr() < 1e-6f)
		return false;

	CBaseEntity* const pProxy = MantleBoost_ResolveProxy(player);
	if (!pProxy)
		return false;
	uint8_t* const pProxyBytes = reinterpret_cast<uint8_t*>(pProxy);

	const uintptr_t pStudioHdr = *reinterpret_cast<const uintptr_t*>(pProxyBytes + MB_ANIM_OFF_STUDIOHDR);
	if (!pStudioHdr || !*reinterpret_cast<const uintptr_t*>(pStudioHdr + 8))
		return false;

	const int nRefId  = *reinterpret_cast<const int*>(pProxyBytes + MB_PROXY_OFF_ATTACH_REF);
	const int nCamId  = *reinterpret_cast<const int*>(pProxyBytes + MB_PROXY_OFF_ATTACH_CAMERA);
	const int nBaseId = *reinterpret_cast<const int*>(pProxyBytes + MB_PROXY_OFF_ATTACH_CAMBASE);
	if (nRefId <= 0 || nCamId <= 0 || nBaseId <= 0)
		return false;

	const MantleBoost_GetAttachmentFn_t fnGetAttachment = reinterpret_cast<MantleBoost_GetAttachmentFn_t>(
		(*reinterpret_cast<void***>(pProxy))[MB_VTBL_OFF_GETATTACHMENT / 8]);

	// The client poses the proxy's sequence at exactly the anim progress; the dedi's
	// own cycle drifts off it by up to ~5e-4, which tilts the camera. Autolayers keep
	// their own cycles.
	uint32_t* const pEFlags = reinterpret_cast<uint32_t*>(pProxyBytes + MB_ENT_OFF_EFLAGS);
	*pEFlags |= MB_EFL_BONECACHE_DIRTY;

	if (bridge_mantle_cam_exact_cycle.GetBool())
		AnimS30_SetCycleOverride(player->Diag_TraversalAnimProgress(),
			*reinterpret_cast<const int*>(pProxyBytes + MB_ANIM_OFF_SEQUENCE));

	matrix3x4_t refW, camW, baseW;
	const bool bOk = fnGetAttachment(pProxy, nRefId, &refW)
		&& fnGetAttachment(pProxy, nCamId, &camW)
		&& fnGetAttachment(pProxy, nBaseId, &baseW);
	AnimS30_SetCycleOverride(-1.0f);
	const float* const pAbsAngles = reinterpret_cast<const float*>(pProxyBytes + MB_ENT_OFF_ABS_ANGLES);
	const QAngle absAngles(pAbsAngles[0], pAbsAngles[1], pAbsAngles[2]);

	if (!bOk)
		return false;

	// World = E * model; undo the proxy's own frame so only the pose remains.
	matrix3x4_t refR, camR, baseR, E, refInv, baseInv, t0, t1, P;
	MantleBoost_AttachmentRotation(refW, refR);
	MantleBoost_AttachmentRotation(camW, camR);
	MantleBoost_AttachmentRotation(baseW, baseR);
	AngleMatrix(absAngles, E);
	MatrixSetColumn(Vector3D(0.0f, 0.0f, 0.0f), 3, E);
	MatrixInvert(refR, refInv);
	MatrixInvert(baseR, baseInv);
	ConcatTransforms(refInv, camR, t0);
	ConcatTransforms(t0, baseInv, t1);
	ConcatTransforms(t1, E, P);

	matrix3x4_t sa, saT, eyeM, a, b, c;
	VectorMatrix(vecFwd, sa);
	MatrixSetColumn(Vector3D(0.0f, 0.0f, 0.0f), 3, sa);
	MatrixInvert(sa, saT);
	AngleMatrix(eyeAngles, eyeM);
	ConcatTransforms(saT, eyeM, a);
	ConcatTransforms(P, a, b);
	ConcatTransforms(sa, b, c);

	QAngle outAngles;
	MatrixAngles(c, outAngles);
	const float flDelta = outAngles.x - eyeAngles.x;
	if (!isfinite(flDelta))
		return false;

	*pflDelta = flDelta;
	return true;
}

//-----------------------------------------------------------------------------
// The view pitch offset the client stores as m_prevMantleAngleOffset on every
// climb tick; false when the eye angles are unusable (no sample, no latch).
//-----------------------------------------------------------------------------
static bool MantleBoost_SampleLiveDelta(CPlayer* const player, const uint8_t* const mv,
	bool* const pbHaveDelta, float* const pflDelta)
{
	// Eye angles from mv, not the usercmd -- same field and offset as the client twin.
	const float* const pflEyeAngles = reinterpret_cast<const float*>(mv + MB_MV_OFF_VIEWANGLES);
	if (!isfinite(pflEyeAngles[0]) || !isfinite(pflEyeAngles[1]))
		return false;
	if (pflEyeAngles[0] < -90.1f || pflEyeAngles[0] > 90.1f)
		return false;

	// The client poses the camera only once a traversal activity is chosen (anim
	// state != 0); before that, and whenever the pose is unavailable, its view
	// angles pass through unchanged and the offset is exactly 0.
	const int nAnimState = *reinterpret_cast<const int*>(
		reinterpret_cast<uintptr_t>(player) + MB_PLAYER_OFF_TRAVERSAL_STATE);
	const QAngle eyeAngles(pflEyeAngles[0], pflEyeAngles[1], pflEyeAngles[2]);
	*pflDelta = 0.0f;
	*pbHaveDelta = nAnimState != 0 && MantleBoost_SampleCameraDelta(player, eyeAngles, pflDelta);
	if (!*pbHaveDelta)
		*pflDelta = 0.0f;
	return true;
}

//-----------------------------------------------------------------------------
// The sweet-spot window is a player setting on S30 (per class); the ConVar only
// stands in when the loaded settings layout has no such field.
//-----------------------------------------------------------------------------
static constexpr ptrdiff_t MB_PLAYER_OFF_SETTINGS_DATA = 0x5F08; // player settings data

static float MantleBoost_SweetSpotAngle(const CPlayer* const player)
{
	static uint32_t s_nOff = 0;
	static bool s_bResolved = false;
	if (!s_bResolved && Bridge_HasPlayerSettingsLayout())
	{
		s_bResolved = true;
		s_nOff = Bridge_LookupPlayerSettingsFieldOffset("mantleBoostSweetSpotAngleThreshold");
		if (s_nOff == UINT32_MAX || s_nOff >= 0x10000)
		{
			s_nOff = 0;
			Warning(eDLL_T::SERVER, "[MANTLE-BOOST] settings field mantleBoostSweetSpotAngleThreshold not in the player layout\n");
		}
	}
	const uint8_t* const pSettings = *reinterpret_cast<const uint8_t* const*>(
		reinterpret_cast<uintptr_t>(player) + MB_PLAYER_OFF_SETTINGS_DATA);
	if (!s_nOff || !pSettings)
		return bridge_mantle_boost_sweet_spot_angle.GetFloat();
	return *reinterpret_cast<const float*>(pSettings + s_nOff);
}

//-----------------------------------------------------------------------------
// Latch 3 or 4 on the first activation press while dangle gates are clear.
//-----------------------------------------------------------------------------
static void MantleBoost_EvaluateTrigger(CPlayer* const player, const uint8_t* const mv,
	MantleBoostSlot_t& s, const int slot, const bool bHaveDelta, const float flLiveDelta)
{
	// Press edge, mantle type 0, dangle clear. mv+40 is m_nButtonsPressed despite MB_MV_OFF_BUTTONS_HELD.
	const bool bButtonPressed = (*reinterpret_cast<const uint32_t*>(mv + MB_MV_OFF_BUTTONS_HELD)
		& MantleBoost_ActivationButtonMask(player)) != 0;
	const bool bMantleType = (*reinterpret_cast<const int*>(
		reinterpret_cast<uintptr_t>(player) + MB_PLAYER_OFF_TRAVERSAL_TYPE) == 0);
	const bool bDangleClear =
		(*reinterpret_cast<const uint8_t*>(reinterpret_cast<uintptr_t>(player) + MB_PLAYER_OFF_DANGLE_FORCEFALL) == 0) &&
		(*reinterpret_cast<const float*>(reinterpret_cast<uintptr_t>(player) + MB_PLAYER_OFF_DANGLE_DISMOUNT) == 0.0f);

	const float flAnim = player->Diag_TraversalAnimProgress();
	const float flProxyCycle = *reinterpret_cast<const float*>(
		reinterpret_cast<uintptr_t>(player) + MB_PLAYER_OFF_ANIM_PROGRESS);
	if (flProxyCycle != flAnim)
	{
		static bool s_bWarnedAnimField = false;
		if (!s_bWarnedAnimField)
		{
			s_bWarnedAnimField = true;
			Warning(eDLL_T::SERVER, "[MANTLE-BOOST] anim progress field mismatch (member %.3f, proxy cycle %.3f)\n",
				flAnim, flProxyCycle);
		}
	}

	if (bButtonPressed && bMantleType && bDangleClear)
	{
		// Decreasing = negative lobe rising toward zero; increasing = positive falling. No epsilon.
		const bool bDecreasingOk = flLiveDelta <= 0.0f && flLiveDelta >= s.m_flPrevDelta;
		const bool bIncreasingOk = flLiveDelta >= 0.0f && s.m_flPrevDelta >= flLiveDelta;
		const char* pszGate = bHaveDelta ? "ok" : "ok-nocam";

		// No camera pose decides on an offset of 0, as the client does.
		if (!bDecreasingOk && mantle_boost_require_increasing_view_angle.GetBool())
		{
			s.m_nState = 3;
			pszGate = "open";
		}
		else if (!bIncreasingOk && mantle_boost_require_decreasing_view_angle.GetBool())
		{
			s.m_nState = 3;
			pszGate = "dec";
		}
		else if (fabsf(flLiveDelta) >= MantleBoost_SweetSpotAngle(player))
		{
			s.m_nState = 3;
			pszGate = "angle";
		}
		else if (flAnim <= mantle_boost_min_valid_traversal_frac.GetFloat())
		{
			s.m_nState = 3;
			pszGate = "frac";
		}
		else
			s.m_nState = 4;

		s.m_pszDecisionGate = pszGate;
		s.m_flDecisionDelta = flLiveDelta;
		s.m_flDecisionAnim  = flAnim;

		static volatile LONG s_nDecisionLines = 0;
		if (bridge_mantle_boost_trig_log.GetBool() || InterlockedIncrement(&s_nDecisionLines) <= 64)
		{
			const float flRaw = player->Diag_TraversalProgress();
			const int nTravState = *reinterpret_cast<const int*>(
				reinterpret_cast<uintptr_t>(player) + MB_PLAYER_OFF_TRAVERSAL_STATE);
			Warning(eDLL_T::SERVER, "[MB-TRIG] t=%.3f travState=%d raw=%.4f anim=%.4f delta=%.4f prev=%.4f thr=%.2f gate=%s -> %d slot=%d\n",
				gpGlobals ? gpGlobals->curTime : 0.0f, nTravState, flRaw, flAnim,
				flLiveDelta, s.m_flPrevDelta, MantleBoost_SweetSpotAngle(player),
				pszGate, s.m_nState, slot);
		}
	}
}

int MantleBoost_GetState(const CPlayer* const player)
{
	if (!player)
		return 0;
	const int slot = static_cast<int>(player->GetEdict()) - 1;
	if (slot < 0 || slot >= MAX_PLAYERS)
		return 0;
	return s_mantleBoost[slot].m_nState;
}

//-----------------------------------------------------------------------------
// Finish apply: overwrite exit velocity, then one native Jump or Duck, never both.
//-----------------------------------------------------------------------------
static float MantleBoost_Gravity(void)
{
	static ConVar* s_pGravity = nullptr;
	if (!s_pGravity && g_pCVar)
		s_pGravity = g_pCVar->FindVar("sv_gravity");
	const float flGravity = s_pGravity ? s_pGravity->GetFloat() : bridge_mantle_boost_gravity.GetFloat();
	return (isfinite(flGravity) && flGravity > 0.0f) ? flGravity : bridge_mantle_boost_gravity.GetFloat();
}

int StatusEffect_LookupTypeByName(const char* const pszName)
{
	return v_MB_StatusEffect_LookupType ? v_MB_StatusEffect_LookupType(pszName) : -1;
}

// Full-boost speed and jump height scale: 2 * boost_mantle_boost severity + 1.
static float MantleBoost_StatusFactor(CPlayer* const player)
{
	static int s_nType = -1;
	if (s_nType < 0 && v_MB_StatusEffect_LookupType)
	{
		s_nType = v_MB_StatusEffect_LookupType("boost_mantle_boost");
		static bool s_bWarned = false;
		if (s_nType < 0 && !s_bWarned)
		{
			s_bWarned = true;
			Warning(eDLL_T::SERVER, "[MB] boost_mantle_boost missing from status_effect_types.txt -- "
				"status scaling uses only bridge_mantle_boost_status_severity\n");
		}
	}

	float flSeverity = 0.0f;
	if (s_nType >= 0 && GetStatusEffectSeverityAndTime && player)
	{
		float flTime = 0.0f;
		GetStatusEffectSeverityAndTime(player, s_nType, &flSeverity, &flTime, false);
	}
	if (!isfinite(flSeverity))
		flSeverity = 0.0f;
	flSeverity = fminf(fmaxf(fmaxf(flSeverity, bridge_mantle_boost_status_severity.GetFloat()), 0.0f), 1.0f);
	return flSeverity * 2.0f + 1.0f;
}

static void MantleBoost_ApplyBoost(void* const ctx, CPlayer* const player,
	MantleBoostSlot_t& s, const int slot, const Vector3D& vecFwd)
{
	uint8_t* const mv = *reinterpret_cast<uint8_t**>(reinterpret_cast<uintptr_t>(ctx) + MB_CTX_OFF_MOVEDATA);
	if (!mv)
		return;
	MantleBoostVmProbe_OnBoostStep(player, "finish");

	// Direction: mv gravity-space move dir, else traversal forward, then reflect over the ledge.
	const float* const pMoveDirGravity = reinterpret_cast<const float*>(mv + MB_MV_OFF_MOVEDIR_GRAVITY);
	Vector3D vecDir(pMoveDirGravity[0], pMoveDirGravity[1], pMoveDirGravity[2]);
	if (fmaxf(fmaxf(fabsf(vecDir.x), fabsf(vecDir.y)), fabsf(vecDir.z)) <= 0.0099999998f)
		vecDir = vecFwd;
	const float flDot = vecDir.x * vecFwd.x + vecDir.y * vecFwd.y + vecDir.z * vecFwd.z;
	if (flDot < 0.0f && isfinite(flDot))
	{
		vecDir.x -= 2.0f * flDot * vecFwd.x;
		vecDir.y -= 2.0f * flDot * vecFwd.y;
		vecDir.z -= 2.0f * flDot * vecFwd.z;
	}

	const float flDirAbs = fmaxf(fmaxf(fabsf(vecDir.x), fabsf(vecDir.y)), fabsf(vecDir.z));
	const bool bHaveDir = (flDirAbs > 0.0099999998f) && isfinite(flDirAbs);

	float flPose = 0.0f;
	float flScale = 1.0f;
	float flSpeed = bridge_mantle_boost_exit_speed.GetFloat();
	if (v_CPlayer__GetPoseSpeed_Sprint)
	{
		flPose = v_CPlayer__GetPoseSpeed_Sprint(player, 0);   // PLAYERPOSE_STANDING
		if (isfinite(flPose) && flPose > 0.0f && flPose < 2000.0f)
		{
			flScale = *reinterpret_cast<const float*>(
				reinterpret_cast<uintptr_t>(player) + MB_PLAYER_OFF_MOVE_SCALE);
			flSpeed = flPose;
		}
	}
	const MantleBoostProfile_t profile = MantleBoost_GetProfile(player);
	const float flStatusFactor = (s.m_nState == 4) ? MantleBoost_StatusFactor(player) : 1.0f;
	if (s.m_nState == 4)
		flSpeed *= bridge_mantle_boost_sprint_mult.GetFloat() * profile.m_flSprintScale * flStatusFactor;

	if (bHaveDir)
	{
		// Overwrite the native plain exit-velocity write.
		float* const pVelocity = reinterpret_cast<float*>(mv + MB_MV_OFF_VELOCITY);
		pVelocity[0] = vecDir.x * flSpeed;
		pVelocity[1] = vecDir.y * flSpeed;
		pVelocity[2] = vecDir.z * flSpeed;
	}
	else
	{
		// Both moveDir and traversalForwardDir degenerate -- keep the native
		// exit velocity; the forced jump/slide grant below still applies.
		Warning(eDLL_T::SERVER, "[MB] no usable boost direction at finish (slot %d) -- native exit velocity kept\n", slot);
	}

	if (s.m_nState == 4)
		player->MantleBoost_StampSlideTime(gpGlobals ? gpGlobals->curTime : 0.0f);

	if (s.m_nState == 4)
		MantleBoost_FireCallback(player);

	const int  nSetting    = MantleBoost_GetInputSetting(player);
	const bool bCrouchMode = (nSetting == 2);

	bool bJumped = false;
	if ((s.m_nState == 4 || !bCrouchMode) && v_CGameMovement__Jump)
	{
		uint32_t* const pHeld    = reinterpret_cast<uint32_t*>(mv + MB_MV_OFF_BUTTONS_HELD);
		const uint32_t nHeldSave = *pHeld;
		*pHeld |= IN_JUMP;

		// Never write the ctx settings block -- per-class shared data, heap corruption.
		// Push skip-window timestamp far into the past so Jump's anti-bhop gate passes.
		float* const pflSkipStamp = reinterpret_cast<float*>(
			reinterpret_cast<uintptr_t>(player) + MB_PLAYER_OFF_SKIP_TIMESTAMP);
		const float flSkipSave = *pflSkipStamp;
		*pflSkipStamp = -100000.0f;

		float* const vel = reinterpret_cast<float*>(mv + MB_MV_OFF_VELOCITY);
		const float velBefore[3] = { vel[0], vel[1], vel[2] };

		MantleBoostVmProbe_OnBoostStep(player, "pre-jump");
		v_CGameMovement__Jump(ctx);
		MantleBoostVmProbe_OnBoostStep(player, "post-jump");
		bJumped = true;

		// Recompose vz as sqrt(2*g*h) so both engines add the same number, then
		// redo the half gravity step Jump ends with (the overwrite discarded it).
		const float flHeight = (s.m_nState == 4)
			? bridge_mantle_boost_jump_height.GetFloat() * profile.m_flHeightScale * flStatusFactor
			: 56.0f;   // player_jumpHeight authored default (state 3)
		vel[2] = velBefore[2] + sqrtf(2.0f * MantleBoost_Gravity() * flHeight);
		if (v_CGameMovement__FinishGravity && gpGlobals)
			v_CGameMovement__FinishGravity(ctx, gpGlobals->frameTime);

		*pflSkipStamp = flSkipSave;
		*pHeld = nHeldSave;
		s.m_flLastBoostTime = gpGlobals ? gpGlobals->curTime : 0.0f;
	}
	else if (s.m_nState == 3 && bCrouchMode)
	{
		if (v_CGameMovement__Duck)
		{
			uint32_t* const pHeldTrue = reinterpret_cast<uint32_t*>(mv + MB_MV_OFF_BUTTONS_HELD_TRUE);
			const uint32_t nHeldTrueSave = *pHeldTrue;
			__try
			{
				*pHeldTrue |= IN_DUCK;
				v_CGameMovement__Duck(ctx);
			}
			__except (EXCEPTION_EXECUTE_HANDLER)
			{
				Warning(eDLL_T::SERVER, "[MANTLE-BOOST] CGameMovement::Duck faulted -- crouch-mode failed-attempt duck skipped\n");
			}
			*pHeldTrue = nHeldTrueSave;
		}
		else
		{
			static bool s_bWarnedNoDuck = false;
			if (!s_bWarnedNoDuck)
			{
				s_bWarnedNoDuck = true;
				Warning(eDLL_T::SERVER, "[MANTLE-BOOST] CGameMovement::Duck unavailable -- "
					"crouch-mode failed attempts get no native reaction (neither jump nor duck)\n");
			}
		}
	}

	if (s.m_nState == 4)
		player->MantleBoost_GrantSlide();
	s.m_flFinishTime = gpGlobals ? gpGlobals->curTime : 0.0f;
	MantleBoostVmProbe_OnBoostStep(player, "slide-set");

	if (bridge_mantle_boost_trig_log.GetBool())
		Msg(eDLL_T::SERVER, "[MB-CLIMB] side=ds climb=%d pred=%d auth=%d apply=%d "
			"gate=%s delta=%.2f src=proxy anim=%.3f speed=%.1f jump=%d t=%.3f slot=%d\n",
			s.m_nTraversalSeq, s.m_nState, s.m_nState, s.m_nState,
			s.m_pszDecisionGate ? s.m_pszDecisionGate : "none",
			s.m_flDecisionDelta, s.m_flDecisionAnim, flSpeed, bJumped ? 1 : 0,
			gpGlobals ? gpGlobals->curTime : 0.0f, slot);

	if (bridge_mantle_boost_apply_log.GetBool())
	{
		const float* const v = reinterpret_cast<const float*>(mv + MB_MV_OFF_VELOCITY);
		const float flMoveSpeedScale = *reinterpret_cast<const float*>(
			reinterpret_cast<uintptr_t>(player) + MB_PLAYER_OFF_MOVE_SPEED_SCALE);
		Msg(eDLL_T::SERVER, "[MB-APPLY] t=%.3f state=%d dir=(%.3f %.3f %.3f) pose=%.1f scale=%.3f mss=%.3f status=%.2f speed=%.1f vel=(%.1f %.1f %.1f) slot=%d\n",
			gpGlobals ? gpGlobals->curTime : 0.0f, s.m_nState,
			vecDir.x, vecDir.y, vecDir.z, flPose, flScale, flMoveSpeedScale, flStatusFactor, flSpeed, v[0], v[1], v[2], slot);
	}

	// Loud first fire, once per process.
	static bool s_bAnnounced = false;
	if (!s_bAnnounced)
	{
		s_bAnnounced = true;
		Warning(eDLL_T::SERVER, "[MANTLE-BOOST] FIRST FIRE -- state=%d dir=(%.2f %.2f %.2f) pose=%.1f scale=%.3f mss=%.3f speed=%.1f jump=%d slot=%d\n",
			s.m_nState, vecDir.x, vecDir.y, vecDir.z, flPose, flScale,
			*reinterpret_cast<const float*>(
				reinterpret_cast<uintptr_t>(player) + MB_PLAYER_OFF_MOVE_SPEED_SCALE),
			flSpeed, bJumped ? 1 : 0, slot);
	}
}

static char Hook_CGameMovement_TraversalMove(void* ctx, char justStarted)
{
	CPlayer* player = nullptr;
	if (ctx)
	{
		player = *reinterpret_cast<CPlayer**>(
			reinterpret_cast<uintptr_t>(ctx) + MB_CTX_OFF_PLAYER);
		if (player && justStarted)
		{
			ZipDisc_OnMantle(player);
			MantleBoostVmProbe_OnClimbStart(player);
		}
	}

	if (!mantle_boost_enabled.GetBool() || !ctx)
		return v_CGameMovement__TraversalMove(ctx, justStarted);

	if (!player || TitanGate_IsTitanPlayer(player))
		return v_CGameMovement__TraversalMove(ctx, justStarted);

	const int slot = static_cast<int>(player->GetEdict()) - 1;
	if (slot < 0 || slot >= MAX_PLAYERS)
		return v_CGameMovement__TraversalMove(ctx, justStarted);

	MantleBoostSlot_t& s = s_mantleBoost[slot];
	MantleBoost_ClaimSlot(player, s);

	// The engine's entry call is the climb boundary. m_traversalStartTime is not:
	// the clock correction re-stamps it mid-climb, which would open a new sequence
	// and wipe a latched decision.
	if (justStarted)
	{
		// Keep m_nPublishedState: wiping it would make a reset-to-0 look unchanged.
		// The boost time and the ground flag outlive the climb; the client's traversal
		// start resets only the state and the view offset.
		const MantleBoostSlot_t prev = s;
		s = MantleBoostSlot_t{};
		s.m_nPublishedState = prev.m_nPublishedState;
		s.m_nTraversalSeq = (prev.m_nTraversalSeq + 1) & 15;
		s.m_flLastBoostTime = prev.m_flLastBoostTime;
		s.m_bWasGrounded = prev.m_bWasGrounded;
		s.m_nOwner = prev.m_nOwner;
	}

	const float flProgressBefore = player->Diag_TraversalProgress();
	const float flJumpOffBefore = *reinterpret_cast<const float*>(
		reinterpret_cast<uintptr_t>(player) + MB_PLAYER_OFF_DANGLE_DISMOUNT);   // m_wallDangleJumpOffTime analog, pre-orig

	// A climb that settles into the idle hang can no longer boost (MANTLE_BOOST_STATE_INVALID).
	if (!justStarted && s.m_nState == 0 && *reinterpret_cast<const int*>(
			reinterpret_cast<uintptr_t>(player) + MB_PLAYER_OFF_TRAVERSAL_STATE) == 11)
		s.m_nState = 1;

	// S30 samples the view offset on every type-0 climb tick (the first included)
	// but latches only with canMantleBoost (the class mod).
	uint8_t* const mvTrig = *reinterpret_cast<uint8_t**>(reinterpret_cast<uintptr_t>(ctx) + MB_CTX_OFF_MOVEDATA);
	const bool bMantleType = *reinterpret_cast<const int*>(
		reinterpret_cast<uintptr_t>(player) + MB_PLAYER_OFF_TRAVERSAL_TYPE) == 0;
	if (mvTrig && s.m_nState == 0 && bMantleType)
	{
		bool bHaveDelta = false;
		float flLiveDelta = 0.0f;
		if (MantleBoost_SampleLiveDelta(player, mvTrig, &bHaveDelta, &flLiveDelta))
		{
			if (!justStarted && MantleBoost_HasClassMod(player))
				MantleBoost_EvaluateTrigger(player, mvTrig, s, slot, bHaveDelta, flLiveDelta);
			s.m_flPrevDelta = flLiveDelta;
		}
	}

	// A decided climb (>=3) must not jump off: past the mid frac a jump press stamps
	// the jump-off and finishes the climb in the same call, before progress hits 1.0.
	uint32_t* const pPressed = mvTrig ? reinterpret_cast<uint32_t*>(mvTrig + MB_MV_OFF_BUTTONS_HELD) : nullptr;
	const bool bMaskJump = pPressed && s.m_nState >= 3;
	const uint32_t nJumpSave = bMaskJump ? (*pPressed & static_cast<uint32_t>(IN_JUMP)) : 0;
	if (bMaskJump)
		*pPressed &= ~static_cast<uint32_t>(IN_JUMP);

	// A decided climb also runs to the top with forward released: TraversalMove
	// reads "pushing forward" as move input dot traversal forward > 0.1. The native
	// calls the same getter itself every tick; the finish may drop the ledge entity,
	// so the boost direction is taken before it too.
	const Vector3D vecLedgeForward = MantleBoost_WorldForward(player);
	float* const pMoveInput = mvTrig ? reinterpret_cast<float*>(mvTrig + MB_MV_OFF_MOVE_INPUT) : nullptr;
	float flMoveInputSave[3] = { 0.0f, 0.0f, 0.0f };
	bool bForceForward = false;
	if (bMaskJump && pMoveInput && v_CPlayer__GetTraversalForwardWorld)
	{
		const float fwd[3] = { vecLedgeForward.x, vecLedgeForward.y, vecLedgeForward.z };
		const float flLenSq = fwd[0] * fwd[0] + fwd[1] * fwd[1] + fwd[2] * fwd[2];
		if (isfinite(flLenSq) && flLenSq > 0.25f)
		{
			for (int i = 0; i < 3; ++i)
			{
				flMoveInputSave[i] = pMoveInput[i];
				pMoveInput[i] = fwd[i];
			}
			bForceForward = true;
		}
	}

	const char ret = v_CGameMovement__TraversalMove(ctx, justStarted);

	static int s_nPrevProbeLines = 0;
	if (justStarted)
		s_nPrevProbeLines = 0;
	if (mvTrig && bMantleType && s.m_nState == 0 && s_nPrevProbeLines < MB_PREV_PROBE_LINES_PER_CLIMB && PredWatch_ShouldLog())
	{
		bool bHaveAfter = false;
		float flAfter = 0.0f;
		if (MantleBoost_SampleLiveDelta(player, mvTrig, &bHaveAfter, &flAfter))
		{
			++s_nPrevProbeLines;
			Msg(eDLL_T::SERVER, "[MANTLE-PREV] pre=%.5f post=%.5f eyeMv=%.5f eyeStored=%.5f prog=%.4f\n", s.m_flPrevDelta, flAfter,
				*reinterpret_cast<const float*>(mvTrig + MB_MV_OFF_VIEWANGLES),
				*reinterpret_cast<const float*>(reinterpret_cast<uintptr_t>(player) + MB_PLAYER_OFF_STORED_EYE),
				player->Diag_TraversalProgress());
		}
	}

	if (bForceForward)
	{
		for (int i = 0; i < 3; ++i)
			pMoveInput[i] = flMoveInputSave[i];
	}
	if (bMaskJump)
		*pPressed |= nJumpSave;

	// Armed 3/4: clear a native jump-off stamp so auto-dismount cannot abort the pull-through.
	if (s.m_nState >= 3 && flJumpOffBefore == 0.0f)
	{
		float* const pJumpOff = reinterpret_cast<float*>(
			reinterpret_cast<uintptr_t>(player) + MB_PLAYER_OFF_DANGLE_DISMOUNT);
		if (*pJumpOff != 0.0f)
			*pJumpOff = 0.0f;
	}

	if (s.m_nState >= 3 && flProgressBefore < 1.0f && player->Diag_TraversalProgress() == 1.0f)
		MantleBoost_ApplyBoost(ctx, player, s, slot, vecLedgeForward);

	// One publish point per tick, after every transition this tick has settled.
	MantleBoost_PublishState(player, s);

	return ret;
}

// A decided climb keeps the player standing until it lands, and every forced exit
// jump holds that for 0.1s more; only a failed unduck still crouches. Duck would
// otherwise read the boost's m_sliding at speed as a crouch and start a slide.
static bool MantleBoost_DuckBlocked(const CPlayer* const player, const MantleBoostSlot_t& s)
{
	const float flCurTime = gpGlobals ? gpGlobals->curTime : 0.0f;
	if (s.m_flLastBoostTime > 0.0f && flCurTime >= s.m_flLastBoostTime
		&& flCurTime - s.m_flLastBoostTime < 0.1f)
		return true;
	if (s.m_nState < 3 || s.m_flFinishTime <= 0.0f || flCurTime < s.m_flFinishTime)
		return false;
	const float flLanded = *reinterpret_cast<const float*>(
		reinterpret_cast<uintptr_t>(player) + MB_PLAYER_OFF_TIMELASTLANDED);
	return flLanded <= s.m_flFinishTime;
}

void MantleBoost_BeforeDuck(void* const ctx, MantleBoostDuckGate_t& gate)
{
	gate.m_bActive = false;
	if (!ctx || !mantle_boost_enabled.GetBool())
		return;

	CPlayer* const player = *reinterpret_cast<CPlayer**>(reinterpret_cast<uintptr_t>(ctx) + MB_CTX_OFF_PLAYER);
	uint8_t* const mv = *reinterpret_cast<uint8_t**>(reinterpret_cast<uintptr_t>(ctx) + MB_CTX_OFF_MOVEDATA);
	if (!player || !mv)
		return;
	const int slot = static_cast<int>(player->GetEdict()) - 1;
	if (slot < 0 || slot >= MAX_PLAYERS)
		return;

	const uintptr_t p = reinterpret_cast<uintptr_t>(player);
	if (*reinterpret_cast<const int*>(p + MB_PLAYER_OFF_DUCK_STATE) != 0)
		return;
	if (!MantleBoost_DuckBlocked(player, s_mantleBoost[slot]))
		return;

	uint8_t* const pSliding = reinterpret_cast<uint8_t*>(p + MB_PLAYER_OFF_SLIDING);
	uint32_t* const pButtons = reinterpret_cast<uint32_t*>(mv + MB_MV_OFF_BUTTONS_HELD_TRUE);
	uint32_t* const pOld = reinterpret_cast<uint32_t*>(mv + MB_MV_OFF_BUTTONS_PRESSED);

	gate.m_bActive     = true;
	gate.m_nSliding    = *pSliding;
	gate.m_nButtons    = *pButtons;
	gate.m_nOldButtons = *pOld;

	// Keep the duck-button edge so the toggle logic still sees a press or release.
	const uint32_t nEdge = (*pButtons ^ *pOld) & static_cast<uint32_t>(IN_DUCK);
	*pSliding = 0;
	*pButtons &= ~static_cast<uint32_t>(IN_DUCK);
	*pOld = (*pOld & ~static_cast<uint32_t>(IN_DUCK)) | nEdge;
}

void MantleBoost_AfterDuck(void* const ctx, const MantleBoostDuckGate_t& gate)
{
	if (!gate.m_bActive)
		return;

	CPlayer* const player = *reinterpret_cast<CPlayer**>(reinterpret_cast<uintptr_t>(ctx) + MB_CTX_OFF_PLAYER);
	uint8_t* const mv = *reinterpret_cast<uint8_t**>(reinterpret_cast<uintptr_t>(ctx) + MB_CTX_OFF_MOVEDATA);

	*reinterpret_cast<uint32_t*>(mv + MB_MV_OFF_BUTTONS_HELD_TRUE) = gate.m_nButtons;
	*reinterpret_cast<uint32_t*>(mv + MB_MV_OFF_BUTTONS_PRESSED) = gate.m_nOldButtons;

	// A blocked unduck may have begun a real slide; that one stands.
	uint8_t* const pSliding = reinterpret_cast<uint8_t*>(reinterpret_cast<uintptr_t>(player) + MB_PLAYER_OFF_SLIDING);
	if (!*pSliding)
		*pSliding = gate.m_nSliding;
}

static constexpr ptrdiff_t MB_PLAYER_OFF_FLAGS    = 0x234;  // m_fFlags
static constexpr ptrdiff_t MB_PLAYER_OFF_MOVETYPE = 0x308;
static constexpr uint32_t  MB_FL_ONGROUND         = 0x1;
static constexpr uint8_t   MB_MOVETYPE_WALK       = 2;

// The S30 client's landing reset clears any decided state when it touches ground
// again: a failed climb as it finishes on the ledge, a boost when it lands.
void MantleBoost_PostRunCommand(const CPlayer* const player)
{
	if (!player)
		return;
	const int slot = static_cast<int>(player->GetEdict()) - 1;
	if (slot < 0 || slot >= MAX_PLAYERS)
		return;

	MantleBoostSlot_t& s = s_mantleBoost[slot];
	MantleBoost_ClaimSlot(player, s);
	const uint8_t* const p = reinterpret_cast<const uint8_t*>(player);
	const bool bGrounded = p[MB_PLAYER_OFF_MOVETYPE] == MB_MOVETYPE_WALK
		&& (*reinterpret_cast<const uint32_t*>(p + MB_PLAYER_OFF_FLAGS) & MB_FL_ONGROUND) != 0;
	const bool bLanded = bGrounded && !s.m_bWasGrounded;
	s.m_bWasGrounded = bGrounded;
	if (!bLanded || s.m_nState < 3)
		return;

	s.m_nState = 0;
	MantleBoost_PublishState(const_cast<CPlayer*>(player), s);
}

// A glide or jetpack start ends a decided climb state as well.
void MantleBoost_OnAirAbilityStart(const CPlayer* const player)
{
	if (!player)
		return;
	const int slot = static_cast<int>(player->GetEdict()) - 1;
	if (slot < 0 || slot >= MAX_PLAYERS)
		return;

	MantleBoostSlot_t& s = s_mantleBoost[slot];
	if (s.m_nState == 0)
		return;
	s.m_nState = 0;
	MantleBoost_PublishState(const_cast<CPlayer*>(player), s);
}

bool MantleBoost_ShouldSuppressTapStrafe(const CPlayer* const player)
{
	if (!mantle_boost_enabled.GetBool() || !mantle_boost_disables_tap_strafes.GetBool() || !player)
		return false;

	const int slot = static_cast<int>(player->GetEdict()) - 1;
	if (slot < 0 || slot >= MAX_PLAYERS)
		return false;

	return s_mantleBoost[slot].m_nState == 4;
}

void VMantleBoostBridge::GetAdr(void) const
{
	LogFunAdr("CGameMovement::TraversalMove", v_CGameMovement__TraversalMove);
	LogFunAdr("CGameMovement::Jump", v_CGameMovement__Jump);
	LogFunAdr("CGameMovement::Duck", v_CGameMovement__Duck);
	LogFunAdr("CGameMovement::FinishGravity", v_CGameMovement__FinishGravity);
	LogFunAdr("CPlayer::GetPoseSpeed_Sprint", v_CPlayer__GetPoseSpeed_Sprint);
	LogFunAdr("PlayerSettings_FindModIndex (mantle boost)", v_PlayerSettings_FindModIndex);
	LogFunAdr("CPlayer::GetTraversalForwardWorld", v_CPlayer__GetTraversalForwardWorld);
}

void VMantleBoostBridge::GetFun(void) const
{
	Module_FindPattern(g_GameDll, "48 8B C4 88 50 ?? 55")
		.GetPtr(v_CGameMovement__TraversalMove);

	Module_FindPattern(g_GameDll, "40 55 57 48 8D AC 24 ?? ?? ?? ?? 48 81 EC ?? ?? ?? ?? 48 8B 51")
		.GetPtr(v_CGameMovement__Jump);

	Module_FindPattern(g_GameDll, "48 8B C4 57 48 81 EC ? ? ? ? 4C 8B 41")
		.GetPtr(v_CGameMovement__Duck);

	// Half gravity step after a jump (Jump calls it with the frame time). The
	// prologue plus the +0x5B8 settings read is unique; the client twin differs.
	Module_FindPattern(g_GameDll,
		"40 53 48 81 EC 80 00 00 00 48 8B 51 08 48 8B D9 0F 29 74 24 70 F3 0F 10 35 ?? ?? ?? ?? "
		"0F 29 7C 24 60 0F 57 FF F3 0F 10 92 B8 05 00 00")
		.GetPtr(v_CGameMovement__FinishGravity);

	// Whole-body pattern; sprintspeed field offset separates it from the Normal twin.
	Module_FindPattern(g_GameDll,
		"F3 0F 10 81 34 61 00 00 4C 8B C1 8B 0D 9B 2B 79 01 85 C9 79 2D "
		"4D 8B 80 08 5F 00 00 8B C1 0F BA F0 1F 42 8B 4C 00 04 8B 05 87 2B 79 01 "
		"49 03 C8 0F AF C2 48 03 C1 8B 0D 24 0E 79 01 F3 0F 59 04 01 C3")
		.GetPtr(v_CPlayer__GetPoseSpeed_Sprint);
	if (!v_CPlayer__GetPoseSpeed_Sprint)
		Warning(eDLL_T::SERVER, "[MANTLE-BOOST] GetPoseSpeed_Sprint pattern unresolved -- "
			"boost exit speed falls back to bridge_mantle_boost_exit_speed\n");

	// Settings handle + mod name -> index into the settings' mod list (same function as
	// entity_script_ext.cpp's AddPlayerClassMod).
	Module_FindPattern(g_GameDll,
		"48 89 74 24 10 57 44 8B D1 48 8B FA 41 81 E2 FF FF 03 00 48 8D 15")
		.GetPtr(v_PlayerSettings_FindModIndex);
	if (!v_PlayerSettings_FindModIndex)
		Warning(eDLL_T::SERVER, "[MANTLE-BOOST] PlayerSettings_FindModIndex pattern unresolved -- "
			"mantle_boost_require_class_mod cannot apply\n");
	// Siblings share the prologue; the ledge-local field offset (+0x66D8) separates them.
	Module_FindPattern(g_GameDll,
		"48 89 5C 24 ?? 48 89 74 24 ?? 57 48 83 EC ?? 44 8B 81 ?? ?? ?? ?? 48 8B F2 48 8B F9 "
		"41 83 F8 FF 74 ?? 41 0F B7 C0 41 C1 E8 10 48 8D 1C 40 48 03 DB 48 8D 05 ?? ?? ?? ?? "
		"44 39 44 D8 08 75 06 48 8B 1C D8 EB 02 33 DB 8B 83 ?? ?? ?? ?? C1 E8 0B A8 01 74 08 "
		"48 8B CB E8 ?? ?? ?? ?? F3 0F 10 93 ?? ?? ?? ?? 48 8B C6 F3 0F 59 97 D8 66 00 00")
		.GetPtr(v_CPlayer__GetTraversalForwardWorld);
	if (!v_CPlayer__GetTraversalForwardWorld)
		Warning(eDLL_T::SERVER, "[MANTLE-BOOST] traversal forward getter unresolved -- "
			"a decided climb stalls when forward is released\n");

	Module_FindPattern(g_GameDll,
		"48 89 5C 24 ?? 44 8B 1D ?? ?? ?? ?? 45 33 C9 48 8B D9 45 85 DB 7E ?? "
		"4C 8D 15 ?? ?? ?? ?? 66 90 49 8B 12")
		.GetPtr(v_MB_StatusEffect_LookupType);
	if (!v_MB_StatusEffect_LookupType)
		Warning(eDLL_T::SERVER, "[MANTLE-BOOST] status-effect lookup unresolved -- "
			"boost_mantle_boost scaling uses only bridge_mantle_boost_status_severity\n");

	if (!v_CGameMovement__TraversalMove)
		Warning(eDLL_T::SERVER, "[MANTLE-BOOST] CGameMovement::TraversalMove pattern unresolved -- mantle boost disabled\n");
	if (!v_CGameMovement__Jump)
		Warning(eDLL_T::SERVER, "[MANTLE-BOOST] CGameMovement::Jump pattern unresolved -- forced boost jump disabled\n");
	if (!v_CGameMovement__FinishGravity)
		Warning(eDLL_T::SERVER, "[MANTLE-BOOST] CGameMovement::FinishGravity pattern unresolved -- boost exit vz misses the half gravity step\n");
	if (!v_CGameMovement__Duck)
		Warning(eDLL_T::SERVER, "[MANTLE-BOOST] CGameMovement::Duck pattern unresolved -- crouch-mode failed-attempt duck disabled\n");
}

void VMantleBoostBridge::Detour(const bool bAttach) const
{
	if (v_CGameMovement__TraversalMove)
		DetourSetup(&v_CGameMovement__TraversalMove, &Hook_CGameMovement_TraversalMove, bAttach);
}


//-----------------------------------------------------------------------------
// Purpose: player.SetMantleBoostProfile( float heightScale, float sprintScale )
//-----------------------------------------------------------------------------
static SQRESULT Script_SetMantleBoostProfile(HSQUIRRELVM v)
{
	void* pPlayer = nullptr;
	if (!v_sq_getentity(v, reinterpret_cast<SQEntity*>(&pPlayer)) || !pPlayer)
		return SQ_ERROR;

	SQFloat flHeight = 1.0f, flSprint = 1.0f;
	if (SQ_FAILED(sq_getfloat(v, 2, &flHeight)) || SQ_FAILED(sq_getfloat(v, 3, &flSprint)))
		return SQ_ERROR;

	// Script input: keep it finite and inside a sane band.
	const auto clampScale = [](const float f) { return isfinite(f) ? fminf(fmaxf(f, 0.25f), 4.0f) : 1.0f; };
	MantleBoostProfile_t& profile = s_mantleBoostProfile[pPlayer];
	profile.m_flHeightScale = clampScale(flHeight);
	profile.m_flSprintScale = clampScale(flSprint);

	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

void MantleBoost_RegisterScriptFunctions(ScriptClassDescriptor_t* playerStruct)
{
	if (!playerStruct)
		return;

	playerStruct->AddFunction(
		"SetMantleBoostProfile",
		"Script_SetMantleBoostProfile",
		"Scales this player's full mantle boost jump height and exit sprint multiplier",
		"void",
		"float heightScale, float sprintScale",
		false,
		Script_SetMantleBoostProfile);
}
