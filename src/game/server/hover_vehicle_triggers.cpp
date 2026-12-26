//=============================================================================//
//
// Purpose: hover vehicle trigger touch and the forces touched triggers apply --
// jump pad, gravity lift, black hole, slide gate, slip.
//
//=============================================================================//
#include "core/stdafx.h"

#include "hover_vehicle_triggers.h"
#include "hover_vehicle.h"
#include "hover_vehicle_fx.h"
#include "jumppad_parity.h"
#include "slip_touch_wire.h"
#include "slide_gate_launch.h"
#include "trigger_cannon.h"
#include "baseentity.h"
#include "game/shared/dt_extend.h"
#include "game/shared/sdk_entity_state.h"
#include "rtech/playlists/playlists.h"
#include "mathlib/mathlib.h"
#include <cmath>
#include <cstring>

#include "game/server/game_globals.h"

//-----------------------------------------------------------------------------
class CHoverTriggerAccess : public CBaseEntity
{
public:
	using CBaseEntity::m_hMoveParent;
	using CBaseEntity::m_localAngles;
};

// CBaseEntity (server half).
static constexpr ptrdiff_t kEntTriggerTypeIgnore = 1444; // trigger types the entity never touches
static constexpr ptrdiff_t kEntRealms = 2792;            // uint64

// CTriggerCylinderHeavy (server half).
static constexpr ptrdiff_t kTrigSpawnFlags = 0x5B4;
static constexpr ptrdiff_t kTrigFilterMask = 0xCB0; // uint64
static constexpr ptrdiff_t kTrigRadius = 0xD10;
static constexpr ptrdiff_t kTrigVertOverride = 0xD24;
static constexpr ptrdiff_t kTrigLaunchPower = 0xD28;
static constexpr ptrdiff_t kTrigType = 0xD38;
static constexpr ptrdiff_t kTrigLaunchDir = 0xD58;

// CTriggerSlip (server half).
static constexpr ptrdiff_t kSlipDirection = 3296;
static constexpr ptrdiff_t kSlipSpeed = 3308;
static constexpr ptrdiff_t kSlipAcceleration = 3312;

static constexpr int kTrigTypeJumpPad = 1;
static constexpr int kTrigTypeGravityLift = 4;
static constexpr int kTrigTypeBlackhole = 8;

static constexpr int kSpawnFlagEverything = 0x40;
static constexpr uint64_t kFilterPlayerVehicle = 0x400;
static constexpr uint64_t kFilterTeamImc = 0x800;      // team 3
static constexpr uint64_t kFilterTeamMilitia = 0x1000; // team 2
static constexpr uint64_t kFilterTeamNeutral = 0x2000;
static constexpr uint64_t kFilterTeamOther = 0x8000;
static constexpr uint64_t kFilterAlive = 0x40000;
static constexpr uint64_t kFilterDead = 0x80000;

static constexpr int kEdictEntityBase = 0x7808; // gpGlobals->m_pEdicts[edict + base] is the entity
static constexpr int kMaxOverlaps = 64;
static constexpr float kSmallestLength = 1.1754944e-38f;

// A lift that let the vehicle go takes it again only after this long.
static constexpr float kLiftReentryDelay = 1.8f;
static constexpr float kLaunchDebounce = 1.0f;

template <class T>
static inline T HoverTrig_Read(const void* p, ptrdiff_t nOff)
{
	return *reinterpret_cast<const T*>(static_cast<const char*>(p) + nOff);
}

static void* HoverTrig_Resolve(int32_t nHandle)
{
	if (nHandle == -1)
		return nullptr;
	return SDKEntityState_Resolve(SDKEntityHandle(static_cast<uint32_t>(nHandle)), ESide::Server);
}

static int32_t HoverTrig_Handle(const void* pEnt)
{
	return static_cast<int32_t>(SDKEntityState_GetHandle(pEnt).Raw());
}

static void* HoverTrig_EntityFromEdict(uint16_t nEdict)
{
	if (!gpGlobals || !gpGlobals->m_pEdicts || nEdict == 0xFFFF)
		return nullptr;
	return reinterpret_cast<void*>(gpGlobals->m_pEdicts[nEdict + kEdictEntityBase]);
}

// Resolved once the datatables are extended: 0 not tried, -1 absent.
static int HoverTrig_PropOffset(const char* pszName, int* pSlot)
{
	if (*pSlot != 0)
		return *pSlot;
	const int nOff = DTExtend_GetOffset("DT_TriggerCylinderHeavy", pszName);
	*pSlot = nOff > 0 ? nOff : -1;
	if (nOff <= 0)
		Warning(eDLL_T::SERVER, "[HOVER] trigger field %s unresolved -- that trigger force does not reach hover vehicles\n", pszName);
	return *pSlot;
}

static bool HoverTrig_TeamFiltersOn(void)
{
	const char* const psz = Playlists_GetCurrentVar("triggers_allow_team_filters");
	if (!psz || !psz[0])
		return false;
	if (V_stricmp(psz, "true") == 0)
		return true;
	if (V_stricmp(psz, "false") == 0)
		return false;
	return atoi(psz) != 0;
}

// The heavy cylinder's entry test for an entity that is a player vehicle.
static bool HoverTrig_CylinderAccepts(const void* pTrig, const void* pVehicle)
{
	const int nType = HoverTrig_Read<int32_t>(pTrig, kTrigType);
	if ((HoverTrig_Read<int32_t>(pVehicle, kEntTriggerTypeIgnore) & nType) != 0)
		return false;
	if ((HoverTrig_Read<uint64_t>(pVehicle, kEntRealms) & HoverTrig_Read<uint64_t>(pTrig, kEntRealms)) == 0)
		return false;
	if ((HoverTrig_Read<int32_t>(pTrig, kTrigSpawnFlags) & kSpawnFlagEverything) != 0)
		return true;

	const uint64_t nMask = HoverTrig_Read<uint64_t>(pTrig, kTrigFilterMask);
	if ((nMask & kFilterPlayerVehicle) == 0)
		return false;

	const CBaseEntity* const pEnt = static_cast<const CBaseEntity*>(pVehicle);
	if (HoverTrig_TeamFiltersOn())
	{
		const int nTeam = pEnt->Diag_TeamNum();
		uint64_t nTeamBit = kFilterTeamOther;
		if (nTeam == 3)
			nTeamBit = kFilterTeamImc;
		else if (nTeam == 2)
			nTeamBit = kFilterTeamMilitia;
		else if (nTeam == 0 || nTeam == 1)
			nTeamBit = kFilterTeamNeutral;
		if ((nMask & nTeamBit) == 0)
			return false;
	}
	return (nMask & (pEnt->Diag_LifeState() == 0 ? kFilterAlive : kFilterDead)) != 0;
}

static bool HoverTrig_Listed(const int32_t* pList, int nCount, const void* pEnt)
{
	for (int i = 0; i < nCount; ++i)
	{
		if (HoverTrig_Resolve(pList[i]) == pEnt)
			return true;
	}
	return false;
}

static bool HoverTrig_Among(void* const* ppEnts, int nCount, const void* pEnt)
{
	for (int i = 0; i < nCount; ++i)
	{
		if (ppEnts[i] == pEnt)
			return true;
	}
	return false;
}

void HoverTriggers_Touch(void* pVehicle, HoverVehicleState* pState)
{
	if (!pVehicle || !pState)
		return;

	uint16_t hits[kMaxOverlaps];
	const int nHits = JumpPad_OverlappedTriggers(pVehicle, hits, kMaxOverlaps);
	if (nHits < 0)
	{
		static bool s_bWarned = false;
		if (!s_bWarned)
		{
			s_bWarned = true;
			Warning(eDLL_T::SERVER, "[HOVER] trigger overlap query unavailable -- jump pads, lifts, black holes, "
				"slide gates and slip triggers do not act on hover vehicles\n");
		}
		return;
	}

	void* touched[kMaxOverlaps];
	int nTouched = 0;
	for (int i = 0; i < nHits; ++i)
	{
		void* const pEnt = HoverTrig_EntityFromEdict(hits[i]);
		if (pEnt && pEnt != pVehicle)
			touched[nTouched++] = pEnt;
	}

	// A trigger the vehicle left drops out; the cylinder list closes the gap in order,
	// the slip list moves its last entry into it.
	for (int i = pState->m_nTouchTriggerCount - 1; i >= 0; --i)
	{
		void* const pTrig = HoverTrig_Resolve(pState->m_nTouchTriggers[i]);
		if (pTrig && HoverTrig_Among(touched, nTouched, pTrig))
			continue;
		const int nAfter = pState->m_nTouchTriggerCount - i - 1;
		if (nAfter > 0)
			memmove(&pState->m_nTouchTriggers[i], &pState->m_nTouchTriggers[i + 1], static_cast<size_t>(nAfter) * sizeof(int32_t));
		--pState->m_nTouchTriggerCount;
	}
	for (int i = pState->m_nSlipTriggerCount - 1; i >= 0; --i)
	{
		void* const pTrig = HoverTrig_Resolve(pState->m_nSlipTriggers[i]);
		if (pTrig && HoverTrig_Among(touched, nTouched, pTrig))
			continue;
		pState->m_nSlipTriggers[i] = pState->m_nSlipTriggers[pState->m_nSlipTriggerCount - 1];
		--pState->m_nSlipTriggerCount;
	}

	for (int i = 0; i < nTouched; ++i)
	{
		void* const pTrig = touched[i];
		if (JumpPad_IsHeavyCylinder(pTrig))
		{
			if (!HoverTrig_CylinderAccepts(pTrig, pVehicle)
				|| HoverTrig_Listed(pState->m_nTouchTriggers, pState->m_nTouchTriggerCount, pTrig))
				continue;
			// A full list drops its oldest entry and does not take the new one.
			if (pState->m_nTouchTriggerCount == HOVER_VEHICLE_TOUCH_TRIGGERS)
			{
				memmove(&pState->m_nTouchTriggers[0], &pState->m_nTouchTriggers[1],
					static_cast<size_t>(HOVER_VEHICLE_TOUCH_TRIGGERS - 1) * sizeof(int32_t));
				--pState->m_nTouchTriggerCount;
				continue;
			}
			pState->m_nTouchTriggers[pState->m_nTouchTriggerCount++] = HoverTrig_Handle(pTrig);
		}
		else if (SlipTouchWire_IsSlipTriggerEntity(pTrig))
		{
			if (pState->m_nSlipTriggerCount == HOVER_VEHICLE_SLIP_TRIGGERS
				|| HoverTrig_Listed(pState->m_nSlipTriggers, pState->m_nSlipTriggerCount, pTrig))
				continue;
			pState->m_nSlipTriggers[pState->m_nSlipTriggerCount++] = HoverTrig_Handle(pTrig);
		}
	}
}

// A trigger riding the vehicle itself never acts on it.
static bool HoverTrig_RidesVehicle(void* pTrig, const void* pVehicle)
{
	void* pWalk = pTrig;
	int nSafety = 0;
	while (pWalk && nSafety++ < 64)
	{
		if (pWalk == pVehicle)
			return true;
		pWalk = HoverTrig_Resolve(static_cast<int32_t>(static_cast<CHoverTriggerAccess*>(static_cast<CBaseEntity*>(pWalk))->m_hMoveParent.ToInt()));
	}
	return false;
}

static void HoverTrig_JumpPad(HoverVehicleState* pState, void* pTrig, float flNow, const Vector3D& forward, Vector3D& vel)
{
	if ((pState->m_flJumpPadUseTime + kLaunchDebounce) >= flNow)
		return;
	pState->m_flJumpPadUseTime = flNow;

	// Only the upward share of the launch direction is used. A pad without one launches
	// straight up or down by the sign of its vertical override.
	const Vector3D dir = HoverTrig_Read<Vector3D>(pTrig, kTrigLaunchDir);
	Vector3D world(0.0f, 0.0f, HoverTrig_Read<float>(pTrig, kTrigVertOverride));
	if (dir.x != 0.0f || dir.y != 0.0f || dir.z != 0.0f)
	{
		const Vector3D& ang = static_cast<CHoverTriggerAccess*>(static_cast<CBaseEntity*>(pTrig))->m_localAngles;
		matrix3x4_t m;
		AngleMatrix(QAngle(ang.x, ang.y, ang.z), m);
		VectorRotate(dir, m, world);
	}
	const float flInv = 1.0f / fmaxf(sqrtf((float)((float)(world.x * world.x) + (float)(world.y * world.y)) + (float)(world.z * world.z)), kSmallestLength);
	const float flUp = (float)(flInv * world.z) * HoverTrig_Read<float>(pTrig, kTrigLaunchPower);

	// A near-standing car is also nudged forward off the pad.
	const float flX = vel.x * 0.94999999f;
	const float flY = vel.y * 0.94999999f;
	if (sqrtf((float)(flY * flY) + (float)(flX * flX)) >= 50.0f)
	{
		vel.x = flX;
		vel.y = flY;
	}
	else
	{
		vel.x = (float)(forward.x * 50.0f) + flX;
		vel.y = flY + (float)(forward.y * 50.0f);
	}
	vel.z = flUp;
}

static bool HoverTrig_SlideGate(HoverVehicleState* pState, void* pTrig, float flNow, Vector3D& vel)
{
	if (!((pState->m_flJumpPadUseTime + kLaunchDebounce) < flNow))
		return false;
	pState->m_flJumpPadUseTime = flNow;

	const float flPower = HoverTrig_Read<float>(pTrig, kTrigLaunchPower);
	const float flInv = 1.0f / fmaxf(sqrtf((float)((float)(vel.x * vel.x) + (float)(vel.y * vel.y)) + (float)(vel.z * vel.z)), kSmallestLength);
	const Vector3D in = vel;
	vel.z = (float)((float)(flInv * in.z) * flPower) * 1.75f;
	vel.x = (float)((float)(in.x * flInv) * flPower) * 1.75f;
	vel.y = (float)((float)(in.y * flInv) * flPower) * 1.75f;
	return true;
}

// Returns true while this lift carries the vehicle.
static bool HoverTrig_GravityLift(HoverVehicleState* pState, void* pTrig, float flNow, const Vector3D& forward, Vector3D& vel)
{
	static int s_nUpSpeed = 0;
	static int s_nEjectUp = 0;
	static int s_nEjectForward = 0;
	static int s_nMaxHover = 0;
	if (HoverTrig_PropOffset("m_gravityLiftUpSpeed", &s_nUpSpeed) <= 0
		|| HoverTrig_PropOffset("m_gravityLiftEjectUpSpeed", &s_nEjectUp) <= 0
		|| HoverTrig_PropOffset("m_gravityLiftEjectForwardSpeed", &s_nEjectForward) <= 0
		|| HoverTrig_PropOffset("m_gravityLiftMaxHoverTime", &s_nMaxHover) <= 0)
		return false;

	if (!((float)(flNow - pState->m_flGravityLiftExitTime) >= kLiftReentryDelay))
		return false;

	vel.z = HoverTrig_Read<float>(pTrig, s_nUpSpeed);

	if (!HoverVehicle_GravityLiftEjects())
		return true;

	if (!pState->m_bGravityLiftActive)
	{
		pState->m_bGravityLiftActive = true;
		pState->m_flGravityLiftEnterTime = flNow;
		return true;
	}
	if (!((float)(flNow - pState->m_flGravityLiftEnterTime) > HoverTrig_Read<float>(pTrig, s_nMaxHover)))
		return true;

	// Held too long: thrown out along its travel, or forward when it has none.
	const float flInv = 1.0f / fmaxf(sqrtf((float)((float)(vel.x * vel.x) + (float)(vel.y * vel.y)) + 0.0f), kSmallestLength);
	Vector3D out(vel.x * flInv, vel.y * flInv, flInv * 0.0f);
	if (out.x == 0.0f && out.y == 0.0f && out.z == 0.0f)
		out = forward;
	const float flForward = HoverTrig_Read<float>(pTrig, s_nEjectForward) * 1.5f;
	const float flUp = HoverTrig_Read<float>(pTrig, s_nEjectUp) * 1.5f;
	vel.x = (float)(out.x * flForward) + (float)(flUp * 0.0f);
	vel.y = (float)(out.y * flForward) + (float)(flUp * 0.0f);
	vel.z = (float)(flForward * out.z) + flUp;
	return true;
}

static void HoverTrig_Blackhole(void* pTrig, bool bHasDriver, const Vector3D& origin, Vector3D& vel)
{
	static int s_nInnerRadius = 0;
	static int s_nOuterPull = 0;
	if (HoverTrig_PropOffset("m_blackholeInnerRadius", &s_nInnerRadius) <= 0
		|| HoverTrig_PropOffset("m_blackholeOuterPullSpeed", &s_nOuterPull) <= 0)
		return;

	TriggerPass_EnsureAbsOrigin(pTrig);
	const Vector3D& centre = static_cast<const CBaseEntity*>(pTrig)->Diag_AbsOrigin();
	Vector3D to(centre.x - origin.x, centre.y - origin.y, centre.z - origin.z);
	const float flDist = sqrtf((float)((float)(to.y * to.y) + (float)(to.x * to.x)) + (float)(to.z * to.z));
	const float flInv = 1.0f / fmaxf(flDist, kSmallestLength);
	to.x = to.x * flInv;
	to.y = to.y * flInv;
	to.z = to.z * flInv;

	// Pull grows from nothing at the inner radius to full at the trigger's edge; a driven
	// car resists most of it.
	float flPull = 0.0f;
	const float flInner = HoverTrig_Read<float>(pTrig, s_nInnerRadius);
	if (flDist > flInner)
	{
		const float flOuter = HoverTrig_Read<float>(pTrig, kTrigRadius);
		float flSpeed = HoverTrig_Read<float>(pTrig, s_nOuterPull);
		if (flInner == flOuter)
		{
			if ((float)(flDist - flOuter) < 0.0f)
				flSpeed = 0.0f;
		}
		else
			flSpeed = (float)((float)(flSpeed - 0.0f) * fminf(fmaxf((float)(flDist - flInner) / (float)(flOuter - flInner), 0.0f), 1.0f)) + 0.0f;
		flPull = bHasDriver ? (flSpeed * 0.15000001f) : (flSpeed * 0.5f);
	}
	const float flZ = (float)(to.z * flPull) + vel.z;
	vel.x = (float)(to.x * flPull) + vel.x;
	vel.y = (float)(to.y * flPull) + vel.y;
	vel.z = flZ;
}

void HoverTriggers_ApplyForces(void* pVehicle, HoverVehicleState* pState, void* pDriver,
	float flNow, const Vector3D& origin, const Vector3D& forward, Vector3D& vel)
{
	if (!pVehicle || !pState)
		return;
	const bool bHasDriver = pDriver != nullptr;

	void* trigs[HOVER_VEHICLE_TOUCH_TRIGGERS];
	int nTypes[HOVER_VEHICLE_TOUCH_TRIGGERS];
	const int nCount = pState->m_nTouchTriggerCount;
	for (int i = 0; i < nCount; ++i)
	{
		void* const pTrig = HoverTrig_Resolve(pState->m_nTouchTriggers[i]);
		trigs[i] = (pTrig && JumpPad_IsHeavyCylinder(pTrig) && !HoverTrig_RidesVehicle(pTrig, pVehicle)) ? pTrig : nullptr;
		nTypes[i] = trigs[i] ? HoverTrig_Read<int32_t>(trigs[i], kTrigType) : 0;
	}

	for (int i = 0; i < nCount; ++i)
	{
		if (nTypes[i] == kTrigTypeJumpPad)
			HoverTrig_JumpPad(pState, trigs[i], flNow, forward, vel);
	}

	bool bLifted = false;
	for (int i = 0; i < nCount; ++i)
	{
		if (nTypes[i] == kTrigTypeGravityLift && HoverTrig_GravityLift(pState, trigs[i], flNow, forward, vel))
			bLifted = true;
	}
	if (!bLifted)
	{
		if (pState->m_bGravityLiftActive)
			pState->m_flGravityLiftExitTime = flNow;
		pState->m_bGravityLiftActive = false;
	}

	for (int i = 0; i < nCount; ++i)
	{
		if (nTypes[i] == kTrigTypeBlackhole)
			HoverTrig_Blackhole(trigs[i], bHasDriver, origin, vel);
	}

	for (int i = 0; i < nCount; ++i)
	{
		if (nTypes[i] == TRIGGER_TYPE_SLIDE_GATE && HoverTrig_SlideGate(pState, trigs[i], flNow, vel))
		{
			HoverFx_BoostBurst(pVehicle, pDriver, pState);
			HoverFx_Sound(pVehicle, pDriver, pState, HOVER_SOUND_BOOST);
		}
	}
}

// The slip direction on the ground: the downhill heading of the surface, unless the
// trigger names its own and the ground is level, has no normal, or slopes against it.
static Vector3D HoverTrig_SlipDirection(const Vector3D& trigDir, const Vector3D& normal)
{
	const Vector3D down(0.0f, 0.0f, -1.0f);

	const float flNormalDown = (float)((float)(down.x * normal.x) + (float)(down.y * normal.y)) + (float)(down.z * normal.z);
	const float flSx = normal.x - (float)(down.x * flNormalDown);
	const float flSy = normal.y - (float)(down.y * flNormalDown);
	const float flSz = normal.z - (float)(down.z * flNormalDown);
	const float flInvS = 1.0f / fmaxf(sqrtf((float)((float)(flSy * flSy) + (float)(flSx * flSx)) + (float)(flSz * flSz)), kSmallestLength);
	Vector3D out(flInvS * flSx, flInvS * flSy, flInvS * flSz);

	const float flTrigDown = (float)((float)(trigDir.y * down.y) + (float)(trigDir.x * down.x)) + (float)(trigDir.z * down.z);
	const float flTx = trigDir.x - (float)(down.x * flTrigDown);
	const float flTy = trigDir.y - (float)(down.y * flTrigDown);
	const float flTz = trigDir.z - (float)(down.z * flTrigDown);
	const float flLenT = sqrtf((float)((float)(flTy * flTy) + (float)(flTx * flTx)) + (float)(flTz * flTz));
	const float flInvT = 1.0f / fmaxf(flLenT, kSmallestLength);
	Vector3D own(0.0f, 0.0f, 0.0f);
	if (flLenT > 0.0f)
		own = Vector3D(flTx * flInvT, flTy * flInvT, flTz * flInvT);

	if (fmax(fmax(fabs(own.x), fabs(own.y)), fabs(own.z)) > 0.009999999776482582
		&& (fmax(fmax(fabs(normal.x), fabs(normal.y)), fabs(normal.z)) <= 0.009999999776482582
			|| (float)((float)((float)(-down.x * normal.x) - (float)(normal.y * down.y)) - (float)(normal.z * down.z)) > 0.89999998f
			|| (float)((float)((float)(own.y * out.y) + (float)(own.x * out.x)) + (float)(own.z * out.z)) < -0.5f))
		out = own;
	return out;
}

bool HoverTriggers_Slip(const HoverVehicleState* pState, const Vector3D& vel, const Vector3D& groundNormal,
	float flDt, float* pSpeed, Vector3D* pDir)
{
	if (!pState || !pSpeed || !pDir)
		return false;

	void* pTrig = nullptr;
	for (int i = pState->m_nSlipTriggerCount - 1; i >= 0 && !pTrig; --i)
	{
		pTrig = HoverTrig_Resolve(pState->m_nSlipTriggers[i]);
		if (pTrig && !SlipTouchWire_IsSlipTriggerEntity(pTrig))
			pTrig = nullptr;
	}
	if (!pTrig)
		return false;

	const Vector3D dir = HoverTrig_SlipDirection(HoverTrig_Read<Vector3D>(pTrig, kSlipDirection), groundNormal);
	if (fmaxf(fmaxf(fabsf(dir.x), fabsf(dir.y)), fabsf(dir.z)) == 0.0f)
		return false;

	const float flMax = HoverTrig_Read<float>(pTrig, kSlipSpeed);
	float flAlong = (float)((float)(dir.y * vel.y) + (float)(dir.x * vel.x)) + (float)(dir.z * vel.z);
	if (flMax > flAlong)
		flAlong = fminf((float)(flDt * HoverTrig_Read<float>(pTrig, kSlipAcceleration)) + flAlong, flMax);
	*pSpeed = flAlong;
	*pDir = dir;
	return true;
}
