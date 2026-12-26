//=============================================================================//
//
// Purpose: hover vehicle (Trident) server sim, sidecar, natives, and command hook.
//
//=============================================================================//
#include "core/stdafx.h"

#include "hover_vehicle.h"
#include "hover_vehicle_triggers.h"
#include "hover_vehicle_physics.h"
#include "hover_vehicle_fx.h"
#include "player.h"
#include "baseentity.h"
#include "entitylist.h"
#include "game/shared/edict_dirty.h"
#include "game/shared/sdk_entity_state.h"
#include "game/shared/usercmd.h"
#include "game/shared/collisionproperty.h"
#include "game/shared/util_shared.h"
#include "game/shared/weapon_script_vars.h"
#include "tier1/cvar.h"
#include "vscript/languages/squirrel_re/include/sqvm.h"
#include "vscript/languages/squirrel_re/vsquirrel.h"
#include "vscript/languages/squirrel_re/include/squirrel.h"
#include "vscript/languages/squirrel_re/include/sqstring.h"
#include "game/shared/vscript_gamedll_defs.h"
#include "vscript_server.h"
#include "vscript_server_natives.h"
#include "script_error_guard.h"
#include "track_entity.h"
#include "rtech/playlists/playlists.h"
#include "mathlib/mathlib.h"
#include "public/cmodel.h"
#include "public/gametrace.h"
#include "public/engine/IEngineTrace.h"
#include "engine/enginetrace.h"
#include "public/edict.h"
#include "tier1/convar.h"
#include "game/shared/activity.h"
#include <atomic>
#include <cmath>
#include <cstring>

#include "game/server/game_globals.h"
#include "game/server/util_server.h"

//-----------------------------------------------------------------------------
class CHoverEntityAccess : public CBaseEntity
{
public:
	using CBaseEntity::m_iClassname;
	using CBaseEntity::m_vecViewOffset;
	using CBaseEntity::m_CollisionGroup;
	using CBaseEntity::m_hMoveParent;
	using CBaseEntity::m_vecAngVelocity;
	using CBaseEntity::m_rgflCoordinateFrame;
	using CBaseEntity::m_entIndex;
	using CBaseEntity::m_iHealth;
	using CBaseEntity::m_iMaxHealth;
	using CBaseEntity::m_baseTakeDamage;
};

//-----------------------------------------------------------------------------
static SDKEntityMap<HoverVehicleState> s_hoverMap(ESide::Server, "hoverVehicle.srv");

// Passengers carry no CPlayer vehicle handle: the engine wipes the command of any player
// holding one, which would stop a passenger from shooting.
struct HoverPassenger
{
	int32_t m_nVehicle = -1;
	float m_flMountTime = 0.0f;
	bool m_bExiting = false;
};
static SDKEntityMap<HoverPassenger> s_passengerMap(ESide::Server, "hoverPassenger.srv");

static void (*v_CBaseEntity_SetAbsOrigin)(void* pEntity, const float* pAbsOrigin) = nullptr;
static void (*v_CBaseEntity_SetAbsVelocity)(void* pEntity, const Vector3D* pVelocity) = nullptr;
static void (*v_CBaseEntity_SetAbsAngles)(void* pEntity, const QAngle* pAngles) = nullptr;
static void (__fastcall* v_Vehicle_ProcessUserCommand)(void* pVehicle, unsigned int* pPlayerHandle, CUserCmd* pCmd) = nullptr;

// CBaseAnimating by sequence or activity name. Play and Duration raise a script error
// for a name the model lacks, so both are only called after HasActivity.
static void (*v_Anim_NonScriptedPlay)(void* pEntity, const char* pszName) = nullptr;
static bool (*v_Anim_HasActivity)(void* pEntity, const char* pszName) = nullptr;
static float (*v_Anim_SequenceDuration)(void* pEntity, const char* pszName) = nullptr;
static int (*v_Anim_LookupPoseParameter)(void* pEntity, const char* pszName) = nullptr;
static void (*v_Anim_SetPoseParameter)(void* pEntity, int nIndex, float flValue) = nullptr;
static void (*v_CBaseEntity_SetLocalOriginAndAngles)(void* pEntity, const Vector3D* pOrigin, const QAngle* pAngles) = nullptr;
static void (*v_CCollisionProperty_SetCollisionBounds)(void* pCollision, const Vector3D* pMins, const Vector3D* pMaxs) = nullptr;
// Re-derive the partition mask and reinsert the collideable; a raw write leaves the car
// in whatever spatial lists its spawn solid type put it in.
static void (*v_CCollisionProperty_SetSolid)(void* pCollision, int nSolidType) = nullptr;
static void (*v_CCollisionProperty_SetSolidFlags)(void* pCollision, int nFlags) = nullptr;
static void (*v_CBaseEntity_SetCollisionGroup)(void* pEntity, int nGroup) = nullptr;

// The engine's slide-and-step move: slides the shape along vel for flTime, tries the same
// move raised by flStep along the context's up axis, and keeps the better of the two.
struct HoverMoveContext
{
	void* pPassEntity;
	float up[3];
	int nSolidType;
	Vector3D mins;
	Vector3D maxs;
	float rayUp[3];
	uint32_t nMask;
	int nCollisionGroup;
	float flHalfLength;
	ITraceFilter* pFilter;
	void* pReserved;
};
static_assert(offsetof(HoverMoveContext, nSolidType) == 0x14, "move context layout");
static_assert(offsetof(HoverMoveContext, mins) == 0x18, "move context layout");
static_assert(offsetof(HoverMoveContext, rayUp) == 0x30, "move context layout");
static_assert(offsetof(HoverMoveContext, nMask) == 0x3C, "move context layout");
static_assert(offsetof(HoverMoveContext, flHalfLength) == 0x44, "move context layout");
static_assert(offsetof(HoverMoveContext, pFilter) == 0x48, "move context layout");
static_assert(offsetof(HoverMoveContext, pReserved) == 0x50, "move context layout");
static void (*v_Move_SlideAndStep)(HoverMoveContext* pCtx, Vector3D* pPos, Vector3D* pVel, Vector3D* pOutDelta,
	float flTime, float flStep, trace_t* pFirstHit, bool bFlag, void* pReserved) = nullptr;

// The three pieces that move is built from: the slide along a velocity, the context's
// trace, and the settle of a trace that ended on a surface.
static void (*v_Move_Slide)(HoverMoveContext* pCtx, Vector3D* pPos, Vector3D* pVel, float flTime,
	const trace_t* pFirstHit, bool bFlag, void* pReserved, const float* pUp) = nullptr;
static void (*v_Move_Trace)(HoverMoveContext* pCtx, const Vector3D* pStart, const Vector3D* pEnd, trace_t* pTrace) = nullptr;
static void (*v_Move_Settle)(HoverMoveContext* pCtx, Vector3D* pPos, Vector3D* pDelta, float flScale,
	trace_t* pTrace, bool bFlag) = nullptr;
static constexpr ptrdiff_t kSlideAndStepCallSlide = 0x17D;
static constexpr ptrdiff_t kSlideAndStepCallTrace = 0x225;
static constexpr ptrdiff_t kSlideAndStepCallSettle = 0x641;

static constexpr ptrdiff_t kEntOffGroundEntity = 964; // CBaseEntity m_hGroundEntity
static constexpr int kSolidFlagHighDetail = 0x2000;

static ConVar* s_pCvGravity = nullptr;

// The client reads these through net_SetConVar, so name, default and the replicated
// flag must match its own registration.
static constexpr int kHoverCvFlags = FCVAR_RELEASE | FCVAR_REPLICATED;
static ConVar hover_vehicle_air_brake_style("hover_vehicle_air_brake_style", "0", kHoverCvFlags, "0 = 0x30000 buttons air brake, 1 = 0x4000004.");
static ConVar hover_vehicle_air_jump("hover_vehicle_air_jump", "0", kHoverCvFlags, "Allow the hover vehicle jump while airborne.");
static ConVar hover_vehicle_banking_effects("hover_vehicle_banking_effects", "1", kHoverCvFlags, "");
static ConVar hover_vehicle_boost_collision_delay("hover_vehicle_boost_collision_delay", "1.0", kHoverCvFlags, "Seconds after a boost collision before boost resumes.");
static ConVar hover_vehicle_boost_collision_tolerance("hover_vehicle_boost_collision_tolerance", "55.0", kHoverCvFlags, "");
static ConVar hover_vehicle_boost_direction_style("hover_vehicle_boost_direction_style", "2", kHoverCvFlags, "0 vehicle yaw, 1 stick, 2 view, 3 velocity.");
static ConVar hover_vehicle_boost_direction_style_freelook("hover_vehicle_boost_direction_style_freelook", "0", kHoverCvFlags, "Boost direction style while the driver free-looks.");
static ConVar hover_vehicle_boost_max_vert_speed("hover_vehicle_boost_max_vert_speed", "600.0", kHoverCvFlags, "");
static ConVar hover_vehicle_boost_on_hold("hover_vehicle_boost_on_hold", "1", kHoverCvFlags, "Boost drains a budget while held.");
static ConVar hover_vehicle_boost_speed_decay_with_pitch("hover_vehicle_boost_speed_decay_with_pitch", "1", kHoverCvFlags, "");
static ConVar hover_vehicle_boost_style("hover_vehicle_boost_style", "0", kHoverCvFlags, "Boost button: 0 = 0x1, 1 = 0x8000, 2 = 0x8001.");
static ConVar hover_vehicle_boost_vert_jump_pad_delay("hover_vehicle_boost_vert_jump_pad_delay", "5.0", kHoverCvFlags, "");
static ConVar hover_vehicle_collision_damage_debounce("hover_vehicle_collision_damage_debounce", "1.0", kHoverCvFlags, "");
static ConVar hover_vehicle_collision_force("hover_vehicle_collision_force", "3000.0", kHoverCvFlags, "");
static ConVar hover_vehicle_collision_min_speed_threshold_vert("hover_vehicle_collision_min_speed_threshold_vert", "300.0", kHoverCvFlags, "");
static ConVar hover_vehicle_collision_player_damage("hover_vehicle_collision_player_damage", "0.0", kHoverCvFlags, "");
static ConVar hover_vehicle_collision_player_damage_boost_only("hover_vehicle_collision_player_damage_boost_only", "0", kHoverCvFlags, "");
static ConVar hover_vehicle_disembark_eye_angles_are_world_angles("hover_vehicle_disembark_eye_angles_are_world_angles", "1", kHoverCvFlags, "");
static ConVar hover_vehicle_eject_enabled("hover_vehicle_eject_enabled", "0", kHoverCvFlags, "");
static ConVar hover_vehicle_full_recharge_on_zero_boost("hover_vehicle_full_recharge_on_zero_boost", "1", kHoverCvFlags, "");
static ConVar hover_vehicle_glide_air_accel("hover_vehicle_glide_air_accel", "250.0", kHoverCvFlags, "");
static ConVar hover_vehicle_glide_check_max_air_time("hover_vehicle_glide_check_max_air_time", "1", kHoverCvFlags, "");
static ConVar hover_vehicle_glide_debounce("hover_vehicle_glide_debounce", "0.5", kHoverCvFlags, "");
static ConVar hover_vehicle_glide_debug("hover_vehicle_glide_debug", "0", kHoverCvFlags, "");
static ConVar hover_vehicle_glide_descent_speed("hover_vehicle_glide_descent_speed", "120.0", kHoverCvFlags, "");
static ConVar hover_vehicle_glide_height_check_dist("hover_vehicle_glide_height_check_dist", "1000.0", kHoverCvFlags, "");
static ConVar hover_vehicle_glide_max_duration("hover_vehicle_glide_max_duration", "5.0", kHoverCvFlags, "");
static ConVar hover_vehicle_glide_max_thrust("hover_vehicle_glide_max_thrust", "0.9", kHoverCvFlags, "");
static ConVar hover_vehicle_glide_max_total_air_time("hover_vehicle_glide_max_total_air_time", "15.0", kHoverCvFlags, "");
static ConVar hover_vehicle_glide_min_height("hover_vehicle_glide_min_height", "-1.0", kHoverCvFlags, "");
static ConVar hover_vehicle_glide_min_thrust("hover_vehicle_glide_min_thrust", "0.4", kHoverCvFlags, "");
static ConVar hover_vehicle_glide_post_jump_delay("hover_vehicle_glide_post_jump_delay", "0.5", kHoverCvFlags, "");
static ConVar hover_vehicle_glide_single_press("hover_vehicle_glide_single_press", "0", kHoverCvFlags, "");
static ConVar hover_vehicle_glide_thrust_speed("hover_vehicle_glide_thrust_speed", "8.0", kHoverCvFlags, "");
static ConVar hover_vehicle_glide_tightness_down("hover_vehicle_glide_tightness_down", "0.25", kHoverCvFlags, "");
static ConVar hover_vehicle_glide_tightness_up("hover_vehicle_glide_tightness_up", "0.1", kHoverCvFlags, "");
static ConVar hover_vehicle_glide_to_min_thrust_duration("hover_vehicle_glide_to_min_thrust_duration", "2.5", kHoverCvFlags, "");
static ConVar hover_vehicle_glide_type("hover_vehicle_glide_type", "3", kHoverCvFlags, "0 off, 1 thrust, 2 capped descent, 3 thrust ramp.");
static ConVar hover_vehicle_glide_when_ascending("hover_vehicle_glide_when_ascending", "1", kHoverCvFlags, "");
static ConVar hover_vehicle_gravity_lift_eject("hover_vehicle_gravity_lift_eject", "1", kHoverCvFlags, "");
static ConVar hover_vehicle_ground_effects("hover_vehicle_ground_effects", "1", kHoverCvFlags, "");
static ConVar hover_vehicle_health_start_on("hover_vehicle_health_start_on", "1", kHoverCvFlags, "");
static ConVar hover_vehicle_hover_height("hover_vehicle_hover_height", "38.0", kHoverCvFlags, "Hover height with a driver.");
static ConVar hover_vehicle_hover_height_parked("hover_vehicle_hover_height_parked", "10.0", kHoverCvFlags, "Hover height without a driver.");
static ConVar hover_vehicle_jump_effect_min_time("hover_vehicle_jump_effect_min_time", "0.5", kHoverCvFlags, "");
static ConVar hover_vehicle_jump_on_hold("hover_vehicle_jump_on_hold", "0", kHoverCvFlags, "");
static ConVar hover_vehicle_player_pushaway_damage_max("hover_vehicle_player_pushaway_damage_max", "50.0", kHoverCvFlags, "");
static ConVar hover_vehicle_player_pushaway_damage_min("hover_vehicle_player_pushaway_damage_min", "5.0", kHoverCvFlags, "");
static ConVar hover_vehicle_player_pushaway_speed_based_damage("hover_vehicle_player_pushaway_speed_based_damage", "0", kHoverCvFlags, "");
static ConVar hover_vehicle_player_pushaway_speed_max("hover_vehicle_player_pushaway_speed_max", "1400.0", kHoverCvFlags, "");
static ConVar hover_vehicle_player_pushaway_speed_min("hover_vehicle_player_pushaway_speed_min", "300.0", kHoverCvFlags, "");
static ConVar hover_vehicle_reset_camera_while_embarking("hover_vehicle_reset_camera_while_embarking", "0", kHoverCvFlags, "");
static ConVar hover_vehicle_yaw_nospring_smoothtime("hover_vehicle_yaw_nospring_smoothtime", "0.3", kHoverCvFlags, "");
static ConVar hover_vehicle_yaw_nospring_smoothtime_boosting("hover_vehicle_yaw_nospring_smoothtime_boosting", "0.7", kHoverCvFlags, "");
static ConVar hover_vehicle_yaw_spring_enabled("hover_vehicle_yaw_spring_enabled", "0", kHoverCvFlags, "");

// Command numbers repeat across clients, so the key also carries the tick and buttons.
static constexpr int kHoverFtRing = 256;

struct HoverCmdFtRec
{
	int nCmd = 0;
	int nTick = 0;
	int nButtons = 0;
	float flFt = 0.0f;
};

static HoverCmdFtRec s_cmdFt[kHoverFtRing];
static int s_cmdFtWrite = 0;

// Physics hull bounds of the two-passenger vehicle model. The bottom sits above the
// origin, so the hover spring alone holds the car clear of the ground.
static const Vector3D kHoverHullMins(-119.275f, -67.936f, 5.153f);
static const Vector3D kHoverHullMaxs(162.800f, 67.936f, 97.571f);

// Convex physics hull of the two-passenger vehicle model, the body the client moves and
// collides.
static const Vector3D kHoverHullVerts[] =
{
	{ -119.275f, -12.520f, 38.766f }, { -119.275f, -10.655f, 49.504f }, { -119.275f, 10.655f, 49.504f },
	{ -119.275f, 12.520f, 38.766f }, { -115.901f, -7.666f, 58.595f }, { -115.901f, 7.666f, 58.595f },
	{ -114.513f, -18.917f, 35.968f }, { -114.513f, -18.917f, 44.714f }, { -114.513f, 18.917f, 35.968f },
	{ -114.513f, 18.917f, 44.714f }, { -114.247f, -14.019f, 53.550f }, { -114.247f, 14.019f, 53.550f },
	{ -77.249f, -23.809f, 87.155f }, { -77.249f, 23.809f, 87.155f }, { -72.125f, -31.785f, 85.884f },
	{ -72.125f, 31.785f, 85.884f }, { -70.260f, -23.088f, 90.576f }, { -70.260f, 23.088f, 90.576f },
	{ -53.401f, -47.927f, 24.912f }, { -53.401f, -47.927f, 36.112f }, { -53.401f, 47.927f, 24.912f },
	{ -53.401f, 47.927f, 36.112f }, { -35.796f, -44.480f, 93.154f }, { -35.796f, 44.480f, 93.154f },
	{ -35.383f, 37.283f, 97.571f }, { -35.382f, -37.283f, 97.571f }, { 36.628f, -67.936f, 5.153f },
	{ 36.628f, -67.936f, 16.168f }, { 36.628f, 67.936f, 5.153f }, { 36.628f, 67.936f, 16.168f },
	{ 38.465f, -63.990f, 72.641f }, { 38.465f, 63.990f, 72.641f }, { 39.287f, -57.438f, 77.149f },
	{ 39.287f, 57.438f, 77.149f }, { 77.593f, -67.936f, 5.153f }, { 77.593f, 67.936f, 5.153f },
	{ 78.188f, -67.936f, 16.456f }, { 78.188f, 67.936f, 16.456f }, { 85.032f, -63.900f, 60.457f },
	{ 85.032f, 63.900f, 60.457f }, { 85.829f, -58.599f, 64.850f }, { 85.829f, 58.599f, 64.850f },
	{ 132.805f, -48.156f, 5.153f }, { 132.805f, 48.156f, 5.153f }, { 135.926f, -47.450f, 18.588f },
	{ 135.926f, 47.450f, 18.588f }, { 137.572f, -43.551f, 44.821f }, { 137.572f, 43.551f, 44.821f },
	{ 142.354f, -34.719f, 47.966f }, { 142.354f, 34.719f, 47.966f }, { 142.671f, -41.730f, 7.362f },
	{ 142.671f, 41.730f, 7.362f }, { 144.211f, -42.472f, 19.593f }, { 144.211f, 42.472f, 19.593f },
	{ 145.053f, -40.201f, 42.309f }, { 145.053f, 40.201f, 42.309f }, { 150.993f, -34.075f, 9.727f },
	{ 150.993f, 34.075f, 9.727f }, { 155.639f, -31.224f, 21.149f }, { 155.639f, 31.224f, 21.149f },
	{ 155.794f, -17.536f, 43.603f }, { 155.794f, 17.536f, 43.603f }, { 156.198f, -24.433f, 15.135f },
	{ 156.198f, 24.433f, 15.135f }, { 157.816f, -20.295f, 38.024f }, { 157.816f, 20.295f, 38.024f },
	{ 159.834f, -19.950f, 22.454f }, { 159.834f, 19.950f, 22.454f }, { 161.194f, 7.783f, 41.850f },
	{ 161.195f, -7.783f, 41.850f }, { 162.800f, -10.443f, 36.350f }, { 162.800f, 10.443f, 36.350f },
};
static constexpr int kHoverHullVertCount = static_cast<int>(sizeof(kHoverHullVerts) / sizeof(kHoverHullVerts[0]));

// Points along the hull's edges and across its faces, so a world edge reaching into the
// body between two vertices is still found.
static const Vector3D kHoverHullSamples[] =
{
	{ -83.957f, 33.422f, 30.440f }, { -23.828f, 48.328f, 17.479f }, { 6.400f, 58.132f, 11.316f },
	{ 62.147f, 61.294f, 68.745f }, { 62.558f, -58.019f, 70.999f }, { -10.768f, -48.799f, 87.819f },
	{ 14.259f, -53.119f, 82.484f }, { -44.599f, -46.203f, 64.633f }, { -22.779f, -53.281f, 48.288f },
	{ 7.843f, -58.636f, 60.465f }, { -53.960f, -38.133f, 89.519f }, { -62.763f, -39.856f, 60.998f },
	{ -83.957f, -33.422f, 40.413f }, { -93.319f, -25.351f, 65.299f }, { -94.013f, 19.726f, 72.239f },
	{ 57.408f, -67.936f, 16.312f }, { 58.327f, -65.963f, 44.549f }, { 37.547f, -65.963f, 44.404f },
	{ -23.391f, -54.597f, 29.464f }, { 6.618f, -61.266f, 22.816f }, { 81.610f, -65.918f, 38.457f },
	{ 106.760f, 57.693f, 11.870f }, { -5.080f, 42.612f, 89.391f }, { 25.223f, 47.941f, 81.210f },
	{ 37.547f, 65.963f, 44.404f }, { -22.779f, 53.281f, 48.288f }, { 7.843f, 58.636f, 60.465f },
	{ -23.391f, 54.597f, 29.464f }, { -70.260f, 0.000f, 90.576f }, { -52.822f, 7.098f, 94.073f },
	{ -52.822f, 30.186f, 94.073f }, { -35.383f, 12.428f, 97.571f }, { -35.382f, -12.428f, 97.571f },
	{ 25.223f, -47.941f, 81.210f }, { -11.140f, -18.107f, 91.027f }, { 13.102f, 1.070f, 84.483f },
	{ 37.345f, 20.246f, 77.938f }, { 61.587f, 39.423f, 71.394f }, { 85.829f, -29.299f, 64.850f },
	{ 85.829f, 0.000f, 64.850f }, { 85.829f, 29.300f, 64.850f }, { -23.828f, -48.328f, 17.479f },
	{ 13.711f, 57.487f, 79.479f }, { -44.599f, 46.203f, 64.633f }, { -62.763f, 39.856f, 60.998f },
	{ 111.701f, 51.075f, 54.835f }, { 110.479f, 55.675f, 39.523f }, { 142.354f, 0.000f, 47.966f },
	{ 110.479f, -55.675f, 39.523f }, { 107.057f, -57.693f, 17.522f }, { 105.199f, -58.046f, 5.153f },
	{ 81.610f, 65.918f, 38.457f }, { 58.327f, 65.963f, 44.549f }, { 57.408f, 67.936f, 16.312f },
	{ -96.575f, -15.738f, 72.875f }, { 111.302f, -53.725f, 52.639f }, { -114.513f, 0.000f, 35.968f },
	{ 36.628f, -33.968f, 5.153f }, { 36.628f, 0.000f, 5.153f }, { 36.628f, 33.968f, 5.153f },
	{ 132.805f, -16.052f, 5.153f }, { 132.805f, 16.052f, 5.153f }, { 150.993f, 0.000f, 9.727f },
	{ 159.834f, 0.000f, 22.454f }, { -38.943f, 43.427f, 20.561f }, { -61.450f, 38.424f, 25.500f },
	{ -99.235f, 26.169f, 33.204f }, { -8.387f, 57.931f, 15.032f }, { 1.335f, -54.235f, 82.898f },
	{ -7.468f, -55.959f, 54.377f }, { -16.911f, -52.132f, 67.302f }, { -53.774f, -41.397f, 71.717f },
	{ -80.013f, -32.876f, 55.570f }, { -8.387f, -57.931f, 26.140f }, { 7.231f, -59.951f, 41.640f },
	{ -7.468f, 55.959f, 54.377f }, { 7.231f, 59.951f, 41.640f }, { -35.383f, 0.000f, 97.571f },
	{ -47.008f, -7.696f, 95.239f }, { -5.080f, 23.971f, 89.391f }, { 25.223f, 29.299f, 81.210f },
	{ -5.080f, 5.329f, 89.391f }, { 25.223f, 10.658f, 81.210f }, { 55.526f, -23.971f, 73.030f },
	{ 55.526f, 5.329f, 73.030f }, { 25.223f, -18.642f, 81.210f }, { 45.425f, -12.428f, 75.757f },
	{ -1.157f, -55.681f, 12.857f }, { -38.943f, -43.427f, 20.561f }, { -76.728f, -31.172f, 28.264f },
	{ 14.121f, -62.934f, 10.093f }, { -61.450f, -38.424f, 25.500f }, { -99.235f, -26.169f, 33.204f },
	{ 1.335f, 54.235f, 82.898f }, { -16.911f, 52.132f, 67.302f }, { -53.774f, 41.397f, 71.717f },
	{ -80.013f, 32.876f, 55.570f }, { 99.715f, -59.762f, 31.834f }, { 99.715f, 59.762f, 31.834f },
	{ 152.836f, -30.573f, 33.827f }, { -100.295f, 21.574f, 61.383f }, { 121.918f, -45.623f, 52.546f },
	{ 152.836f, 30.573f, 33.827f }, { -1.157f, 46.223f, 12.857f }, { -76.728f, 21.713f, 28.264f },
	{ -38.943f, 24.510f, 20.561f }, { -76.728f, 2.796f, 28.264f }, { -64.133f, 22.645f, 25.696f },
	{ -1.157f, 12.255f, 12.857f }, { -1.157f, -21.713f, 12.857f }, { -38.943f, -9.459f, 20.561f },
	{ -13.752f, -6.306f, 15.425f }, { -73.772f, 38.257f, 35.246f }, { 104.671f, -27.493f, 59.222f },
	{ 123.512f, -19.533f, 53.594f }, { 123.512f, 3.613f, 53.594f }, { 104.671f, 11.573f, 59.222f },
	{ 123.512f, 42.679f, 53.594f }, { 50.283f, 22.645f, 5.153f }, { 50.283f, -22.645f, 5.153f },
	{ 50.283f, -67.936f, 5.153f }, { 63.938f, -22.645f, 5.153f }, { 63.938f, -67.936f, 5.153f },
	{ 50.283f, 67.936f, 5.153f }, { 63.938f, 67.936f, 5.153f }, { 63.938f, 22.645f, 5.153f },
	{ 77.593f, 22.645f, 5.153f }, { 77.593f, -22.645f, 5.153f }, { 114.401f, 9.459f, 5.153f },
	{ 114.401f, -22.645f, 5.153f }, { 95.997f, -29.239f, 5.153f }, { 95.997f, 61.343f, 5.153f },
	{ 95.997f, 16.052f, 5.153f }, { -90.133f, -2.555f, 77.635f }, { -103.017f, 7.936f, 68.115f },
	{ 132.805f, 0.000f, 5.153f }, { 145.445f, -11.358f, 8.150f }, { 148.219f, 13.910f, 8.939f },
};
static constexpr int kHoverHullSampleCount = static_cast<int>(sizeof(kHoverHullSamples) / sizeof(kHoverHullSamples[0]));
static const Vector3D kHoverHullCentre(27.26f, 0.0f, 43.80f);

// The client moves the car as a rigid body of unit mass about the hull centre and
// solves its contacts without friction; these are that solve's constants.
static constexpr float kHoverBodyInertia = 12902.0f;
static constexpr float kHoverContactErp = 0.05f;
static constexpr float kHoverContactCfm = 0.0001f;
static constexpr float kHoverContactSlop = 0.04f;
static constexpr float kHoverContactMaxPushVel = 30.0f;
static constexpr float kHoverContactBounce = 0.2f;
static constexpr float kHoverContactBounceVel = 4.0f;
static constexpr int kHoverMaxContacts = 12;
static constexpr int kHoverSolveIterations = 20;
static constexpr float kHoverBodyMaxSpeed = 4000.0f;
static constexpr float kHoverBodyMaxTurnRate = 15.707964f;
// Distance from the hull centre to its nearest face.
static constexpr float kHoverCentreToFace = 35.587f;

static constexpr int kHoverMaxBumps = 4;

static const Vector3D kHoverCorners[4] =
{
	Vector3D(1.0f, 0.0f, 0.0f),
	Vector3D(-1.0f, 0.0f, 0.0f),
	Vector3D(0.0f, 1.0f, 0.0f),
	Vector3D(0.0f, -1.0f, 0.0f)
};

static inline float Hover_CurTime(void)
{
	return gpGlobals ? gpGlobals->curTime : 0.0f;
}

static inline float Hover_FrameTime(void)
{
	return gpGlobals ? gpGlobals->frameTime : 0.0f;
}

static inline int32_t Hover_GetI32(const void* p, int nOff)
{
	return *reinterpret_cast<const int32_t*>(static_cast<const char*>(p) + nOff);
}

static inline void Hover_SetI32(void* p, int nOff, int32_t nVal)
{
	*reinterpret_cast<int32_t*>(static_cast<char*>(p) + nOff) = nVal;
}

static inline uint8_t Hover_GetU8(const void* p, int nOff)
{
	return *reinterpret_cast<const uint8_t*>(static_cast<const char*>(p) + nOff);
}

static inline void Hover_SetU8(void* p, int nOff, uint8_t nVal)
{
	*reinterpret_cast<uint8_t*>(static_cast<char*>(p) + nOff) = nVal;
}

static inline void Hover_SetF32(void* p, int nOff, float flVal)
{
	*reinterpret_cast<float*>(static_cast<char*>(p) + nOff) = flVal;
}

static inline Vector3D Hover_GetVec(const void* p, int nOff)
{
	return *reinterpret_cast<const Vector3D*>(static_cast<const char*>(p) + nOff);
}

static inline void Hover_SetVec(void* p, int nOff, const Vector3D& v)
{
	*reinterpret_cast<Vector3D*>(static_cast<char*>(p) + nOff) = v;
}

static const char* Hover_Classname(const void* pEntity)
{
	if (!pEntity)
		return "";
	const CHoverEntityAccess* const pAccess =
		static_cast<const CHoverEntityAccess*>(reinterpret_cast<const CBaseEntity*>(pEntity));
	if (!pAccess->m_iClassname)
		return "";
	return STRING(pAccess->m_iClassname);
}

bool HoverVehicle_HasHealthPool(void)
{
	return hover_vehicle_health_start_on.GetBool();
}

bool HoverVehicle_GravityLiftEjects(void)
{
	return hover_vehicle_gravity_lift_eject.GetBool();
}

bool HoverVehicle_IsPlayerVehicle(const void* pEntity)
{
	return pEntity && V_strcmp(Hover_Classname(pEntity), "player_vehicle") == 0;
}

int HoverVehicle_GetType(const void* pVehicle)
{
	if (!pVehicle)
		return 0;
	return Hover_GetI32(pVehicle, kVehOffType);
}

bool HoverVehicle_IsHover(const void* pEntity)
{
	return HoverVehicle_IsPlayerVehicle(pEntity) && HoverVehicle_GetType(pEntity) == HOVER_VEHICLE_TYPE;
}

void HoverVehicle_SetType(void* pVehicle, int nType)
{
	if (!pVehicle)
		return;
	Hover_SetI32(pVehicle, kVehOffType, nType);
	MarkEntityEdictDirty(pVehicle);
}

HoverVehicleState* HoverVehicle_Get(const void* pVehicle)
{
	return pVehicle ? s_hoverMap.Find(pVehicle) : nullptr;
}

HoverVehicleState* HoverVehicle_Ensure(void* pVehicle)
{
	if (!pVehicle)
		return nullptr;
	return &s_hoverMap[pVehicle];
}

void HoverVehicle_RecordCmdFrametime(const CUserCmd* pCmd)
{
	if (!pCmd)
		return;
	HoverCmdFtRec& rec = s_cmdFt[s_cmdFtWrite];
	rec.nCmd = pCmd->command_number;
	rec.nTick = pCmd->tick_count;
	rec.nButtons = pCmd->buttons;
	rec.flFt = pCmd->frametime;
	s_cmdFtWrite = (s_cmdFtWrite + 1) % kHoverFtRing;
}

// Newest record first. The buttons tell two clients' commands with the same number and
// tick apart; a command whose buttons the engine changed since it was read still
// matches when every record with its number and tick agrees.
float HoverVehicle_LookupCmdFrametime(const CUserCmd* pCmd)
{
	const HoverCmdFtRec* pLoose = nullptr;
	bool bAmbiguous = false;
	for (int i = 1; i <= kHoverFtRing; ++i)
	{
		const HoverCmdFtRec& rec = s_cmdFt[(s_cmdFtWrite - i + kHoverFtRing) % kHoverFtRing];
		if (rec.nCmd != pCmd->command_number || rec.nTick != pCmd->tick_count)
			continue;
		if (rec.nButtons == pCmd->buttons)
			return rec.flFt;
		if (!pLoose)
			pLoose = &rec;
		else if (rec.nButtons != pLoose->nButtons || rec.flFt != pLoose->flFt)
			bAmbiguous = true;
	}
	if (pLoose && !bAmbiguous)
		return pLoose->flFt;

	static int s_nMisses = 0;
	static float s_flNextWarn = 0.0f;
	++s_nMisses;
	const float flNow = Hover_CurTime();
	if (flNow >= s_flNextWarn || flNow < s_flNextWarn - 10.0f)
	{
		s_flNextWarn = flNow + 5.0f;
		Warning(eDLL_T::SERVER, "[HOVER] command %d tick %d has no recorded frame time (%s, %d so far) -- using the command's own %.5f\n",
			pCmd->command_number, pCmd->tick_count, pLoose ? "ambiguous" : "not recorded", s_nMisses, pCmd->frametime);
	}
	return pCmd->frametime;
}

static void Hover_CacheConVars(void)
{
	if (s_pCvGravity || !g_pCVar)
		return;
	s_pCvGravity = g_pCVar->FindVar("sv_gravity");
}

static float Hover_Cv(ConVar* pVar, float flDefault)
{
	return pVar ? pVar->GetFloat() : flDefault;
}

static inline float Hover_Clamp(float fl, float flLo, float flHi)
{
	return fminf(fmaxf(fl, flLo), flHi);
}

// Source matrix3x4 convention: column 0 forward, 1 left, 2 up.
static inline Vector3D Hover_Col(const matrix3x4_t& m, int nCol)
{
	return Vector3D(m[0][nCol], m[1][nCol], m[2][nCol]);
}

static constexpr char kHoverSolidVPhysics = 6;
static constexpr int kHoverSolidFlagNotSolid = 0x4;

static void Hover_ApplyHull(void* pVehicle, HoverVehicleState* pState)
{
	if (!pVehicle || !pState)
		return;
	CBaseEntity* const pBase = reinterpret_cast<CBaseEntity*>(pVehicle);
	CCollisionProperty* const pColl = pBase->CollisionProp();
	if (!pColl)
		return;
	const Vector3D& curMins = pColl->Diag_Mins();
	const Vector3D& curMaxs = pColl->Diag_Maxs();
	const bool bBounds = curMins.x == kHoverHullMins.x && curMins.y == kHoverHullMins.y && curMins.z == kHoverHullMins.z
		&& curMaxs.x == kHoverHullMaxs.x && curMaxs.y == kHoverHullMaxs.y && curMaxs.z == kHoverHullMaxs.z;
	if (pState->m_bHullApplied && bBounds)
		return;

	// Only the engine's setter flags the bounds as changed for the wire; a plain write
	// stays on the server and the client keeps an empty box.
	if (v_CCollisionProperty_SetCollisionBounds)
	{
		if (bBounds)
			pColl->SetBounds(vec3_origin, vec3_origin);
		v_CCollisionProperty_SetCollisionBounds(pColl, &kHoverHullMins, &kHoverHullMaxs);
	}
	else
		pColl->SetBounds(kHoverHullMins, kHoverHullMaxs);
	// Collides as its model, like the client's physics shadow. Flags first: the solid setter
	// reads FSOLID_NOT_SOLID when it picks the partition lists.
	if (v_CCollisionProperty_SetSolidFlags && v_CCollisionProperty_SetSolid && v_CBaseEntity_SetCollisionGroup)
	{
		v_CCollisionProperty_SetSolidFlags(pColl, pColl->Diag_SolidFlags() & ~kHoverSolidFlagNotSolid);
		v_CCollisionProperty_SetSolid(pColl, kHoverSolidVPhysics);
		v_CBaseEntity_SetCollisionGroup(pVehicle, HOVER_VEHICLE_COLLISION_GROUP);
	}
	else
	{
		static bool s_bWarned = false;
		if (!s_bWarned)
		{
			s_bWarned = true;
			Warning(eDLL_T::SERVER, "[HOVER] solid setters unresolved -- raw solid write, the car may be missing from traces\n");
		}
		pColl->SetSolidTypeRaw(kHoverSolidVPhysics);
		static_cast<CHoverEntityAccess*>(pBase)->m_CollisionGroup = HOVER_VEHICLE_COLLISION_GROUP;
	}
	pState->m_bHullApplied = true;
	MarkEntityEdictDirty(pVehicle);
}

static void Hover_SetOrigin(void* pEnt, const Vector3D& v)
{
	if (!pEnt || !v_CBaseEntity_SetAbsOrigin)
		return;
	const float xyz[3] = { v.x, v.y, v.z };
	v_CBaseEntity_SetAbsOrigin(pEnt, xyz);
}

static void Hover_SetVelocity(void* pEnt, const Vector3D& v)
{
	if (!pEnt || !v_CBaseEntity_SetAbsVelocity)
		return;
	v_CBaseEntity_SetAbsVelocity(pEnt, &v);
}

static void Hover_SetAngles(void* pEnt, const QAngle& a)
{
	if (!pEnt || !v_CBaseEntity_SetAbsAngles)
		return;
	v_CBaseEntity_SetAbsAngles(pEnt, &a);
}

static Vector3D Hover_GetOrigin(const void* pEnt)
{
	if (!pEnt)
		return vec3_origin;
	return reinterpret_cast<const CBaseEntity*>(pEnt)->Diag_AbsOrigin();
}

static QAngle Hover_GetAngles(const void* pEnt)
{
	if (!pEnt)
		return QAngle(0.0f, 0.0f, 0.0f);
	const Vector3D a = reinterpret_cast<const CBaseEntity*>(pEnt)->Diag_AbsRotation();
	return QAngle(a.x, a.y, a.z);
}

static void Hover_EntityMatrix(const void* pEnt, matrix3x4_t& out)
{
	AngleMatrix(Hover_GetAngles(pEnt), out);
}

static void Hover_SetParent(void* pEnt, void* pParent, int nAttachment = -1)
{
	if (!pEnt)
		return;
	using SetParentFn_t = void(__fastcall*)(void* pEnt, void* pParent, int attachment);
	SetParentFn_t* const pVtbl = *reinterpret_cast<SetParentFn_t**>(pEnt);
	if (!pVtbl)
		return;
	pVtbl[31](pEnt, pParent, nAttachment);
}

// Attachment id by name, 0 when the model has none.
static int Hover_LookupAttachment(void* pEnt, const char* pszName)
{
	if (!pEnt)
		return 0;
	using LookupFn_t = int(__fastcall*)(void* pEnt, const char* pszName);
	LookupFn_t* const pVtbl = *reinterpret_cast<LookupFn_t**>(pEnt);
	const int nId = pVtbl ? pVtbl[54](pEnt, pszName) : 0;
	return nId > 0 ? nId : 0;
}

static void* Hover_ResolveHandle(int32_t nHandle)
{
	if (nHandle == -1 || nHandle == 0)
		return nullptr;
	return SDKEntityState_Resolve(SDKEntityHandle(static_cast<uint32_t>(nHandle)), ESide::Server);
}

// Ground handles: 0 is the world, -1 none.
static void* Hover_ResolveGround(int32_t nHandle)
{
	if (nHandle == -1)
		return nullptr;
	return SDKEntityState_Resolve(SDKEntityHandle(static_cast<uint32_t>(nHandle)), ESide::Server);
}

static int32_t Hover_EntityHandle(const void* pEnt)
{
	if (!pEnt)
		return -1;
	return static_cast<int32_t>(SDKEntityState_GetHandle(pEnt).Raw());
}

// The car sweeps through players: its occupants sit inside its hull, and the client's
// own body step ignores them too.
static bool Hover_TraceSkipPlayers(IHandleEntity* pEntity, int /*contentsMask*/)
{
	return !ServerScript_EntityIsPlayer(pEntity);
}

// The client sweeps its hover probes as capsules: a cube-shaped hull becomes a sphere.
static constexpr int kHoverSolidCapsule = 11;

static void Hover_TraceHull(const Vector3D& start, const Vector3D& end,
	const Vector3D& mins, const Vector3D& maxs, IHandleEntity* pPass, trace_t& tr,
	unsigned int nMask = HOVER_VEHICLE_TRACE_MASK, int nSolidType = 0)
{
	memset(&tr, 0, sizeof(tr));
	tr.fraction = 1.0f;
	tr.endpos = end;
	if (!g_pEngineTraceServer || !v_Ray_t_InitStartEndMinsMaxsUp)
		return;

	// The ray init offsets the start by the box centre itself, so the off-centre hull
	// must be passed as is.
	CTraceFilterSimple filter(pPass, HOVER_VEHICLE_TRACE_GROUP, &Hover_TraceSkipPlayers);
	alignas(16) Ray_t ray;
	memset(&ray, 0, sizeof(ray));
	const Vector3D up(0.0f, 0.0f, 1.0f);
	v_Ray_t_InitStartEndMinsMaxsUp(&ray, &start, &end, &mins, &maxs, &up);
	ray.m_nSolidType = nSolidType;
	// A high-detail entity traces the world at high detail.
	if (pPass && (reinterpret_cast<CBaseEntity*>(pPass)->CollisionProp()->Diag_SolidFlags() & kSolidFlagHighDetail) != 0)
		ray.m_nDetailLevel = 2;
	g_pEngineTraceServer->TraceRayFiltered(ray, nMask, &filter, &tr);
}

static inline bool Hover_TraceHit(const trace_t& tr)
{
	return tr.fraction < 1.0f || tr.allsolid || tr.startsolid;
}

static void Hover_LogSolidStart(const char* pszWhat, int nIdx, const Vector3D& start, const trace_t& tr)
{
	static float s_flNext = 0.0f;
	if (!tr.startsolid || Hover_CurTime() < s_flNext)
		return;
	s_flNext = Hover_CurTime() + 1.0f;
	Warning(eDLL_T::SERVER, "[HOVER] %s %d starts solid at %.1f %.1f %.1f: ent '%s' contents %08X surface '%s' all %d\n",
		pszWhat, nIdx, start.x, start.y, start.z, tr.hit_entity ? Hover_Classname(tr.hit_entity) : "",
		tr.contents, tr.surface.name ? tr.surface.name : "", tr.allsolid ? 1 : 0);
}

static CBaseEntity* Hover_MoveParent(void* pEnt)
{
	if (!pEnt)
		return nullptr;
	CHoverEntityAccess* const pAccess = static_cast<CHoverEntityAccess*>(reinterpret_cast<CBaseEntity*>(pEnt));
	if (!pAccess->m_hMoveParent.IsValid())
		return nullptr;
	return reinterpret_cast<CBaseEntity*>(Hover_ResolveHandle(static_cast<int32_t>(pAccess->m_hMoveParent.ToInt())));
}

static Vector3D Hover_GroundPointVelocity(void* pEnt, const Vector3D& point)
{
	Vector3D vel = vec3_origin;
	void* pWalk = pEnt;
	int nSafety = 0;
	while (pWalk && nSafety++ < 16)
	{
		CBaseEntity* const pBase = reinterpret_cast<CBaseEntity*>(pWalk);
		vel += pBase->Diag_AbsVelocity();
		CHoverEntityAccess* const pAccess = static_cast<CHoverEntityAccess*>(pBase);
		const Vector3D omega = pAccess->m_vecAngVelocity;
		if (omega.x != 0.0f || omega.y != 0.0f || omega.z != 0.0f)
		{
			const Vector3D origin = pBase->Diag_AbsOrigin();
			const Vector3D r = point - origin;
			const float ox = omega.x * 0.017453292f;
			const float oy = omega.y * 0.017453292f;
			const float oz = omega.z * 0.017453292f;
			vel.x += (oy * r.z) - (oz * r.y);
			vel.y += (oz * r.x) - (ox * r.z);
			vel.z += (ox * r.y) - (oy * r.x);
		}
		pWalk = Hover_MoveParent(pWalk);
	}
	return vel;
}

static Vector3D Hover_GroundLocalToWorld(void* pEnt)
{
	Vector3D worldOmega = vec3_origin;
	void* pWalk = pEnt;
	int nSafety = 0;
	while (pWalk && nSafety++ < 16)
	{
		CHoverEntityAccess* const pAccess =
			static_cast<CHoverEntityAccess*>(reinterpret_cast<CBaseEntity*>(pWalk));
		const Vector3D omega = pAccess->m_vecAngVelocity;
		if (omega.x != 0.0f || omega.y != 0.0f || omega.z != 0.0f)
		{
			Vector3D f, r, u;
			const Vector3D ang = reinterpret_cast<CBaseEntity*>(pWalk)->Diag_AbsRotation();
			AngleVectors(QAngle(ang.x, ang.y, ang.z), &f, &r, &u);
			worldOmega += f * omega.x + r * omega.y + u * omega.z;
		}
		pWalk = Hover_MoveParent(pWalk);
	}
	return worldOmega;
}

static bool Hover_ControlsDisabled(const HoverVehicleState* pState)
{
	if (!pState)
		return true;
	const float flNow = Hover_CurTime();
	if (pState->m_flStunTimeEnd > flNow)
		return true;
	const int nSeat0 = pState->m_seats[0].m_nState;
	const float flAct = flNow - pState->m_flDriverActivationTime;
	if (nSeat0 == 1)
		return flAct < 0.5f;
	if (nSeat0 == 2 || (nSeat0 == 3 && flAct < 0.75f))
		return false;
	return true;
}

static float Hover_HoverHeight(const void* pVehicle)
{
	const int32_t nDriver = pVehicle ? Hover_GetI32(pVehicle, kVehOffDriver) : -1;
	if (nDriver != -1 && Hover_ResolveHandle(nDriver))
		return hover_vehicle_hover_height.GetFloat();
	return hover_vehicle_hover_height_parked.GetFloat();
}

static constexpr int kHoverParkStillTicks = 8;

static bool Hover_IsMoving(const Vector3D& vel, float flYawVel)
{
	return (float)((vel.x * vel.x) + (vel.y * vel.y) + (vel.z * vel.z)) >= 25.0f
		|| flYawVel != 0.0f;
}

static int Hover_AirBrakeMask(void)
{
	return hover_vehicle_air_brake_style.GetInt() == 1 ? 0x4000004 : 0x30000;
}

static int Hover_BoostMask(void)
{
	switch (hover_vehicle_boost_style.GetInt())
	{
	case 1: return 0x8000;
	case 2: return 0x8001;
	default: return 0x1;
	}
}

static bool Hover_AirBrakeHeld(const HoverVehicleState* pState, int nButtons)
{
	return !Hover_ControlsDisabled(pState) && (nButtons & Hover_AirBrakeMask()) != 0;
}

static bool Hover_JumpHeld(const HoverVehicleState* pState, int nButtons)
{
	return !Hover_ControlsDisabled(pState) && (nButtons & 0x2) != 0;
}

static bool Hover_BoostInput(const HoverVehicleState* pState, int nButtons, int nPrev, bool bPressed)
{
	if (Hover_ControlsDisabled(pState))
		return false;
	if ((nButtons & Hover_AirBrakeMask()) != 0)
		return false;
	if (pState->m_seats[0].m_nState == 3)
		return false;
	if ((Hover_CurTime() - pState->m_flDriverActivationTime) < 0.1f)
		return false;
	const int nMask = Hover_BoostMask();
	if (bPressed)
		return (nButtons & ~nPrev & nMask) != 0;
	return (nButtons & nMask) != 0;
}

static void Hover_SpringStepUnderdamped(float* pX, float* pDx, float flDamp, float flDisc, float flDt)
{
	const float x0 = *pX;
	const float root = sqrtf(-flDisc);
	const float a = (float)((x0 * flDamp) + (*pDx + *pDx)) / root;
	const float e = expf((float)(flDamp * -0.5f) * flDt);
	float s = 0.0f;
	float c = 0.0f;
	SinCos((float)(root * 0.5f) * flDt, &s, &c);
	const float y = (float)(c * x0) + (float)(s * a);
	*pX = y * e;
	*pDx = (float)((float)((y * flDamp) - (float)((float)((c * a) - (s * x0)) * root)) * (float)(e * -0.5f));
}

static void Hover_SpringStep(float* pX, float* pDx, float flK, float flDamp, float flDt)
{
	const float disc = (float)((flDamp * flDamp) - (flK * 4.0f));
	if (disc <= 0.001f)
	{
		if (disc >= -0.001f)
		{
			const float x0 = *pX;
			const float mid = (float)(x0 * (float)(flDamp * 0.5f)) + *pDx;
			const float e = expf((float)(flDamp * -0.5f) * flDt);
			const float y = (float)(mid * flDt) + x0;
			*pX = y * e;
			*pDx = (float)(mid - (float)(y * (float)(flDamp * 0.5f))) * e;
		}
		else
			Hover_SpringStepUnderdamped(pX, pDx, flDamp, disc, flDt);
	}
	else
	{
		const float x0 = *pX;
		const float root = sqrtf(disc);
		const float a = (float)((float)((float)((float)(flDamp * 0.5f) + (float)(root * 0.5f)) * x0) + *pDx) / root;
		const float e = expf((float)(flDamp * -0.5f) * flDt);
		const float lo = expf((float)(root * -0.5f) * flDt) * (float)(x0 - a);
		const float hi = expf((float)(root * 0.5f) * flDt) * a;
		*pX = (float)(hi + lo) * e;
		*pDx = (float)((float)((float)((hi + lo) * flDamp) - (float)((hi - lo) * root)) * (float)(e * -0.5f));
	}
}

// Critically damped smoothing with time constant 1/flOmega (the client's yaw and tilt follow).
static void Hover_SmoothDamp(float* pX, float* pDx, float flTarget, float flOmega, float flDt)
{
	const float x = flOmega * flDt;
	const float flInv = 1.0f / (float)((float)((float)((float)(x * 0.47999999f) * x) + (float)(x + 1.0f))
		+ (float)((float)((float)(x * 0.235f) * x) * x));
	const float flErr = *pX - flTarget;
	const float flT = (float)((float)(flErr * flOmega) + *pDx) * flDt;
	*pDx = (float)(*pDx - (float)(flT * flOmega)) * flInv;
	*pX = (float)((float)(flT + flErr) * flInv) + flTarget;
}

static float Hover_AngleUnwrap(float flA)
{
	float fl = fmodf(flA, 360.0f);
	if (fl < 0.0f)
		fl = fl + 360.0f;
	return fl;
}

static void Hover_Rotate(HoverVehicleState* pState, const Vector3D& vehVel, float flDt,
	float flViewYaw, float* pRelYawVel, matrix3x4_t& viewBasis, matrix3x4_t& yawBasis)
{
	AngleMatrix(QAngle(0.0f, flViewYaw, 0.0f), viewBasis);

	const float flCur = Hover_AngleUnwrap(pState->m_flSmoothYaw);
	const float flTgt = Hover_AngleUnwrap(flViewYaw);
	float flAlt = (flTgt >= 180.0f) ? (flTgt - 360.0f) : (flTgt + 360.0f);
	if (fabsf(flTgt - flCur) <= fabsf(flAlt - flCur))
		flAlt = flTgt;
	if (Hover_ControlsDisabled(pState))
		flAlt = flCur;

	float flYaw = pState->m_flSmoothYaw;
	float& flRel = *pRelYawVel;
	if (fabsf(flAlt - flCur) >= 0.1f || fabsf(flRel) >= 0.2f)
	{
		if (pState->m_bDriverFreelook)
			flRel = 0.0f;
		else if (hover_vehicle_yaw_spring_enabled.GetBool())
		{
			const float flHoriz = sqrtf((float)(vehVel.x * vehVel.x) + (float)(vehVel.y * vehVel.y));
			const float flK = (float)(Hover_Clamp((flHoriz - 100.0f) / 400.0f, 0.0f, 1.0f) * 20.0f) + 0.0f;
			float flErr = flCur - flAlt;
			Hover_SpringStep(&flErr, &flRel, flK, 5.0f, flDt);
			flYaw = flErr + flAlt;
		}
		else
		{
			const float flSmooth = pState->m_bBoosting
				? hover_vehicle_yaw_nospring_smoothtime_boosting.GetFloat()
				: hover_vehicle_yaw_nospring_smoothtime.GetFloat();
			float flX = flCur;
			Hover_SmoothDamp(&flX, &flRel, flAlt, 2.0f / fmaxf(flSmooth, 0.001f), flDt);
			flYaw = flX;
		}
	}
	else
	{
		flYaw = flAlt;
		flRel = 0.0f;
	}

	flYaw = fmodf(flYaw, 360.0f);
	if (flYaw > 180.0f)
		flYaw = flYaw + -360.0f;
	else if (flYaw < -180.0f)
		flYaw = flYaw + 360.0f;

	pState->m_flSmoothYaw = flYaw;
	AngleMatrix(QAngle(0.0f, flYaw, 0.0f), yawBasis);
}

// Pitch or roll from the four corner hit heights; the pair that sits lower sets the
// plain slope, the other pair is blended toward its lower corner.
static float Hover_CornerBlend(float flA, float flB, float flMid, float flSpan, float flSlope)
{
	float flW = 1.0f;
	float flEdge;
	if (flA > flB)
	{
		if (flB == flMid)
		{
			if ((float)(flA - flMid) < 0.0f)
				flW = 0.0f;
		}
		else
			flW = Hover_Clamp((float)(flA - flB) / (float)(flMid - flB), 0.0f, 1.0f) + 0.0f;
		flEdge = flA - flMid;
	}
	else
	{
		if (flA == flMid)
		{
			if ((float)(flB - flMid) < 0.0f)
				flW = 0.0f;
		}
		else
			flW = Hover_Clamp((float)(flB - flA) / (float)(flMid - flA), 0.0f, 1.0f) + 0.0f;
		flEdge = flMid - flB;
	}
	return (float)((float)((float)(flEdge / flSpan) - flSlope) * flW) + flSlope;
}

static void Hover_GravityAndHover(void* pVehicle, HoverVehicleState* pState, float flDt, Vector3D& vel)
{
	const float flGravity = Hover_Cv(s_pCvGravity, 750.0f);
	const float flHoverH = Hover_HoverHeight(pVehicle);
	if (pState->m_flStunTimeEnd > Hover_CurTime())
	{
		for (int i = 0; i < 4; ++i)
			pState->m_flHoverOffsetPrev[i] = -flHoverH;
		return;
	}

	const bool bHasDriver = Hover_ResolveHandle(Hover_GetI32(pVehicle, kVehOffDriver)) != nullptr;
	if (!bHasDriver && !pState->m_bHoverMoving)
		return;

	const Vector3D origin = Hover_GetOrigin(pVehicle);
	matrix3x4_t m;
	Hover_EntityMatrix(pVehicle, m);

	const Vector3D& mins = kHoverHullMins;
	const Vector3D& maxs = kHoverHullMaxs;
	float flPad = fmaxf(15.0f, 0.0f);
	flPad = fminf(flPad, (float)((float)((maxs.y - mins.y) * 0.5f) - 12.0f) - 1.0f);
	const float flSpanY = (float)((float)((maxs.y - mins.y) * 0.5f) - 12.0f) - flPad;
	const float flSpanX = fmaxf(1.0f, (float)((float)((maxs.x - mins.x) * 0.5f) - 12.0f) - flPad);
	const float flCx = (float)(mins.x + maxs.x) * 0.5f;
	const float flCy = (float)(mins.y + maxs.y) * 0.5f;
	const float flCz = (float)(mins.z + maxs.z) * 0.5f;
	const float flDown = flCz + 200.0f;
	const float flRef = flCz + flHoverH;

	int nHits = 0;
	float flZ[4] = {};
	IHandleEntity* const pPass = reinterpret_cast<IHandleEntity*>(pVehicle);

	for (int i = 0; i < 4; ++i)
	{
		const Vector3D local(
			(float)(kHoverCorners[i].x * flSpanX) + flCx,
			(float)(kHoverCorners[i].y * flSpanY) + flCy,
			kHoverCorners[i].z + flCz);
		const Vector3D start(
			(float)((float)((float)(m[0][1] * local.y) + (float)(m[0][0] * local.x)) + (float)(m[0][2] * local.z)) + origin.x,
			(float)((float)((float)(m[1][1] * local.y) + (float)(m[1][0] * local.x)) + (float)(m[1][2] * local.z)) + origin.y,
			(float)((float)((float)(m[2][1] * local.y) + (float)(m[2][0] * local.x)) + (float)(m[2][2] * local.z)) + origin.z);
		const Vector3D end(start.x - 0.0f, start.y - 0.0f, start.z - flDown);
		trace_t tr;
		Hover_TraceHull(start, end, Vector3D(-flPad, -flPad, -flPad), Vector3D(flPad, flPad, flPad), pPass, tr,
			HOVER_VEHICLE_TRACE_MASK, kHoverSolidCapsule);

		float flOff = (float)((float)(tr.fraction * flDown) + flPad) - flRef;
		Hover_LogSolidStart("probe", i, start, tr);
		flZ[i] = Hover_TraceHit(tr) ? tr.endpos.z : -65536.0f;

		if (flHoverH <= flOff)
		{
			flOff = flHoverH;
			vel.z = vel.z - (float)((float)(flGravity * flDt) * 0.25f);
		}
		else
		{
			++nHits;
			const bool bFlat = pState->m_nSlipTriggerCount == 0 && tr.plane.normal.z >= 0.69999999f;
			const float flForce = fmaxf(
				-flGravity,
				(float)((float)((float)(flOff - pState->m_flHoverOffsetPrev[i]) / flDt) * -5.0f)
				- (float)((float)((float)(flGravity * 0.5f) / fmaxf(0.1f, flHoverH)) * flOff));
			if (bFlat)
				vel.z = (float)((float)(flForce * flDt) * 0.25f) + vel.z;
			else
			{
				const float flN = (float)((tr.plane.normal.x * 0.0f) + (tr.plane.normal.y * 0.0f))
					+ (float)((float)(flForce + flGravity) * tr.plane.normal.z);
				vel.x = (float)((float)((float)((float)(tr.plane.normal.x * flN) - 0.0f) * flDt) * 0.25f) + vel.x;
				vel.y = (float)((float)((float)((float)(tr.plane.normal.y * flN) - 0.0f) * flDt) * 0.25f) + vel.y;
				vel.z = (float)((float)((float)((float)(tr.plane.normal.z * flN) - flGravity) * flDt) * 0.25f) + vel.z;
			}
		}
		pState->m_flHoverOffsetPrev[i] = flOff;
	}

	const float flMidX = (float)(flZ[0] + flZ[1]) * 0.5f;
	const float flMidY = (float)(flZ[2] + flZ[3]) * 0.5f;
	float flPitchArg;
	float flRollArg;
	if (flMidX > flMidY)
	{
		flPitchArg = Hover_Clamp((float)(flZ[1] - flZ[0]) / (float)(flSpanX + flSpanX), -1.0f, 1.0f);
		const float flSlope = (float)(flZ[2] - flZ[3]) / (float)(flSpanY + flSpanY);
		flRollArg = fmaxf(Hover_CornerBlend(flZ[2], flZ[3], flMidX, flSpanY, flSlope), -1.0f);
	}
	else
	{
		const float flSlope = (float)(flZ[1] - flZ[0]) / (float)(flSpanX + flSpanX);
		// Pitch is back minus front, the reverse of the blend's own order.
		flPitchArg = Hover_Clamp(-Hover_CornerBlend(flZ[0], flZ[1], flMidY, flSpanX, -flSlope), -1.0f, 1.0f);
		flRollArg = fmaxf((float)(flZ[2] - flZ[3]) / (float)(flSpanY + flSpanY), -1.0f);
	}
	pState->m_vecHoverTilt.x = Hover_Clamp(asinf(flPitchArg) * 57.295776f, -45.0f, 45.0f);
	pState->m_vecHoverTilt.z = Hover_Clamp(asinf(fminf(flRollArg, 1.0f)) * 57.295776f, -45.0f, 45.0f);

	if (!bHasDriver && nHits == 4
		&& !Hover_IsMoving(Hover_GetVec(pVehicle, kVehOffVelocity), pState->m_flSmoothYawVel))
	{
		pState->m_bHoverMoving = false;
		vel.z = 0.0f;
		DevMsg(eDLL_T::SERVER, "[HOVER] vehicle %08X parked at z %.1f\n",
			Hover_EntityHandle(pVehicle), origin.z);
	}
}

static float Hover_Decel(void* pVehicle, const HoverVehicleState* pState, const CUserCmd* pCmd)
{
	const HoverVehicleTuning& t = pState->m_tuning;
	if (pCmd && Hover_AirBrakeHeld(pState, pCmd->buttons))
		return t.m_flDecelPowerBrake;

	matrix3x4_t m;
	Hover_EntityMatrix(pVehicle, m);
	const Vector3D vel = Hover_GetVec(pVehicle, kVehOffVelocity);
	if (fabsf(pState->m_flSteerSide) >= fabsf(pState->m_flThrottle)
		&& fabsf(vel.Dot(Hover_Col(m, 1))) > fabsf(vel.Dot(Hover_Col(m, 0))))
		return t.m_vecDecel.x;
	if (vel.Dot(Hover_Col(m, 0)) <= 0.0f)
		return t.m_vecDecel.z;
	return t.m_vecDecel.y;
}

static Vector3D Hover_Steer(void* pVehicle, HoverVehicleState* pState, float flFwd, float flSide,
	const CUserCmd* pCmd, const matrix3x4_t& basis, Vector3D vel, float flGroundDist,
	const Vector3D& groundN, float flDt)
{
	const HoverVehicleTuning& t = pState->m_tuning;
	const float flHoverH = Hover_HoverHeight(pVehicle);
	const bool bHigh = (flHoverH + flHoverH) > flGroundDist;
	// Near the ground inside a slip trigger the car does not steer: its speed along the
	// slip direction is brought up to the trigger's and the rest of its velocity kept.
	float flSlipSpeed = 0.0f;
	Vector3D slipDir = vec3_origin;
	const bool bSlip = bHigh && HoverTriggers_Slip(pState, vel, groundN, flDt, &flSlipSpeed, &slipDir);
	pState->m_flThrottle = flFwd;
	pState->m_flSteerSide = flSide;

	const Vector3D colF = Hover_Col(basis, 0);
	const Vector3D colL = Hover_Col(basis, 1);
	const float flDotF = vel.Dot(colF);
	const float flDotL = vel.Dot(colL);
	float flAf = (t.m_flMaxSpeed * flFwd) - flDotF;
	float flAs = (t.m_flMaxSpeed * flSide) - flDotL;
	bool bGrounded = !bSlip && bHigh && groundN.z >= 0.69999999f;
	bool bTiltCut = false;
	const float flPush = t.m_flMaxSpeed * 0.89999998f;
	if (fabsf(pState->m_vecHoverTilt.x) > 44.0f)
	{
		flAf = flAf + (copysignf(1.0f, pState->m_vecHoverTilt.x) * flPush);
		bGrounded = false;
		bTiltCut = true;
	}
	if (fabsf(pState->m_vecHoverTilt.z) > 44.0f)
	{
		flAs = flAs - (copysignf(1.0f, pState->m_vecHoverTilt.z) * flPush);
		bGrounded = false;
	}
	else if (!bTiltCut)
	{
		flAf = flAf + (float)(pState->m_vecPhysPush.Dot(colF) * flPush);
		flAs = flAs + (float)(pState->m_vecPhysPush.Dot(colL) * flPush);
	}

	if (bSlip)
	{
		const float flAlong = (float)((float)(slipDir.y * vel.y) + (float)(slipDir.x * vel.x)) + (float)(slipDir.z * vel.z);
		const float flHeld = fmaxf(flAlong, flSlipSpeed);
		vel.x = (float)(vel.x - (float)(slipDir.x * flAlong)) + (float)(slipDir.x * flHeld);
		vel.y = (float)(vel.y - (float)(slipDir.y * flAlong)) + (float)(slipDir.y * flHeld);
		vel.z = (float)(vel.z - (float)(slipDir.z * flAlong)) + (float)(slipDir.z * flHeld);
		return vel;
	}
	if (flAf == 0.0f && flAs == 0.0f)
		return vel;

	const bool bAccelSide = (float)(flAs * flDotL) >= 0.00000011920929f;
	const bool bBraking = (float)(flAf * flDotF) < 0.00000011920929f;
	float flRateF;
	float flRateS;
	if (bGrounded)
	{
		const float flDecel = Hover_Decel(pVehicle, pState, pCmd);
		if (bBraking)
			flRateF = flDecel;
		else if (flFwd <= 0.0f)
			flRateF = t.m_vecAccel.z;
		else
			flRateF = t.m_vecAccel.y;
		flRateS = bAccelSide ? t.m_vecAccel.x : flDecel;
	}
	else
	{
		flRateF = pState->m_bGliding ? hover_vehicle_glide_air_accel.GetFloat() : t.m_flAirAccel;
		if (pCmd && Hover_AirBrakeHeld(pState, pCmd->buttons) && bBraking)
			flRateF = Hover_Decel(pVehicle, pState, pCmd);
		flRateS = flRateF;
	}

	const float flStepF = flRateF * flDt;
	const float flStepS = flRateS * flDt;
	if (fabsf(flAf) > flStepF)
		flAf = copysignf(1.0f, flAf) * flStepF;
	if (fabsf(flAs) > flStepS)
		flAs = copysignf(1.0f, flAs) * flStepS;
	vel.x = (float)((colF.x * flAf) + vel.x) + (float)(colL.x * flAs);
	vel.y = (float)(vel.y + (float)(colF.y * flAf)) + (float)(colL.y * flAs);
	vel.z = (float)(vel.z + (float)(colF.z * flAf)) + (float)(colL.z * flAs);
	return vel;
}

// viewBasis' = T * view, yawBasis' = yaw * T, with T the clamped tilt.
static void Hover_ComposeTilt(const Vector3D& tilt, matrix3x4_t& viewBasis, matrix3x4_t& yawBasis)
{
	if ((float)((tilt.x * tilt.x) + (tilt.y * tilt.y) + (tilt.z * tilt.z)) == 0.0f)
		return;
	matrix3x4_t tm;
	AngleMatrix(QAngle(fminf(tilt.x, 45.0f), 0.0f, fminf(tilt.z, 45.0f)), tm);
	matrix3x4_t out;
	ConcatTransforms(tm, viewBasis, out);
	viewBasis = out;
	ConcatTransforms(yawBasis, tm, out);
	yawBasis = out;
}

static void Hover_Tilt(void* pVehicle, HoverVehicleState* pState, const Vector3D& wish, float flDt,
	matrix3x4_t& viewBasis, matrix3x4_t& yawBasis)
{
	const float v5 = pState->m_vecHoverTilt.x + wish.x;
	const float v8 = pState->m_vecHoverTilt.z + wish.z;
	const float v9 = wish.y;
	Vector3D& t = pState->m_vecSmoothTilt;
	Vector3D& tv = pState->m_vecSmoothTiltVel;
	const float dx = v5 - t.x;
	const float dy = v9 - t.y;
	const float dz = v8 - t.z;
	if ((float)((dy * dy) + (dx * dx) + (dz * dz)) >= 0.0099999998f
		|| (float)((tv.x * tv.x) + (tv.y * tv.y) + (tv.z * tv.z)) >= 0.0099999998f)
	{
		Hover_SmoothDamp(&t.x, &tv.x, v5, 5.0f, flDt);
		Hover_SmoothDamp(&t.y, &tv.y, v9, 5.0f, flDt);
		Hover_SmoothDamp(&t.z, &tv.z, v8, 5.0f, flDt);
	}
	else
	{
		t.x = v5;
		t.y = v9;
		t.z = v8;
		tv = vec3_origin;
	}

	Hover_ComposeTilt(t, viewBasis, yawBasis);

	QAngle out;
	MatrixAngles(yawBasis, out);
	const QAngle cur = Hover_GetAngles(pVehicle);
	if (out.x != cur.x || out.y != cur.y || out.z != cur.z)
		Hover_SetAngles(pVehicle, out);
}

// Moves a box set (offsets from pos) along vel for flDt, clipping vel against the
// first plane any box hits. Boxes that start inside geometry sit the sweep out; returns
// false only when all of them do.
static bool Hover_SlideMove(IHandleEntity* pPass, const Vector3D* pMins, const Vector3D* pMaxs, int nBoxes,
	Vector3D& pos, Vector3D& vel, float flDt, trace_t& firstHit, int nSolidType = 0)
{
	firstHit.fraction = 1.0f;
	float flLeft = flDt;
	for (int i = 0; i < kHoverMaxBumps && flLeft > 0.0f; ++i)
	{
		const Vector3D end = pos + vel * flLeft;
		trace_t best;
		best.fraction = 2.0f;
		int nSolid = 0;
		for (int b = 0; b < nBoxes; ++b)
		{
			trace_t tr;
			Hover_TraceHull(pos, end, pMins[b], pMaxs[b], pPass, tr, HOVER_VEHICLE_TRACE_MASK, nSolidType);
			if (tr.startsolid)
			{
				++nSolid;
				continue;
			}
			if (tr.fraction < best.fraction)
				best = tr;
		}
		if (nSolid == nBoxes && best.fraction > 1.0f)
			return false;
		if (best.fraction > 1.0f)
		{
			pos = end;
			break;
		}
		pos = best.endpos;
		if (best.fraction >= 1.0f)
			break;
		if (firstHit.fraction >= 1.0f)
			firstHit = best;
		flLeft -= flLeft * best.fraction;
		const float flDot = vel.Dot(best.plane.normal);
		if (flDot < 0.0f)
			vel -= best.plane.normal * flDot;
	}
	return true;
}

// Slides a capsule along vel for flTime, stepping over rises up to flStep along up; keeps
// whichever of the plain and stepped moves got farther along vel.
static Vector3D Hover_StepSlide(IHandleEntity* pPass, const Vector3D& mins, const Vector3D& maxs,
	const Vector3D& up, const Vector3D& start, const Vector3D& vel, float flTime, float flStep)
{
	trace_t hit;
	Vector3D plainPos = start;
	Vector3D plainVel = vel;
	if (!Hover_SlideMove(pPass, &mins, &maxs, 1, plainPos, plainVel, flTime, hit, kHoverSolidCapsule))
		return start;

	trace_t tr;
	Hover_TraceHull(start, start + up * flStep, mins, maxs, pPass, tr, HOVER_VEHICLE_TRACE_MASK, kHoverSolidCapsule);
	if (tr.startsolid)
		return plainPos;
	const float flRise = (tr.endpos - start).Dot(up);
	Vector3D stepPos = tr.endpos;
	Vector3D stepVel = vel;
	if (!Hover_SlideMove(pPass, &mins, &maxs, 1, stepPos, stepVel, flTime, hit, kHoverSolidCapsule))
		return plainPos;
	Hover_TraceHull(stepPos, stepPos - up * flRise, mins, maxs, pPass, tr, HOVER_VEHICLE_TRACE_MASK, kHoverSolidCapsule);
	if (tr.startsolid || (tr.fraction < 1.0f && tr.plane.normal.Dot(up) < 0.7f))
		return plainPos;
	stepPos = tr.endpos;

	return ((stepPos - start).Dot(vel) > (plainPos - start).Dot(vel)) ? stepPos : plainPos;
}

static inline float Hover_Dot3(const float* pUp, const Vector3D& v)
{
	return (float)((float)(pUp[1] * v.y) + (float)(pUp[0] * v.x)) + (float)(pUp[2] * v.z);
}

// Slides the context's shape along vel for flTime, then tries the same move raised by
// flStep along the context's up axis and set back down, and takes the raised result when
// it got farther along the velocity and came down on something it may rest on. A shape
// whose entity stands on nothing also keeps a raised move that found nothing below it.
// Both pos and vel receive the plain slide unless the raised move is taken; pOutDelta is
// then the move from the start, along the landing surface when up is not straight up.
static void Hover_SlideAndStep(HoverMoveContext* pCtx, Vector3D* pPos, Vector3D* pVel, Vector3D* pOutDelta,
	float flTime, float flStep, const trace_t* pFirstHit)
{
	*pOutDelta = vec3_origin;
	if ((float)((float)((float)(pVel->x * pVel->x) + (float)(pVel->y * pVel->y)) + (float)(pVel->z * pVel->z)) == 0.0f)
		return;

	const float* const up = pCtx->up;
	const Vector3D upv(up[0], up[1], up[2]);
	const Vector3D start = *pPos;
	const Vector3D vel0 = *pVel;

	Vector3D plainPos = start;
	Vector3D plainVel = vel0;
	v_Move_Slide(pCtx, &plainPos, &plainVel, flTime, pFirstHit, false, nullptr, nullptr);
	*pPos = plainPos;
	*pVel = plainVel;

	const float flRaise = static_cast<float>(static_cast<double>(flStep) + 0.03125);
	const Vector3D raised((float)(flRaise * up[0]) + start.x, (float)(flRaise * up[1]) + start.y, (float)(flRaise * up[2]) + start.z);
	trace_t tr;
	v_Move_Trace(pCtx, &start, &raised, &tr);
	Vector3D stepStart = start;
	float flRose = 0.0f;
	if (!tr.allsolid && !tr.startsolid)
	{
		stepStart = tr.endpos;
		flRose = tr.fraction * flRaise;
	}

	const float flUpSpeed = Hover_Dot3(up, vel0);
	const float flStrip = fmaxf(flUpSpeed * 0.99900001f, flUpSpeed * 1.001f) + 0.0078125f;
	const Vector3D velFlat(vel0.x - (float)(up[0] * flStrip), vel0.y - (float)(up[1] * flStrip), vel0.z - (float)(up[2] * flStrip));
	const float flFlatSq = (float)((float)(velFlat.x * velFlat.x) + (float)(velFlat.y * velFlat.y)) + (float)(velFlat.z * velFlat.z);
	if (flFlatSq == 0.0f)
		return;

	Vector3D stepPos = stepStart;
	Vector3D stepVel = velFlat;
	v_Move_Slide(pCtx, &stepPos, &stepVel, flTime, nullptr, false, nullptr, up);

	const Vector3D stepMove = stepPos - start;
	const Vector3D plainMove = plainPos - start;
	const float flStepUp = Hover_Dot3(up, stepMove);
	const float flPlainUp = Hover_Dot3(up, plainMove);
	const Vector3D plainSide(plainMove.x - (float)(up[0] * flPlainUp), plainMove.y - (float)(up[1] * flPlainUp), plainMove.z - (float)(up[2] * flPlainUp));
	const float flPlainGain = (float)((float)((float)(plainSide.y * plainSide.y) + (float)(plainSide.x * plainSide.x)) + (float)(plainSide.z * plainSide.z)) * flFlatSq;
	const float flStepGain = (float)((float)((float)(stepMove.x - (float)(up[0] * flStepUp)) * velFlat.x)
		+ (float)((float)(stepMove.y - (float)(up[1] * flStepUp)) * velFlat.y))
		+ (float)((float)(stepMove.z - (float)(up[2] * flStepUp)) * velFlat.z);
	if (!(flStepGain > 0.0f))
		return;
	{
		const float flNeed = flStepGain * 0.999f;
		if (!(flPlainGain < (float)(flNeed * flNeed)))
			return;
	}

	const bool bStanding = !pCtx->pPassEntity || Hover_ResolveGround(Hover_GetI32(pCtx->pPassEntity, kEntOffGroundEntity)) != nullptr;
	const float flDown = bStanding ? ((float)(flRose + 0.03125f) + flStep) : (flRose + 0.03125f);
	const Vector3D below(stepPos.x - (float)(up[0] * flDown), stepPos.y - (float)(up[1] * flDown), stepPos.z - (float)(up[2] * flDown));
	v_Move_Trace(pCtx, &stepPos, &below, &tr);
	if (tr.fraction < 1.0f)
	{
		Vector3D from = stepPos;
		Vector3D drop(below.x - stepPos.x, below.y - stepPos.y, below.z - stepPos.z);
		v_Move_Settle(pCtx, &from, &drop, 1.0f, &tr, false);
	}

	const Vector3D landNormal = tr.plane.normal;
	const float flLandUp = (float)((float)(landNormal.x * up[0]) + (float)(landNormal.y * up[1])) + (float)(landNormal.z * up[2]);
	const bool bWalkable = flLandUp > 0.69999999f;
	if (!(tr.gap3A[1] || tr.fraction == 1.0f || (float)((float)(1.0f - flLandUp) * pCtx->flHalfLength) <= (float)(flDown * tr.fraction)))
		return;

	const Vector3D land = tr.endpos;
	const Vector3D landMove(land.x - start.x, land.y - start.y, land.z - start.z);
	{
		const float flMoveUp = (float)((float)(landMove.x * up[0]) + (float)(landMove.y * up[1])) + (float)(landMove.z * up[2]);
		const float flGain = (float)((float)((float)(landMove.x - (float)(flMoveUp * up[0])) * velFlat.x)
			+ (float)((float)(landMove.y - (float)(flMoveUp * up[1])) * velFlat.y))
			+ (float)((float)(landMove.z - (float)(flMoveUp * up[2])) * velFlat.z);
		if (!(flGain > 0.0f))
			return;
		const float flNeed = flGain * 0.999f;
		if (!(flPlainGain < (float)(flNeed * flNeed)))
			return;
	}

	if (!(bWalkable || (!bStanding && tr.fraction == 1.0f)))
	{
		// Came down on a slope: accepted only when the slide from the raised start, cut
		// short at about one step's travel, still comes down at much the same height.
		Vector3D past(land.x - plainPos.x, land.y - plainPos.y, land.z - plainPos.z);
		const float flPastUp = (float)((float)(past.x * up[0]) + (float)(past.y * up[1])) + (float)(past.z * up[2]);
		const float flPastSideSq = (float)((float)((float)(past.y - (float)(flPastUp * up[1])) * (float)(past.y - (float)(flPastUp * up[1])))
			+ (float)((float)(past.x - (float)(flPastUp * up[0])) * (float)(past.x - (float)(flPastUp * up[0]))))
			+ (float)((float)(past.z - (float)(flPastUp * up[2])) * (float)(past.z - (float)(flPastUp * up[2])));
		if (!(flPastSideSq > 0.0f))
			return;

		bool bRest = false;
		const float flFlatSpeed = sqrtf(flFlatSq);
		const float flReach = static_cast<float>(static_cast<double>((float)(flFlatSpeed * flTime) + (float)(flStep * 1.0202f)) + 0.03125);
		Vector3D checkNormal = landNormal;
		Vector3D checkLand = land;
		if (!((float)(flReach * flReach) <= flPastSideSq))
		{
			Vector3D shortPos = stepStart;
			Vector3D shortVel = velFlat;
			v_Move_Slide(pCtx, &shortPos, &shortVel, flReach / flFlatSpeed, nullptr, true, nullptr, up);
			const Vector3D shortBelow(shortPos.x - (float)(flDown * up[0]), shortPos.y - (float)(flDown * up[1]), shortPos.z - (float)(flDown * up[2]));
			v_Move_Trace(pCtx, &shortPos, &shortBelow, &tr);
			if (tr.fraction < 1.0f)
			{
				Vector3D from = shortPos;
				Vector3D drop(shortBelow.x - shortPos.x, shortBelow.y - shortPos.y, shortBelow.z - shortPos.z);
				v_Move_Settle(pCtx, &from, &drop, 1.0f, &tr, false);
			}
			checkNormal = tr.plane.normal;
			checkLand = tr.endpos;
			past = Vector3D(checkLand.x - plainPos.x, checkLand.y - plainPos.y, checkLand.z - plainPos.z);
			bRest = ((float)((float)(checkNormal.x * up[0]) + (float)(checkNormal.y * up[1])) + (float)(checkNormal.z * up[2])) > 0.69999999f;
		}

		const float flCheckUp = (float)((float)(checkNormal.y * up[1]) + (float)(checkNormal.x * up[0])) + (float)(checkNormal.z * up[2]);
		if (flCheckUp > 0.0f && bStanding)
		{
			const float flRise = (float)((float)(up[1] * past.y) + (float)(up[0] * past.x)) + (float)(up[2] * past.z);
			if (flRise <= 0.0f)
				bRest = true;
			else
			{
				const float flSideSq = (float)((float)((float)(past.y - (float)(up[1] * flRise)) * (float)(past.y - (float)(up[1] * flRise)))
					+ (float)((float)(past.x - (float)(up[0] * flRise)) * (float)(past.x - (float)(up[0] * flRise))))
					+ (float)((float)(past.z - (float)(up[2] * flRise)) * (float)(past.z - (float)(up[2] * flRise)));
				if ((float)(flSideSq / (float)((float)(flRise * flRise) + flSideSq)) > 0.48999998f)
					bRest = true;
			}
		}

		const float flStartUp = (float)((float)(up[1] * start.y) + (float)(up[0] * start.x)) + (float)(start.z * up[2]);
		const float flCheckHeight = fabsf((float)((float)((float)(checkLand.y * up[1]) + (float)(checkLand.x * up[0])) + (float)(checkLand.z * up[2])) - flStartUp);
		const float flLandHeight = fabsf((float)((float)((float)(up[1] * land.y) + (float)(up[0] * land.x)) + (float)(up[2] * land.z)) - flStartUp);
		if (!(flLandHeight <= fmaxf(flCheckHeight + flCheckHeight, flStep * 0.25f)) || !bRest)
			return;

		// Two steep surfaces facing the same way, one right behind the other, are a wall.
		if (flCheckUp < 0.69999999f
			&& ((float)((float)(checkNormal.x * landNormal.x) + (float)(checkNormal.y * landNormal.y)) + (float)(checkNormal.z * landNormal.z)) > 0.89999998f
			&& fabsf((float)((float)((float)(checkLand.x - land.x) * landNormal.x) + (float)((float)(checkLand.y - land.y) * landNormal.y))
				+ (float)((float)(checkLand.z - land.z) * landNormal.z)) < 5.0f)
			return;
	}

	*pOutDelta = landMove;
	if (up[2] != 1.0f)
	{
		const float flAlong = (float)((float)(landMove.x * landNormal.x) + (float)(landMove.y * landNormal.y)) + (float)(landMove.z * landNormal.z);
		if (flAlong <= 0.0f)
			*pOutDelta = vec3_origin;
		else
			*pOutDelta = Vector3D(landNormal.x * flAlong, landNormal.y * flAlong, landNormal.z * flAlong);
	}
	*pPos = land;
	*pVel = vel0;
}

// Lift toward a rise the car is about to run into: sweep a sphere of the hull's smallest
// extent one second ahead, slide it past the hit, and accelerate along the part of
// that path that is not along the velocity so the car arrives over it.
// Where the last lookahead refresh stopped, for the stage trace: 1 slow or high,
// 2 nothing ahead, 3 slide too short, 4 path not a rise, 5 no lift, 6 lifted.
static int s_nLookAheadStop = 0;
static float s_flLookAheadFrac = 0.0f;

static void Hover_LookAhead(void* pVehicle, HoverVehicleState* pState, const Vector3D& vel,
	const matrix3x4_t& basis, float flGroundDist)
{
	pState->m_vecLookAheadAccel = vec3_origin;
	s_nLookAheadStop = 1;
	s_flLookAheadFrac = 0.0f;
	if (pState->m_flStunTimeEnd > Hover_CurTime())
		return;
	const float flSpeedH2 = (vel.x * vel.x) + (vel.y * vel.y);
	if (flSpeedH2 < 40000.0f)
		return;
	const Vector3D up = Hover_Col(basis, 2);
	if ((vel - up * vel.Dot(up)).LengthSqr() < 40000.0f || flGroundDist >= 200.0f)
		return;

	IHandleEntity* const pPass = reinterpret_cast<IHandleEntity*>(pVehicle);
	const Vector3D origin = Hover_GetOrigin(pVehicle);
	const float flHoverH = Hover_HoverHeight(pVehicle);
	const Vector3D ext = kHoverHullMaxs - kHoverHullMins;
	const float flCube = fminf(fminf(ext.x, ext.y), ext.z);
	Vector3D centre;
	VectorRotate((kHoverHullMins + kHoverHullMaxs) * 0.5f, basis, centre);
	const Vector3D half(flCube * 0.5f, flCube * 0.5f, flCube * 0.5f);
	const Vector3D mins = centre - half;
	const Vector3D maxs = centre + half;

	const Vector3D start(origin.x, origin.y, origin.z - fminf(flGroundDist, flHoverH) * 0.25f);
	trace_t tr;
	Hover_TraceHull(start, start + vel, mins, maxs, pPass, tr, HOVER_VEHICLE_TRACE_MASK, kHoverSolidCapsule);
	s_nLookAheadStop = 2;
	s_flLookAheadFrac = tr.fraction;
	if (!Hover_TraceHit(tr))
		return;

	const float flSpeedH = sqrtf(flSpeedH2);
	const float flSlideTime = ((flCube * 0.5f) / flSpeedH) + tr.fraction;
	Vector3D slid = origin;
	if (v_Move_SlideAndStep)
	{
		// The engine's own move refuses a raised move with nothing below it, so it only
		// stands in when its pieces could not be resolved.
		CTraceFilterSimple filter(pPass, HOVER_VEHICLE_TRACE_GROUP, &Hover_TraceSkipPlayers);
		HoverMoveContext ctx = {};
		ctx.pPassEntity = pVehicle;
		ctx.up[0] = up.x;
		ctx.up[1] = up.y;
		ctx.up[2] = up.z;
		ctx.nSolidType = kHoverSolidCapsule;
		ctx.mins = mins;
		ctx.maxs = maxs;
		ctx.rayUp[2] = 1.0f;
		ctx.nMask = HOVER_VEHICLE_TRACE_MASK;
		ctx.flHalfLength = (kHoverHullMaxs.x - kHoverHullMins.x) * 0.5f;
		ctx.pFilter = &filter;
		Vector3D slideVel = vel;
		Vector3D delta = vec3_origin;
		trace_t first = tr;
		if (v_Move_Slide && v_Move_Trace && v_Move_Settle)
			Hover_SlideAndStep(&ctx, &slid, &slideVel, &delta, flSlideTime, 50.0f, &first);
		else
			v_Move_SlideAndStep(&ctx, &slid, &slideVel, &delta, flSlideTime, 50.0f, &first, false, nullptr);
	}
	else
		slid = Hover_StepSlide(pPass, mins, maxs, up, origin, vel, flSlideTime, 50.0f);
	const Vector3D dirH(vel.x / flSpeedH, vel.y / flSpeedH, 0.0f);
	s_nLookAheadStop = 3;
	if ((slid - tr.endpos).Dot(dirH) < flCube * 0.2f)
		return;

	const float flSpeed = vel.Length();
	const Vector3D dir = vel / flSpeed;
	const Vector3D path = slid - origin;
	const Vector3D side = path - dir * dir.Dot(path);
	s_nLookAheadStop = 4;
	if (side.z <= 0.0f || ((side.x * side.x) + (side.y * side.y)) > (side.z * side.z))
		return;
	s_nLookAheadStop = 5;

	Vector3D lift = path + up * flHoverH;
	lift -= dir * dir.Dot(lift);
	const float flLen2 = lift.LengthSqr();
	if (flLen2 < 1.0f)
		return;
	const float flLen = sqrtf(flLen2);
	lift /= flLen;
	const float flT = dir.Dot(tr.endpos - origin) / flSpeed;
	float flAccel = ((flLen - (lift.Dot(vel) * flT)) * 2.0f) / (flT * flT);
	if (flAccel != flAccel)
		return;
	if (fabsf(flAccel) > 6500.0f)
		flAccel = copysignf(6500.0f, flAccel);
	pState->m_vecLookAheadAccel = lift * flAccel + Vector3D(0.0f, 0.0f, Hover_Cv(s_pCvGravity, 750.0f));
	s_nLookAheadStop = 6;
}

// Adds the stored lookahead acceleration until the velocity along it reaches 300.
static void Hover_ApplyLookAhead(const HoverVehicleState* pState, float flDt, Vector3D& vel)
{
	const Vector3D& acc = pState->m_vecLookAheadAccel;
	if (fmaxf(fmaxf(fabsf(acc.x), fabsf(acc.y)), fabsf(acc.z)) <= 0.01f)
		return;
	const Vector3D dir = acc * (1.0f / fmaxf(acc.Length(), 1.1754944e-38f));
	const float flAlong = vel.Dot(dir);
	if (flAlong >= 300.0f)
		return;
	const float flRoom = 300.0f - flAlong;
	Vector3D add = acc * flDt;
	if (add.LengthSqr() > (flRoom * flRoom))
		add = dir * flRoom;
	vel += add;
}

struct HoverContact
{
	Vector3D pos;
	Vector3D normal;
	float depth;
	int surfaceProp;
};
static constexpr int kHoverSurfaceUnresolved = -1;

// Last step's contacts, for the [HOVER-STEP] trace.
static int s_nStepContacts = 0;
static int s_nStepCmd = -1; // driven command the current step runs, -1 for an empty car
static HoverContact s_stepContacts[kHoverMaxContacts];

static inline Vector3D Hover_Cross(const Vector3D& a, const Vector3D& b)
{
	return Vector3D((a.y * b.z) - (a.z * b.y), (a.z * b.x) - (a.x * b.z), (a.x * b.y) - (a.y * b.x));
}

static void Hover_KeepContact(HoverContact* pOut, int& nCount, const Vector3D& pos, const Vector3D& normal, float flDepth, int nSurfaceProp)
{
	int nSlot = nCount;
	if (nCount < kHoverMaxContacts)
		++nCount;
	else
	{
		nSlot = 0;
		for (int c = 1; c < kHoverMaxContacts; ++c)
		{
			if (pOut[c].depth < pOut[nSlot].depth)
				nSlot = c;
		}
		if (pOut[nSlot].depth >= flDepth)
			return;
	}
	pOut[nSlot].pos = pos;
	pOut[nSlot].normal = normal;
	pOut[nSlot].depth = flDepth;
	pOut[nSlot].surfaceProp = nSurfaceProp;
}

// Where the hull reaches into the world: a ray from the hull centre to each vertex, edge
// and face sample stops at the surface that point has passed. Keeps the deepest ones;
// none while the centre itself is inside something, so a wedged car can still be driven
// out. The vertices are always tried: a box that does not move reports nothing against
// terrain, which has no inside. The edge and face samples follow when a vertex or that
// box found something.
static int Hover_HullContacts(IHandleEntity* pPass, const Vector3D& origin, const matrix3x4_t& basis, HoverContact* pOut)
{
	Vector3D lo(FLT_MAX, FLT_MAX, FLT_MAX);
	Vector3D hi(-FLT_MAX, -FLT_MAX, -FLT_MAX);
	for (int i = 0; i < kHoverHullVertCount; ++i)
	{
		Vector3D vert;
		VectorRotate(kHoverHullVerts[i], basis, vert);
		lo = Vector3D(fminf(lo.x, vert.x), fminf(lo.y, vert.y), fminf(lo.z, vert.z));
		hi = Vector3D(fmaxf(hi.x, vert.x), fmaxf(hi.y, vert.y), fmaxf(hi.z, vert.z));
	}
	trace_t box;
	Hover_TraceHull(origin, origin, lo, hi, pPass, box);
	const bool bBoxTouches = box.startsolid || box.allsolid;

	Vector3D centre;
	VectorRotate(kHoverHullCentre, basis, centre);
	centre += origin;
	int nCount = 0;
	for (int i = 0; i < kHoverHullVertCount + kHoverHullSampleCount; ++i)
	{
		if (i == kHoverHullVertCount && nCount == 0 && !bBoxTouches)
			break;
		const Vector3D& local = i < kHoverHullVertCount ? kHoverHullVerts[i] : kHoverHullSamples[i - kHoverHullVertCount];
		Vector3D point;
		VectorRotate(local, basis, point);
		point += origin;
		trace_t tr;
		Hover_TraceHull(centre, point, vec3_origin, vec3_origin, pPass, tr);
		if (tr.startsolid)
			return 0;
		if (tr.fraction >= 1.0f)
			continue;
		const float flDepth = (tr.endpos - point).Dot(tr.plane.normal);
		if (flDepth > 0.0f)
			Hover_KeepContact(pOut, nCount, tr.endpos, tr.plane.normal, flDepth, tr.surface.surfaceProp);
	}
	return nCount;
}

// The contacts the client's body step gets: the engine collide of the vehicle's physics hull
// against the world. Contacts with other simulated bodies are left to the physics step.
// -1 when the hull is unavailable.
// Every step with a contact is logged by command number so it joins the client's step
// trace; the per-second cap only guards against many cars touching at once.
static void Hover_LogStepContacts(void* pVehicle, const HoverEngineContact* pContacts, int nFound, int nStatic)
{
	if (nFound <= 0 || s_nStepCmd < 0)
		return;
	static constexpr int kPerSecond = 400;
	static float s_flWindow = 0.0f;
	static int s_nInWindow = 0;
	static int s_nDropped = 0;
	const float flNow = Hover_CurTime();
	if (flNow >= s_flWindow + 1.0f || flNow < s_flWindow)
	{
		if (s_nDropped)
			Warning(eDLL_T::SERVER, "[HOVER-PHYS] %d contact steps not logged in the last second\n", s_nDropped);
		s_flWindow = flNow;
		s_nInWindow = 0;
		s_nDropped = 0;
	}
	if (++s_nInWindow > kPerSecond)
	{
		++s_nDropped;
		return;
	}
	const HoverEngineContact& c = pContacts[0];
	Msg(eDLL_T::SERVER, "[HOVER-PHYS] cmd %d %08X contacts %d static %d first d %.2f n %.3f %.3f %.3f p %.1f %.1f %.1f %s\n",
		s_nStepCmd, Hover_EntityHandle(pVehicle), nFound, nStatic, c.depth, c.normal.x, c.normal.y, c.normal.z,
		c.pos.x, c.pos.y, c.pos.z, c.bStatic ? "static" : "body");
}

static int Hover_EngineContacts(void* pVehicle, const Vector3D& origin, const QAngle& angles, HoverContact* pOut)
{
	HoverEngineContact engine[kHoverMaxContacts];
	const int nFound = HoverPhysics_Contacts(pVehicle, origin, angles, engine, kHoverMaxContacts);
	if (nFound < 0)
	{
		static bool s_bWarned = false;
		if (!s_bWarned)
		{
			s_bWarned = true;
			Warning(eDLL_T::SERVER, "[HOVER-PHYS] no physics hull -- contacts come from the hull samples\n");
		}
		return -1;
	}
	int nCount = 0;
	for (int i = 0; i < nFound; ++i)
	{
		if (!engine[i].bStatic)
			continue;
		HoverContact& c = pOut[nCount++];
		c.pos = engine[i].pos;
		c.normal = engine[i].normal;
		c.depth = engine[i].depth;
		c.surfaceProp = kHoverSurfaceUnresolved;
	}
	Hover_LogStepContacts(pVehicle, engine, nFound, nCount);
	return nCount;
}

// Each contact may only push: it brings the body's speed along its normal at the contact
// point up to the larger of a capped push out of the surface and a bounce off it.
// Returns the contact that pushed hardest, or -1.
static int Hover_SolveContacts(const HoverContact* pContacts, int nContacts, const Vector3D& centre, float flDt,
	float flErp, float flCfm, Vector3D& vel, Vector3D& angVel)
{
	Vector3D arm[kHoverMaxContacts];
	float flInvMass[kHoverMaxContacts];
	float flTarget[kHoverMaxContacts];
	float flImpulse[kHoverMaxContacts] = {};
	const float flSoft = flCfm / flDt;
	for (int i = 0; i < nContacts; ++i)
	{
		const HoverContact& c = pContacts[i];
		arm[i] = Hover_Cross(c.pos - centre, c.normal);
		const float flApproach = -(c.normal.Dot(vel) + arm[i].Dot(angVel));
		flTarget[i] = fminf(kHoverContactMaxPushVel, (flErp * fmaxf(0.0f, c.depth - kHoverContactSlop)) / flDt);
		if (flApproach > kHoverContactBounceVel)
			flTarget[i] = fmaxf(flTarget[i], kHoverContactBounce * flApproach);
		flInvMass[i] = 1.0f + (arm[i].LengthSqr() / kHoverBodyInertia) + flSoft;
	}
	for (int n = 0; n < kHoverSolveIterations; ++n)
	{
		for (int i = 0; i < nContacts; ++i)
		{
			const Vector3D& normal = pContacts[i].normal;
			const float flAlong = normal.Dot(vel) + arm[i].Dot(angVel);
			const float flTotal = fmaxf(0.0f, flImpulse[i] + ((flTarget[i] - flAlong - (flImpulse[i] * flSoft)) / flInvMass[i]));
			const float flAdd = flTotal - flImpulse[i];
			flImpulse[i] = flTotal;
			vel += normal * flAdd;
			angVel += arm[i] * (flAdd / kHoverBodyInertia);
		}
	}
	int nBest = -1;
	for (int i = 0; i < nContacts; ++i)
	{
		if (flImpulse[i] > 0.0f && (nBest < 0 || flImpulse[i] > flImpulse[nBest]))
			nBest = i;
	}
	return nBest;
}

// The body's speed limits: each axis of its velocity, and its turn rate.
static void Hover_LimitBodyVelocity(Vector3D& vel, Vector3D& angVel)
{
	for (int i = 0; i < 3; ++i)
	{
		float& fl = vel[i];
		if (fabsf(fl) < 0.01f)
			fl = 0.0f;
		fl = Hover_Clamp(fl, -kHoverBodyMaxSpeed, kHoverBodyMaxSpeed);
	}
	const float flTurn2 = angVel.LengthSqr();
	if (flTurn2 > (kHoverBodyMaxTurnRate * kHoverBodyMaxTurnRate))
		angVel *= kHoverBodyMaxTurnRate / sqrtf(flTurn2);
	if (flTurn2 < 0.0000010000001f)
		angVel = vec3_origin;
}

// Once the hull centre has moved most of its smallest half-size since it was last checked,
// a box sweep along that path catches a pass-through and sets up a contact at the surface
// for the next step.
static void Hover_CheckTunnelling(IHandleEntity* pPass, HoverVehicleState* pState, const Vector3D& origin, const QAngle& angles)
{
	matrix3x4_t basis;
	AngleMatrix(angles, basis);
	Vector3D centre;
	VectorRotate(kHoverHullCentre, basis, centre);
	centre += origin;
	if (!pState->m_bTunnelCentreValid)
	{
		pState->m_bTunnelCentreValid = true;
		pState->m_vecTunnelCentre = centre;
		return;
	}
	const Vector3D from = pState->m_vecTunnelCentre;
	const Vector3D path = centre - from;
	const float flLen2 = path.LengthSqr();
	const float flCheck = kHoverCentreToFace * 0.8f;
	if (flLen2 == 0.0f || flLen2 <= (flCheck * flCheck))
	{
		pState->m_vecTunnelCentre = centre;
		return;
	}
	const float flLen = sqrtf(flLen2);
	const float flSwept = flLen + 0.01f;
	const Vector3D end = from + path * (flSwept / flLen);
	const float flHalf = kHoverCentreToFace * 0.9f;
	trace_t tr;
	Hover_TraceHull(from, end, Vector3D(-flHalf, -flHalf, -flHalf), Vector3D(flHalf, flHalf, flHalf), pPass, tr);
	if (tr.fraction >= 1.0f || tr.startsolid)
	{
		pState->m_vecTunnelCentre = centre;
		return;
	}
	const float flAlong = fmaxf(-tr.plane.normal.Dot(path * (flSwept / flLen)), 1.1920929e-07f);
	const float flStop = Hover_Clamp((tr.fraction - (0.02f / flAlong)) * flSwept, 0.0f, flLen) / flLen;
	pState->m_bTunnelled = true;
	pState->m_vecTunnelPos = from + path * flStop;
	pState->m_vecTunnelNormal = tr.plane.normal;
}

// What a body contact does besides deflecting the car: a boost that runs into the surface
// ends, and a car lying on walkable ground with idle controls and a corner in the air is
// nudged toward its low side, or away from the contact when it sits level.
static void Hover_BodyContact(void* pVehicle, HoverVehicleState* pState, const Vector3D& origin,
	const QAngle& angles, const Vector3D& velBefore, const HoverContact& contact, float flDt)
{
	const float flTolerance = hover_vehicle_boost_collision_tolerance.GetFloat();
	if (flTolerance < 90.0f && flTolerance >= 0.0f && pState->m_bBoosting
		&& (contact.normal.x != 0.0f || contact.normal.y != 0.0f || contact.normal.z != 0.0f))
	{
		const float flNx = contact.normal.x * -1.0f;
		const float flNy = contact.normal.y * -1.0f;
		const float flInvN = 1.0f / fmaxf(sqrtf((float)((float)(flNx * flNx) + (float)(flNy * flNy)) + 0.0f), 1.1754944e-38f);
		const float flInvV = 1.0f / fmaxf(sqrtf((float)((float)(velBefore.y * velBefore.y) + (float)(velBefore.x * velBefore.x)) + 0.0f), 1.1754944e-38f);
		const float flInto = (float)((float)(flNx * flInvN) * (float)(velBefore.x * flInvV))
			+ (float)((float)(velBefore.y * flInvV) * (float)(flNy * flInvN));
		if (flInto > cosf(flTolerance * 0.017453292f))
			pState->m_flBoostCollisionTime = Hover_CurTime();
	}

	float flDirX = 0.0f;
	float flDirY = 0.0f;
	if (contact.normal.z > 0.69999999f
		&& (float)((float)(pState->m_flSteerSide * pState->m_flSteerSide) + (float)(pState->m_flThrottle * pState->m_flThrottle)) < 0.25f)
	{
		const float flHalf = Hover_HoverHeight(pVehicle) * 0.5f;
		bool bCornerUp = false;
		for (int i = 0; i < 4; ++i)
		{
			if (pState->m_flHoverOffsetPrev[i] > flHalf)
				bCornerUp = true;
		}
		if (bCornerUp)
		{
			matrix3x4_t m;
			AngleMatrix(angles, m);
			const Vector3D& tilt = pState->m_vecHoverTilt;
			bool bFromContact = (float)((float)(tilt.z * tilt.z) + (float)(tilt.x * tilt.x)) < 25.0f;
			if (!bFromContact)
			{
				const float flX = (float)(tilt.x * m[0][0]) - (float)(m[0][1] * tilt.z);
				const float flY = (float)(tilt.x * m[1][0]) - (float)(m[1][1] * tilt.z);
				const float flLen = sqrtf((float)((float)(flY * flY) + (float)(flX * flX)) + 0.0f);
				const float flInv = 1.0f / fmaxf(flLen, 1.1754944e-38f);
				flDirX = flX * flInv;
				flDirY = flY * flInv;
				bFromContact = flLen == 0.0f;
			}
			if (bFromContact)
			{
				Vector3D centre;
				VectorRotate((kHoverHullMins + kHoverHullMaxs) * 0.5f, m, centre);
				centre += origin;
				const float flX = centre.x - contact.pos.x;
				const float flY = centre.y - contact.pos.y;
				const float flLen = sqrtf((float)((float)(flY * flY) + (float)(flX * flX)) + 0.0f);
				const float flInv = 1.0f / fmaxf(flLen, 1.1754944e-38f);
				flDirX = flX * flInv;
				flDirY = flY * flInv;
				if (flLen == 0.0f)
				{
					flDirX = 1.0f;
					flDirY = 0.0f;
				}
			}
		}
	}

	Vector3D& push = pState->m_vecPhysPush;
	if ((float)((float)(push.x * push.x) + (float)(push.y * push.y)) >= 0.1f
		|| (float)((float)(flDirX * flDirX) + (float)(flDirY * flDirY)) >= 0.1f)
	{
		const float flE = expf(flDt * -5.0f);
		push.x = (float)(flE * push.x) + (float)(flDirX * (float)(1.0f - flE));
		push.y = (float)(flE * push.y) + (float)(flDirY * (float)(1.0f - flE));
		push.z = 0.0f;
	}
	else
		push = vec3_origin;
}

// Each angle as the client's body reports it, in [0, 360).
static inline float Hover_BodyAngle(float flAngle)
{
	const float flTurns = flAngle / 360.0f;
	return (float)(flTurns - floorf(flTurns)) * 360.0f;
}

// Surface property under a contact; engine contacts carry none, so it is read where the
// contact touches.
static int Hover_ContactSurface(void* pVehicle, const HoverContact& c)
{
	if (c.surfaceProp != kHoverSurfaceUnresolved)
		return c.surfaceProp;
	trace_t tr;
	Hover_TraceHull(c.pos + c.normal * 4.0f, c.pos - c.normal * 4.0f, vec3_origin, vec3_origin,
		reinterpret_cast<IHandleEntity*>(pVehicle), tr);
	return tr.fraction < 1.0f ? tr.surface.surfaceProp : 0;
}

// A step's contacts raise one event. It is the impact of the contact closing fastest
// along its normal, unless some contact slides across its surface (horizontal slip) at
// 100 or more and the root of that slip beats the closing speed: then it is a friction
// event of that contact, which records the scrape when the car was faster than 200.
static void Hover_ContactEvent(void* pVehicle, HoverVehicleState* pState, const Vector3D& origin, const Vector3D& bodyCentre,
	const QAngle& angles, const Vector3D& velBefore, const Vector3D& angVelBefore, float flDt)
{
	int nImpact = 0;
	int nSlide = 0;
	float flImpact = 0.0f;
	float flSlide = 0.0f;
	for (int i = 0; i < s_nStepContacts; ++i)
	{
		const HoverContact& c = s_stepContacts[i];
		const Vector3D arm(c.pos.x - bodyCentre.x, c.pos.y - bodyCentre.y, c.pos.z - bodyCentre.z);
		const float flRx = 0.0f - ((float)((float)(arm.z * angVelBefore.y) - (float)(arm.y * angVelBefore.z)) + velBefore.x);
		const float flRy = 0.0f - ((float)((float)(arm.x * angVelBefore.z) - (float)(arm.z * angVelBefore.x)) + velBefore.y);
		const float flRz = 0.0f - ((float)((float)(arm.y * angVelBefore.x) - (float)(arm.x * angVelBefore.y)) + velBefore.z);
		const float flClose = fabsf((float)((float)(flRy * c.normal.y) + (float)(flRx * c.normal.x)) + (float)(flRz * c.normal.z));
		if (flClose > flImpact)
		{
			flImpact = flClose;
			nImpact = i;
		}
		const float flSy = flRy - (float)(c.normal.y * flClose);
		const float flSx = flRx - (float)(c.normal.x * flClose);
		const float flSlip = sqrtf((float)(flSy * flSy) + (float)(flSx * flSx));
		if (flSlip > flSlide)
		{
			flSlide = flSlip;
			nSlide = i;
		}
	}

	if (flSlide >= 100.0f && sqrtf(flSlide) > flImpact)
	{
		if (velBefore.LengthSqr() > 40000.0f)
		{
			const HoverContact& c = s_stepContacts[nSlide];
			pState->m_flFrictionLastTime = Hover_CurTime();
			pState->m_vecFrictionNormal = c.normal;
			pState->m_vecFrictionPos = c.pos;
			pState->m_nFrictionSurf = Hover_ContactSurface(pVehicle, c);
		}
		return;
	}
	Hover_BodyContact(pVehicle, pState, origin, angles, velBefore, s_stepContacts[nImpact], flDt);
}

// Turns an orientation by a world angular velocity (radians per second) for flDt: the
// rate of change of its quaternion applied once, then renormalised.
static void Hover_TurnBody(const QAngle& angStart, const Vector3D& angVel, float flDt, matrix3x4_t& basisOut, QAngle& angOut)
{
	Quaternion q;
	AngleQuaternion(angStart, q);
	const float flDw = (float)((float)((float)(-angVel.x * q.x) - (float)(angVel.y * q.y)) - (float)(angVel.z * q.z)) * 0.5f;
	const float flDx = (float)((float)((float)(angVel.x * q.w) + (float)(angVel.y * q.z)) - (float)(angVel.z * q.y)) * 0.5f;
	const float flDy = (float)((float)((float)(angVel.y * q.w) - (float)(angVel.x * q.z)) + (float)(angVel.z * q.x)) * 0.5f;
	const float flDz = (float)((float)((float)(angVel.x * q.y) - (float)(angVel.y * q.x)) + (float)(angVel.z * q.w)) * 0.5f;
	q.w = (float)(flDw * flDt) + q.w;
	q.x = (float)(flDx * flDt) + q.x;
	q.y = (float)(flDy * flDt) + q.y;
	q.z = (float)(flDz * flDt) + q.z;
	const float flLen2 = (float)((float)((float)(q.w * q.w) + (float)(q.x * q.x)) + (float)(q.y * q.y)) + (float)(q.z * q.z);
	if (flLen2 <= 0.0f)
		q = Quaternion(0.0f, 0.0f, 0.0f, 1.0f);
	else
	{
		const float flInv = 1.0f / sqrtf(flLen2);
		q.x *= flInv;
		q.y *= flInv;
		q.z *= flInv;
		q.w *= flInv;
	}
	QuaternionMatrix(q, basisOut);
	MatrixAngles(basisOut, angOut);
}

// Moves the car as the client's body does. The body sits at the hull's centre of mass,
// posed at the angles the command started with and turning toward the new ones; it
// collides where it stands, the contacts adjust its linear and angular velocity, and it
// then moves and turns by the result, so the car pivots about its centre of mass rather
// than its origin. The roll rate turns about the horizontal part of the new forward
// axis; yaw comes from the yaw rate alone. The car's angles are read back from the body.
static void Hover_Integrate(void* pVehicle, HoverVehicleState* pState, const QAngle& angStart,
	const Vector3D& forwardNew, Vector3D& origin, Vector3D& vel, float flDt)
{
	IHandleEntity* const pPass = reinterpret_cast<IHandleEntity*>(pVehicle);
	const Vector3D start = origin;
	flDt = fmaxf(flDt, 0.001f);

	matrix3x4_t basis;
	AngleMatrix(angStart, basis);
	Vector3D centre;
	VectorRotate(kHoverHullCentre, basis, centre);

	pState->m_vecPhysPush = vec3_origin;

	const QAngle angNew = Hover_GetAngles(pVehicle);
	const float flYaw = DEG2RAD(angStart.y);
	const Vector3D left(-sinf(flYaw), cosf(flYaw), 0.0f);
	const Vector3D forward(forwardNew.x, forwardNew.y, 0.0f);
	const float flPitchRate = remainderf(angNew.x - angStart.x, 360.0f) * (float)(1.0f / flDt);
	const float flRollRate = remainderf(angNew.z - angStart.z, 360.0f) * (float)(1.0f / flDt);
	const Vector3D angVelIn(
		Hover_Clamp((float)((float)(left.x * flPitchRate) + (float)(flRollRate * forward.x)) * 0.017453292f, -kHoverBodyMaxTurnRate, kHoverBodyMaxTurnRate),
		Hover_Clamp((float)((float)(flRollRate * forward.y) + (float)(flPitchRate * left.y)) * 0.017453292f, -kHoverBodyMaxTurnRate, kHoverBodyMaxTurnRate),
		Hover_Clamp(pState->m_flSmoothYawVel * 0.017453292f, -kHoverBodyMaxTurnRate, kHoverBodyMaxTurnRate));
	Vector3D angVel = angVelIn;
	for (int i = 0; i < 3; ++i)
		vel[i] = Hover_Clamp(vel[i], -kHoverBodyMaxSpeed, kHoverBodyMaxSpeed);
	const Vector3D velIn = vel;

	s_nStepContacts = Hover_EngineContacts(pVehicle, start, angStart, s_stepContacts);
	if (s_nStepContacts < 0)
		s_nStepContacts = Hover_HullContacts(pPass, start, basis, s_stepContacts);
	// A pass-through caught last step adds its own contact, and every world contact then
	// pushes out harder and without give.
	const bool bTunnelled = pState->m_bTunnelled;
	pState->m_bTunnelled = false;
	if (bTunnelled)
		Hover_KeepContact(s_stepContacts, s_nStepContacts, pState->m_vecTunnelPos, pState->m_vecTunnelNormal,
			kHoverCentreToFace - (kHoverCentreToFace * 0.9f), 0);
	if (s_nStepContacts > 0)
		Hover_SolveContacts(s_stepContacts, s_nStepContacts, start + centre, flDt,
			bTunnelled ? fmaxf(kHoverContactErp, 0.5f) : kHoverContactErp, bTunnelled ? 0.0f : kHoverContactCfm, vel, angVel);
	Hover_LimitBodyVelocity(vel, angVel);
	if (s_nStepContacts > 0)
		Hover_ContactEvent(pVehicle, pState, start, start + centre, angNew, velIn, angVelIn, flDt);

	// The yaw rate is read back from the body after the step.
	pState->m_flSmoothYawVel = angVel.z * 57.295776f;

	matrix3x4_t basisEnd;
	QAngle angEnd;
	Hover_TurnBody(angStart, angVel, flDt, basisEnd, angEnd);
	Vector3D centreEnd;
	VectorRotate(kHoverHullCentre, basisEnd, centreEnd);
	origin = ((start + centre) + vel * flDt) - centreEnd;

	angEnd.x = Hover_BodyAngle(angEnd.x);
	angEnd.y = Hover_BodyAngle(angEnd.y);
	angEnd.z = Hover_BodyAngle(angEnd.z);
	Hover_SetAngles(pVehicle, angEnd);
	Hover_CheckTunnelling(pPass, pState, origin, angEnd);
	Hover_SetOrigin(pVehicle, origin);
	HoverPhysics_Sync(pVehicle, origin, angEnd);
}

static float Hover_TridentFloat(const char* pszKey, float flRework, float flOld);

// Damage a ram deals to a player: by speed between the tuned bounds, or a flat amount.
static float Hover_RamDamage(const HoverVehicleState* pState, float flSpeed)
{
	if (Hover_TridentFloat("collision_requires_boost", 0.0f, 1.0f) != 0.0f && !pState->m_bBoosting)
		return 0.0f;
	if (Hover_TridentFloat("speedbasedcollisiondamage_enabled", 1.0f, 0.0f) != 0.0f)
	{
		const float flLo = Hover_TridentFloat("speedbasedcollisiondamage_speed_min", 720.0f, 280.0f);
		const float flHi = Hover_TridentFloat("speedbasedcollisiondamage_speed_max", 1000.0f, 1400.0f);
		const float flDmgLo = Hover_TridentFloat("speedbasedcollisiondamage_damage_min", 10.0f, 10.0f);
		const float flDmgHi = Hover_TridentFloat("speedbasedcollisiondamage_damage_max", 20.0f, 100.0f);
		const float flT = flHi > flLo ? Hover_Clamp((flSpeed - flLo) / (flHi - flLo), 0.0f, 1.0f) : 1.0f;
		return flDmgLo + ((flDmgHi - flDmgLo) * flT);
	}
	return Hover_TridentFloat("collision_player_damage", 10.0f, 0.0f);
}

// Hands a ram to the server script, which applies the damage with the driver as attacker.
static void Hover_FireRam(void* pPlayer, void* pVehicle, float flDamage)
{
	static const char* const kszRam = "CodeCallback_HoverVehicleRamPlayer";
	if (!g_pServerScript)
		return;
	const HSCRIPT hPlayer = reinterpret_cast<CBaseEntity*>(pPlayer)->GetScriptInstance();
	const HSCRIPT hVeh = reinterpret_cast<CBaseEntity*>(pVehicle)->GetScriptInstance();
	const HSCRIPT hFunc = g_pServerScript->FindFunction(kszRam, nullptr, nullptr);
	if (!hPlayer || !hVeh || !hFunc)
	{
		static bool s_bWarned = false;
		if (!s_bWarned && !hFunc)
		{
			s_bWarned = true;
			Warning(eDLL_T::SERVER, "[HOVER] %s not found -- rams deal no damage\n", kszRam);
		}
		return;
	}
	ScriptVariant_t args[3];
	args[0] = hPlayer;
	args[1] = hVeh;
	args[2] = flDamage;
	if (!ScriptErrorGuard_Execute(hFunc, args, 3, nullptr, kszRam))
		Warning(eDLL_T::SERVER, "[HOVER] %s SCRIPT_ERROR\n", kszRam);
}

static float s_flNextRam[129] = {};

// The client's player collide: players whose bounds overlap the car's world box and who
// stand in the corridor the car sweeps along its horizontal velocity are hit. It never
// changes their velocity; the server adds only the ram damage.
static void Hover_CollidePlayers(void* pVehicle, HoverVehicleState* pState, const Vector3D& vel)
{
	if (hover_vehicle_collision_player_damage_boost_only.GetBool() && !pState->m_bBoosting)
		return;
	const float flMin = hover_vehicle_player_pushaway_speed_min.GetFloat();
	if ((float)((vel.x * vel.x) + (vel.y * vel.y) + (vel.z * vel.z)) <= (flMin * flMin))
		return;
	if (!gpGlobals)
		return;

	const Vector3D origin = Hover_GetOrigin(pVehicle);
	matrix3x4_t m;
	Hover_EntityMatrix(pVehicle, m);
	const Vector3D half = (kHoverHullMaxs - kHoverHullMins) * 0.5f;
	const Vector3D centreLocal = (kHoverHullMins + kHoverHullMaxs) * 0.5f;
	Vector3D centre;
	VectorRotate(centreLocal, m, centre);
	centre += origin;
	Vector3D boxMin = centre;
	Vector3D boxMax = centre;
	for (int a = 0; a < 3; ++a)
	{
		const float flExtent = fabsf(m[a][0]) * half.x + fabsf(m[a][1]) * half.y + fabsf(m[a][2]) * half.z;
		boxMin[a] -= flExtent;
		boxMax[a] += flExtent;
	}

	// Left of the horizontal velocity; the corridor half-width is the car's box along it.
	Vector3D side(1.0f, 0.0f, 0.0f);
	const float flFlat = sqrtf((vel.x * vel.x) + (vel.y * vel.y));
	if (flFlat > 0.0f)
		side = Vector3D(-vel.y / flFlat, vel.x / flFlat, 0.0f);
	const float flCorridor = fabsf(Hover_Col(m, 0).Dot(side)) * half.x
		+ fabsf(Hover_Col(m, 1).Dot(side)) * half.y
		+ fabsf(Hover_Col(m, 2).Dot(side)) * half.z;
	const float flCentreSide = centre.Dot(side);

	const int nMax = gpGlobals->maxClients;
	for (int i = 1; i <= nMax && i < 128; ++i)
	{
		CPlayer* const pPl = UTIL_PlayerByIndex(i);
		if (!pPl || pPl->Diag_LifeState() != 0 || pPl->Diag_HasMoveParent())
			continue;
		const int32_t nH = Hover_EntityHandle(pPl);
		bool bOcc = false;
		for (int s = 0; s < HOVER_VEHICLE_SEAT_COUNT; ++s)
		{
			if (pState->m_seats[s].m_nPlayer == nH)
				bOcc = true;
		}
		if (bOcc)
			continue;
		const Vector3D po = pPl->Diag_AbsOrigin();
		const CCollisionProperty* const pPlColl = reinterpret_cast<CBaseEntity*>(pPl)->CollisionProp();
		const Vector3D plMin = po + pPlColl->Diag_Mins();
		const Vector3D plMax = po + pPlColl->Diag_Maxs();
		if (plMin.x > boxMax.x || plMin.y > boxMax.y || plMin.z > boxMax.z
			|| boxMin.x > plMax.x || boxMin.y > plMax.y || boxMin.z > plMax.z)
			continue;
		if (fabsf(po.Dot(side) - flCentreSide) >= pPlColl->Diag_Maxs().x + flCorridor)
			continue;

		const float flNow = Hover_CurTime();
		if (flNow >= s_flNextRam[i])
		{
			const float flDamage = Hover_RamDamage(pState, vel.Length());
			if (flDamage > 0.0f)
			{
				s_flNextRam[i] = flNow + hover_vehicle_collision_damage_debounce.GetFloat();
				Hover_FireRam(pPl, pVehicle, flDamage);
			}
		}
	}
}

enum
{
	kHoverAnimNone,
	kHoverAnimGrounded,
	kHoverAnimDeactivate,
	kHoverAnimActivate,
	kHoverAnimHoverIdle,
	kHoverAnimDrive,
	kHoverAnimBraking,
	kHoverAnimCount
};

static const char* const kHoverAnimNames[kHoverAnimCount] =
{
	"",
	"ACT_MP_HOVER_VEHICLE_GROUNDED_IDLE",
	"ACT_MP_HOVER_VEHICLE_DEACTIVATE",
	"ACT_MP_HOVER_VEHICLE_ACTIVATE",
	"ACT_MP_HOVER_VEHICLE_HOVER_IDLE",
	"ACT_MP_HOVER_VEHICLE_DRIVE",
	"ACT_MP_HOVER_VEHICLE_BRAKING"
};

static void Hover_PlayAnim(void* pVehicle, HoverVehicleState* pState, int nAnim)
{
	if (nAnim == pState->m_nAnimAct)
		return;
	pState->m_nAnimAct = nAnim;
	pState->m_flAnimActEnd = Hover_CurTime();

	const char* const pszAct = kHoverAnimNames[nAnim];
	if (!v_Anim_NonScriptedPlay || !v_Anim_HasActivity || !v_Anim_HasActivity(pVehicle, pszAct))
	{
		static bool s_bWarned = false;
		if (!s_bWarned)
		{
			s_bWarned = true;
			Warning(eDLL_T::SERVER, "[HOVER] vehicle model has no %s -- the car is not animated\n", pszAct);
		}
		return;
	}
	v_Anim_NonScriptedPlay(pVehicle, pszAct);
	if ((nAnim == kHoverAnimActivate || nAnim == kHoverAnimDeactivate) && v_Anim_SequenceDuration)
		pState->m_flAnimActEnd += v_Anim_SequenceDuration(pVehicle, pszAct);
	MarkEntityEdictDirty(pVehicle);

	static int s_nLogged = 0;
	if (s_nLogged < 12)
	{
		++s_nLogged;
		DevMsg(eDLL_T::SERVER, "[HOVER] vehicle %08X plays %s (%.2f s)\n", Hover_EntityHandle(pVehicle), pszAct,
			pState->m_flAnimActEnd - Hover_CurTime());
	}
}

// The animation natives raise a script error on an entity without a model.
static bool Hover_ModelReady(void* pVehicle, HoverVehicleState* pState)
{
	if (pState->m_nAnimModel > 0)
		return true;
	if (!v_Anim_HasActivity || Hover_CurTime() < pState->m_flAnimModelRetry)
		return false;
	pState->m_flAnimModelRetry = Hover_CurTime() + 2.0f;
	if (v_Anim_HasActivity(pVehicle, kHoverAnimNames[kHoverAnimGrounded]))
		pState->m_nAnimModel = 1;
	return pState->m_nAnimModel > 0;
}

static void Hover_SetPose(void* pVehicle, int* pIndex, const char* pszName, float flValue)
{
	if (!v_Anim_LookupPoseParameter || !v_Anim_SetPoseParameter)
		return;
	if (*pIndex == -2)
		*pIndex = v_Anim_LookupPoseParameter(pVehicle, pszName);
	if (*pIndex >= 0 && *pIndex < 12)
		v_Anim_SetPoseParameter(pVehicle, *pIndex, flValue);
}

// Body lean while strafing, drift otherwise, and the activate / hover / drive / brake /
// deactivate / grounded cycle the client runs for its own car.
static void Hover_UpdateAnim(void* pVehicle, HoverVehicleState* pState, const CUserCmd* pCmd, const Vector3D& vel, float flDt)
{
	matrix3x4_t m;
	Hover_EntityMatrix(pVehicle, m);
	const float flFwdSpeed = vel.Dot(Hover_Col(m, 0));
	const float flSideSpeed = vel.Dot(Hover_Col(m, 1));
	const bool bStrafing = fabsf(pState->m_flSteerSide) >= fabsf(pState->m_flThrottle)
		&& fabsf(flSideSpeed) > fabsf(flFwdSpeed);

	const float e = expf(flDt * -5.0f);
	if (bStrafing)
	{
		pState->m_flAnimLean = (float)((1.0f - e) * pState->m_flBanking) + (pState->m_flAnimLean * e);
		pState->m_flAnimBank = pState->m_flAnimBank * e;
	}
	else
	{
		pState->m_flAnimLean = pState->m_flAnimLean * e;
		pState->m_flAnimBank = (float)((1.0f - e) * pState->m_flBanking) + (pState->m_flAnimBank * e);
	}

	pState->m_bAirbrakePose = false;
	if (!Hover_ModelReady(pVehicle, pState))
		return;
	Hover_SetPose(pVehicle, &pState->m_nPoseLean, "lean", pState->m_flAnimLean);
	Hover_SetPose(pVehicle, &pState->m_nPoseDrift, "drift", pState->m_flAnimBank);

	const int nCur = pState->m_nAnimAct;
	const bool bFinished = Hover_CurTime() >= pState->m_flAnimActEnd;
	const bool bDriver = Hover_ResolveHandle(Hover_GetI32(pVehicle, kVehOffDriver)) != nullptr;
	int nWant;
	if (pState->m_flStunTimeEnd > Hover_CurTime() || !bDriver)
	{
		if (nCur == kHoverAnimGrounded || (nCur == kHoverAnimDeactivate && bFinished))
			nWant = kHoverAnimGrounded;
		else
			nWant = kHoverAnimDeactivate;
	}
	else if (nCur == kHoverAnimDeactivate || nCur == kHoverAnimGrounded || (nCur == kHoverAnimActivate && !bFinished))
		nWant = kHoverAnimActivate;
	else
	{
		bool bBraking = false;
		if (pCmd)
		{
			if (Hover_AirBrakeHeld(pState, pCmd->buttons))
				bBraking = true;
			else if (-fabsf(pState->m_flSteerSide) > pState->m_flThrottle
				&& flFwdSpeed > fabsf(flSideSpeed) && flFwdSpeed > 30.0f && pState->m_flThrottle < -0.5f)
				bBraking = true;
		}
		pState->m_bAirbrakePose = bBraking;
		if (bBraking)
			nWant = kHoverAnimBraking;
		else if ((float)((vel.x * vel.x) + (vel.y * vel.y)) <= 25.0f)
			nWant = kHoverAnimHoverIdle;
		else
			nWant = kHoverAnimDrive;
	}
	Hover_PlayAnim(pVehicle, pState, nWant);
}

static constexpr int kHoverMaxPlayerIndex = 128;

// Seat activity per player entity index, read by the animation jobs: activity + 1, 0 when
// the player is not seated.
static std::atomic<int> s_seatActivity[kHoverMaxPlayerIndex + 1];

enum
{
	kSeatActDrive,
	kSeatActRight,
	kSeatActRightBack,
	kSeatActLeft,
	kSeatActLeftBack,
	kSeatActCount
};

static int Hover_SeatActivityId(int nWhich)
{
	static const char* const kNames[kSeatActCount] =
	{
		"ACT_MP_HOVER_VEHICLE_DRIVE",
		"ACT_MP_HOVER_VEHICLE_RIDE_RIGHT",
		"ACT_MP_HOVER_VEHICLE_RIDE_RIGHT_FACE_BACK",
		"ACT_MP_HOVER_VEHICLE_RIDE_LEFT",
		"ACT_MP_HOVER_VEHICLE_RIDE_LEFT_FACE_BACK"
	};
	static int s_nIds[kSeatActCount];
	static int s_nGen = -1;
	const int nGen = ActivityList_Generation();
	if (nGen != s_nGen)
	{
		s_nGen = nGen;
		for (int i = 0; i < kSeatActCount; ++i)
		{
			s_nIds[i] = FindActivityByName(kNames[i]);
			if (s_nIds[i] < 0)
				Warning(eDLL_T::SERVER, "[HOVER] %s is not registered -- occupants keep their standing pose\n", kNames[i]);
		}
	}
	return s_nIds[nWhich];
}

static int Hover_PlayerIndex(const void* pPlayer)
{
	const int nIdx = static_cast<const CHoverEntityAccess*>(reinterpret_cast<const CBaseEntity*>(pPlayer))->m_entIndex;
	return (nIdx > 0 && nIdx <= kHoverMaxPlayerIndex) ? nIdx : 0;
}

static void Hover_ClearSeatActivity(const void* pPlayer)
{
	const int nIdx = pPlayer ? Hover_PlayerIndex(pPlayer) : 0;
	if (nIdx)
		s_seatActivity[nIdx].store(0, std::memory_order_relaxed);
}

// The driver sits; a passenger faces forward until the view turns more than 82 degrees
// toward the rear, and faces back until it returns inside 62.
static void Hover_UpdateSeatActivity(void* pVehicle, HoverVehicleState* pState, int nSeat, void* pOcc)
{
	const int nIdx = Hover_PlayerIndex(pOcc);
	if (!nIdx)
		return;

	int nWhich = kSeatActDrive;
	if (nSeat != 0)
	{
		const bool bRight = nSeat == HOVER_VEHICLE_SEAT_PASSENGER_RIGHT;
		QAngle eye(0.0f, 0.0f, 0.0f);
		if (CPlayer__EyeAngles)
			CPlayer__EyeAngles(reinterpret_cast<CPlayer*>(pOcc), &eye);
		float flDiff = fmodf(eye.y - Hover_GetAngles(pVehicle).y, 360.0f);
		if (flDiff > 180.0f)
			flDiff -= 360.0f;
		else if (flDiff < -180.0f)
			flDiff += 360.0f;
		if (bRight)
			flDiff = -flDiff;
		const bool bWasBack = pState->m_seats[nSeat].m_nFacing != 0;
		const bool bBack = flDiff > (bWasBack ? 62.0f : 82.0f);
		if (bBack != bWasBack)
		{
			pState->m_seats[nSeat].m_nFacing = bBack ? 1 : 0;
			MarkEntityEdictDirty(pVehicle);
		}
		nWhich = bRight ? (bBack ? kSeatActRightBack : kSeatActRight) : (bBack ? kSeatActLeftBack : kSeatActLeft);
	}

	const int nAct = Hover_SeatActivityId(nWhich);
	const int nStore = nAct >= 0 ? nAct + 1 : 0;
	if (s_seatActivity[nIdx].exchange(nStore, std::memory_order_relaxed) != nStore)
		DevMsg(eDLL_T::SERVER, "[HOVER] player %d seat %d activity %d\n", nIdx, nSeat, nAct);
}

int HoverVehicle_AnimActivity(const void* pPlayer)
{
	if (!pPlayer)
		return -1;
	const int nIdx = Hover_PlayerIndex(pPlayer);
	if (!nIdx)
		return -1;
	const int nStored = s_seatActivity[nIdx].load(std::memory_order_relaxed);
	if (!nStored)
		return -1;
	// An entity index outlives a disconnected occupant.
	if (!static_cast<const CHoverEntityAccess*>(reinterpret_cast<const CBaseEntity*>(pPlayer))->m_hMoveParent.IsValid())
		return -1;
	return nStored - 1;
}

// False when the script callback did not run; the caller then keeps the player seated.
static bool Hover_FireCallback(const char* pszName, void* pPlayer, void* pVehicle)
{
	if (!pPlayer || !pVehicle || !g_pServerScript)
		return false;
	CBaseEntity* const pPl = reinterpret_cast<CBaseEntity*>(pPlayer);
	CBaseEntity* const pVeh = reinterpret_cast<CBaseEntity*>(pVehicle);
	const HSCRIPT hPlayer = pPl->GetScriptInstance();
	const HSCRIPT hVeh = pVeh->GetScriptInstance();
	if (!hPlayer || !hVeh)
		return false;
	const HSCRIPT hFunc = g_pServerScript->FindFunction(pszName, nullptr, nullptr);
	if (!hFunc)
	{
		Warning(eDLL_T::SERVER, "[HOVER] %s not found\n", pszName);
		return false;
	}
	ScriptVariant_t args[2];
	args[0] = hPlayer;
	args[1] = hVeh;
	if (!ScriptErrorGuard_Execute(hFunc, args, 2, nullptr, pszName))
	{
		Warning(eDLL_T::SERVER, "[HOVER] %s SCRIPT_ERROR\n", pszName);
		return false;
	}
	return true;
}

// Disembark runs inside the leaving player's own movement; the seat is released and
// the player placed on the next server frame.
struct HoverPendingExit
{
	SDKEntityHandle m_player;
	SDKEntityHandle m_vehicle;
};
static HoverPendingExit s_pendingExits[HOVER_VEHICLE_SEAT_COUNT * 32];
static int s_nPendingExits = 0;

// When each player last left a seat. The vehicle command wipes the player's own button
// history, so the use press that left the seat reads as a fresh press right after and
// would seat the player again.
static constexpr float kHoverReuseDelay = 0.5f;
static float s_flSeatLeftTime[128];

static int Hover_PlayerSlot(const void* pPlayer)
{
	return static_cast<const CHoverEntityAccess*>(reinterpret_cast<const CBaseEntity*>(pPlayer))->m_entIndex & 127;
}

static bool Hover_JustLeftSeat(const void* pPlayer)
{
	const float flSince = Hover_CurTime() - s_flSeatLeftTime[Hover_PlayerSlot(pPlayer)];
	return flSince >= 0.0f && flSince < kHoverReuseDelay;
}

static bool Hover_FireDisembark(void* pPlayer, void* pVehicle)
{
	if (!Hover_FireCallback("CodeCallback_DisembarkVehicleStart", pPlayer, pVehicle))
		return false;
	Hover_SetF32(pPlayer, kPlayerOffLastUseTime, Hover_CurTime());
	s_flSeatLeftTime[Hover_PlayerSlot(pPlayer)] = Hover_CurTime();
	if (s_nPendingExits >= static_cast<int>(sizeof(s_pendingExits) / sizeof(s_pendingExits[0])))
	{
		Warning(eDLL_T::SERVER, "[HOVER] disembark queue full -- player stays seated\n");
		return true;
	}
	HoverPendingExit& exit = s_pendingExits[s_nPendingExits++];
	exit.m_player = SDKEntityState_GetHandle(pPlayer);
	exit.m_vehicle = SDKEntityState_GetHandle(pVehicle);
	return true;
}

static void Hover_TickSeat0(HoverVehicleState* pState)
{
	if (!pState)
		return;
	if (pState->m_seats[0].m_nState == 1
		&& (Hover_CurTime() - pState->m_flDriverActivationTime) >= 1.0f)
		pState->m_seats[0].m_nState = 2;
}

static const char* const kHoverSeatAttachments[HOVER_VEHICLE_SEAT_COUNT] = { "driver", "passenger0", "passenger1" };

// Occupants ride the seat's attachment with no offset of their own.
static void Hover_SeatOccupant(void* pVehicle, void* pOcc, int nSeat, const Vector3D& origin)
{
	const int nAttachment = Hover_LookupAttachment(pVehicle, kHoverSeatAttachments[nSeat]);
	if (nAttachment > 0 && v_CBaseEntity_SetLocalOriginAndAngles)
	{
		Hover_SetParent(pOcc, pVehicle, nAttachment);
		const QAngle angZero(0.0f, 0.0f, 0.0f);
		v_CBaseEntity_SetLocalOriginAndAngles(pOcc, &vec3_origin, &angZero);
	}
	else
	{
		static bool s_bWarned = false;
		if (!s_bWarned)
		{
			s_bWarned = true;
			Warning(eDLL_T::SERVER, "[HOVER] no '%s' attachment -- occupants ride the vehicle origin\n", kHoverSeatAttachments[nSeat]);
		}
		Hover_SetParent(pOcc, pVehicle);
		Hover_SetOrigin(pOcc, origin);
	}
}

static void Hover_UpdateSeatActivity(void* pVehicle, HoverVehicleState* pState, int nSeat, void* pOcc);

static void Hover_WeldOccupants(void* pVehicle, HoverVehicleState* pState, const Vector3D& origin)
{
	for (int i = 0; i < HOVER_VEHICLE_SEAT_COUNT; ++i)
	{
		void* const pOcc = Hover_ResolveHandle(pState->m_seats[i].m_nPlayer);
		if (!pOcc)
			continue;
		Hover_SeatOccupant(pVehicle, pOcc, i, origin);
		Hover_SetVelocity(pOcc, vec3_origin);
		Hover_UpdateSeatActivity(pVehicle, pState, i, pOcc);
		MarkEntityEdictDirty(pOcc);
	}
}

void HoverVehicle_QuantizeRestore(void* pVehicle, HoverVehicleState* pState)
{
	(void)pVehicle;
	(void)pState;
}

void HoverVehicle_ScrubCmd(CUserCmd* pCmd, bool bPassenger)
{
	if (!pCmd)
		return;
	pCmd->forwardmove = 0.0f;
	pCmd->sidemove = 0.0f;
	pCmd->upmove = 0.0f;
	pCmd->impulse = 0;
	pCmd->cycleslot = 0;
	pCmd->weaponindex = 0;
	if (bPassenger)
		pCmd->buttons &= ~0x4;
	pCmd->buttons &= 0x2020;
	pCmd->weaponselect = -1;
}

int32_t HoverVehicle_PlayerVehicleHandle(const void* pPlayer)
{
	if (!pPlayer)
		return -1;
	const int32_t nDriven = Hover_GetI32(pPlayer, kPlayerOffVehicleDriven);
	if (nDriven != -1)
		return nDriven;
	const HoverPassenger* const pPass = s_passengerMap.Find(pPlayer);
	if (!pPass || !Hover_ResolveHandle(pPass->m_nVehicle))
		return -1;
	return pPass->m_nVehicle;
}


// Passenger side of the client's run command: no crouch while seated, and use leaves
// once the seat has been held for 0.7 s.
bool HoverVehicle_BeforeFullWalkMove(void* pPlayer)
{
	if (!pPlayer)
		return false;
	HoverPassenger* const pPass = s_passengerMap.Find(pPlayer);
	if (!pPass)
		return false;
	void* const pVeh = Hover_ResolveHandle(pPass->m_nVehicle);
	if (!pVeh || !HoverVehicle_IsHover(pVeh))
	{
		s_passengerMap.Erase(pPlayer);
		return false;
	}

	Hover_SetI32(pPlayer, kPlayerOffButtons, Hover_GetI32(pPlayer, kPlayerOffButtons) & ~0x4);
	if (!pPass->m_bExiting
		&& (Hover_GetI32(pPlayer, kPlayerOffButtonPressed) & 0x2000) != 0
		&& (Hover_CurTime() - pPass->m_flMountTime) > 0.69999999f)
	{
		pPass->m_bExiting = Hover_FireDisembark(pPlayer, pVeh);
	}
	return false;
}

// Jump, then glide. Returns true when this command jumped.
static bool Hover_JumpAndGlide(void* pVehicle, HoverVehicleState* pState, const CUserCmd* pCmd,
	int nPressed, float flDt, Vector3D& vel)
{
	HoverVehicleTuning& t = pState->m_tuning;
	const float flNow = Hover_CurTime();
	const float flSinceJump = fmaxf(flNow - pState->m_flLastJumpTime, 0.0f);
	const bool bJumpInput = hover_vehicle_jump_on_hold.GetBool()
		? Hover_JumpHeld(pState, pCmd->buttons)
		: (!Hover_ControlsDisabled(pState) && (nPressed & 0x2) != 0);

	bool bJumped = false;
	if (!t.m_bJumpToExit && t.m_flJumpSpeed > 0.0f && bJumpInput
		&& flSinceJump > t.m_flJumpDebounce
		&& fmaxf(0.0f, t.m_flTotalBoostTime - pState->m_flUsedBoostTime) >= t.m_flJumpBoostCost
		&& (hover_vehicle_air_jump.GetInt() != 0 || pState->m_bOnGround))
	{
		vel.z = t.m_flJumpSpeed + vel.z;
		vel.x = (float)(t.m_flJumpSpeed * 0.0f) + vel.x;
		vel.y = (float)(t.m_flJumpSpeed * 0.0f) + vel.y;
		pState->m_flLastJumpTime = flNow;
		pState->m_flUsedBoostTime = fminf(t.m_flTotalBoostTime, t.m_flJumpBoostCost + pState->m_flUsedBoostTime);
		if ((float)(t.m_flTotalBoostTime * 0.050000001f) > fmaxf(0.0f, t.m_flTotalBoostTime - pState->m_flUsedBoostTime))
			pState->m_flUsedBoostTime = t.m_flTotalBoostTime;
		pState->m_bJumpEffectsStarted = true;
		bJumped = true;
	}
	else if (pState->m_bJumpEffectsStarted
		&& flSinceJump >= hover_vehicle_jump_effect_min_time.GetFloat()
		&& !pState->m_bGliding
		&& (pState->m_bOnGround || (float)((float)((vel.y * 0.0f) + (vel.x * 0.0f)) - (float)(vel.z * 1.0f)) >= 0.0f))
	{
		pState->m_bJumpEffectsStarted = false;
	}

	if (hover_vehicle_glide_type.GetInt() <= 0 || hover_vehicle_air_jump.GetInt() != 0)
		return bJumped;

	const bool bHeld = Hover_JumpHeld(pState, pCmd->buttons);
	if (bJumped)
		pState->m_bInputHeldPostJump = true;
	if (pState->m_bInputHeldPostJump && !bHeld)
		pState->m_bInputHeldPostJump = false;

	float flAirTime = 0.0f;
	if (hover_vehicle_glide_check_max_air_time.GetBool() && pState->m_flAirStartTime > 0.0f)
		flAirTime = flNow - pState->m_flAirStartTime;

	const bool bMayGlide = !pState->m_bOnGround && bHeld
		&& flAirTime < hover_vehicle_glide_max_total_air_time.GetFloat()
		&& (flNow - pState->m_flLastGlideEndTime) >= hover_vehicle_glide_debounce.GetFloat()
		&& flSinceJump >= hover_vehicle_glide_post_jump_delay.GetFloat()
		&& !(pState->m_bInputHeldPostJump && !hover_vehicle_glide_single_press.GetBool() && !pState->m_bGliding)
		&& !(pState->m_bGliding && hover_vehicle_glide_max_duration.GetFloat() < pState->m_flGlideDuration);

	if (!bMayGlide)
	{
		if (pState->m_bGliding)
		{
			pState->m_flLastGlideEndTime = flNow;
			pState->m_flGlideDuration = 0.0f;
			pState->m_bJumpEffectsStarted = false;
		}
		pState->m_bGliding = false;
		return bJumped;
	}

	if (!hover_vehicle_glide_when_ascending.GetBool()
		&& (float)((float)((vel.x * 0.0f) + (vel.y * 0.0f)) - (float)(vel.z * 1.0f)) <= 0.0f)
		return bJumped;

	if (!pState->m_bGliding)
	{
		const float flMinH = hover_vehicle_glide_min_height.GetFloat();
		if (flMinH > 0.0f)
		{
			matrix3x4_t m;
			Hover_EntityMatrix(pVehicle, m);
			const Vector3D start = Hover_GetOrigin(pVehicle);
			const float flDist = hover_vehicle_glide_height_check_dist.GetFloat() * -1.0f;
			const Vector3D end(
				(float)(flDist * m[0][2]) + start.x,
				(float)(flDist * m[1][2]) + start.y,
				(float)(flDist * m[2][2]) + start.z);
			trace_t tr;
			Hover_TraceHull(start, end, vec3_origin, vec3_origin,
				reinterpret_cast<IHandleEntity*>(pVehicle), tr, 0x201400B);
			if ((flMinH * flMinH) > (tr.endpos - start).LengthSqr())
				return bJumped;
		}
		pState->m_bGliding = true;
		pState->m_flLastGlideStartTime = flNow;
		pState->m_bInputHeldPostJump = true;
	}

	pState->m_flGlideDuration = flDt + pState->m_flGlideDuration;
	switch (hover_vehicle_glide_type.GetInt())
	{
	case 1:
		vel.z = vel.z - (-1.0f * hover_vehicle_glide_thrust_speed.GetFloat());
		break;
	case 2:
	{
		const float flDown = (float)((float)(vel.x * 0.0f) + (float)(vel.y * 0.0f)) + (float)(vel.z * -1.0f);
		const float flCap = hover_vehicle_glide_descent_speed.GetFloat();
		if (flDown > flCap)
			vel.z = (float)(vel.z - (float)(flDown * -1.0f)) + (float)(-1.0f * flCap);
		break;
	}
	case 3:
	{
		const float flRamp = Hover_Clamp((flNow - pState->m_flLastGlideStartTime)
			/ hover_vehicle_glide_to_min_thrust_duration.GetFloat(), 0.0f, 1.0f);
		const float flMax = hover_vehicle_glide_max_thrust.GetFloat();
		const float flThrust = (float)((float)((float)((float)(hover_vehicle_glide_min_thrust.GetFloat() - flMax) * flRamp) + flMax)
			* Hover_Cv(s_pCvGravity, 750.0f)) * flDt;
		const float flTarget = flThrust + vel.z;
		const float flRate = (flTarget > 0.0f)
			? hover_vehicle_glide_tightness_up.GetFloat()
			: hover_vehicle_glide_tightness_down.GetFloat();
		const float e = expf((-0.69314718f / flRate) * flDt);
		vel.z = (float)((float)(e * flTarget) - flTarget) + flTarget;
		break;
	}
	default:
		break;
	}
	pState->m_bJumpEffectsStarted = true;
	return bJumped;
}

static Vector3D Hover_BoostDirection(const HoverVehicleState* pState, const CUserCmd* pCmd,
	const matrix3x4_t& viewBasis, const matrix3x4_t& yawBasis, const Vector3D& vel, bool bHold)
{
	const int nStyle = (bHold && pState->m_bDriverFreelook)
		? hover_vehicle_boost_direction_style_freelook.GetInt()
		: hover_vehicle_boost_direction_style.GetInt();
	const float flF = fmaxf(0.1f, pCmd->forwardmove);
	const float flS = -pCmd->sidemove;
	Vector3D dir;
	switch (nStyle)
	{
	case 1:
		dir.x = (float)(flF * viewBasis[0][0]) + (float)(viewBasis[0][1] * flS);
		dir.y = (float)(flF * viewBasis[1][0]) + (float)(viewBasis[1][1] * flS);
		dir.z = bHold ? 0.0f : (float)(flF * viewBasis[2][0]) + (float)(viewBasis[2][1] * flS);
		break;
	case 2:
		dir = Vector3D(viewBasis[0][0], viewBasis[1][0], 0.0f);
		break;
	case 3:
		dir = Vector3D(vel.x, vel.y, bHold ? 0.0f : vel.z);
		break;
	default:
		dir = Vector3D(yawBasis[0][0], yawBasis[1][0], bHold ? 0.0f : yawBasis[2][0]);
		if (!bHold)
			return dir;
		break;
	}
	VectorNormalize(dir);
	return dir;
}

static void Hover_Boost(void* pVehicle, HoverVehicleState* pState, const CUserCmd* pCmd, void* pPlayer,
	const matrix3x4_t& viewBasis, const matrix3x4_t& yawBasis, float flDt, Vector3D& vel)
{
	HoverVehicleTuning& t = pState->m_tuning;
	pState->m_bBoosting = false;
	if (t.m_flBoostMin <= 0.0f)
		return;

	const float flNow = Hover_CurTime();
	const float flSinceBoost = fmaxf(flNow - pState->m_flLastBoostTime, 0.0f);
	const float flSinceJump = fmaxf(flNow - pState->m_flLastJumpTime, 0.0f);
	const int nPrev = pPlayer ? pState->m_nPrevButtons : 0;

	if (!hover_vehicle_boost_on_hold.GetBool())
	{
		if (flSinceBoost < t.m_flBoostCooldown)
			return;
		if (!Hover_BoostInput(pState, pCmd->buttons, nPrev, true))
			return;
		pState->m_bBoosting = true;
		pState->m_flLastBoostTime = flNow;
		const Vector3D dir = Hover_BoostDirection(pState, pCmd, viewBasis, yawBasis, vel, false);
		const float flAlong = dir.Dot(vel);
		const float flAdd = fminf(fmaxf(flAlong + t.m_flBoostMin, t.m_flBoostMin) - flAlong, t.m_flBoostMax);
		vel += dir * flAdd;
		HoverFx_BoostBurst(pVehicle, pPlayer, pState);
		HoverFx_Sound(pVehicle, pPlayer, pState, HOVER_SOUND_BOOST);
		return;
	}

	const float flUsed = pState->m_flUsedBoostTime;
	const bool bBudget = fmaxf(0.0f, t.m_flTotalBoostTime - flUsed) > 0.0f
		&& (flNow - pState->m_flBoostCollisionTime) > hover_vehicle_boost_collision_delay.GetFloat();
	if (!bBudget)
	{
		pState->m_bBoostHeld = false;
		if (hover_vehicle_full_recharge_on_zero_boost.GetBool())
		{
			if (flSinceBoost >= t.m_flBoostCooldown
				&& (t.m_flJumpBoostCost == 0.0f || flSinceJump >= t.m_flBoostCooldown))
				pState->m_flUsedBoostTime = 0.0f;
		}
		else if ((t.m_flJumpBoostCost == 0.0f || flSinceJump >= t.m_flBoostPartialCooldown)
			&& flSinceBoost >= t.m_flBoostPartialCooldown && flUsed > 0.0f)
		{
			pState->m_flUsedBoostTime = fmaxf(flUsed - (float)(t.m_flBoostRegenRate * flDt), 0.0f);
		}
		return;
	}

	const bool bWasHeld = pState->m_bBoostHeld;
	if (!Hover_BoostInput(pState, pCmd->buttons, nPrev, false))
	{
		pState->m_bBoostHeld = false;
		if ((t.m_flJumpBoostCost == 0.0f || flSinceJump >= t.m_flBoostPartialCooldown)
			&& flSinceBoost >= t.m_flBoostPartialCooldown && flUsed > 0.0f)
		{
			pState->m_flUsedBoostTime = fmaxf(flUsed - (float)(t.m_flBoostRegenRate * flDt), 0.0f);
		}
		return;
	}

	pState->m_bBoosting = true;
	if (!bWasHeld)
	{
		pState->m_flBoostStartUsed = flUsed;
		pState->m_bBoostHeld = true;
		if ((flNow - pState->m_flLastBoostEffectTime) > 1.0f)
		{
			pState->m_flLastBoostEffectTime = flNow;
			HoverFx_BoostBurst(pVehicle, pPlayer, pState);
		}
		HoverFx_Sound(pVehicle, pPlayer, pState, HOVER_SOUND_BOOST);
	}
	const float flNewUsed = fminf(flUsed + flDt, t.m_flTotalBoostTime);
	pState->m_flUsedBoostTime = flNewUsed;
	pState->m_flLastBoostTime = flNow;

	const Vector3D dir = Hover_BoostDirection(pState, pCmd, viewBasis, yawBasis, vel, true);
	const float flOldZ = vel.z;
	const float flAlong = (float)((float)(dir.x * vel.x) + (float)(dir.y * vel.y)) + (float)(vel.z * dir.z);
	const float flAdd = fmaxf(flAlong + t.m_flBoostMin, t.m_flBoostMin) - flAlong;
	float flScale = 1.0f;
	if (hover_vehicle_boost_speed_decay_with_pitch.GetBool() && fabsf(pState->m_vecSmoothTilt.x) > 10.0f)
	{
		const float flPitch = Hover_Clamp(pState->m_vecSmoothTilt.x / -90.0f, 0.0f, 1.0f);
		flScale = Hover_Clamp(expf(flPitch * -1.73287f), 0.0f, 1.0f);
	}
	const float flSpeed = fminf(flAdd, t.m_flBoostMax) * flScale;
	const float flRamp = (float)(Hover_Clamp(fminf(flNewUsed - pState->m_flBoostStartUsed, 1.0f), 0.0f, 1.0f) * 0.2f) + 0.8f;
	vel.x = (float)(flSpeed * dir.x) * flRamp;
	vel.y = (float)(flSpeed * dir.y) * flRamp;
	vel.z = (float)(flSpeed * dir.z) * flRamp;

	const float flMaxVert = hover_vehicle_boost_max_vert_speed.GetFloat();
	if (flMaxVert > 0.0f && (flNow - pState->m_flJumpPadUseTime) > hover_vehicle_boost_vert_jump_pad_delay.GetFloat())
		vel.z = fminf(fmaxf(flOldZ, flMaxVert * -1.0f), flMaxVert);
	else
		vel.z = flOldZ;
}

//-----------------------------------------------------------------------------
// Playlist-driven setup. Defaults are the S30 Trident tunings (the rework); a playlist
// can switch back to the old ones with hovervehicle_rework_enabled 0.
//-----------------------------------------------------------------------------
static bool Hover_PlBool(const char* pszVar, bool bDefault)
{
	const char* const psz = Playlists_GetCurrentVar(pszVar);
	if (!psz || !psz[0])
		return bDefault;
	if (V_stricmp(psz, "true") == 0)
		return true;
	if (V_stricmp(psz, "false") == 0)
		return false;
	return atoi(psz) != 0;
}

static int Hover_PlInt(const char* pszVar, int nDefault)
{
	const char* const psz = Playlists_GetCurrentVar(pszVar);
	return (psz && psz[0]) ? atoi(psz) : nDefault;
}

static float Hover_PlFloat(const char* pszVar, float flDefault)
{
	const char* const psz = Playlists_GetCurrentVar(pszVar);
	if (!psz || !psz[0])
		return flDefault;
	const float fl = static_cast<float>(atof(psz));
	return IsFinite(fl) ? fl : flDefault;
}

static bool Hover_Rework(void)
{
	return Hover_PlBool("hovervehicle_rework_enabled", true);
}

static float Hover_TridentFloat(const char* pszKey, float flRework, float flOld)
{
	char szVar[96];
	V_snprintf(szVar, sizeof(szVar), "hoverveh_trident_%s", pszKey);
	return Hover_PlFloat(szVar, Hover_Rework() ? flRework : flOld);
}

// Shared tunings are replicated convars; the client derives the same values from the
// same playlist keys.
static void Hover_SetSharedConVars(void)
{
	const bool bRework = Hover_Rework();

	hover_vehicle_yaw_spring_enabled.SetValue(Hover_PlBool("hoverveh_camera_yaw_spring_enabled", !bRework) ? 1 : 0);
	hover_vehicle_yaw_nospring_smoothtime.SetValue(Hover_PlFloat("hoverveh_camera_yaw_nospring_smoothtime", bRework ? 0.15f : 0.3f));
	hover_vehicle_yaw_nospring_smoothtime_boosting.SetValue(Hover_PlFloat("hoverveh_camera_yaw_nospring_smoothtime_boosting", 0.5f));

	hover_vehicle_boost_on_hold.SetValue(Hover_PlBool("hoverveh_boost_on_hold", bRework) ? 1 : 0);
	hover_vehicle_boost_style.SetValue(Hover_PlInt("hover_vehicle_boost_style", 0));
	hover_vehicle_air_brake_style.SetValue(Hover_PlInt("hoverveh_air_brake_style", bRework ? 1 : 0));
	hover_vehicle_health_start_on.SetValue(Hover_PlBool("hoverveh_health_start_on", bRework) ? 1 : 0);
	hover_vehicle_eject_enabled.SetValue(Hover_PlBool("hoverveh_eject_enabled", false) ? 1 : 0);
	hover_vehicle_reset_camera_while_embarking.SetValue(Hover_PlBool("hover_vehicle_reset_camera_while_embarking", bRework) ? 1 : 0);
	hover_vehicle_full_recharge_on_zero_boost.SetValue(0);

	// The client reads the glide settings from the playlist only under the rework.
	int nGlideType = 3;
	float flGlideDebounce = 1.0f;
	float flGlideThrustSpeed = 8.0f;
	float flGlideDescentSpeed = 240.0f;
	bool bGlideWhenAscending = true;
	float flGlideMaxThrust = 0.9f;
	float flGlideMinThrust = 0.4f;
	float flGlideToMinThrust = 2.5f;
	float flGlideAirAccel = 250.0f;
	float flGlideTightnessUp = 0.1f;
	float flGlideTightnessDown = 0.25f;
	float flGlideMaxDuration = 5.0f;
	if (bRework)
	{
		nGlideType = Hover_PlInt("hover_vehicle_glide_type", nGlideType);
		flGlideDebounce = Hover_PlFloat("hover_vehicle_glide_debounce", flGlideDebounce);
		flGlideThrustSpeed = Hover_PlFloat("hover_vehicle_glide_thrust_speed", flGlideThrustSpeed);
		flGlideDescentSpeed = Hover_PlFloat("hover_vehicle_glide_descent_speed", flGlideDescentSpeed);
		bGlideWhenAscending = Hover_PlBool("hover_vehicle_glide_when_ascending", bGlideWhenAscending);
		flGlideMaxThrust = Hover_PlFloat("hover_vehicle_glide_max_thrust", flGlideMaxThrust);
		flGlideMinThrust = Hover_PlFloat("hover_vehicle_glide_min_thrust", flGlideMinThrust);
		flGlideToMinThrust = Hover_PlFloat("hover_vehicle_glide_to_min_thrust_duration", flGlideToMinThrust);
		flGlideAirAccel = Hover_PlFloat("hover_vehicle_glide_air_accel", flGlideAirAccel);
		flGlideTightnessUp = Hover_PlFloat("hover_vehicle_glide_tightness_up", flGlideTightnessUp);
		flGlideTightnessDown = Hover_PlFloat("hover_vehicle_glide_tightness_down", flGlideTightnessDown);
		// The client reads this key for the max duration as well.
		flGlideMaxDuration = Hover_PlFloat("hover_vehicle_hold_to_glide", flGlideMaxDuration);
	}
	hover_vehicle_glide_type.SetValue(nGlideType);
	hover_vehicle_glide_debounce.SetValue(flGlideDebounce);
	hover_vehicle_glide_thrust_speed.SetValue(flGlideThrustSpeed);
	hover_vehicle_glide_descent_speed.SetValue(flGlideDescentSpeed);
	hover_vehicle_glide_when_ascending.SetValue(bGlideWhenAscending ? 1 : 0);
	hover_vehicle_glide_max_thrust.SetValue(flGlideMaxThrust);
	hover_vehicle_glide_min_thrust.SetValue(flGlideMinThrust);
	hover_vehicle_glide_to_min_thrust_duration.SetValue(flGlideToMinThrust);
	hover_vehicle_glide_air_accel.SetValue(flGlideAirAccel);
	hover_vehicle_glide_tightness_up.SetValue(flGlideTightnessUp);
	hover_vehicle_glide_tightness_down.SetValue(flGlideTightnessDown);
	hover_vehicle_glide_max_duration.SetValue(flGlideMaxDuration);

	hover_vehicle_hover_height.SetValue(Hover_PlFloat("hover_vehicle_hover_height", 38.0f));
}

// ImpactEffectTableNames; the client looks the scrape table up when the car grinds a
// surface and cannot add it to the server-owned table itself.
static void** s_ppImpactEffectTableNames = nullptr;

static void Hover_PrecacheScrapeTable(void)
{
	void* const pTable = s_ppImpactEffectTableNames ? *s_ppImpactEffectTableNames : nullptr;
	if (!pTable)
	{
		Warning(eDLL_T::SERVER, "[HOVER] ImpactEffectTableNames unresolved -- hover_vehicle_scrape not precached\n");
		return;
	}
	using AddString_t = int(__fastcall*)(void* pTable, bool bIsServer, const char* pszValue, int nLength, const void* pUserData);
	AddString_t* const pVtbl = *reinterpret_cast<AddString_t**>(pTable);
	pVtbl[8](pTable, true, "hover_vehicle_scrape", -1, nullptr);
}

static bool s_bLevelSetupDone = false;
static constexpr int kHoverDamageLogBudget = 64;
static int s_nDamageLogs = 0;

void HoverVehicle_LevelShutdown(void)
{
	s_bLevelSetupDone = false;
	s_nDamageLogs = 0;
	HoverPhysics_LevelShutdown();
	HoverFx_LevelShutdown();
	s_nPendingExits = 0;
	memset(s_flSeatLeftTime, 0, sizeof(s_flSeatLeftTime));
	for (std::atomic<int>& act : s_seatActivity)
		act.store(0, std::memory_order_relaxed);
}

// Rows of the game-rules collision matrix: row = trace group, bit = entity group.
// The dedi has 22 groups; row 22 is the object's alignment padding and the last
// dword it owns, the next global follows right after it.
static constexpr ptrdiff_t kColRulesRowsDisp = 0x804C;
static constexpr int kColRulesRows = 23;
static_assert(HOVER_VEHICLE_COLLISION_GROUP < kColRulesRows, "hover group needs a row inside the matrix");
// Retail hover-vehicle rules in dedi indices: everything but DEBRIS (1), DEBRIS_TRIGGER (2),
// group 4, the no-collide group (21) and the groups the dedi lacks; also itself.
static constexpr uint32_t kHoverCollidesWith = 0x001FFFE9u | (1u << HOVER_VEHICLE_COLLISION_GROUP);
static uint8_t** s_ppColRules = nullptr;

static void Hover_EnsureCollisionRules(void)
{
	uint8_t* const pRules = s_ppColRules ? *s_ppColRules : nullptr;
	if (!pRules)
		return;
	uint32_t* const pRows = reinterpret_cast<uint32_t*>(pRules + kColRulesRowsDisp);
	if (pRows[HOVER_VEHICLE_COLLISION_GROUP] == kHoverCollidesWith)
		return;
	const uint32_t bit = 1u << HOVER_VEHICLE_COLLISION_GROUP;
	for (int g = 0; g < kColRulesRows; ++g)
	{
		if (g == HOVER_VEHICLE_COLLISION_GROUP)
			pRows[g] = kHoverCollidesWith;
		else if ((kHoverCollidesWith >> g) & 1u)
			pRows[g] |= bit;
		else
			pRows[g] &= ~bit;
	}
	DevMsg(eDLL_T::SERVER, "[HOVER] collision group %d added to the rules matrix (0x%08X)\n",
		HOVER_VEHICLE_COLLISION_GROUP, kHoverCollidesWith);
}

static void Hover_LevelSetup(void)
{
	if (s_bLevelSetupDone)
		return;
	s_bLevelSetupDone = true;
	Hover_EnsureCollisionRules();
	Hover_SetSharedConVars();
	Hover_PrecacheScrapeTable();
}

static void Hover_ApplyTunings(void* pVehicle, HoverVehicleState* pState)
{
	if (pState->m_bTuned)
		return;
	pState->m_bTuned = true;
	Hover_LevelSetup();

	const bool bRework = Hover_Rework();
	HoverVehicleTuning& t = pState->m_tuning;
	// The client takes the forward accel default from the forward max speed.
	t.m_flMaxSpeed = Hover_TridentFloat("maxspeed_forward", 800.0f, 1000.0f);
	t.m_vecAccel = Vector3D(Hover_TridentFloat("accel_strafe", 1000.0f, 750.0f),
		Hover_TridentFloat("accel_forward", t.m_flMaxSpeed, t.m_flMaxSpeed),
		Hover_TridentFloat("accel_Reverse", 750.0f, 750.0f));
	t.m_vecDecel = Vector3D(Hover_TridentFloat("decel_strafe", 750.0f, 550.0f),
		Hover_TridentFloat("decel_forward", 750.0f, 550.0f),
		Hover_TridentFloat("decel_Reverse", 750.0f, 500.0f));
	t.m_flDecelPowerBrake = Hover_TridentFloat("decel_powerbrake", 1000.0f, 1000.0f);
	t.m_flAirAccel = Hover_TridentFloat("acceleration_air", 500.0f, 250.0f);

	t.m_flBoostMin = Hover_TridentFloat("boost_min_speed", 1000.0f, 2000.0f);
	t.m_flBoostMax = Hover_TridentFloat("boost_max_speed", 1600.0f, 2000.0f);
	t.m_flBoostCooldown = Hover_TridentFloat("boost_cooldown", 10.0f, 25.0f);
	t.m_flTotalBoostTime = Hover_TridentFloat("boost_duration", 5.0f, 2.0f);
	t.m_flBoostPartialCooldown = 5.0f;
	t.m_flBoostRegenRate = bRework ? 0.5f : 0.3f;
	pState->m_flUsedBoostTime = fminf(pState->m_flUsedBoostTime, t.m_flTotalBoostTime);

	t.m_flJumpSpeed = Hover_TridentFloat("jumpspeed", 600.0f, 0.0f);
	t.m_flJumpDebounce = Hover_TridentFloat("jumpdebounce", 1.0f, 2.0f);
	t.m_flJumpBoostCost = Hover_TridentFloat("jumpboostcost", 0.0f, 1.0f);
	t.m_bJumpToExit = false;

	t.m_flStunDuration = 5.0f;
	t.m_flStunDebounce = 2.0f;
	MarkEntityEdictDirty(pVehicle);
}

// The spawn script gives every vehicle the old health; the Trident's comes from the
// playlist, so it is applied on the first sim tick after spawn.
static void Hover_ApplyHealth(void* pVehicle, HoverVehicleState* pState)
{
	if (pState->m_bHealthApplied)
		return;
	pState->m_bHealthApplied = true;
	const int nHealth = Hover_PlInt("hoverveh_trident_health", Hover_Rework() ? 800 : 500);
	if (nHealth <= 0)
		return;
	CHoverEntityAccess* const pAccess = static_cast<CHoverEntityAccess*>(reinterpret_cast<CBaseEntity*>(pVehicle));
	pAccess->m_iMaxHealth = nHealth;
	pAccess->m_iHealth = nHealth;
	MarkEntityEdictDirty(pVehicle);
}

// One line per health drop, so a shot that reaches the car is told apart from one
// that never hit it.
static void Hover_DamageProbe(void* pVehicle, HoverVehicleState* pState)
{
	CHoverEntityAccess* const pAccess = static_cast<CHoverEntityAccess*>(reinterpret_cast<CBaseEntity*>(pVehicle));
	const int nHealth = pAccess->m_iHealth;
	const int nWas = pState->m_nLastHealth;
	pState->m_nLastHealth = nHealth;
	if (s_nDamageLogs >= kHoverDamageLogBudget)
		return;
	const CCollisionProperty* const pColl = reinterpret_cast<CBaseEntity*>(pVehicle)->CollisionProp();
	if (nWas < 0)
	{
		++s_nDamageLogs;
		Msg(eDLL_T::SERVER, "[TRIDENT-DMG] %08X armed hp %d td %d life %d solid %d flags 0x%X group %d\n",
			Hover_EntityHandle(pVehicle), nHealth, pAccess->m_baseTakeDamage, reinterpret_cast<CBaseEntity*>(pVehicle)->Diag_LifeState(),
			pColl->Diag_SolidType(), pColl->Diag_SolidFlags(), pAccess->m_CollisionGroup);
		return;
	}
	if (nHealth >= nWas)
		return;
	++s_nDamageLogs;
	Msg(eDLL_T::SERVER, "[TRIDENT-DMG] %08X hit dmg %d hp %d->%d td %d life %d\n",
		Hover_EntityHandle(pVehicle), nWas - nHealth, nWas, nHealth, pAccess->m_baseTakeDamage,
		reinterpret_cast<CBaseEntity*>(pVehicle)->Diag_LifeState());
}

void HoverVehicle_Move(void* pVehicle, void* pPlayer, CUserCmd* pCmd)
{
	if (!pVehicle || !pCmd)
		return;
	if (!HoverVehicle_IsPlayerVehicle(pVehicle))
		return;

	HoverVehicleState* const pState = HoverVehicle_Ensure(pVehicle);
	if (!pState)
		return;

	Hover_CacheConVars();
	Hover_ApplyHull(pVehicle, pState);
	Hover_ApplyTunings(pVehicle, pState);
	Hover_ApplyHealth(pVehicle, pState);
	Hover_DamageProbe(pVehicle, pState);
	Hover_TickSeat0(pState);

	// Triggers are touched where the car stands before each command. A parked car only
	// looks a few times a second, enough for a lift or black hole to wake it.
	{
		const float flNow = Hover_CurTime();
		if (pPlayer || pState->m_bHoverMoving || flNow >= pState->m_flNextParkedTouch || flNow < pState->m_flNextParkedTouch - 1.0f)
		{
			pState->m_flNextParkedTouch = flNow + 0.125f;
			HoverTriggers_Touch(pVehicle, pState);
		}
	}

	if (pPlayer)
		Hover_SetU8(pPlayer, kPlayerOffVehAnalog, 0);

	const bool bEmpty = (pPlayer == nullptr);
	float flDt = bEmpty ? Hover_FrameTime() : HoverVehicle_LookupCmdFrametime(pCmd);
	if (!IsFinite(flDt) || flDt <= 0.0f)
		flDt = bEmpty ? Hover_FrameTime() : 0.015f;
	if (flDt > 0.1f)
		flDt = 0.1f;
	if (flDt <= 0.0f)
		return;

	if (!IsFinite(pCmd->forwardmove))
		pCmd->forwardmove = 0.0f;
	if (!IsFinite(pCmd->sidemove))
		pCmd->sidemove = 0.0f;
	if (!IsFinite(pCmd->viewangles.y))
		pCmd->viewangles.y = pState->m_flSmoothYaw;

	// The client keeps the last driven command's raw buttons; the player's own button
	// state is wiped by the vehicle command and cannot stand in for it.
	const int nButtons = pPlayer ? pCmd->buttons : 0;
	const int nPrev = pPlayer ? pState->m_nPrevButtons : 0;
	const int nPressed = nButtons & ~nPrev;
	pState->m_nPrevButtons = nButtons;

	if (pPlayer)
	{
		if ((nButtons & 0x30000) != 0)
			pState->m_bDriverFreelook = true;
		else if (pState->m_bDriverFreelook
			&& fabsf(Hover_AngleUnwrap(pCmd->viewangles.y) - Hover_AngleUnwrap(pState->m_flSmoothYaw)) <= 8.0f)
			pState->m_bDriverFreelook = false;

		const int nSeat0 = pState->m_seats[0].m_nState;
		const float flAct = Hover_CurTime() - pState->m_flDriverActivationTime;
		if ((nPressed & 0x80002020) != 0)
			DevMsg(eDLL_T::SERVER, "[HOVER-EXIT] cmd %d buttons 0x%X pressed 0x%X seat state %d since %.2f\n",
				pCmd->command_number, nButtons, nPressed, nSeat0, flAct);
		if ((nSeat0 == 1 && flAct >= 1.0f) || nSeat0 == 2)
		{
			const int nExitMask = pState->m_tuning.m_bJumpToExit ? 0x2002 : 0x2000;
			if ((nPressed & nExitMask) != 0 || nPressed < 0)
			{
				const int nPrevState = pState->m_seats[0].m_nState;
				const float flPrevAct = pState->m_flDriverActivationTime;
				pState->m_seats[0].m_nState = 3;
				pState->m_flDriverActivationTime = Hover_CurTime();
				if (Hover_FireDisembark(pPlayer, pVehicle))
					return;
				pState->m_seats[0].m_nState = nPrevState;
				pState->m_flDriverActivationTime = flPrevAct;
			}
		}
	}

	if (Hover_ControlsDisabled(pState))
	{
		pCmd->forwardmove = 0.0f;
		pCmd->sidemove = 0.0f;
	}

	Vector3D origin = Hover_GetOrigin(pVehicle);
	const QAngle angStart = Hover_GetAngles(pVehicle);
	Vector3D vel = Hover_GetVec(pVehicle, kVehOffVelocity);
	const Vector3D stageIn = vel;
	const int nStageGround = pState->m_nGroundEntity == -1 ? 0 : 1;
	const Vector3D stageGroundN = pState->m_vecGroundNormal;
	const float flStageGroundDist = pState->m_flGroundDist;

	// Moved by anything but this sim (spawn, script teleport): settle again from there.
	if (!pState->m_bSimOriginValid || (origin - pState->m_vecSimOrigin).LengthSqr() > 1.0f)
		pState->m_bHoverMoving = true;

	IHandleEntity* const pPass = reinterpret_cast<IHandleEntity*>(pVehicle);
	void* pGround = Hover_ResolveGround(pState->m_nGroundEntity);
	Vector3D groundN = pState->m_vecGroundNormal;
	float flGroundDist = pState->m_flGroundDist;
	if (!pGround)
	{
		trace_t tr;
		const Vector3D end(origin.x - 0.0f, origin.y - 0.0f, origin.z - 200.0f);
		Hover_TraceHull(origin, end, vec3_origin, vec3_origin, pPass, tr, HOVER_VEHICLE_TRACE_MASK, kHoverSolidCapsule);
		if (Hover_TraceHit(tr))
		{
			groundN = tr.plane.normal;
			flGroundDist = tr.fraction * 200.0f;
			pGround = tr.hit_entity;
		}
		else
		{
			groundN = vec3_origin;
			flGroundDist = 200.0f;
		}
		pState->m_flGroundDist = flGroundDist;
	}
	Vector3D groundVel = vec3_origin;
	Vector3D groundOmega = vec3_origin;
	if (pGround)
	{
		groundVel = Hover_GroundPointVelocity(pGround, origin);
		groundOmega = Hover_GroundLocalToWorld(pGround);
	}

	Vector3D rel = vel - groundVel;
	float flRelYawVel = pState->m_flSmoothYawVel - groundOmega.z;
	matrix3x4_t viewBasis;
	matrix3x4_t yawBasis;
	Hover_Rotate(pState, vel, flDt, pCmd->viewangles.y, &flRelYawVel, viewBasis, yawBasis);
	pState->m_flSmoothYawVel = groundOmega.z + flRelYawVel;

	if (Hover_IsMoving(vel, pState->m_flSmoothYawVel))
		pState->m_bHoverMoving = true;

	Hover_GravityAndHover(pVehicle, pState, flDt, rel);
	const Vector3D stageProbe = rel;
	const Vector3D stageTilt = pState->m_vecHoverTilt;

	// Lateral damping on the hover-tilted frame.
	matrix3x4_t damp;
	AngleMatrix(QAngle(pState->m_vecHoverTilt.x, angStart.y, pState->m_vecHoverTilt.z), damp);
	{
		const Vector3D colL = Hover_Col(damp, 1);
		const float flLat = (float)((float)((float)((colL.y * rel.y) + (colL.x * rel.x)) + (colL.z * rel.z)) * 0.30000001f) * flDt;
		rel.x = rel.x - (colL.x * flLat);
		rel.y = rel.y - (colL.y * flLat);
		rel.z = rel.z - (colL.z * flLat);
	}

	float flFwd = Hover_Clamp(pCmd->forwardmove, -1.0f, 1.0f);
	float flSide = Hover_Clamp(pCmd->sidemove, -1.0f, 1.0f);
	{
		const float flLen2 = (float)(flSide * flSide) + (float)(flFwd * flFwd);
		if (flLen2 > 1.0f)
		{
			const float flInv = 1.0f / sqrtf(flLen2);
			flFwd = flFwd * flInv;
			flSide = flSide * flInv;
		}
		if (pPlayer && Hover_BoostInput(pState, nButtons, nPrev, false))
		{
			const float flL = (float)(flSide * flSide) + (float)(flFwd * flFwd);
			if (flL < 0.00000011920929f)
			{
				flFwd = 1.0f;
				flSide = 0.0f;
			}
			else if (1.0f > flL)
			{
				const float flInv = 1.0f / sqrtf(flL);
				flFwd = flFwd * flInv;
				flSide = flSide * flInv;
			}
		}
		else if (pPlayer && Hover_AirBrakeHeld(pState, nButtons))
		{
			flFwd = 0.0f;
			flSide = 0.0f;
		}
	}

	// Steering projects onto the hover-tilted frame at the entity's current yaw, not the
	// smoothed yaw basis; the bank below reads the smoothed basis.
	const Vector3D relIn = rel;
	const Vector3D relOut = Hover_Steer(pVehicle, pState, flFwd, -flSide, pPlayer ? pCmd : nullptr,
		damp, rel, flGroundDist, groundN, flDt);
	vel = relOut + groundVel;

	{
		const Vector3D accel((relOut.x - relIn.x) / flDt, (relOut.y - relIn.y) / flDt, (relOut.z - relIn.z) / flDt);
		const Vector3D colF = Hover_Col(yawBasis, 0);
		const Vector3D colL = Hover_Col(yawBasis, 1);
		const float flBank = (float)((float)((float)(colL.y * accel.y) + (float)(colL.x * accel.x)) + (float)(colL.z * accel.z)) * -0.0125f;
		Vector3D wish;
		wish.x = (float)((float)((float)((float)(colF.y * accel.y) + (float)(colF.x * accel.x)) + (float)(colF.z * accel.z)) * 0.0099999998f) + 0.0f;
		wish.y = 0.0f;
		wish.z = flBank + 0.0f;
		const float flTgt = Hover_Clamp(flBank / 18.0f, -1.0f, 1.0f);
		const float flE = expf(flDt * -5.0f);
		pState->m_flBanking = (float)((float)(1.0f - flE) * flTgt) + (float)(flE * pState->m_flBanking);
		if (pPlayer)
		{
			*reinterpret_cast<float*>(static_cast<char*>(pVehicle) + kVehOffSoundCtrlValue) = fabsf(flTgt);
			Hover_SetU8(pVehicle, kVehOffSoundCtrlSet, 1);
		}
		Hover_Tilt(pVehicle, pState, wish, flDt, viewBasis, yawBasis);
	}

	const bool bWasDrivingForward = pState->m_bDrivingForward;
	pState->m_bDrivingForward = flFwd > 0.5f && !(pPlayer && Hover_AirBrakeHeld(pState, nButtons));
	if (pPlayer && pState->m_bDrivingForward && !bWasDrivingForward)
		HoverFx_Sound(pVehicle, pPlayer, pState, HOVER_SOUND_FORWARD_ACCEL_START);
	if (pPlayer && Hover_AirBrakeHeld(pState, nButtons) && (pState->m_nPrevButtons & Hover_AirBrakeMask()) == 0)
		HoverFx_Sound(pVehicle, pPlayer, pState, HOVER_SOUND_AIRBRAKE);

	{
		matrix3x4_t now;
		AngleMatrix(Hover_GetAngles(pVehicle), now);
		HoverTriggers_ApplyForces(pVehicle, pState, Hover_ResolveHandle(Hover_GetI32(pVehicle, kVehOffDriver)),
			Hover_CurTime(), origin, Hover_Col(now, 0), vel);
	}

	// A destroyed car still steers its velocity but no longer jumps, boosts or moves.
	if (reinterpret_cast<const CBaseEntity*>(pVehicle)->Diag_LifeState() != 0)
	{
		Hover_SetVec(pVehicle, kVehOffVelocity, vel);
		pState->m_nLastCmdNumber = pCmd->command_number;
		pState->m_flLastCmdFrametime = flDt;
		MarkEntityEdictDirty(pVehicle);
		return;
	}

	if (pPlayer)
	{
		if (Hover_JumpAndGlide(pVehicle, pState, pCmd, nPressed, flDt, vel))
		{
			HoverFx_BoostBurst(pVehicle, pPlayer, pState);
			HoverFx_Sound(pVehicle, pPlayer, pState, HOVER_SOUND_BOOST);
		}
		Hover_Boost(pVehicle, pState, pCmd, pPlayer, viewBasis, yawBasis, flDt, vel);
	}
	else
	{
		pState->m_bBoosting = false;
		pState->m_bBoostHeld = false;
	}

	if (pPlayer)
	{
		// Refreshed on every seventh command, staggered by the driver's entity index.
		const int nPlayerIdx = static_cast<const CHoverEntityAccess*>(reinterpret_cast<const CBaseEntity*>(pPlayer))->m_entIndex;
		if (((pCmd->command_number + nPlayerIdx) % 7) == 0)
			Hover_LookAhead(pVehicle, pState, vel, damp, flGroundDist);
		Hover_ApplyLookAhead(pState, flDt, vel);
	}
	else
		pState->m_vecLookAheadAccel = vec3_origin;

	const Vector3D stepOrg = origin;
	const Vector3D stepVel = vel;
	const float flStepYawVel = pState->m_flSmoothYawVel;
	if (pPlayer)
		DevMsg(eDLL_T::SERVER, "[HOVER-STAGE] %d dt %.5f in %.3f %.3f %.3f ge %d gn %.3f %.3f %.3f gd %.3f probe 1 %.3f %.3f %.3f"
			" steer 1 f %.3f s %.3f gd %.3f nz %.3f in %.3f %.3f %.3f out %.3f %.3f %.3f pre %.3f %.3f %.3f"
			" bf %.4f %.4f %.4f bl %.4f %.4f %.4f ang %.3f %.3f %.3f tilt %.3f %.3f fx %d la %.1f %.1f %.1f stop %d frac %.3f\n",
			pCmd->command_number, flDt, stageIn.x, stageIn.y, stageIn.z, nStageGround, stageGroundN.x, stageGroundN.y, stageGroundN.z,
			flStageGroundDist, stageProbe.x, stageProbe.y, stageProbe.z, flFwd, -flSide, flGroundDist, groundN.z,
			relIn.x, relIn.y, relIn.z, relOut.x, relOut.y, relOut.z, vel.x, vel.y, vel.z,
			damp[0][0], damp[1][0], damp[2][0], damp[0][1], damp[1][1], damp[2][1], angStart.x, angStart.y, angStart.z,
			stageTilt.x, stageTilt.z, pState->m_bJumpEffectsStarted ? 1 : 0,
			pState->m_vecLookAheadAccel.x, pState->m_vecLookAheadAccel.y, pState->m_vecLookAheadAccel.z,
			s_nLookAheadStop, s_flLookAheadFrac);
	s_nStepContacts = 0;
	s_nStepCmd = pPlayer ? pCmd->command_number : -1;
	Hover_Integrate(pVehicle, pState, angStart, Hover_Col(yawBasis, 0), origin, vel, flDt);
	if (pPlayer && (s_nStepContacts > 0 || (pCmd->command_number & 7) == 0))
	{
		const QAngle angNow = Hover_GetAngles(pVehicle);
		char szContacts[400];
		int nLen = 0;
		szContacts[0] = '\0';
		for (int i = 0; i < s_nStepContacts && i < 4; ++i)
		{
			const HoverContact& c = s_stepContacts[i];
			const int nWrote = snprintf(szContacts + nLen, sizeof(szContacts) - nLen, " [d %.2f n %.3f %.3f %.3f p %.1f %.1f %.1f]",
				c.depth, c.normal.x, c.normal.y, c.normal.z, c.pos.x, c.pos.y, c.pos.z);
			if (nWrote <= 0 || nWrote >= static_cast<int>(sizeof(szContacts)) - nLen)
				break;
			nLen += nWrote;
		}
		DevMsg(eDLL_T::SERVER, "[HOVER-STEP] %d dt %.4f pre org %.2f %.2f %.2f ang %.2f %.2f %.2f vel %.1f %.1f %.1f yaw %.1f"
			" post org %.2f %.2f %.2f ang %.2f %.2f %.2f vel %.1f %.1f %.1f yaw %.1f contacts %d%s\n",
			pCmd->command_number, flDt, stepOrg.x, stepOrg.y, stepOrg.z, angStart.x, angStart.y, angStart.z,
			stepVel.x, stepVel.y, stepVel.z, flStepYawVel,
			origin.x, origin.y, origin.z, angNow.x, angNow.y, angNow.z, vel.x, vel.y, vel.z,
			pState->m_flSmoothYawVel, s_nStepContacts, szContacts);
	}
	Hover_CollidePlayers(pVehicle, pState, vel);

	if (pPlayer)
	{
		static float s_flNextDriveLog = 0.0f;
		if (Hover_CurTime() >= s_flNextDriveLog)
		{
			s_flNextDriveLog = Hover_CurTime() + 1.0f;
			const Vector3D& la = pState->m_vecLookAheadAccel;
			const float* const off = pState->m_flHoverOffsetPrev;
			DevMsg(eDLL_T::SERVER, "[HOVER] drive cmd %d view yaw %.1f car yaw %.1f yaw vel %.1f speed %.0f vz %.0f ground %.1f lookahead %.0f %.0f %.0f z %.2f offsets %.2f %.2f %.2f %.2f dt %.4f\n",
				pCmd->command_number, pCmd->viewangles.y, Hover_GetAngles(pVehicle).y, pState->m_flSmoothYawVel, vel.Length2D(), vel.z,
				pState->m_flGroundDist, la.x, la.y, la.z, origin.z, off[0], off[1], off[2], off[3], flDt);
		}
		// One command in eight, to line up against the client's prediction error lines.
		if ((pCmd->command_number & 7) == 0)
		{
			const QAngle ang = Hover_GetAngles(pVehicle);
			const float* const off = pState->m_flHoverOffsetPrev;
			DevMsg(eDLL_T::SERVER, "[HOVER-CMD] %d org %.2f %.2f %.2f ang %.2f %.2f %.2f vel %.1f %.1f %.1f off %.2f %.2f %.2f %.2f tilt %.2f %.2f\n",
				pCmd->command_number, origin.x, origin.y, origin.z, ang.x, ang.y, ang.z, vel.x, vel.y, vel.z,
				off[0], off[1], off[2], off[3], pState->m_vecHoverTilt.x, pState->m_vecHoverTilt.z);
		}
	}

	if (pState->m_bBoosting || vel.z > 0.0f)
	{
		pState->m_nGroundEntity = -1;
		pState->m_vecGroundNormal = vec3_origin;
	}
	else
	{
		trace_t tr;
		const float flLen = (float)(Hover_HoverHeight(pVehicle) + 0.0f) + 1.0f;
		const Vector3D end(origin.x - 0.0f, origin.y - 0.0f, origin.z - flLen);
		Hover_TraceHull(origin, end, vec3_origin, vec3_origin, pPass, tr, HOVER_VEHICLE_TRACE_MASK, kHoverSolidCapsule);
		if (Hover_TraceHit(tr))
		{
			pState->m_nGroundEntity = tr.hit_entity ? Hover_EntityHandle(tr.hit_entity) : -1;
			pState->m_vecGroundNormal = tr.plane.normal;
			pState->m_flGroundDist = tr.fraction * flLen;
		}
		else
		{
			pState->m_nGroundEntity = -1;
			pState->m_vecGroundNormal = vec3_origin;
		}
	}

	bool bOn = false;
	const float flHoverH = Hover_HoverHeight(pVehicle);
	for (int i = 0; i < 4; ++i)
	{
		if (flHoverH > pState->m_flHoverOffsetPrev[i])
			bOn = true;
	}
	if (bOn != pState->m_bOnGround)
	{
		pState->m_flAirStartTime = bOn ? -1000.0f : Hover_CurTime();
		pState->m_bOnGround = bOn;
	}

	Hover_UpdateAnim(pVehicle, pState, pPlayer ? pCmd : nullptr, vel, flDt);

	Hover_SetVelocity(pVehicle, vel);
	Hover_SetVec(pVehicle, kVehOffVelocity, vel);
	Hover_SetU8(pVehicle, kVehOffActivated, 1);

	// The client only runs the vehicle's think (camera FOV, engine sound, scrape, effects)
	// while this is clear. An empty car that has come to rest counts as parked even while
	// its hover sim stays awake, as it does with a corner probe over a ledge.
	if (pPlayer || Hover_IsMoving(vel, pState->m_flSmoothYawVel))
		pState->m_nStillTicks = 0;
	else if (pState->m_nStillTicks < kHoverParkStillTicks)
		++pState->m_nStillTicks;
	const bool bParked = !pPlayer && (!pState->m_bHoverMoving || pState->m_nStillTicks >= kHoverParkStillTicks);
	if (bParked && !pState->m_bParked)
		pState->m_flFrictionLastTime = 0.0f;
	pState->m_bParked = bParked;

	// The smoothed yaw is read back from the body, like the car's angles.
	pState->m_flSmoothYaw = Hover_GetAngles(pVehicle).y;

	pState->m_nLastCmdNumber = pCmd->command_number;
	pState->m_flLastCmdFrametime = flDt;

	HoverVehicle_QuantizeRestore(pVehicle, pState);
	pState->m_vecSimOrigin = Hover_GetOrigin(pVehicle);
	pState->m_bSimOriginValid = true;
	Hover_WeldOccupants(pVehicle, pState, pState->m_vecSimOrigin);
	MarkEntityEdictDirty(pVehicle);
	if (pPlayer)
		MarkEntityEdictDirty(pPlayer);
}

static void Hover_RunPendingExits(void);

void HoverVehicle_ThinkEmptyCars(void)
{
	Hover_EnsureCollisionRules();
	Hover_RunPendingExits();

	SDKEntityHandle parked[64];
	int nParked = 0;
	s_hoverMap.ForEach([&](SDKEntityHandle h, const HoverVehicleState&) -> bool
	{
		if (nParked < 64)
			parked[nParked++] = h;
		return true;
	});

	for (int i = 0; i < nParked; ++i)
	{
		void* const pVeh = SDKEntityState_Resolve(parked[i], ESide::Server);
		if (!pVeh || !HoverVehicle_IsHover(pVeh))
			continue;
		if (Hover_ResolveHandle(Hover_GetI32(pVeh, kVehOffDriver)))
			continue;

		alignas(CUserCmd) unsigned char cmdBuf[sizeof(CUserCmd)];
		memset(cmdBuf, 0, sizeof(cmdBuf));
		CUserCmd* const pCmd = reinterpret_cast<CUserCmd*>(cmdBuf);
		pCmd->frametime = Hover_FrameTime();
		HoverVehicle_Move(pVeh, nullptr, pCmd);
	}
}

static void __fastcall Hook_Vehicle_ProcessUserCommand(void* pVehicle, unsigned int* pPlayerHandle, CUserCmd* pCmd)
{
	if (!pVehicle || !pPlayerHandle || !pCmd)
	{
		if (v_Vehicle_ProcessUserCommand)
			v_Vehicle_ProcessUserCommand(pVehicle, pPlayerHandle, pCmd);
		return;
	}

	if (!Hover_GetU8(pVehicle, kVehOffActivated))
	{
		if (v_Vehicle_ProcessUserCommand)
			v_Vehicle_ProcessUserCommand(pVehicle, pPlayerHandle, pCmd);
		return;
	}

	const int nType = Hover_GetI32(pVehicle, kVehOffType);
	if (nType == 1 || nType == 2)
	{
		v_Vehicle_ProcessUserCommand(pVehicle, pPlayerHandle, pCmd);
		return;
	}
	if (nType != HOVER_VEHICLE_TYPE)
	{
		if (v_Vehicle_ProcessUserCommand)
			v_Vehicle_ProcessUserCommand(pVehicle, pPlayerHandle, pCmd);
		return;
	}

	void* const pPlayer = Hover_ResolveHandle(static_cast<int32_t>(*pPlayerHandle));
	void* const pDriver = Hover_ResolveHandle(Hover_GetI32(pVehicle, kVehOffDriver));
	if (pPlayer && pDriver && pPlayer != pDriver)
	{
		HoverVehicle_ScrubCmd(pCmd, true);
		return;
	}

	HoverVehicle_Move(pVehicle, pPlayer, pCmd);
	HoverVehicle_ScrubCmd(pCmd, false);
}

//-----------------------------------------------------------------------------
static void* Hover_ScriptThis(HSQUIRRELVM v)
{
	void* pEnt = ServerScript_EntityPtrFromStackIdx(v, 1);
	if (!pEnt && v_sq_getentity)
		v_sq_getentity(v, reinterpret_cast<SQEntity*>(&pEnt));
	return pEnt;
}

static void Hover_WarnBad(const char* pszWhat)
{
	Warning(eDLL_T::SERVER, "[HOVER] %s -- rejected\n", pszWhat);
}

static SQRESULT Script_IsPlayerVehicle(HSQUIRRELVM v)
{
	sq_pushbool(v, HoverVehicle_IsPlayerVehicle(Hover_ScriptThis(v)));
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT Script_IsHoverVehicle(HSQUIRRELVM v)
{
	sq_pushbool(v, HoverVehicle_IsHover(Hover_ScriptThis(v)));
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT Script_HoverVehicle_GetOccupantForSeat(HSQUIRRELVM v)
{
	void* const pEnt = Hover_ScriptThis(v);
	if (!HoverVehicle_IsPlayerVehicle(pEnt))
	{
		Hover_WarnBad("GetOccupantForSeat entity");
		sq_pushnull(v);
		SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
	}
	SQInteger nSeat = -1;
	sq_getinteger(v, 2, &nSeat);
	if (nSeat < 0 || nSeat >= HOVER_VEHICLE_SEAT_COUNT)
	{
		Hover_WarnBad("GetOccupantForSeat seat");
		sq_pushnull(v);
		SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
	}
	const HoverVehicleState* const pState = HoverVehicle_Get(pEnt);
	void* const pOcc = pState ? Hover_ResolveHandle(pState->m_seats[nSeat].m_nPlayer) : nullptr;
	if (pOcc && v_CSquirrelVM_PushEntity_Server)
		v_CSquirrelVM_PushEntity_Server(v, pOcc);
	else
		sq_pushnull(v);
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

// Seats the player and returns the seat, or -1. The driver also gets the vehicle camera.
static int Hover_AddPlayer(void* pEnt, void* pPlayer, bool bPreferDriver)
{
	const int32_t nCurVeh = HoverVehicle_PlayerVehicleHandle(pPlayer);
	if (nCurVeh != -1 && Hover_ResolveHandle(nCurVeh))
	{
		Hover_WarnBad("AddPlayerImmediate player already seated");
		return -1;
	}
	if (Hover_GetI32(pPlayer, kPlayerOffVehicleDriven) != -1)
		Hover_SetI32(pPlayer, kPlayerOffVehicleDriven, -1);

	HoverVehicleState* const pState = HoverVehicle_Ensure(pEnt);
	if (!pState)
		return -1;

	// A player who disconnected while seated leaves a handle that no longer resolves.
	for (int i = 0; i < HOVER_VEHICLE_SEAT_COUNT; ++i)
	{
		if (pState->m_seats[i].m_nPlayer == -1 || Hover_ResolveHandle(pState->m_seats[i].m_nPlayer))
			continue;
		pState->m_seats[i].m_nPlayer = -1;
		pState->m_seats[i].m_nState = 0;
		pState->m_nVehiclePlayers[i] = -1;
		Hover_SetI32(pEnt, kVehOffPlayers + i * 4, -1);
		if (i == 0)
			Hover_SetI32(pEnt, kVehOffDriver, -1);
	}

	int nSeat = -1;
	if (bPreferDriver && pState->m_seats[0].m_nPlayer == -1)
		nSeat = 0;
	else
	{
		for (int i = (bPreferDriver ? 0 : 1); i < HOVER_VEHICLE_SEAT_COUNT; ++i)
		{
			if (pState->m_seats[i].m_nPlayer == -1)
			{
				nSeat = i;
				break;
			}
		}
	}
	if (nSeat < 0)
	{
		Hover_WarnBad("AddPlayerImmediate full");
		return -1;
	}

	const int32_t nPlayerH = Hover_EntityHandle(pPlayer);
	const int32_t nVehH = Hover_EntityHandle(pEnt);
	pState->m_seats[nSeat].m_nPlayer = nPlayerH;
	pState->m_seats[nSeat].m_nState = 1;
	pState->m_nVehiclePlayers[nSeat] = nPlayerH;
	if (nSeat == 0)
	{
		Hover_SetI32(pEnt, kVehOffDriver, nPlayerH);
		pState->m_bParked = false;
		pState->m_nStillTicks = 0;
		pState->m_flDriverActivationTime = Hover_CurTime();
		pState->m_nPrevButtons = 0;
		Hover_SetI32(pPlayer, kPlayerOffVehicleDriven, nVehH);
		s_passengerMap.Erase(pPlayer);
	}
	else
	{
		HoverPassenger& pass = s_passengerMap[pPlayer];
		pass.m_nVehicle = nVehH;
		pass.m_flMountTime = Hover_CurTime();
		pass.m_bExiting = false;
	}
	Hover_SetI32(pEnt, kVehOffPlayers + nSeat * 4, nPlayerH);
	int nCount = 0;
	for (int i = 0; i < HOVER_VEHICLE_SEAT_COUNT; ++i)
	{
		if (pState->m_seats[i].m_nPlayer != -1)
			++nCount;
	}
	Hover_SetI32(pEnt, kVehOffPlayerCount, nCount);
	Hover_SetU8(pEnt, kVehOffActivated, 1);
	HoverVehicle_SetType(pEnt, HOVER_VEHICLE_TYPE);
	Hover_SeatOccupant(pEnt, pPlayer, nSeat, Hover_GetOrigin(pEnt));
	Hover_UpdateSeatActivity(pEnt, pState, nSeat, pPlayer);
	if (nSeat == 0)
		TrackEntity_SetHoverDriverCamera(pPlayer, pEnt);
	MarkEntityEdictDirty(pEnt);
	MarkEntityEdictDirty(pPlayer);
	return nSeat;
}

static void Hover_RemovePlayer(void* pEnt, void* pPlayer)
{
	TrackEntity_ClearHoverDriverCamera(pPlayer, pEnt);

	HoverVehicleState* const pState = HoverVehicle_Get(pEnt);
	if (!pState)
		return;

	const int32_t nPlayerH = Hover_EntityHandle(pPlayer);
	for (int i = 0; i < HOVER_VEHICLE_SEAT_COUNT; ++i)
	{
		if (pState->m_seats[i].m_nPlayer == nPlayerH)
		{
			pState->m_seats[i].m_nPlayer = -1;
			pState->m_seats[i].m_nState = 0;
			pState->m_nVehiclePlayers[i] = -1;
			Hover_SetI32(pEnt, kVehOffPlayers + i * 4, -1);
		}
	}
	if (Hover_GetI32(pEnt, kVehOffDriver) == nPlayerH)
	{
		Hover_SetI32(pEnt, kVehOffDriver, -1);
		pState->m_flDriverDeactivationTime = Hover_CurTime();
	}
	int nCount = 0;
	for (int i = 0; i < HOVER_VEHICLE_SEAT_COUNT; ++i)
	{
		if (pState->m_seats[i].m_nPlayer != -1)
			++nCount;
	}
	Hover_SetI32(pEnt, kVehOffPlayerCount, nCount);
	if (Hover_GetI32(pPlayer, kPlayerOffVehicleDriven) == Hover_EntityHandle(pEnt))
		Hover_SetI32(pPlayer, kPlayerOffVehicleDriven, -1);
	s_passengerMap.Erase(pPlayer);
	Hover_ClearSeatActivity(pPlayer);
	Hover_SetParent(pPlayer, nullptr);
	MarkEntityEdictDirty(pEnt);
	MarkEntityEdictDirty(pPlayer);
}

static int Hover_SeatOf(const void* pEnt, const void* pPlayer)
{
	const HoverVehicleState* const pState = HoverVehicle_Get(pEnt);
	if (!pState)
		return -1;
	const int32_t nPlayerH = Hover_EntityHandle(pPlayer);
	for (int i = 0; i < HOVER_VEHICLE_SEAT_COUNT; ++i)
	{
		if (pState->m_seats[i].m_nPlayer == nPlayerH)
			return i;
	}
	return -1;
}

// Leave on the seat's side (the right-hand passenger to the right, everyone else to the
// left), carrying the car's velocity.
static void Hover_FinishDisembark(void* pPlayer, void* pVehicle)
{
	const int nSeat = Hover_SeatOf(pVehicle, pPlayer);
	if (nSeat < 0)
		return;

	matrix3x4_t m;
	Hover_EntityMatrix(pVehicle, m);
	const Vector3D left = Hover_Col(m, 1);
	const float flSide = (nSeat == HOVER_VEHICLE_SEAT_PASSENGER_RIGHT) ? -1.0f : 1.0f;
	const Vector3D origin = Hover_GetOrigin(pVehicle);
	const Vector3D exitPos = origin + left * (flSide * 110.0f) + Vector3D(0.0f, 0.0f, 24.0f);
	const Vector3D safeStart = origin + Vector3D(0.0f, 0.0f, 48.0f);
	const Vector3D vel = Hover_GetVec(pVehicle, kVehOffVelocity);

	Hover_RemovePlayer(pVehicle, pPlayer);
	Hover_SetOrigin(pPlayer, exitPos);
	ServerNatives_PutEntityInSafeSpot(reinterpret_cast<CBaseEntity*>(pPlayer), nullptr, nullptr, &safeStart.x, &exitPos.x);
	Hover_SetVelocity(pPlayer, vel);
	Hover_SetF32(pPlayer, kPlayerOffLastUseTime, Hover_CurTime());
	s_flSeatLeftTime[Hover_PlayerSlot(pPlayer)] = Hover_CurTime();

	Hover_FireCallback("CodeCallback_DisembarkVehicleFinished", pPlayer, pVehicle);
}

static void Hover_RunPendingExits(void)
{
	const int nCount = s_nPendingExits;
	s_nPendingExits = 0;
	for (int i = 0; i < nCount; ++i)
	{
		void* const pPlayer = SDKEntityState_Resolve(s_pendingExits[i].m_player, ESide::Server);
		void* const pVehicle = SDKEntityState_Resolve(s_pendingExits[i].m_vehicle, ESide::Server);
		if (pPlayer && pVehicle && HoverVehicle_IsHover(pVehicle))
			Hover_FinishDisembark(pPlayer, pVehicle);
	}
}

static SQRESULT Script_HoverVehicle_AddPlayerImmediate(HSQUIRRELVM v)
{
	void* const pEnt = Hover_ScriptThis(v);
	if (!HoverVehicle_IsPlayerVehicle(pEnt))
	{
		Hover_WarnBad("AddPlayerImmediate entity");
		SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
	}
	void* pPlayer = ServerScript_EntityPtrFromStackIdx(v, 2);
	if (!pPlayer || !ServerScript_EntityIsPlayer(pPlayer))
	{
		Hover_WarnBad("AddPlayerImmediate player");
		SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
	}
	SQBool bPreferDriver = SQTrue;
	sq_getbool(v, 3, &bPreferDriver);
	Hover_AddPlayer(pEnt, pPlayer, bPreferDriver != SQFalse);
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT Script_HoverVehicle_RemovePlayerImmediate(HSQUIRRELVM v)
{
	void* const pEnt = Hover_ScriptThis(v);
	if (!HoverVehicle_IsPlayerVehicle(pEnt))
	{
		Hover_WarnBad("RemovePlayerImmediate entity");
		SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
	}
	void* pPlayer = ServerScript_EntityPtrFromStackIdx(v, 2);
	if (!pPlayer || !ServerScript_EntityIsPlayer(pPlayer))
	{
		Hover_WarnBad("RemovePlayerImmediate player");
		SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
	}
	Hover_RemovePlayer(pEnt, pPlayer);
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT Script_HoverVehicle_SetAbilityAttachmentEntity(HSQUIRRELVM v)
{
	void* const pEnt = Hover_ScriptThis(v);
	if (!HoverVehicle_IsPlayerVehicle(pEnt))
	{
		Hover_WarnBad("SetAbilityAttachmentEntity");
		SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
	}
	SQInteger nSlot = -1;
	sq_getinteger(v, 2, &nSlot);
	if (nSlot < 0 || nSlot >= HOVER_VEHICLE_ABILITY_SLOTS)
	{
		Hover_WarnBad("SetAbilityAttachmentEntity slot");
		SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
	}
	HoverVehicleState* const pState = HoverVehicle_Ensure(pEnt);
	if (!pState)
		SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
	void* const pAtt = ServerScript_EntityPtrFromStackIdx(v, 3);
	pState->m_nAbilityEnts[nSlot] = pAtt ? Hover_EntityHandle(pAtt) : -1;
	MarkEntityEdictDirty(pEnt);
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT Script_HoverVehicle_GetAbilityAttachmentEntity(HSQUIRRELVM v)
{
	void* const pEnt = Hover_ScriptThis(v);
	if (!HoverVehicle_IsPlayerVehicle(pEnt))
	{
		Hover_WarnBad("GetAbilityAttachmentEntity");
		sq_pushnull(v);
		SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
	}
	SQInteger nSlot = -1;
	sq_getinteger(v, 2, &nSlot);
	if (nSlot < 0 || nSlot >= HOVER_VEHICLE_ABILITY_SLOTS)
	{
		Hover_WarnBad("GetAbilityAttachmentEntity slot");
		sq_pushnull(v);
		SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
	}
	const HoverVehicleState* const pState = HoverVehicle_Get(pEnt);
	void* const pAtt = pState ? Hover_ResolveHandle(pState->m_nAbilityEnts[nSlot]) : nullptr;
	if (pAtt && v_CSquirrelVM_PushEntity_Server)
		v_CSquirrelVM_PushEntity_Server(v, pAtt);
	else
		sq_pushnull(v);
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT Script_HoverVehicle_SeatAddEmbarkAnim(HSQUIRRELVM v)
{
	void* const pEnt = Hover_ScriptThis(v);
	if (!HoverVehicle_IsPlayerVehicle(pEnt))
	{
		Hover_WarnBad("SeatAddEmbarkAnim");
		SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
	}
	SQInteger nSeat = -1;
	sq_getinteger(v, 2, &nSeat);
	if (nSeat < 0 || nSeat >= HOVER_VEHICLE_SEAT_COUNT)
	{
		Hover_WarnBad("SeatAddEmbarkAnim seat");
		SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
	}
	const SQChar* psz1p = nullptr;
	const SQChar* psz3p = nullptr;
	sq_getstring(v, 4, &psz1p);
	sq_getstring(v, 5, &psz3p);
	HoverVehicleState* const pState = HoverVehicle_Ensure(pEnt);
	if (!pState)
		SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
	if (psz1p)
		V_strncpy(pState->m_szEmbark1p[nSeat], psz1p, sizeof(pState->m_szEmbark1p[nSeat]));
	if (psz3p)
		V_strncpy(pState->m_szEmbark3p[nSeat], psz3p, sizeof(pState->m_szEmbark3p[nSeat]));
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT Script_HoverVehicle_SeatAddDisembarkAnim(HSQUIRRELVM v)
{
	void* const pEnt = Hover_ScriptThis(v);
	if (!HoverVehicle_IsPlayerVehicle(pEnt))
	{
		Hover_WarnBad("SeatAddDisembarkAnim");
		SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
	}
	SQInteger nSeat = -1;
	sq_getinteger(v, 2, &nSeat);
	if (nSeat < 0 || nSeat >= HOVER_VEHICLE_SEAT_COUNT)
	{
		Hover_WarnBad("SeatAddDisembarkAnim seat");
		SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
	}
	const SQChar* psz1p = nullptr;
	const SQChar* psz3p = nullptr;
	sq_getstring(v, 3, &psz1p);
	sq_getstring(v, 4, &psz3p);
	HoverVehicleState* const pState = HoverVehicle_Ensure(pEnt);
	if (!pState)
		SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
	if (psz1p)
		V_strncpy(pState->m_szDisembark1p[nSeat], psz1p, sizeof(pState->m_szDisembark1p[nSeat]));
	if (psz3p)
		V_strncpy(pState->m_szDisembark3p[nSeat], psz3p, sizeof(pState->m_szDisembark3p[nSeat]));
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT Script_HoverVehicle_StunBegin(HSQUIRRELVM v)
{
	void* const pEnt = Hover_ScriptThis(v);
	if (!HoverVehicle_IsPlayerVehicle(pEnt))
	{
		Hover_WarnBad("StunBegin");
		SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
	}
	SQFloat flDur = 0.0;
	sq_getfloat(v, 2, &flDur);
	HoverVehicleState* const pState = HoverVehicle_Ensure(pEnt);
	if (!pState)
		SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
	// Same gate as the client's own StunBegin; a non-positive argument takes the tuned duration.
	float flDuration = IsFinite(flDur) && flDur > 0.0f ? fminf(flDur, 60.0f) : pState->m_tuning.m_flStunDuration;
	if (flDuration <= 0.0f)
		flDuration = 5.0f;
	const float flDebounce = pState->m_tuning.m_flStunDebounce > 0.0f ? pState->m_tuning.m_flStunDebounce : 2.0f;
	const float flNow = Hover_CurTime();
	if ((flDebounce + pState->m_flStunTimeEnd) <= flNow)
		pState->m_flStunTimeEnd = flNow + flDuration;
	MarkEntityEdictDirty(pEnt);
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static bool Hover_ReadTuningFloat(HSQUIRRELVM v, SQInteger nIdx, float flMax, float* pOut)
{
	SQFloat fl = 0.0f;
	if (SQ_FAILED(sq_getfloat(v, nIdx, &fl)) || !IsFinite(fl) || fl < 0.0f || fl > flMax)
		return false;
	*pOut = fl;
	return true;
}

static bool Hover_ReadTuningVector(HSQUIRRELVM v, SQInteger nIdx, float flMax, Vector3D* pOut)
{
	const SQVector3D* pVec = nullptr;
	if (SQ_FAILED(sq_getvector(v, nIdx, &pVec)) || !pVec)
		return false;
	const Vector3D vec(pVec->x, pVec->y, pVec->z);
	if (!vec.IsValid() || vec.x < 0.0f || vec.y < 0.0f || vec.z < 0.0f
		|| vec.x > flMax || vec.y > flMax || vec.z > flMax)
		return false;
	*pOut = vec;
	return true;
}

static HoverVehicleState* Hover_TuningTarget(HSQUIRRELVM v, const char* pszWhat, void** ppEnt)
{
	void* const pEnt = Hover_ScriptThis(v);
	if (!HoverVehicle_IsPlayerVehicle(pEnt))
	{
		Hover_WarnBad(pszWhat);
		return nullptr;
	}
	*ppEnt = pEnt;
	return HoverVehicle_Ensure(pEnt);
}

static SQRESULT Script_HoverVehicle_SetMovementTunings(HSQUIRRELVM v)
{
	void* pEnt = nullptr;
	HoverVehicleState* const pState = Hover_TuningTarget(v, "SetMovementTunings entity", &pEnt);
	if (!pState)
		SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
	HoverVehicleTuning t = pState->m_tuning;
	if (!Hover_ReadTuningFloat(v, 2, 20000.0f, &t.m_flMaxSpeed)
		|| !Hover_ReadTuningVector(v, 3, 50000.0f, &t.m_vecAccel)
		|| !Hover_ReadTuningVector(v, 4, 50000.0f, &t.m_vecDecel)
		|| !Hover_ReadTuningFloat(v, 5, 50000.0f, &t.m_flDecelPowerBrake)
		|| !Hover_ReadTuningFloat(v, 6, 50000.0f, &t.m_flAirAccel))
	{
		Hover_WarnBad("SetMovementTunings values");
		SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
	}
	pState->m_tuning = t;
	MarkEntityEdictDirty(pEnt);
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT Script_HoverVehicle_SetBoostTunings(HSQUIRRELVM v)
{
	void* pEnt = nullptr;
	HoverVehicleState* const pState = Hover_TuningTarget(v, "SetBoostTunings entity", &pEnt);
	if (!pState)
		SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
	HoverVehicleTuning t = pState->m_tuning;
	if (!Hover_ReadTuningFloat(v, 2, 20000.0f, &t.m_flBoostMin)
		|| !Hover_ReadTuningFloat(v, 3, 20000.0f, &t.m_flBoostMax)
		|| !Hover_ReadTuningFloat(v, 4, 600.0f, &t.m_flBoostCooldown)
		|| !Hover_ReadTuningFloat(v, 5, 600.0f, &t.m_flTotalBoostTime)
		|| !Hover_ReadTuningFloat(v, 6, 600.0f, &t.m_flBoostPartialCooldown)
		|| !Hover_ReadTuningFloat(v, 7, 100.0f, &t.m_flBoostRegenRate))
	{
		Hover_WarnBad("SetBoostTunings values");
		SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
	}
	pState->m_tuning = t;
	pState->m_flUsedBoostTime = fminf(pState->m_flUsedBoostTime, t.m_flTotalBoostTime);
	MarkEntityEdictDirty(pEnt);
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT Script_HoverVehicle_SetJumpTunings(HSQUIRRELVM v)
{
	void* pEnt = nullptr;
	HoverVehicleState* const pState = Hover_TuningTarget(v, "SetJumpTunings entity", &pEnt);
	if (!pState)
		SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
	HoverVehicleTuning t = pState->m_tuning;
	SQBool bJumpToExit = SQFalse;
	if (!Hover_ReadTuningFloat(v, 2, 20000.0f, &t.m_flJumpSpeed)
		|| !Hover_ReadTuningFloat(v, 3, 600.0f, &t.m_flJumpDebounce)
		|| !Hover_ReadTuningFloat(v, 4, 600.0f, &t.m_flJumpBoostCost)
		|| SQ_FAILED(sq_getbool(v, 5, &bJumpToExit)))
	{
		Hover_WarnBad("SetJumpTunings values");
		SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
	}
	t.m_bJumpToExit = bJumpToExit != SQFalse;
	pState->m_tuning = t;
	MarkEntityEdictDirty(pEnt);
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT Script_HoverVehicle_SetStunTunings(HSQUIRRELVM v)
{
	void* pEnt = nullptr;
	HoverVehicleState* const pState = Hover_TuningTarget(v, "SetStunTunings entity", &pEnt);
	if (!pState)
		SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
	HoverVehicleTuning t = pState->m_tuning;
	if (!Hover_ReadTuningFloat(v, 2, 60.0f, &t.m_flStunDuration)
		|| !Hover_ReadTuningFloat(v, 3, 60.0f, &t.m_flStunDebounce))
	{
		Hover_WarnBad("SetStunTunings values");
		SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
	}
	pState->m_tuning = t;
	MarkEntityEdictDirty(pEnt);
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT Script_HoverVehicle_GetBoostRemaining(HSQUIRRELVM v)
{
	void* const pEnt = Hover_ScriptThis(v);
	const HoverVehicleState* const pState = HoverVehicle_IsPlayerVehicle(pEnt) ? HoverVehicle_Get(pEnt) : nullptr;
	const float flLeft = pState ? fmaxf(0.0f, pState->m_tuning.m_flTotalBoostTime - pState->m_flUsedBoostTime) : 0.0f;
	sq_pushfloat(v, flLeft);
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT Script_HoverVehicle_IsBoosting(HSQUIRRELVM v)
{
	void* const pEnt = Hover_ScriptThis(v);
	const HoverVehicleState* const pState = HoverVehicle_IsPlayerVehicle(pEnt) ? HoverVehicle_Get(pEnt) : nullptr;
	sq_pushbool(v, pState && pState->m_bBoosting);
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT Script_HoverVehicle_SetBoostCollisionTime(HSQUIRRELVM v)
{
	void* pEnt = nullptr;
	HoverVehicleState* const pState = Hover_TuningTarget(v, "SetBoostCollisionTime entity", &pEnt);
	if (pState)
	{
		pState->m_flBoostCollisionTime = Hover_CurTime();
		MarkEntityEdictDirty(pEnt);
	}
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT Script_HoverVehicle_StunTimeRemaining(HSQUIRRELVM v)
{
	void* const pEnt = Hover_ScriptThis(v);
	if (!HoverVehicle_IsPlayerVehicle(pEnt))
	{
		Hover_WarnBad("StunTimeRemaining");
		sq_pushfloat(v, 0.0f);
		SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
	}
	const HoverVehicleState* const pState = HoverVehicle_Get(pEnt);
	const float flLeft = pState ? fmaxf(0.0f, pState->m_flStunTimeEnd - Hover_CurTime()) : 0.0f;
	sq_pushfloat(v, flLeft);
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT Script_Vehicle_GetForwardSpeed(HSQUIRRELVM v)
{
	void* const pEnt = Hover_ScriptThis(v);
	if (!HoverVehicle_IsPlayerVehicle(pEnt))
	{
		Hover_WarnBad("Vehicle_GetForwardSpeed");
		sq_pushfloat(v, 0.0f);
		SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
	}
	const HoverVehicleState* const pState = HoverVehicle_Get(pEnt);
	QAngle ang(0.0f, pState ? pState->m_flSmoothYaw : 0.0f, 0.0f);
	Vector3D fwd;
	AngleVectors(ang, &fwd);
	sq_pushfloat(v, Hover_GetVec(pEnt, kVehOffVelocity).Dot(fwd));
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

// An asset argument reads like a string.
static const SQChar* Hover_StackStringOrAsset(HSQUIRRELVM v, SQInteger nIdx)
{
	const SQChar* psz = nullptr;
	if (SQ_SUCCEEDED(sq_getstring(v, nIdx, &psz)))
		return psz;
	SQObject obj;
	if (SQ_SUCCEEDED(sq_getstackobj(v, nIdx, &obj)) && (sq_isstring(obj) || obj._type == OT_ASSET))
		return _stringval(obj);
	return nullptr;
}

static void Hover_AddEffect(HSQUIRRELVM v, const char* pszWhat, bool bJump)
{
	void* const pEnt = Hover_ScriptThis(v);
	if (!HoverVehicle_IsPlayerVehicle(pEnt))
	{
		Hover_WarnBad(pszWhat);
		return;
	}
	const SQChar* const pszEffect = Hover_StackStringOrAsset(v, 2);
	const SQChar* pszAttachment = nullptr;
	sq_getstring(v, 3, &pszAttachment);
	HoverVehicleState* const pState = HoverVehicle_Ensure(pEnt);
	if (!pState || !pszEffect || !pszAttachment)
		return;
	HoverVehicleFx* const pList = bJump ? pState->m_jumpFx : pState->m_boostFx;
	int32_t& nCount = bJump ? pState->m_nJumpFx : pState->m_nBoostFx;
	if (nCount >= HOVER_VEHICLE_FX_SLOTS)
	{
		Hover_WarnBad(pszWhat);
		return;
	}
	const int nEffect = HoverFx_ParticleIndex(pszEffect);
	if (nEffect < 0)
	{
		Warning(eDLL_T::SERVER, "[HOVER-FX] %s: '%s' is not precached\n", pszWhat, pszEffect);
		return;
	}
	pList[nCount].m_nEffect = nEffect;
	pList[nCount].m_nAttachment = Hover_LookupAttachment(pEnt, pszAttachment);
	++nCount;
}

static SQRESULT Script_HoverVehicle_AddBoostEffect(HSQUIRRELVM v)
{
	Hover_AddEffect(v, "AddBoostEffect", false);
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT Script_HoverVehicle_AddJumpEffect(HSQUIRRELVM v)
{
	Hover_AddEffect(v, "AddJumpEffect", true);
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static void Hover_SetSound(HSQUIRRELVM v, const char* pszWhat, int nSound)
{
	void* const pEnt = Hover_ScriptThis(v);
	if (!HoverVehicle_IsPlayerVehicle(pEnt))
	{
		Hover_WarnBad(pszWhat);
		return;
	}
	const SQChar* psz = nullptr;
	sq_getstring(v, 2, &psz);
	HoverVehicleState* const pState = HoverVehicle_Ensure(pEnt);
	if (pState && psz)
		V_strncpy(pState->m_szSound[nSound], psz, sizeof(pState->m_szSound[nSound]));
}

static SQRESULT Script_HoverVehicle_SetBoostSound(HSQUIRRELVM v) { Hover_SetSound(v, "SetBoostSound", HOVER_SOUND_BOOST); SCRIPT_CHECK_AND_RETURN(v, SQ_OK); }
static SQRESULT Script_HoverVehicle_SetForwardAccelerationStartSound(HSQUIRRELVM v) { Hover_SetSound(v, "SetForwardAccelerationStartSound", HOVER_SOUND_FORWARD_ACCEL_START); SCRIPT_CHECK_AND_RETURN(v, SQ_OK); }
static SQRESULT Script_HoverVehicle_SetHornSound(HSQUIRRELVM v) { Hover_SetSound(v, "SetHornSound", HOVER_SOUND_HORN); SCRIPT_CHECK_AND_RETURN(v, SQ_OK); }
static SQRESULT Script_HoverVehicle_SetAirbrakeSound(HSQUIRRELVM v) { Hover_SetSound(v, "SetAirbrakeSound", HOVER_SOUND_AIRBRAKE); SCRIPT_CHECK_AND_RETURN(v, SQ_OK); }
static SQRESULT Script_HoverVehicle_SetGlideSound(HSQUIRRELVM v) { Hover_SetSound(v, "SetGlideSound", HOVER_SOUND_GLIDE); SCRIPT_CHECK_AND_RETURN(v, SQ_OK); }

void HoverVehicle_RegisterScriptFunctions(ScriptClassDescriptor_t* entityStruct)
{
	if (!entityStruct)
		return;

	entityStruct->AddFunction("HoverVehicle_AddBoostEffect", "Script_HoverVehicle_AddBoostEffect",
		"Effect played at an attachment when the vehicle boosts.", "void", "asset effect, string attachment", false, Script_HoverVehicle_AddBoostEffect);
	entityStruct->AddFunction("HoverVehicle_AddJumpEffect", "Script_HoverVehicle_AddJumpEffect",
		"Effect played at an attachment while the vehicle jumps.", "void", "asset effect, string attachment", false, Script_HoverVehicle_AddJumpEffect);
	entityStruct->AddFunction("HoverVehicle_SetBoostSound", "Script_HoverVehicle_SetBoostSound",
		"Sound played when the vehicle boosts.", "void", "string sound", false, Script_HoverVehicle_SetBoostSound);
	entityStruct->AddFunction("HoverVehicle_SetForwardAccelerationStartSound", "Script_HoverVehicle_SetForwardAccelerationStartSound",
		"Sound played when the driver starts accelerating forward.", "void", "string sound", false, Script_HoverVehicle_SetForwardAccelerationStartSound);
	entityStruct->AddFunction("HoverVehicle_SetHornSound", "Script_HoverVehicle_SetHornSound",
		"Horn sound.", "void", "string sound", false, Script_HoverVehicle_SetHornSound);
	entityStruct->AddFunction("HoverVehicle_SetAirbrakeSound", "Script_HoverVehicle_SetAirbrakeSound",
		"Sound played when the air brake engages.", "void", "string sound", false, Script_HoverVehicle_SetAirbrakeSound);
	entityStruct->AddFunction("HoverVehicle_SetGlideSound", "Script_HoverVehicle_SetGlideSound",
		"Sound looped while the vehicle glides.", "void", "string sound", false, Script_HoverVehicle_SetGlideSound);
	entityStruct->AddFunction("IsPlayerVehicle", "Script_IsPlayerVehicle",
		"True if this entity is a player_vehicle.", "bool", "", false, Script_IsPlayerVehicle);
	entityStruct->AddFunction("IsHoverVehicle", "Script_IsHoverVehicle",
		"True if this player_vehicle is type 4.", "bool", "", false, Script_IsHoverVehicle);
	entityStruct->AddFunction("HoverVehicle_GetOccupantForSeat", "Script_HoverVehicle_GetOccupantForSeat",
		"Occupant in seat 0..2 or null.", "entity", "int seat", false, Script_HoverVehicle_GetOccupantForSeat);
	entityStruct->AddFunction("HoverVehicle_AddPlayerImmediate", "Script_HoverVehicle_AddPlayerImmediate",
		"Seat a player immediately.", "void", "entity player, bool preferDriver", false, Script_HoverVehicle_AddPlayerImmediate);
	entityStruct->AddFunction("HoverVehicle_RemovePlayerImmediate", "Script_HoverVehicle_RemovePlayerImmediate",
		"Remove a seated player.", "void", "entity player", false, Script_HoverVehicle_RemovePlayerImmediate);
	entityStruct->AddFunction("HoverVehicle_SetAbilityAttachmentEntity", "Script_HoverVehicle_SetAbilityAttachmentEntity",
		"Set ability attachment slot 0..1.", "void", "int slot, entity ent", false, Script_HoverVehicle_SetAbilityAttachmentEntity);
	entityStruct->AddFunction("HoverVehicle_GetAbilityAttachmentEntity", "Script_HoverVehicle_GetAbilityAttachmentEntity",
		"Ability attachment slot 0..1 or null.", "entity", "int slot", false, Script_HoverVehicle_GetAbilityAttachmentEntity);
	entityStruct->AddFunction("HoverVehicle_SeatAddEmbarkAnim", "Script_HoverVehicle_SeatAddEmbarkAnim",
		"Store embark sequence names for a seat.", "void", "int seat, float yaw, string anim1p, string anim3p", false, Script_HoverVehicle_SeatAddEmbarkAnim);
	entityStruct->AddFunction("HoverVehicle_SeatAddDisembarkAnim", "Script_HoverVehicle_SeatAddDisembarkAnim",
		"Store disembark sequence names for a seat.", "void", "int seat, string anim1p, string anim3p", false, Script_HoverVehicle_SeatAddDisembarkAnim);
	entityStruct->AddFunction("HoverVehicle_StunBegin", "Script_HoverVehicle_StunBegin",
		"Begin a stun window the sim honors; 0 uses the tuned duration.", "void", "float duration", false, Script_HoverVehicle_StunBegin);
	entityStruct->AddFunction("HoverVehicle_SetMovementTunings", "Script_HoverVehicle_SetMovementTunings",
		"Max speed, accel <strafe, forward, reverse>, decel <strafe, forward, reverse>, power-brake decel, air accel.",
		"void", "float maxSpeed, vector accel, vector decel, float decelPowerBrake, float accelAir", false, Script_HoverVehicle_SetMovementTunings);
	entityStruct->AddFunction("HoverVehicle_SetBoostTunings", "Script_HoverVehicle_SetBoostTunings",
		"Boost min/max speed, cooldown, duration (budget), partial cooldown, regen rate.",
		"void", "float minSpeed, float maxSpeed, float cooldown, float duration, float partialCooldown, float regenRate", false, Script_HoverVehicle_SetBoostTunings);
	entityStruct->AddFunction("HoverVehicle_SetJumpTunings", "Script_HoverVehicle_SetJumpTunings",
		"Jump speed, debounce, boost cost, and whether jump exits the vehicle.",
		"void", "float speed, float debounce, float boostCost, bool jumpToExit", false, Script_HoverVehicle_SetJumpTunings);
	entityStruct->AddFunction("HoverVehicle_SetStunTunings", "Script_HoverVehicle_SetStunTunings",
		"Stun duration and debounce.", "void", "float duration, float debounce", false, Script_HoverVehicle_SetStunTunings);
	entityStruct->AddFunction("HoverVehicle_GetBoostRemaining", "Script_HoverVehicle_GetBoostRemaining",
		"Seconds of boost budget left.", "float", "", false, Script_HoverVehicle_GetBoostRemaining);
	entityStruct->AddFunction("HoverVehicle_IsBoosting", "Script_HoverVehicle_IsBoosting",
		"True while the driver boosts.", "bool", "", false, Script_HoverVehicle_IsBoosting);
	entityStruct->AddFunction("HoverVehicle_SetBoostCollisionTime", "Script_HoverVehicle_SetBoostCollisionTime",
		"Mark a boost collision now; boost pauses for hover_vehicle_boost_collision_delay.", "void", "", false, Script_HoverVehicle_SetBoostCollisionTime);
	entityStruct->AddFunction("HoverVehicle_StunTimeRemaining", "Script_HoverVehicle_StunTimeRemaining",
		"Seconds of stun remaining.", "float", "", false, Script_HoverVehicle_StunTimeRemaining);
	entityStruct->AddFunction("Vehicle_GetForwardSpeed", "Script_Vehicle_GetForwardSpeed",
		"Forward-axis speed.", "float", "", false, Script_Vehicle_GetForwardSpeed);
}


static void CC_HoverTraceShapes(const CCommand& /*args*/)
{
	int nShown = 0;
	s_hoverMap.ForEach([&](SDKEntityHandle h, const HoverVehicleState&) -> bool
	{
		void* const pVeh = SDKEntityState_Resolve(h, ESide::Server);
		if (!pVeh || !HoverVehicle_IsHover(pVeh))
			return true;
		IHandleEntity* const pPass = reinterpret_cast<IHandleEntity*>(pVeh);
		const Vector3D origin = Hover_GetOrigin(pVeh);
		const Vector3D start(origin.x, origin.y, origin.z + (kHoverHullMins.z + kHoverHullMaxs.z) * 0.5f);
		const Vector3D end(start.x, start.y, start.z - 300.0f);
		const Vector3D ext(15.0f, 15.0f, 15.0f);
		trace_t tPoint, tBox, tCap;
		Hover_TraceHull(start, end, vec3_origin, vec3_origin, pPass, tPoint, HOVER_VEHICLE_TRACE_MASK, 0);
		Hover_TraceHull(start, end, -ext, ext, pPass, tBox, HOVER_VEHICLE_TRACE_MASK, 0);
		Hover_TraceHull(start, end, -ext, ext, pPass, tCap, HOVER_VEHICLE_TRACE_MASK, kHoverSolidCapsule);
		Msg(eDLL_T::SERVER, "[HOVER-SHAPE] at %.1f %.1f %.1f: point %.2f (n %.2f) box %.2f (n %.2f ss %d) capsule %.2f (n %.2f ss %d)\n",
			start.x, start.y, start.z,
			tPoint.fraction * 300.0f, tPoint.plane.normal.z,
			tBox.fraction * 300.0f, tBox.plane.normal.z, tBox.startsolid ? 1 : 0,
			tCap.fraction * 300.0f, tCap.plane.normal.z, tCap.startsolid ? 1 : 0);

		CBaseEntity* const pBase = reinterpret_cast<CBaseEntity*>(pVeh);
		const CCollisionProperty* const pColl = pBase->CollisionProp();
		const Vector3D side(origin.x + 300.0f, origin.y, origin.z + 50.0f);
		const Vector3D across(origin.x - 300.0f, origin.y, origin.z + 50.0f);
		Msg(eDLL_T::SERVER, "[HOVER-SHAPE]   solid type %d flags 0x%X group %d\n",
			pColl ? pColl->Diag_SolidType() : -1, pColl ? pColl->Diag_SolidFlags() : -1,
			static_cast<CHoverEntityAccess*>(pBase)->m_CollisionGroup);
		if (pColl && g_pEngineTraceServer && v_Ray_t_InitStartEndMinsMaxsUp)
		{
			CCollisionProperty* const pCollMut = pBase->CollisionProp();
			const char nWas = pCollMut->Diag_SolidType();
			static const char kTypes[] = { 2, 3, 6, 11 };
			float flFrac[4];
			for (int t = 0; t < 4; ++t)
			{
				pCollMut->SetSolidTypeRaw(kTypes[t]);
				alignas(16) Ray_t ray;
				memset(&ray, 0, sizeof(ray));
				const Vector3D up(0.0f, 0.0f, 1.0f);
				v_Ray_t_InitStartEndMinsMaxsUp(&ray, &side, &across, &vec3_origin, &vec3_origin, &up);
				trace_t tClip;
				memset(&tClip, 0, sizeof(tClip));
				tClip.fraction = 1.0f;
				g_pEngineTraceServer->ClipRayToCollideable(ray, 0xFFFFFFFFu, pCollMut, &tClip);
				flFrac[t] = tClip.fraction;
			}
			pCollMut->SetSolidTypeRaw(nWas);
			Msg(eDLL_T::SERVER, "[HOVER-SHAPE]   clip vs vehicle only: bbox %.2f obb %.2f vphysics %.2f capsule %.2f\n",
				flFrac[0], flFrac[1], flFrac[2], flFrac[3]);

			matrix3x4_t m;
			Hover_EntityMatrix(pVeh, m);
			const Vector3D fwd = Hover_Col(m, 0);
			const Vector3D left = Hover_Col(m, 1);
			const Vector3D upv = Hover_Col(m, 2);
			const Vector3D dirs[4] = { fwd, fwd * -1.0f, left, left * -1.0f };
			static const float kHeights[3] = { 15.0f, 45.0f, 80.0f };
			for (int hgt = 0; hgt < 3; ++hgt)
			{
				float flEdge[4];
				for (int d = 0; d < 4; ++d)
				{
					const Vector3D c = origin + upv * kHeights[hgt];
					const Vector3D from = c + dirs[d] * 400.0f;
					alignas(16) Ray_t ray;
					memset(&ray, 0, sizeof(ray));
					const Vector3D up(0.0f, 0.0f, 1.0f);
					v_Ray_t_InitStartEndMinsMaxsUp(&ray, &from, &c, &vec3_origin, &vec3_origin, &up);
					trace_t tE;
					memset(&tE, 0, sizeof(tE));
					tE.fraction = 1.0f;
					g_pEngineTraceServer->ClipRayToCollideable(ray, 0xFFFFFFFFu, pCollMut, &tE);
					flEdge[d] = tE.fraction < 1.0f ? 400.0f * (1.0f - tE.fraction) : -1.0f;
				}
				Msg(eDLL_T::SERVER, "[HOVER-SHAPE]   collision edge at height %.0f: front %.1f rear %.1f left %.1f right %.1f (-1 = none)\n",
					kHeights[hgt], flEdge[0], flEdge[1], flEdge[2], flEdge[3]);
			}

			char szGroups[128] = {};
			int nLen = 0;
			for (int g = 0; g < 32 && nLen < 120; ++g)
			{
				CTraceFilterSimple filter(nullptr, g, nullptr);
				alignas(16) Ray_t ray;
				memset(&ray, 0, sizeof(ray));
				const Vector3D up(0.0f, 0.0f, 1.0f);
				v_Ray_t_InitStartEndMinsMaxsUp(&ray, &side, &across, &vec3_origin, &vec3_origin, &up);
				trace_t tG;
				memset(&tG, 0, sizeof(tG));
				g_pEngineTraceServer->TraceRayFiltered(ray, TRACE_MASK_PLAYERSOLID, &filter, &tG);
				if (tG.hit_entity == pVeh)
					nLen += snprintf(szGroups + nLen, sizeof(szGroups) - nLen, "%d ", g);
			}
			Msg(eDLL_T::SERVER, "[HOVER-SHAPE]   player-mask world trace hits it for collision groups: %s\n", szGroups);
		}
		return ++nShown < 16;
	});
	if (!nShown)
		Msg(eDLL_T::SERVER, "[HOVER-SHAPE] no hover vehicles\n");
}
static ConCommand hover_trace_shapes("hover_trace_shapes", CC_HoverTraceShapes,
	"Traces down from each hover vehicle with a point, a 15 box and a 15 capsule.", FCVAR_GAMEDLL | FCVAR_CHEAT);

//-----------------------------------------------------------------------------
// Using a Trident seats the player: the driver seat when it is free, otherwise a
// passenger seat. The engine calls this only after the vehicle's script can-use check
// passed; the dedi's own CPlayerVehicle::Use is empty.
//-----------------------------------------------------------------------------
static constexpr ptrdiff_t kEntityVtblUse = 128;
static void* v_CPlayerVehicle_Use = nullptr;

static __int64 __fastcall Hook_CPlayerVehicle_Use(void* pVehicle, void* pActivator, void* /*pCaller*/,
	int /*useType*/, unsigned int /*nValue*/, int /*nUnk*/)
{
	if (!HoverVehicle_IsHover(pVehicle) || !pActivator || !ServerScript_EntityIsPlayer(pActivator))
		return 0;
	if (reinterpret_cast<CBaseEntity*>(pActivator)->Diag_Health() <= 0)
		return 0;
	const int32_t nCurVeh = HoverVehicle_PlayerVehicleHandle(pActivator);
	if (nCurVeh != -1 && Hover_ResolveHandle(nCurVeh))
		return 0;
	if (Hover_JustLeftSeat(pActivator))
		return 0;

	const bool bPreferDriver = Hover_ResolveHandle(Hover_GetI32(pVehicle, kVehOffDriver)) == nullptr;
	if (Hover_AddPlayer(pVehicle, pActivator, bPreferDriver) < 0)
		return 0;
	Hover_FireCallback("CodeCallback_EmbarkVehicleStart", pActivator, pVehicle);
	Hover_FireCallback("CodeCallback_EmbarkVehicleFinished", pActivator, pVehicle);
	return 0;
}

static void Hover_InstallUse(const bool bAttach)
{
	const CMemory vtbl = g_GameDll.GetVirtualMethodTable(".?AVCPlayerVehicle@@");
	if (!vtbl)
	{
		Warning(eDLL_T::SERVER, "[HOVER] CPlayerVehicle vtable not found -- using a Trident does nothing\n");
		return;
	}
	const uintptr_t vt = vtbl.GetPtr();
	if (bAttach)
	{
		const uint8_t* const pSlot = *reinterpret_cast<uint8_t* const*>(vt + kEntityVtblUse * sizeof(void*));
		// Only replace the empty stub; anything else means the layout is not the one read.
		const bool bEmpty = pSlot && (pSlot[0] == 0xC3 || (pSlot[0] == 0xC2 && pSlot[1] == 0x00 && pSlot[2] == 0x00));
		if (!bEmpty)
		{
			Warning(eDLL_T::SERVER, "[HOVER] CPlayerVehicle::Use slot is not the empty stub -- not replaced\n");
			return;
		}
		CMemory::HookVirtualMethod(vt, reinterpret_cast<const void*>(&Hook_CPlayerVehicle_Use), kEntityVtblUse, &v_CPlayerVehicle_Use);
	}
	else if (v_CPlayerVehicle_Use)
	{
		void* pDiscard = nullptr;
		CMemory::HookVirtualMethod(vt, v_CPlayerVehicle_Use, kEntityVtblUse, &pDiscard);
		v_CPlayerVehicle_Use = nullptr;
	}
}

// The spawn script marks a Trident with VehicleSetType( VEHICLE_HOVER ); that is where
// the dedi first learns about the car and starts simulating it.
static __int64 (__fastcall* v_Script_VehicleSetType)(HSQUIRRELVM v) = nullptr;

static __int64 __fastcall Hook_Script_VehicleSetType(HSQUIRRELVM v)
{
	const __int64 result = v_Script_VehicleSetType(v);
	void* const pEnt = Hover_ScriptThis(v);
	if (HoverVehicle_IsHover(pEnt))
	{
		HoverVehicleState* const pState = HoverVehicle_Ensure(pEnt);
		if (pState)
			Hover_ApplyTunings(pEnt, pState);
	}
	return result;
}

void VHoverVehicle::GetAdr(void) const
{
	LogFunAdr("HoverVehicle_Move", v_Vehicle_ProcessUserCommand);
	LogFunAdr("CBaseEntity::SetAbsOrigin", v_CBaseEntity_SetAbsOrigin);
	LogFunAdr("CBaseEntity::SetAbsVelocity", v_CBaseEntity_SetAbsVelocity);
	LogFunAdr("CBaseEntity::SetAbsAngles", v_CBaseEntity_SetAbsAngles);
	LogFunAdr("Script_VehicleSetType", v_Script_VehicleSetType);
	LogFunAdr("Move_SlideAndStep", v_Move_SlideAndStep);
	LogFunAdr("Move_Slide", v_Move_Slide);
	LogFunAdr("Move_Trace", v_Move_Trace);
	LogFunAdr("Move_Settle", v_Move_Settle);
	LogVarAdr("ImpactEffectTableNames", s_ppImpactEffectTableNames);
	HoverPhysics_GetAdr();
	HoverFx_GetAdr();
}

void VHoverVehicle::GetFun(void) const
{
	HoverPhysics_GetFun();
	HoverFx_GetFun();
	const CMemory colRules = Module_FindPattern(g_GameDll,
		"48 8B 05 ?? ?? ?? ?? 8B 93 A4 03 00 00 48 8B 5C 24 ?? 8B 8C B8 4C 80 00 00 0F A3 D1");
	s_ppColRules = colRules ? colRules.ResolveRelativeAddress(3, 7).RCast<uint8_t**>() : nullptr;
	if (!s_ppColRules)
		Warning(eDLL_T::SERVER, "[HOVER] collision rules not found -- hover vehicles have no collision group\n");

	// Server half: the byte-identical client twin calls a different trace (call rel32 at +0x3C).
	Module_FindPattern(g_GameDll,
		"40 55 53 56 41 54 41 56 41 57 48 8D AC 24 A8 FD FF FF 48 81 EC 58 03 00 00 4C 8B FA "
		"44 0F 29 84 24 20 03 00 00 4C 8B F1 49 8B D9 4C 8B 8D C0 02 00 00 48 8D 4D 30 49 8B D1 "
		"49 8B F0 E8 9F 05 67")
		.GetPtr(v_Move_SlideAndStep);
	if (!v_Move_SlideAndStep)
		Warning(eDLL_T::SERVER, "[HOVER] slide-and-step move unresolved -- look-ahead uses the local slide\n");
	else
	{
		const CMemory move(reinterpret_cast<const void*>(v_Move_SlideAndStep));
		const uint8_t* const pBytes = reinterpret_cast<const uint8_t*>(v_Move_SlideAndStep);
		if (pBytes[kSlideAndStepCallSlide] == 0xE8 && pBytes[kSlideAndStepCallTrace] == 0xE8 && pBytes[kSlideAndStepCallSettle] == 0xE8)
		{
			move.Offset(kSlideAndStepCallSlide).FollowNearCall().GetPtr(v_Move_Slide);
			move.Offset(kSlideAndStepCallTrace).FollowNearCall().GetPtr(v_Move_Trace);
			move.Offset(kSlideAndStepCallSettle).FollowNearCall().GetPtr(v_Move_Settle);
		}
		if (!v_Move_Slide || !v_Move_Trace || !v_Move_Settle)
			Warning(eDLL_T::SERVER, "[HOVER] slide-and-step pieces unresolved -- look-ahead refuses a raised move over a drop the client takes\n");
	}

	Module_FindPattern(g_GameDll,
		"48 89 5C 24 10 48 89 74 24 18 57 48 83 EC 20 80 B9 0C 12 00 00 00")
		.GetPtr(v_Vehicle_ProcessUserCommand);
	if (!v_Vehicle_ProcessUserCommand)
		Warning(eDLL_T::SERVER, "[HOVER] Vehicle command hook unresolved -- type 4 off\n");

	Module_FindPattern(g_GameDll,
		"48 8B C4 55 53 57 48 8D 68 A1 48 81 EC F0 00 00 00 0F 29 70 D8 48 8B D9 0F 29 78 C8")
		.GetPtr(v_CBaseEntity_SetAbsOrigin);
	if (!v_CBaseEntity_SetAbsOrigin)
		Warning(eDLL_T::SERVER, "[HOVER] SetAbsOrigin unresolved\n");

	Module_FindPattern(g_GameDll,
		"48 8B C4 48 89 58 10 48 89 68 18 48 89 70 20 57 48 81 EC B0 00 00 00 "
		"48 8B 1D ?? ?? ?? ?? 48 8B E9 44 0F 29 40 C8 48 8B F2 0F BF 41 58")
		.GetPtr(v_CBaseEntity_SetAbsVelocity);
	if (!v_CBaseEntity_SetAbsVelocity)
		Warning(eDLL_T::SERVER, "[HOVER] SetAbsVelocity unresolved\n");

	Module_FindPattern(g_GameDll,
		"40 55 53 57 48 8D 6C 24 ?? 48 81 EC ?? ?? ?? ?? 48 8B FA 48 8B D9 E8 ?? ?? ?? ?? "
		"F3 0F 10 07 0F 2E 83 5C 04 00 00 7A ?? 75 ?? F3 0F 10 47 04 0F 2E 83 60 04 00 00")
		.GetPtr(v_CBaseEntity_SetAbsAngles);
	if (!v_CBaseEntity_SetAbsAngles)
		Warning(eDLL_T::SERVER, "[HOVER] SetAbsAngles unresolved\n");

	// Server CBaseAnimating natives behind Anim_NonScriptedPlay (tail-jumps through vtable
	// +0x930), Anim_HasActivity, GetSequenceDuration, LookupPoseParameterIndex and
	// SetPoseParameter. +0xFD8 is the server m_pStudioHdr.
	Module_FindPattern(g_GameDll,
		"40 53 48 83 EC 20 48 8B D9 E8 ?? ?? ?? ?? 48 8B CB E8 ?? ?? ?? ?? 48 8B 03 48 8B CB 48 83 C4 20 5B 48 FF A0 30 09 00 00")
		.GetPtr(v_Anim_NonScriptedPlay);
	Module_FindPattern(g_GameDll,
		"48 89 5C 24 08 57 48 83 EC 20 48 83 B9 D8 0F 00 00 00 48 8B FA 48 8B D9 75 21 0F BF 91 DE 00 00 00 48 8B 0D ?? ?? ?? ?? "
		"48 8B 01 FF 50 08 48 85 C0 74 08 48 8B CB E8 ?? ?? ?? ?? 48 8B 8B D8 0F 00 00 48 85 C9 74 20 48 83 79 08 00 74 19 "
		"48 8B D7 E8 ?? ?? ?? ?? 83 F8 FF 0F 95 C0")
		.GetPtr(v_Anim_HasActivity);
	Module_FindPattern(g_GameDll,
		"48 89 5C 24 08 48 89 74 24 10 57 48 83 EC 20 48 83 B9 D8 0F 00 00 00 48 8B F2 48 8B F9 75 21 0F BF 91 DE 00 00 00 "
		"48 8B 0D ?? ?? ?? ?? 48 8B 01 FF 50 08 48 85 C0 74 08 48 8B CF E8 ?? ?? ?? ?? 48 8B 9F D8 0F 00 00 48 85 DB 74 72 "
		"48 83 7B 08 00 74 6B 48 8B D6 48 8B CF E8 ?? ?? ?? ?? 48 8B CF 85 C0 7F 3F")
		.GetPtr(v_Anim_SequenceDuration);
	Module_FindPattern(g_GameDll,
		"48 89 5C 24 08 57 48 83 EC 20 48 83 B9 D8 0F 00 00 00 48 8B FA 48 8B D9 75 21 0F BF 91 DE 00 00 00 48 8B 0D ?? ?? ?? ?? "
		"48 8B 01 FF 50 08 48 85 C0 74 08 48 8B CB E8 ?? ?? ?? ?? 48 8B 9B D8 0F 00 00 48 85 DB 74 07 48 83 7B 08 00 75 0E "
		"33 DB 48 8D 0D ?? ?? ?? ?? E8 ?? ?? ?? ?? 48 8B 53 08 83 BA 58 01 00 00 00")
		.GetPtr(v_Anim_LookupPoseParameter);
	Module_FindPattern(g_GameDll,
		"48 89 5C 24 08 48 89 74 24 10 57 48 83 EC 30 48 83 B9 D8 0F 00 00 00 8B F2 0F 29 74 24 20 48 8B D9 0F 28 F2 75 21")
		.GetPtr(v_Anim_SetPoseParameter);
	if (!v_Anim_NonScriptedPlay || !v_Anim_HasActivity || !v_Anim_SequenceDuration
		|| !v_Anim_LookupPoseParameter || !v_Anim_SetPoseParameter)
		Warning(eDLL_T::SERVER, "[HOVER] animation natives unresolved -- the car is not animated\n");

	Module_FindPattern(g_GameDll,
		"48 89 5C 24 08 48 89 74 24 10 48 89 7C 24 18 41 56 48 83 EC 30 F2 0F 10 02 49 8B F8 F3 0F 10 49 10 4C 8B F2 0F 2E C1 8B 42 08 48 8B F1")
		.GetPtr(v_CCollisionProperty_SetCollisionBounds);
	if (!v_CCollisionProperty_SetCollisionBounds)
		Warning(eDLL_T::SERVER, "[HOVER] SetCollisionBounds unresolved -- the client gets no vehicle bounds\n");

	Module_FindPattern(g_GameDll,
		"40 56 57 41 56 48 83 EC 50 0F B6 41 2C 8B F2 48 8B F9 3B C2 0F 84 ?? ?? ?? ?? 48 89 5C 24 70 4C 89 6C 24 48 84 C0 74 ?? F6 41 28 44")
		.GetPtr(v_CCollisionProperty_SetSolid);
	Module_FindPattern(g_GameDll,
		"40 53 55 56 57 48 83 EC 28 8B 69 28 8B DA 48 8B F9 3B D5 0F 84 ?? ?? ?? ?? 48 8B 01 48 8D 51 28 FF 90 10 01 00 00")
		.GetPtr(v_CCollisionProperty_SetSolidFlags);
	// Writes m_CollisionGroup (+0x3A4) and flags the edict field changed.
	Module_FindPattern(g_GameDll,
		"44 8B CA 39 91 A4 03 00 00 74 ?? 0F B7 41 58 66 83 F8 FF")
		.GetPtr(v_CBaseEntity_SetCollisionGroup);
	if (!v_CCollisionProperty_SetSolid || !v_CCollisionProperty_SetSolidFlags || !v_CBaseEntity_SetCollisionGroup)
		Warning(eDLL_T::SERVER, "[HOVER] solid setters unresolved (solid %p flags %p group %p)\n",
			v_CCollisionProperty_SetSolid, v_CCollisionProperty_SetSolidFlags, v_CBaseEntity_SetCollisionGroup);

	Module_FindPattern(g_GameDll,
		"48 89 5C 24 18 56 48 83 EC 30 48 8B D9 49 8B F0 48 8B CA 4C 8B CA E8 ?? ?? ?? ?? 84 C0 0F 84 ?? ?? ?? ?? F2 0F 10 02 8B 42 08")
		.GetPtr(v_CBaseEntity_SetLocalOriginAndAngles);
	if (!v_CBaseEntity_SetLocalOriginAndAngles)
		Warning(eDLL_T::SERVER, "[HOVER] SetLocalOriginAndAngles unresolved -- occupants ride the vehicle origin\n");

	// VehicleSetType script native; cmp [r9+1214h] is the CPlayerVehicle type field.
	Module_FindPattern(g_GameDll,
		"40 53 48 83 EC 20 48 8D 54 24 38 48 8B D9 E8 ?? ?? ?? ?? 84 C0 74 ?? 48 8B 43 58 48 83 C0 10 "
		"81 38 02 00 00 05 75 06 44 8B 40 08 EB 06 F3 44 0F 2C 40 08 4C 8B 4C 24 38 45 39 81 14 12 00 00")
		.GetPtr(v_Script_VehicleSetType);
	if (!v_Script_VehicleSetType)
		Warning(eDLL_T::SERVER, "[HOVER] VehicleSetType unresolved -- Tridents are not simulated until used\n");

	// Server PrecacheImpactEffectTable native: mov rcx, [ImpactEffectTableNames].
	const CMemory precache = Module_FindPattern(g_GameDll,
		"40 53 48 83 EC 40 48 8B 41 58 48 8B D9 4C 8B 40 18 49 83 C0 40 74 ?? 41 80 38 00 74 ?? "
		"48 8B 0D ?? ?? ?? ?? 41 B9 FF FF FF FF B2 01");
	if (precache)
		s_ppImpactEffectTableNames = precache.Offset(0x1D).ResolveRelativeAddress(3, 7).RCast<void**>();
	if (!s_ppImpactEffectTableNames)
		Warning(eDLL_T::SERVER, "[HOVER] ImpactEffectTableNames unresolved\n");
}

void VHoverVehicle::Detour(const bool bAttach) const
{
	if (v_Vehicle_ProcessUserCommand)
		DetourSetup(&v_Vehicle_ProcessUserCommand, &Hook_Vehicle_ProcessUserCommand, bAttach);
	if (v_Script_VehicleSetType)
		DetourSetup(&v_Script_VehicleSetType, &Hook_Script_VehicleSetType, bAttach);
	Hover_InstallUse(bAttach);
}
