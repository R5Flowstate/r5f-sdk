//=============================================================================//
//
// Purpose: hover vehicle (Trident) server sim, sidecar, and natives.
//
//=============================================================================//
#ifndef HOVER_VEHICLE_H
#define HOVER_VEHICLE_H

#include "thirdparty/detours/include/idetour.h"
#include "game/shared/sdk_entity_state.h"
#include "mathlib/vector.h"

class CUserCmd;
struct ScriptClassDescriptor_t;

enum
{
	HOVER_VEHICLE_TYPE = 4,
	HOVER_VEHICLE_SEAT_COUNT = 3,
	HOVER_VEHICLE_SEAT_PASSENGER_RIGHT = 1,
	HOVER_VEHICLE_PLAYER_SLOTS = 4,
	HOVER_VEHICLE_ABILITY_SLOTS = 2,
	HOVER_VEHICLE_TOUCH_TRIGGERS = 16,
	HOVER_VEHICLE_SLIP_TRIGGERS = 6,
	HOVER_VEHICLE_COLLISION_GROUP = 22, // dedi rules row past its 22 groups; ships as the client's 24
	HOVER_VEHICLE_TRACE_GROUP = 8,      // dedi PLAYER_MOVEMENT, the group the client's vehicle trace filter uses
	HOVER_VEHICLE_TRACE_MASK = 0x0220400B
};

// S3 CPlayerVehicle native fields (server half).
enum
{
	kVehOffDriver = 4592,
	kVehOffPlayers = 4600,
	kVehOffPlayerCount = 4616,
	kVehOffActivated = 4620,
	kVehOffBlockDuck = 4621,
	kVehOffFlags = 4624,
	kVehOffType = 4628,
	kVehOffLaunchTime = 4632,
	kVehOffVelocity = 4636,
	kVehOffOverrideAngles = 4712,
	kVehOffOverrideUntilTick = 4724,
	kVehOffPushedFixedPoint = 4728,
	kVehOffSoundCtrlSet = 0xAC8, // DT_BaseEntity m_bIsSoundCodeControllerValueSet
	kVehOffSoundCtrlValue = 0xACC // DT_BaseEntity m_flSoundCodeControllerValue
};

enum
{
	kPlayerOffButtons = 0x60DC,
	kPlayerOffButtonPressed = 0x60E0,
	kPlayerOffButtonLast = 0x60E8,
	kPlayerOffLastUseTime = 0x6238, // held use repeats 0.7 s after this
	kPlayerOffVehicleDriven = 0x6120,
	kPlayerOffVehAnalog = 30965
};

struct HoverVehicleSeat
{
	int32_t m_nPlayer = -1;
	int32_t m_nState = 0;
	int32_t m_nFacing = 0;
};

// Driver-exclusive tuning the client reads from the wire. Defaults are the rework
// Trident defaults, so a car spawned before script tunes it still matches.
struct HoverVehicleTuning
{
	float m_flMaxSpeed = 800.0f;
	Vector3D m_vecAccel = Vector3D(1000.0f, 800.0f, 750.0f); // strafe, forward, reverse
	Vector3D m_vecDecel = Vector3D(750.0f, 750.0f, 750.0f);
	float m_flDecelPowerBrake = 1000.0f;
	float m_flAirAccel = 500.0f;
	float m_flBoostMin = 1000.0f;
	float m_flBoostMax = 1600.0f;
	float m_flBoostCooldown = 10.0f;
	float m_flBoostPartialCooldown = 5.0f;
	float m_flBoostRegenRate = 0.5f;
	float m_flTotalBoostTime = 5.0f;
	bool m_bJumpToExit = false;
	float m_flJumpSpeed = 600.0f;
	float m_flJumpBoostCost = 0.0f;
	float m_flJumpDebounce = 1.0f;
	float m_flStunDuration = 5.0f;
	float m_flStunDebounce = 2.0f;
};

// Effects and sounds the vehicle script registers (HoverVehicle_SetEffects).
enum HoverVehicleSound_e
{
	HOVER_SOUND_BOOST = 0,
	HOVER_SOUND_FORWARD_ACCEL_START,
	HOVER_SOUND_HORN,
	HOVER_SOUND_AIRBRAKE,
	HOVER_SOUND_GLIDE,
	HOVER_SOUND_COUNT
};
static constexpr int HOVER_VEHICLE_FX_SLOTS = 8;
struct HoverVehicleFx
{
	int32_t m_nEffect = -1;     // ParticleEffectNames index
	int32_t m_nAttachment = 0;
};

struct HoverVehicleState
{
	HoverVehicleFx m_boostFx[HOVER_VEHICLE_FX_SLOTS];
	int32_t m_nBoostFx = 0;
	HoverVehicleFx m_jumpFx[HOVER_VEHICLE_FX_SLOTS];
	int32_t m_nJumpFx = 0;
	char m_szSound[HOVER_SOUND_COUNT][64] = {};
	HoverVehicleTuning m_tuning;
	float m_flUsedBoostTime = 0.0f;
	float m_flBoostCollisionTime = -1000.0f;
	bool m_bBoosting = false;
	bool m_bGliding = false;
	float m_flLastJumpTime = -1000.0f;
	float m_flLastGlideStartTime = -1000.0f;
	float m_flAirStartTime = -1000.0f;
	float m_flGlideDuration = 0.0f;
	float m_flLastGlideEndTime = -1000.0f;
	bool m_bInputHeldPostJump = false;
	bool m_bDriverFreelook = false;
	bool m_bJumpEffectsStarted = false;
	float m_flLastBoostEffectTime = -1000.0f;
	bool m_bBoostHeld = false;          // boost window open (not networked)
	float m_flBoostStartUsed = 0.0f;    // used time when the window opened
	float m_flJumpPadUseTime = 0.0f;    // last jump pad or slide gate launch (not networked)
	bool m_bGravityLiftActive = false;
	float m_flGravityLiftEnterTime = 0.0f;
	float m_flGravityLiftExitTime = 0.0f;
	float m_flDriverActivationTime = 0.0f;
	float m_flDriverDeactivationTime = 0.0f;
	float m_flCameraVehicleMaxDist = 0.0f;
	float m_flCameraVehicleMaxVertDist = 0.0f;
	int32_t m_nGroundEntity = -1;
	Vector3D m_vecGroundNormal = vec3_origin;
	float m_flGroundDist = 200.0f;
	float m_flHoverOffsetPrev[4] = {};
	bool m_bOnGround = false;
	float m_flLastBoostTime = -1000.0f;
	bool m_bParked = true;
	bool m_bDrivingForward = false;
	float m_flStunTimeEnd = 0.0f;
	float m_flThrottle = 0.0f;
	float m_flBanking = 0.0f;
	float m_flFrictionLastTime = 0.0f;
	int32_t m_nFrictionSurf = 0;
	Vector3D m_vecFrictionNormal = vec3_origin;
	Vector3D m_vecFrictionPos = vec3_origin;
	HoverVehicleSeat m_seats[HOVER_VEHICLE_SEAT_COUNT];
	int32_t m_nAbilityEnts[HOVER_VEHICLE_ABILITY_SLOTS] = { -1, -1 };
	int32_t m_nAbilityInts[HOVER_VEHICLE_ABILITY_SLOTS] = {};
	int32_t m_nPushingEnt = -1;
	Vector3D m_vecSmoothTilt = vec3_origin;
	Vector3D m_vecSmoothTiltVel = vec3_origin;
	Vector3D m_vecHoverTilt = vec3_origin;
	float m_flSmoothYaw = 0.0f;
	float m_flSmoothYawVel = 0.0f;
	Vector3D m_vecLookAheadAccel = vec3_origin;
	// Tunnelling check: hull centre where it last passed, and the contact a caught
	// pass-through adds to the next step.
	bool m_bTunnelCentreValid = false;
	Vector3D m_vecTunnelCentre = vec3_origin;
	bool m_bTunnelled = false;
	Vector3D m_vecTunnelPos = vec3_origin;
	Vector3D m_vecTunnelNormal = vec3_origin;
	bool m_bDebugFly = false;
	bool m_bHoverMoving = false;
	bool m_bSimOriginValid = false;
	Vector3D m_vecSimOrigin = vec3_origin;
	bool m_bAirbrakePose = false;
	float m_flSteerSide = 0.0f;
	float m_flAnimLean = 0.0f;
	float m_flAnimBank = 0.0f;
	int32_t m_nAnimAct = 0;           // activity the vehicle model plays
	float m_flAnimActEnd = 0.0f;      // when a one-shot activity finishes
	int32_t m_nAnimModel = 0;         // 1 once the model's activities resolved
	float m_flAnimModelRetry = 0.0f;
	int32_t m_nPoseLean = -2;         // -2 = not looked up
	int32_t m_nPoseDrift = -2;
	Vector3D m_vecPhysPush = vec3_origin;
	// Triggers the vehicle stands in, in the order it entered them (not networked).
	int32_t m_nTouchTriggers[HOVER_VEHICLE_TOUCH_TRIGGERS] = {};
	int32_t m_nTouchTriggerCount = 0;
	int32_t m_nSlipTriggers[HOVER_VEHICLE_SLIP_TRIGGERS] = {};
	int32_t m_nSlipTriggerCount = 0;
	float m_flNextParkedTouch = 0.0f;
	int32_t m_nMaterialDualColorMask = 0;
	int32_t m_nVehiclePlayers[HOVER_VEHICLE_PLAYER_SLOTS] = { -1, -1, -1, -1 };
	bool m_bHullApplied = false;
	int32_t m_nStillTicks = 0;       // consecutive sim ticks below the autosleep threshold
	int32_t m_nLastHealth = -1;      // last health the damage probe saw
	bool m_bTuned = false;          // playlist tunings applied
	bool m_bHealthApplied = false;  // playlist health applied after the spawn script
	int32_t m_nPrevButtons = 0;
	int32_t m_nLastCmdNumber = 0;
	float m_flLastCmdFrametime = 0.0f;
	Vector3D m_vecViewOffset = Vector3D(0.0f, 0.0f, 105.0f);
	char m_szEmbark1p[HOVER_VEHICLE_SEAT_COUNT][64] = {};
	char m_szEmbark3p[HOVER_VEHICLE_SEAT_COUNT][64] = {};
	char m_szDisembark1p[HOVER_VEHICLE_SEAT_COUNT][64] = {};
	char m_szDisembark3p[HOVER_VEHICLE_SEAT_COUNT][64] = {};
};

HoverVehicleState* HoverVehicle_Get(const void* pVehicle);
HoverVehicleState* HoverVehicle_Ensure(void* pVehicle);

bool HoverVehicle_IsPlayerVehicle(const void* pEntity);
bool HoverVehicle_HasHealthPool(void);
bool HoverVehicle_GravityLiftEjects(void);
bool HoverVehicle_IsHover(const void* pEntity);
int HoverVehicle_GetType(const void* pVehicle);
void HoverVehicle_SetType(void* pVehicle, int nType);

void HoverVehicle_Move(void* pVehicle, void* pPlayer, CUserCmd* pCmd);
void HoverVehicle_ThinkEmptyCars(void);
void HoverVehicle_LevelShutdown(void);
void HoverVehicle_QuantizeRestore(void* pVehicle, HoverVehicleState* pState);

void HoverVehicle_RecordCmdFrametime(const CUserCmd* pCmd);
float HoverVehicle_LookupCmdFrametime(const CUserCmd* pCmd);

int32_t HoverVehicle_PlayerVehicleHandle(const void* pPlayer);
// Seat activity for the player's animation state, -1 when not seated. Any thread.
int HoverVehicle_AnimActivity(const void* pPlayer);
bool HoverVehicle_BeforeFullWalkMove(void* pPlayer);
void HoverVehicle_ScrubCmd(CUserCmd* pCmd, bool bPassenger);

void HoverVehicle_ApplySend(void** tables, int count);
void* HoverVehicle_ValueProxyForProp(const char* pszTable, const char* pszProp);
void __fastcall PxPlayerVehicles_ValueProxy(void* pProp, void* pStruct, void* pData, void* pOut, int iElement, int objectID);

void HoverVehicle_RegisterScriptFunctions(ScriptClassDescriptor_t* entityStruct);

///////////////////////////////////////////////////////////////////////////////
class VHoverVehicle : public IDetour
{
	virtual void GetAdr(void) const;
	virtual void GetFun(void) const;
	virtual void GetVar(void) const { }
	virtual void GetCon(void) const { }
	virtual void Detour(const bool bAttach) const;
};
///////////////////////////////////////////////////////////////////////////////

#endif // HOVER_VEHICLE_H
