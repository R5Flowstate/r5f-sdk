//=============================================================================//
//
// Purpose: Hover vehicle send-table appends and sidecar value proxies.
//
//=============================================================================//
#include "core/stdafx.h"
#include "hover_vehicle.h"
#include "baseentity.h"
#include "game/shared/dt_extend.h"
#include "game/shared/sdk_entity_state.h"
#include "mathlib/vector.h"
#include <cstring>
#include <cstdlib>

static int32_t HoverSend_PackHandle(int32_t nS3)
{
	return SDKEntityState_PackS21RecvEHandle(nS3);
}

static const HoverVehicleState* HoverSend_State(const void* pStruct)
{
	return pStruct ? HoverVehicle_Get(pStruct) : nullptr;
}

static void HoverSend_WriteI32(void* pOut, int32_t nVal)
{
	if (pOut)
		*reinterpret_cast<int32_t*>(pOut) = nVal;
}

static void HoverSend_WriteF32(void* pOut, float flVal)
{
	if (pOut)
		*reinterpret_cast<float*>(pOut) = flVal;
}

static void HoverSend_WriteVec(void* pOut, const Vector3D& v)
{
	if (!pOut)
		return;
	float* const p = reinterpret_cast<float*>(pOut);
	p[0] = v.x;
	p[1] = v.y;
	p[2] = v.z;
}

static void __fastcall PxHover_DriverActivationTime(void*, void* pStruct, void*, void* pOut, int, int)
{
	const HoverVehicleState* const p = HoverSend_State(pStruct);
	HoverSend_WriteF32(pOut, p ? p->m_flDriverActivationTime : 0.0f);
}
static void __fastcall PxHover_DriverDeactivationTime(void*, void* pStruct, void*, void* pOut, int, int)
{
	const HoverVehicleState* const p = HoverSend_State(pStruct);
	HoverSend_WriteF32(pOut, p ? p->m_flDriverDeactivationTime : 0.0f);
}
static void __fastcall PxHover_CamMaxDist(void*, void* pStruct, void*, void* pOut, int, int)
{
	const HoverVehicleState* const p = HoverSend_State(pStruct);
	HoverSend_WriteF32(pOut, p ? p->m_flCameraVehicleMaxDist : 0.0f);
}
static void __fastcall PxHover_CamMaxVert(void*, void* pStruct, void*, void* pOut, int, int)
{
	const HoverVehicleState* const p = HoverSend_State(pStruct);
	HoverSend_WriteF32(pOut, p ? p->m_flCameraVehicleMaxVertDist : 0.0f);
}
static void __fastcall PxHover_Banking(void*, void* pStruct, void*, void* pOut, int, int)
{
	const HoverVehicleState* const p = HoverSend_State(pStruct);
	HoverSend_WriteF32(pOut, p ? p->m_flBanking : 0.0f);
}
static void __fastcall PxHover_FrictionTime(void*, void* pStruct, void*, void* pOut, int, int)
{
	const HoverVehicleState* const p = HoverSend_State(pStruct);
	HoverSend_WriteF32(pOut, p ? p->m_flFrictionLastTime : 0.0f);
}
static void __fastcall PxHover_FrictionSurf(void*, void* pStruct, void*, void* pOut, int, int)
{
	const HoverVehicleState* const p = HoverSend_State(pStruct);
	HoverSend_WriteI32(pOut, p ? p->m_nFrictionSurf : 0);
}
static void __fastcall PxHover_DrivingFwd(void*, void* pStruct, void*, void* pOut, int, int)
{
	const HoverVehicleState* const p = HoverSend_State(pStruct);
	HoverSend_WriteI32(pOut, p && p->m_bDrivingForward ? 1 : 0);
}
static void __fastcall PxHover_OnGround(void*, void* pStruct, void*, void* pOut, int, int)
{
	const HoverVehicleState* const p = HoverSend_State(pStruct);
	HoverSend_WriteI32(pOut, p && p->m_bOnGround ? 1 : 0);
}
static void __fastcall PxHover_Parked(void*, void* pStruct, void*, void* pOut, int, int)
{
	const HoverVehicleState* const p = HoverSend_State(pStruct);
	HoverSend_WriteI32(pOut, p && p->m_bParked ? 1 : 0);
}
static void __fastcall PxHover_LastBoost(void*, void* pStruct, void*, void* pOut, int, int)
{
	const HoverVehicleState* const p = HoverSend_State(pStruct);
	HoverSend_WriteF32(pOut, p ? p->m_flLastBoostTime : 0.0f);
}
static void __fastcall PxHover_StunEnd(void*, void* pStruct, void*, void* pOut, int, int)
{
	const HoverVehicleState* const p = HoverSend_State(pStruct);
	HoverSend_WriteF32(pOut, p ? p->m_flStunTimeEnd : 0.0f);
}
static void __fastcall PxHover_Throttle(void*, void* pStruct, void*, void* pOut, int, int)
{
	const HoverVehicleState* const p = HoverSend_State(pStruct);
	HoverSend_WriteF32(pOut, p ? p->m_flThrottle : 0.0f);
}
// The vehicle's own health, which script damage and SetHealth change.
static void __fastcall PxHover_Health(void*, void* pStruct, void*, void* pOut, int, int)
{
	HoverSend_WriteI32(pOut, pStruct ? reinterpret_cast<const CBaseEntity*>(pStruct)->Diag_Health() : 0);
}
static void __fastcall PxHover_MaxHealth(void*, void* pStruct, void*, void* pOut, int, int)
{
	HoverSend_WriteI32(pOut, pStruct ? reinterpret_cast<const CBaseEntity*>(pStruct)->Diag_MaxHealth() : 0);
}
// Bit 2 marks a vehicle with a health pool; the client's HUD only shows health then.
static void __fastcall PxHover_Flags(void*, void* pStruct, void*, void* pOut, int, int)
{
	if (!pStruct)
	{
		HoverSend_WriteI32(pOut, 0);
		return;
	}
	int32_t nFlags = *reinterpret_cast<const int32_t*>(static_cast<const uint8_t*>(pStruct) + kVehOffFlags);
	if (HoverSend_State(pStruct) && HoverVehicle_HasHealthPool())
		nFlags |= 4;
	HoverSend_WriteI32(pOut, nFlags);
}
static void __fastcall PxHover_DualColor(void*, void* pStruct, void*, void* pOut, int, int)
{
	const HoverVehicleState* const p = HoverSend_State(pStruct);
	HoverSend_WriteI32(pOut, p ? p->m_nMaterialDualColorMask : 0);
}
static void __fastcall PxHover_GroundEnt(void*, void* pStruct, void*, void* pOut, int, int)
{
	const HoverVehicleState* const p = HoverSend_State(pStruct);
	if (!p)
	{
		HoverSend_WriteI32(pOut, 0x00FFFFFF);
		return;
	}
	if (p->m_nGroundEntity == 0)
		HoverSend_WriteI32(pOut, 0);
	else
		HoverSend_WriteI32(pOut, HoverSend_PackHandle(p->m_nGroundEntity));
}
static void __fastcall PxHover_FrictionNormal(void*, void* pStruct, void*, void* pOut, int, int)
{
	const HoverVehicleState* const p = HoverSend_State(pStruct);
	HoverSend_WriteVec(pOut, p ? p->m_vecFrictionNormal : vec3_origin);
}
static void __fastcall PxHover_FrictionPos(void*, void* pStruct, void*, void* pOut, int, int)
{
	const HoverVehicleState* const p = HoverSend_State(pStruct);
	HoverSend_WriteVec(pOut, p ? p->m_vecFrictionPos : vec3_origin);
}
static void __fastcall PxHover_GroundNormal(void*, void* pStruct, void*, void* pOut, int, int)
{
	const HoverVehicleState* const p = HoverSend_State(pStruct);
	HoverSend_WriteVec(pOut, p ? p->m_vecGroundNormal : vec3_origin);
}
static void __fastcall PxHover_SmoothTilt(void*, void* pStruct, void*, void* pOut, int, int)
{
	const HoverVehicleState* const p = HoverSend_State(pStruct);
	HoverSend_WriteVec(pOut, p ? p->m_vecSmoothTilt : vec3_origin);
}
static void __fastcall PxHover_SmoothTiltVel(void*, void* pStruct, void*, void* pOut, int, int)
{
	const HoverVehicleState* const p = HoverSend_State(pStruct);
	HoverSend_WriteVec(pOut, p ? p->m_vecSmoothTiltVel : vec3_origin);
}
static void __fastcall PxHover_SmoothYaw(void*, void* pStruct, void*, void* pOut, int, int)
{
	const HoverVehicleState* const p = HoverSend_State(pStruct);
	HoverSend_WriteF32(pOut, p ? p->m_flSmoothYaw : 0.0f);
}
static void __fastcall PxHover_SmoothYawVel(void*, void* pStruct, void*, void* pOut, int, int)
{
	const HoverVehicleState* const p = HoverSend_State(pStruct);
	HoverSend_WriteF32(pOut, p ? p->m_flSmoothYawVel : 0.0f);
}
static void __fastcall PxHover_LookAhead(void*, void* pStruct, void*, void* pOut, int, int)
{
	const HoverVehicleState* const p = HoverSend_State(pStruct);
	HoverSend_WriteVec(pOut, p ? p->m_vecLookAheadAccel : vec3_origin);
}
static void __fastcall PxHover_DebugFly(void*, void* pStruct, void*, void* pOut, int, int)
{
	const HoverVehicleState* const p = HoverSend_State(pStruct);
	HoverSend_WriteI32(pOut, p && p->m_bDebugFly ? 1 : 0);
}
static void __fastcall PxHover_PhysPush(void*, void* pStruct, void*, void* pOut, int, int)
{
	const HoverVehicleState* const p = HoverSend_State(pStruct);
	HoverSend_WriteVec(pOut, p ? p->m_vecPhysPush : vec3_origin);
}
static void __fastcall PxHover_HoverOffsetPrev(void*, void* pStruct, void*, void* pOut, int iElement, int)
{
	const HoverVehicleState* const p = HoverSend_State(pStruct);
	const float fl = (p && iElement >= 0 && iElement < 4) ? p->m_flHoverOffsetPrev[iElement] : 0.0f;
	HoverSend_WriteF32(pOut, fl);
}
#define PX_HOVER_F(fn, expr) \
	static void __fastcall fn(void*, void* pStruct, void*, void* pOut, int, int) \
	{ \
		const HoverVehicleState* const p = HoverSend_State(pStruct); \
		HoverSend_WriteF32(pOut, p ? (expr) : 0.0f); \
	}
#define PX_HOVER_B(fn, expr) \
	static void __fastcall fn(void*, void* pStruct, void*, void* pOut, int, int) \
	{ \
		const HoverVehicleState* const p = HoverSend_State(pStruct); \
		HoverSend_WriteI32(pOut, (p && (expr)) ? 1 : 0); \
	}
#define PX_HOVER_V(fn, expr) \
	static void __fastcall fn(void*, void* pStruct, void*, void* pOut, int, int) \
	{ \
		const HoverVehicleState* const p = HoverSend_State(pStruct); \
		HoverSend_WriteVec(pOut, p ? (expr) : vec3_origin); \
	}

PX_HOVER_F(PxHover_MaxSpeed, p->m_tuning.m_flMaxSpeed)
PX_HOVER_V(PxHover_Accel, p->m_tuning.m_vecAccel)
PX_HOVER_V(PxHover_Decel, p->m_tuning.m_vecDecel)
PX_HOVER_F(PxHover_DecelPowerBrake, p->m_tuning.m_flDecelPowerBrake)
PX_HOVER_F(PxHover_AirAccel, p->m_tuning.m_flAirAccel)
PX_HOVER_F(PxHover_BoostMin, p->m_tuning.m_flBoostMin)
PX_HOVER_F(PxHover_BoostMax, p->m_tuning.m_flBoostMax)
PX_HOVER_F(PxHover_BoostCooldown, p->m_tuning.m_flBoostCooldown)
PX_HOVER_F(PxHover_BoostPartialCooldown, p->m_tuning.m_flBoostPartialCooldown)
PX_HOVER_F(PxHover_BoostRegenRate, p->m_tuning.m_flBoostRegenRate)
PX_HOVER_F(PxHover_TotalBoostTime, p->m_tuning.m_flTotalBoostTime)
PX_HOVER_F(PxHover_UsedBoostTime, p->m_flUsedBoostTime)
PX_HOVER_F(PxHover_BoostCollisionTime, p->m_flBoostCollisionTime)
PX_HOVER_B(PxHover_JumpToExit, p->m_tuning.m_bJumpToExit)
PX_HOVER_F(PxHover_JumpSpeed, p->m_tuning.m_flJumpSpeed)
PX_HOVER_F(PxHover_JumpBoostCost, p->m_tuning.m_flJumpBoostCost)
PX_HOVER_F(PxHover_LastJumpTime, p->m_flLastJumpTime)
PX_HOVER_F(PxHover_JumpDebounce, p->m_tuning.m_flJumpDebounce)
PX_HOVER_B(PxHover_IsBoosting, p->m_bBoosting)
PX_HOVER_B(PxHover_IsGliding, p->m_bGliding)
PX_HOVER_B(PxHover_JumpEffectsStarted, p->m_bJumpEffectsStarted)
PX_HOVER_F(PxHover_LastGlideStartTime, p->m_flLastGlideStartTime)
PX_HOVER_F(PxHover_AirStartTime, p->m_flAirStartTime)
PX_HOVER_F(PxHover_GlideDuration, p->m_flGlideDuration)
PX_HOVER_F(PxHover_LastGlideEndTime, p->m_flLastGlideEndTime)
PX_HOVER_B(PxHover_InputHeldPostJump, p->m_bInputHeldPostJump)
PX_HOVER_B(PxHover_DriverFreelook, p->m_bDriverFreelook)
PX_HOVER_F(PxHover_LastBoostEffectTime, p->m_flLastBoostEffectTime)
PX_HOVER_F(PxHover_StunDuration, p->m_tuning.m_flStunDuration)
PX_HOVER_F(PxHover_StunDebounce, p->m_tuning.m_flStunDebounce)
PX_HOVER_B(PxHover_GravityLiftActive, p->m_bGravityLiftActive)
PX_HOVER_F(PxHover_GravityLiftEnterTime, p->m_flGravityLiftEnterTime)
PX_HOVER_F(PxHover_GravityLiftExitTime, p->m_flGravityLiftExitTime)

#undef PX_HOVER_F
#undef PX_HOVER_B
#undef PX_HOVER_V

// Every element of a DataTable array is its own leaf prop and sees iElement 0,
// so each element gets its own proxy instance.
template <int N>
static void __fastcall PxHover_SeatPlayer(void*, void* pStruct, void*, void* pOut, int, int)
{
	const HoverVehicleState* const p = HoverSend_State(pStruct);
	HoverSend_WriteI32(pOut, HoverSend_PackHandle(p ? p->m_seats[N].m_nPlayer : -1));
}
template <int N>
static void __fastcall PxHover_SeatState(void*, void* pStruct, void*, void* pOut, int, int)
{
	const HoverVehicleState* const p = HoverSend_State(pStruct);
	HoverSend_WriteI32(pOut, p ? p->m_seats[N].m_nState : 0);
}
template <int N>
static void __fastcall PxHover_AbilityEnt(void*, void* pStruct, void*, void* pOut, int, int)
{
	const HoverVehicleState* const p = HoverSend_State(pStruct);
	HoverSend_WriteI32(pOut, HoverSend_PackHandle(p ? p->m_nAbilityEnts[N] : -1));
}
template <int N>
static void __fastcall PxHover_AbilityInt(void*, void* pStruct, void*, void* pOut, int, int)
{
	const HoverVehicleState* const p = HoverSend_State(pStruct);
	HoverSend_WriteI32(pOut, p ? p->m_nAbilityInts[N] : 0);
}
template <int N>
static void __fastcall PxHover_VehiclePlayer(void*, void* pStruct, void*, void* pOut, int, int)
{
	const HoverVehicleState* const p = HoverSend_State(pStruct);
	HoverSend_WriteI32(pOut, HoverSend_PackHandle(p ? p->m_nVehiclePlayers[N] : -1));
}
static void __fastcall PxHover_PushingEnt(void*, void* pStruct, void*, void* pOut, int, int)
{
	const HoverVehicleState* const p = HoverSend_State(pStruct);
	HoverSend_WriteI32(pOut, HoverSend_PackHandle(p ? p->m_nPushingEnt : -1));
}

void __fastcall PxPlayerVehicles_ValueProxy(void*, void* pStruct, void*, void* pOut, int iElement, int)
{
	if (!pOut)
		return;
	if (!pStruct || iElement != 0)
	{
		*reinterpret_cast<int32_t*>(pOut) = 0x00FFFFFF;
		return;
	}
	*reinterpret_cast<int32_t*>(pOut) = HoverSend_PackHandle(HoverVehicle_PlayerVehicleHandle(pStruct));
}

static void __fastcall PxPlayerVehicleCount_ValueProxy(void*, void* pStruct, void*, void* pOut, int, int)
{
	HoverSend_WriteI32(pOut, (pStruct && HoverVehicle_PlayerVehicleHandle(pStruct) != -1) ? 1 : 0);
}

static void __fastcall PxHover_PlayerVehicle0(void* pProp, void* pStruct, void* pData, void* pOut, int, int nObj)
{
	PxPlayerVehicles_ValueProxy(pProp, pStruct, pData, pOut, 0, nObj);
}
static void __fastcall PxHover_PlayerVehicle1(void* pProp, void* pStruct, void* pData, void* pOut, int, int nObj)
{
	PxPlayerVehicles_ValueProxy(pProp, pStruct, pData, pOut, 1, nObj);
}

struct HoverProxyRow
{
	const char* pszTable;
	const char* pszProp;
	DTExtendProxyFn pfn;
};

static const HoverProxyRow s_hoverProxies[] =
{
	{ "DT_PlayerVehicle", "m_driverActivationTime", &PxHover_DriverActivationTime },
	{ "DT_PlayerVehicle", "m_driverDeactivationTime", &PxHover_DriverDeactivationTime },
	{ "DT_PlayerVehicle", "m_cameraVehicleMaxDist", &PxHover_CamMaxDist },
	{ "DT_PlayerVehicle", "m_cameraVehicleMaxVertDist", &PxHover_CamMaxVert },
	{ "DT_PlayerVehicle", "m_hoverVehicleBanking", &PxHover_Banking },
	{ "DT_PlayerVehicle", "m_hoverVehicleFrictionLastTime", &PxHover_FrictionTime },
	{ "DT_PlayerVehicle", "m_hoverVehicleFrictionSurfPropOther", &PxHover_FrictionSurf },
	{ "DT_PlayerVehicle", "m_hoverVehicleIsMarkedAsDrivingForward", &PxHover_DrivingFwd },
	{ "DT_PlayerVehicle", "m_hoverVehicleIsOnGround", &PxHover_OnGround },
	{ "DT_PlayerVehicle", "m_hoverVehicleIsParked", &PxHover_Parked },
	{ "DT_PlayerVehicle", "m_hoverVehicleLastBoostTime", &PxHover_LastBoost },
	{ "DT_PlayerVehicle", "m_hoverVehicleStunTimeEnd", &PxHover_StunEnd },
	{ "DT_PlayerVehicle", "m_hoverVehicleThrottle", &PxHover_Throttle },
	{ "DT_PlayerVehicle", "m_iHealth", &PxHover_Health },
	{ "DT_PlayerVehicle", "m_iMaxHealth", &PxHover_MaxHealth },
	{ "DT_PlayerVehicle", "m_materialDualColorMask", &PxHover_DualColor },
	{ "DT_PlayerVehicle", "m_vehicleGroundEntity", &PxHover_GroundEnt },
	{ "DT_PlayerVehicle", "m_hoverVehicleFrictionNormal", &PxHover_FrictionNormal },
	{ "DT_PlayerVehicle", "m_hoverVehicleFrictionPos", &PxHover_FrictionPos },
	{ "DT_PlayerVehicle", "m_vehicleGroundNormal", &PxHover_GroundNormal },
	{ "DT_PlayerVehicle", "m_pushingEnt", &PxHover_PushingEnt },
	{ "DT_VehicleDriverExclusive", "m_hoverVehicleHoverOffsetPrev", &PxHover_HoverOffsetPrev },
	{ "DT_VehicleDriverExclusive", "m_hoverVehicleSmoothTilt", &PxHover_SmoothTilt },
	{ "DT_VehicleDriverExclusive", "m_hoverVehicleSmoothTiltVelocity", &PxHover_SmoothTiltVel },
	{ "DT_VehicleDriverExclusive", "m_hoverVehicleSmoothYaw", &PxHover_SmoothYaw },
	{ "DT_VehicleDriverExclusive", "m_hoverVehicleSmoothYawVelocity", &PxHover_SmoothYawVel },
	{ "DT_VehicleDriverExclusive", "m_hoverVehicleLookAheadAcceleration", &PxHover_LookAhead },
	{ "DT_VehicleDriverExclusive", "m_hoverVehicleDebugFlyMode", &PxHover_DebugFly },
	{ "DT_VehicleDriverExclusive", "m_hoverVehiclePhysPush", &PxHover_PhysPush },
	{ "DT_PlayerVehicle", "m_hoverVehicleLastBoostEffectTime", &PxHover_LastBoostEffectTime },
	{ "DT_PlayerVehicle", "m_hoverVehicleStunDuration", &PxHover_StunDuration },
	{ "DT_PlayerVehicle", "m_hoverVehicleStunDebounce", &PxHover_StunDebounce },
	{ "DT_VehicleDriverExclusive", "m_hoverVehicleMaxSpeed", &PxHover_MaxSpeed },
	{ "DT_VehicleDriverExclusive", "m_hoverVehicleAccel", &PxHover_Accel },
	{ "DT_VehicleDriverExclusive", "m_hoverVehicleDecel", &PxHover_Decel },
	{ "DT_VehicleDriverExclusive", "m_hoverVehicleDecelPowerBraking", &PxHover_DecelPowerBrake },
	{ "DT_VehicleDriverExclusive", "m_hoverVehicleAirAccel", &PxHover_AirAccel },
	{ "DT_VehicleDriverExclusive", "m_hoverVehicleBoostMin", &PxHover_BoostMin },
	{ "DT_VehicleDriverExclusive", "m_hoverVehicleBoostMax", &PxHover_BoostMax },
	{ "DT_VehicleDriverExclusive", "m_hoverVehicleBoostCooldown", &PxHover_BoostCooldown },
	{ "DT_VehicleDriverExclusive", "m_hoverVehicleBoostPartialCooldown", &PxHover_BoostPartialCooldown },
	{ "DT_VehicleDriverExclusive", "m_hoverVehicleBoostRegenRate", &PxHover_BoostRegenRate },
	{ "DT_VehicleDriverExclusive", "m_hoverVehicleTotalBoostTime", &PxHover_TotalBoostTime },
	{ "DT_VehicleDriverExclusive", "m_hoverVehicleUsedBoostTime", &PxHover_UsedBoostTime },
	{ "DT_VehicleDriverExclusive", "m_hoverVehicleBoostCollisionTime", &PxHover_BoostCollisionTime },
	{ "DT_VehicleDriverExclusive", "m_hoverVehicleJumpToExit", &PxHover_JumpToExit },
	{ "DT_VehicleDriverExclusive", "m_hoverVehicleJumpSpeed", &PxHover_JumpSpeed },
	{ "DT_VehicleDriverExclusive", "m_hoverVehicleJumpBoostCost", &PxHover_JumpBoostCost },
	{ "DT_VehicleDriverExclusive", "m_hoverVehicleLastJumpTime", &PxHover_LastJumpTime },
	{ "DT_VehicleDriverExclusive", "m_hoverVehicleJumpDebounceDuration", &PxHover_JumpDebounce },
	{ "DT_VehicleDriverExclusive", "m_hoverVehicleIsBoosting", &PxHover_IsBoosting },
	{ "DT_VehicleDriverExclusive", "m_hoverVehicleIsGliding", &PxHover_IsGliding },
	{ "DT_VehicleDriverExclusive", "m_jumpEffectsStarted", &PxHover_JumpEffectsStarted },
	{ "DT_VehicleDriverExclusive", "m_hoverVehicleLastGlideStartTime", &PxHover_LastGlideStartTime },
	{ "DT_VehicleDriverExclusive", "m_hoverVehicleAirStartTime", &PxHover_AirStartTime },
	{ "DT_VehicleDriverExclusive", "m_hoverVehicleGlideDuration", &PxHover_GlideDuration },
	{ "DT_VehicleDriverExclusive", "m_hoverVehicleLastGlideEndTime", &PxHover_LastGlideEndTime },
	{ "DT_VehicleDriverExclusive", "m_inputHeldPostJump", &PxHover_InputHeldPostJump },
	{ "DT_VehicleDriverExclusive", "m_hoverVehicleDriverInFreelook", &PxHover_DriverFreelook },
	{ "DT_VehicleDriverExclusive", "m_gravityLiftActive", &PxHover_GravityLiftActive },
	{ "DT_VehicleDriverExclusive", "m_gravityLiftEnterTime", &PxHover_GravityLiftEnterTime },
	{ "DT_VehicleDriverExclusive", "m_gravityLiftExitTime", &PxHover_GravityLiftExitTime },
	{ "DT_Player", "m_playerVehicles", &PxPlayerVehicles_ValueProxy },
	{ "DT_Player", "m_playerVehicleCount", &PxPlayerVehicleCount_ValueProxy },
};

void* HoverVehicle_ValueProxyForProp(const char* pszTable, const char* pszProp)
{
	if (!pszTable || !pszProp)
		return nullptr;
	for (const HoverProxyRow& row : s_hoverProxies)
	{
		if (strcmp(pszTable, row.pszTable) == 0 && strcmp(pszProp, row.pszProp) == 0)
			return reinterpret_cast<void*>(row.pfn);
	}
	return nullptr;
}

static const char* const kHoverElemNames[4] = { "[0000]", "[0001]", "[0002]", "[0003]" };

static bool HoverSend_AppendScalar(uint8_t* table, int type, const char* pszName, DTExtendProxyFn pfn)
{
	if (!table || !pszName)
		return false;
	uint8_t* props = *reinterpret_cast<uint8_t**>(table + ST_PROPS);
	const int nProps = *reinterpret_cast<int*>(table + ST_NPROPS);
	if (DTExtend_FindExistingPropIdx(props, nProps, pszName) >= 0)
		return true;
	const uint8_t* const donor = DTExtend_FindCleanTemplateProp(type);
	if (!donor)
		return false;
	uint8_t* const np = static_cast<uint8_t*>(malloc(static_cast<size_t>(nProps + 1) * SP_SIZE));
	if (!np)
		return false;
	if (props && nProps > 0)
		memcpy(np, props, static_cast<size_t>(nProps) * SP_SIZE);
	uint8_t* const dest = np + static_cast<size_t>(nProps) * SP_SIZE;
	memcpy(dest, donor, SP_SIZE);
	*reinterpret_cast<const char**>(dest + SP_VARNAME) = pszName;
	*reinterpret_cast<int*>(dest + SP_OFFSET) = 0;
	*reinterpret_cast<uintptr_t*>(dest + 0x60) = reinterpret_cast<uintptr_t>(pfn);
	*reinterpret_cast<uint8_t**>(table + ST_PROPS) = np;
	*reinterpret_cast<int*>(table + ST_NPROPS) = nProps + 1;
	return true;
}

static void HoverSend_InitIntLeaf(uint8_t* dst, const uint8_t* donor, const char* pszName, DTExtendProxyFn pfn)
{
	memcpy(dst, donor, SP_SIZE);
	*reinterpret_cast<int*>(dst + SP_TYPE) = 0;
	*reinterpret_cast<int*>(dst + SP_NBITS) = 32;
	*reinterpret_cast<const char**>(dst + SP_VARNAME) = pszName;
	*reinterpret_cast<int*>(dst + SP_NELEMENTS) = 1;
	*reinterpret_cast<int*>(dst + SP_OFFSET) = 0;
	*reinterpret_cast<uintptr_t*>(dst + 0x60) = reinterpret_cast<uintptr_t>(pfn);
}

// The DataTable props come from the captured type-10 template so their DataTable
// proxy is a real one; a zero there is a call through null on the first pack.
static bool HoverSend_BuildIntArray(uint8_t* destSlot, const char* pszName, int nCount,
	const DTExtendProxyFn* pfns)
{
	const uint8_t* const intDonor = DTExtend_FindCleanTemplateProp(0);
	if (!destSlot || !intDonor || !s_canonTmpl[10] || nCount <= 0 || nCount > 4)
		return false;
	uint8_t* const child = DTExtend_AllocSyntheticTable(pszName, nCount);
	if (!child)
		return false;
	uint8_t* const props = *reinterpret_cast<uint8_t**>(child + ST_PROPS);
	for (int i = 0; i < nCount; ++i)
		HoverSend_InitIntLeaf(props + static_cast<size_t>(i) * SP_SIZE, intDonor, kHoverElemNames[i], pfns[i]);
	DTExtend_InitSyntheticDataTableProp(destSlot, s_canonTmpl[10], pszName, child);
	return true;
}

static bool HoverSend_BuildSeatTable(uint8_t* destSlot)
{
	static const DTExtendProxyFn kPlayer[3] = { &PxHover_SeatPlayer<0>, &PxHover_SeatPlayer<1>, &PxHover_SeatPlayer<2> };
	static const DTExtendProxyFn kState[3] = { &PxHover_SeatState<0>, &PxHover_SeatState<1>, &PxHover_SeatState<2> };

	const uint8_t* const intDonor = DTExtend_FindCleanTemplateProp(0);
	if (!destSlot || !intDonor || !s_canonTmpl[10])
		return false;

	uint8_t* const arr = DTExtend_AllocSyntheticTable("m_hoverVehicleSeats", HOVER_VEHICLE_SEAT_COUNT);
	if (!arr)
		return false;
	uint8_t* const arrProps = *reinterpret_cast<uint8_t**>(arr + ST_PROPS);
	for (int i = 0; i < HOVER_VEHICLE_SEAT_COUNT; ++i)
	{
		uint8_t* const seat = DTExtend_AllocSyntheticTable("DT_HoverVehicleSeat_s", 2);
		if (!seat)
			return false;
		uint8_t* const seatProps = *reinterpret_cast<uint8_t**>(seat + ST_PROPS);
		HoverSend_InitIntLeaf(seatProps, intDonor, "player", kPlayer[i]);
		HoverSend_InitIntLeaf(seatProps + SP_SIZE, intDonor, "state", kState[i]);
		DTExtend_InitSyntheticDataTableProp(arrProps + static_cast<size_t>(i) * SP_SIZE,
			s_canonTmpl[10], kHoverElemNames[i], seat);
	}
	DTExtend_InitSyntheticDataTableProp(destSlot, s_canonTmpl[10], "m_hoverVehicleSeats", arr);
	return true;
}

static void HoverSend_InsertSlot(uint8_t* table, const uint8_t* slot)
{
	if (!table || !slot)
		return;
	uint8_t* props = *reinterpret_cast<uint8_t**>(table + ST_PROPS);
	const int nProps = *reinterpret_cast<int*>(table + ST_NPROPS);
	const char* const pszName = *reinterpret_cast<const char* const*>(slot + SP_VARNAME);
	if (pszName && DTExtend_FindExistingPropIdx(props, nProps, pszName) >= 0)
		return;
	uint8_t* const np = static_cast<uint8_t*>(malloc(static_cast<size_t>(nProps + 1) * SP_SIZE));
	if (!np)
		return;
	if (props && nProps > 0)
		memcpy(np, props, static_cast<size_t>(nProps) * SP_SIZE);
	memcpy(np + static_cast<size_t>(nProps) * SP_SIZE, slot, SP_SIZE);
	*reinterpret_cast<uint8_t**>(table + ST_PROPS) = np;
	*reinterpret_cast<int*>(table + ST_NPROPS) = nProps + 1;
}

// A DPT_Array is its element template followed by the array prop; the encoder walks the
// template once per element, so the proxy sees iElement 0..count-1.
static const uint8_t* HoverSend_FindArrayDonor(const uint8_t* table, const char* pszName)
{
	if (!table)
		return nullptr;
	const uint8_t* const props = *reinterpret_cast<uint8_t* const*>(table + ST_PROPS);
	const int nProps = *reinterpret_cast<const int*>(table + ST_NPROPS);
	for (int i = 1; i < nProps && props; ++i)
	{
		const uint8_t* const p = props + static_cast<size_t>(i) * SP_SIZE;
		const char* const pszVar = *reinterpret_cast<const char* const*>(p + SP_VARNAME);
		if (*reinterpret_cast<const int*>(p + SP_TYPE) == 5 && pszVar && strcmp(pszVar, pszName) == 0)
			return p;
	}
	return nullptr;
}

static bool HoverSend_AppendFloatArray(uint8_t* table, const uint8_t* arrDonor, const char* pszName,
	int nCount, DTExtendProxyFn pfnElem)
{
	if (!table || !arrDonor || !pszName || nCount <= 0)
		return false;
	uint8_t* props = *reinterpret_cast<uint8_t**>(table + ST_PROPS);
	const int nProps = *reinterpret_cast<int*>(table + ST_NPROPS);
	if (DTExtend_FindExistingPropIdx(props, nProps, pszName) >= 0)
		return true;
	const uint8_t* const floatDonor = DTExtend_FindCleanTemplateProp(1);
	if (!floatDonor)
		return false;
	uint8_t* const np = static_cast<uint8_t*>(malloc(static_cast<size_t>(nProps + 2) * SP_SIZE));
	if (!np)
		return false;
	if (props && nProps > 0)
		memcpy(np, props, static_cast<size_t>(nProps) * SP_SIZE);

	uint8_t* const elem = np + static_cast<size_t>(nProps) * SP_SIZE;
	memcpy(elem, floatDonor, SP_SIZE);
	*reinterpret_cast<const char**>(elem + SP_VARNAME) = pszName;
	*reinterpret_cast<int*>(elem + SP_OFFSET) = 0;
	*reinterpret_cast<int*>(elem + SP_NELEMENTS) = 1;
	*reinterpret_cast<int*>(elem + SP_FLAGS) |= 0x80; // array element, as the native float arrays carry
	*reinterpret_cast<uintptr_t*>(elem + 0x60) = reinterpret_cast<uintptr_t>(pfnElem);

	uint8_t* const arr = elem + SP_SIZE;
	memcpy(arr, arrDonor, SP_SIZE);
	*reinterpret_cast<const char**>(arr + SP_VARNAME) = pszName;
	*reinterpret_cast<int*>(arr + SP_OFFSET) = 0;
	*reinterpret_cast<int*>(arr + SP_NELEMENTS) = nCount;
	*reinterpret_cast<int*>(arr + SP_ELEMSTRIDE) = static_cast<int>(sizeof(float));
	*reinterpret_cast<uint8_t**>(arr + SP_ARRAYPROP) = elem;

	*reinterpret_cast<uint8_t**>(table + ST_PROPS) = np;
	*reinterpret_cast<int*>(table + ST_NPROPS) = nProps + 2;
	return true;
}

void HoverVehicle_ApplySend(void** tables, int count)
{
	(void)tables;
	(void)count;

	if (!s_canonTmpl[10] || !DTExtend_FindCleanTemplateProp(0))
	{
		Warning(eDLL_T::ENGINE, "[HOVER] no DataTable/int template captured -- hover arrays not sent\n");
		return;
	}

	static const DTExtendProxyFn kAbilityEnt[2] = { &PxHover_AbilityEnt<0>, &PxHover_AbilityEnt<1> };
	static const DTExtendProxyFn kAbilityInt[2] = { &PxHover_AbilityInt<0>, &PxHover_AbilityInt<1> };
	static const DTExtendProxyFn kVehPlayers[4] = {
		&PxHover_VehiclePlayer<0>, &PxHover_VehiclePlayer<1>, &PxHover_VehiclePlayer<2>, &PxHover_VehiclePlayer<3> };
	static const DTExtendProxyFn kPlayerVehicles[2] = { &PxHover_PlayerVehicle0, &PxHover_PlayerVehicle1 };

	uint8_t* const pVeh = DTExtend_FindTableByName("DT_PlayerVehicle");
	if (pVeh)
	{
		uint8_t slot[SP_SIZE];
		if (HoverSend_BuildSeatTable(slot))
			HoverSend_InsertSlot(pVeh, slot);
		if (HoverSend_BuildIntArray(slot, "m_abilityAttachmentEnts", 2, kAbilityEnt))
			HoverSend_InsertSlot(pVeh, slot);
		if (HoverSend_BuildIntArray(slot, "m_abilityAttachmentInts", 2, kAbilityInt))
			HoverSend_InsertSlot(pVeh, slot);
		if (HoverSend_BuildIntArray(slot, "m_vehiclePlayers", 4, kVehPlayers))
			HoverSend_InsertSlot(pVeh, slot);
		HoverSend_AppendScalar(pVeh, 9, "m_hoverVehicleLastBoostEffectTime", &PxHover_LastBoostEffectTime);
		HoverSend_AppendScalar(pVeh, 1, "m_hoverVehicleStunDuration", &PxHover_StunDuration);
		HoverSend_AppendScalar(pVeh, 1, "m_hoverVehicleStunDebounce", &PxHover_StunDebounce);
		// The flags go out in 2 bits, too few for the health pool bit, and nothing sets it.
		uint8_t* const props = *reinterpret_cast<uint8_t**>(pVeh + ST_PROPS);
		const int nFlagsIdx = DTExtend_FindExistingPropIdx(props, *reinterpret_cast<int*>(pVeh + ST_NPROPS), "m_vehicleFlags");
		if (nFlagsIdx >= 0)
		{
			uint8_t* const pFlags = props + static_cast<size_t>(nFlagsIdx) * SP_SIZE;
			*reinterpret_cast<int*>(pFlags + SP_NBITS) = 8;
			*reinterpret_cast<uintptr_t*>(pFlags + 0x60) = reinterpret_cast<uintptr_t>(&PxHover_Flags);
		}
		else
			Warning(eDLL_T::ENGINE, "[HOVER] m_vehicleFlags not in DT_PlayerVehicle -- the HUD shows no vehicle health\n");
		DTExtend_FixParentTablesInTree(pVeh);
	}

	uint8_t* const pExcl = DTExtend_FindTableByName("DT_VehicleDriverExclusive");
	if (pExcl)
	{
		struct Scalar_t { int nType; const char* pszName; DTExtendProxyFn pfn; };
		static const Scalar_t kExcl[] =
		{
			{ 2, "m_hoverVehicleSmoothTilt", &PxHover_SmoothTilt },
			{ 2, "m_hoverVehicleSmoothTiltVelocity", &PxHover_SmoothTiltVel },
			{ 1, "m_hoverVehicleSmoothYaw", &PxHover_SmoothYaw },
			{ 1, "m_hoverVehicleSmoothYawVelocity", &PxHover_SmoothYawVel },
			{ 2, "m_hoverVehicleLookAheadAcceleration", &PxHover_LookAhead },
			{ 0, "m_hoverVehicleDebugFlyMode", &PxHover_DebugFly },
			{ 2, "m_hoverVehiclePhysPush", &PxHover_PhysPush },
			{ 1, "m_hoverVehicleMaxSpeed", &PxHover_MaxSpeed },
			{ 2, "m_hoverVehicleAccel", &PxHover_Accel },
			{ 2, "m_hoverVehicleDecel", &PxHover_Decel },
			{ 1, "m_hoverVehicleDecelPowerBraking", &PxHover_DecelPowerBrake },
			{ 1, "m_hoverVehicleAirAccel", &PxHover_AirAccel },
			{ 1, "m_hoverVehicleBoostMin", &PxHover_BoostMin },
			{ 1, "m_hoverVehicleBoostMax", &PxHover_BoostMax },
			{ 1, "m_hoverVehicleBoostCooldown", &PxHover_BoostCooldown },
			{ 1, "m_hoverVehicleBoostPartialCooldown", &PxHover_BoostPartialCooldown },
			{ 1, "m_hoverVehicleBoostRegenRate", &PxHover_BoostRegenRate },
			{ 1, "m_hoverVehicleTotalBoostTime", &PxHover_TotalBoostTime },
			{ 1, "m_hoverVehicleUsedBoostTime", &PxHover_UsedBoostTime },
			{ 1, "m_hoverVehicleBoostCollisionTime", &PxHover_BoostCollisionTime },
			{ 0, "m_hoverVehicleJumpToExit", &PxHover_JumpToExit },
			{ 1, "m_hoverVehicleJumpSpeed", &PxHover_JumpSpeed },
			{ 1, "m_hoverVehicleJumpBoostCost", &PxHover_JumpBoostCost },
			{ 1, "m_hoverVehicleLastJumpTime", &PxHover_LastJumpTime },
			{ 1, "m_hoverVehicleJumpDebounceDuration", &PxHover_JumpDebounce },
			{ 0, "m_hoverVehicleIsBoosting", &PxHover_IsBoosting },
			{ 0, "m_hoverVehicleIsGliding", &PxHover_IsGliding },
			{ 0, "m_jumpEffectsStarted", &PxHover_JumpEffectsStarted },
			{ 1, "m_hoverVehicleLastGlideStartTime", &PxHover_LastGlideStartTime },
			{ 1, "m_hoverVehicleAirStartTime", &PxHover_AirStartTime },
			{ 1, "m_hoverVehicleGlideDuration", &PxHover_GlideDuration },
			{ 1, "m_hoverVehicleLastGlideEndTime", &PxHover_LastGlideEndTime },
			{ 0, "m_inputHeldPostJump", &PxHover_InputHeldPostJump },
			{ 0, "m_hoverVehicleDriverInFreelook", &PxHover_DriverFreelook },
			{ 0, "m_gravityLiftActive", &PxHover_GravityLiftActive },
			{ 1, "m_gravityLiftEnterTime", &PxHover_GravityLiftEnterTime },
			{ 1, "m_gravityLiftExitTime", &PxHover_GravityLiftExitTime },
		};
		int nAdded = 0;
		for (const Scalar_t& s : kExcl)
			nAdded += HoverSend_AppendScalar(pExcl, s.nType, s.pszName, s.pfn) ? 1 : 0;

		// Last, so no later realloc of this props array moves the element template.
		const uint8_t* const pArrDonor = HoverSend_FindArrayDonor(pVeh, "m_vehiclePlayers");
		const bool bOffsets = HoverSend_AppendFloatArray(pExcl, pArrDonor,
			"m_hoverVehicleHoverOffsetPrev", 4, &PxHover_HoverOffsetPrev);
		DTExtend_FixParentTablesInTree(pExcl);
		Msg(eDLL_T::ENGINE, "[HOVER] DT_VehicleDriverExclusive: %d of %d scalars, hover offsets array %s\n",
			nAdded, static_cast<int>(sizeof(kExcl) / sizeof(kExcl[0])), bOffsets ? "sent" : "NOT sent");
	}

	uint8_t* const pPlayer = DTExtend_FindTableByName("DT_Player");
	if (pPlayer)
	{
		uint8_t slot[SP_SIZE];
		if (HoverSend_BuildIntArray(slot, "m_playerVehicles", 2, kPlayerVehicles))
			HoverSend_InsertSlot(pPlayer, slot);
		DTExtend_FixParentTablesInTree(pPlayer);
	}

	Msg(eDLL_T::ENGINE, "[HOVER] send tables applied\n");
}
