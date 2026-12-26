//=============================================================================//
//
// Purpose: staged projectile flight on the dedi physics-toss move.
//
// A weapon with projectile_gravity_scale_time_2 and _time_final both set flies
// three stages (base, _2, _final) of gravity plus a constant air-friction
// deceleration, split between horizontal speed and rising speed by the launch
// direction. The dedi only knows drag + one gravity scale, so those weapons
// (bunker buster, cluster launchers, charge gauntlet, ...) flew far past the
// arc the client draws.
//
//=============================================================================//
#include "core/stdafx.h"

#include "tier1/cvar.h"
#include "public/const.h"
#include "public/edict.h"
#include "projectile_gravity_flight.h"
#include "weapon_kv_s21_ext.h"
#include "game/server/game_globals.h"
#include "game/shared/dt_extend.h"
#include "game/shared/sdk_entity_state.h"

#include <cmath>

static ConVar bridge_projectile_gravity_flight("bridge_projectile_gravity_flight", "1", FCVAR_RELEASE,
	"Fly projectiles with the weapon's staged gravity and air friction (projectile_gravity_scale_2/_final, projectile_air_friction*).");

static ConVar bridge_projectile_gravity_flight_diag("bridge_projectile_gravity_flight_diag", "1", FCVAR_DEVELOPMENTONLY,
	"Log each new staged-flight projectile ([GRAV-FLIGHT], rate-limited).");

// Server-half CBaseEntity.
static constexpr ptrdiff_t PGF_OFF_EFLAGS      = 0x230; // m_iEFlags; 0x1000 = abs velocity dirty
static constexpr ptrdiff_t PGF_OFF_FLAGS       = 0x234; // m_fFlags; 1 = on ground
static constexpr ptrdiff_t PGF_OFF_BASEVEL     = 0x3CC; // m_vecBaseVelocity
static constexpr ptrdiff_t PGF_OFF_ABSVEL      = 0x3DC; // m_vecAbsVelocity
static constexpr ptrdiff_t PGF_OFF_SERVERCLASS = 0x50;
static constexpr ptrdiff_t PGF_VT_GRAVITYSCALE = 1272;  // float GetGravityScale()
// Server-half CProjectile.
static constexpr ptrdiff_t PGF_OFF_MODBITS     = 0x120C; // u32 m_modBitfield at fire time
static constexpr ptrdiff_t PGF_OFF_WEAPON      = 0x1224; // EHANDLE of the firing weapon
// Server-half CWeaponX.
static constexpr ptrdiff_t PGF_WEAPON_OFF_NAME = 0x15B0;

static void(__fastcall* v_PhysicsAddGravityMove)(void* pEnt, float* pMove, float flDt) = nullptr;
static void(__fastcall* v_CalcAbsoluteVelocity)(void* pEnt) = nullptr;
static void(__fastcall* v_SetAbsVelocity)(void* pEnt, const float* pVel) = nullptr;

struct GravityFlight_s
{
	uint32_t hEnt;        // raw EHANDLE; a reused slot carries a new serial
	bool     bFlies;
	float    flLaunchTime;
	float    vLaunch[3];
	float    flGravity[3]; // base, stage 2, final (units/s^2)
	float    flFriction[3];
	float    flStage1;     // projectile_gravity_scale_time_2
	float    flStage2;     // projectile_gravity_scale_time_final: stage 2 duration
};
static GravityFlight_s s_flights[NUM_ENT_ENTRIES];

struct ProjClassCache_s
{
	const void* pServerClass;
	bool        bProjectile;
};
static ProjClassCache_s s_classCache[32];
static int s_nClassCache = 0;

static ConVar* s_pGravityVar = nullptr;
static volatile LONG s_nLogged = 0;

static float GravityFlight_SvGravity(void)
{
	if (!s_pGravityVar && g_pCVar)
		s_pGravityVar = g_pCVar->FindVar("sv_gravity");
	const float fl = s_pGravityVar ? s_pGravityVar->GetFloat() : 750.0f;
	return std::isfinite(fl) ? fl : 750.0f;
}

static bool GravityFlight_IsProjectile(const void* pEnt)
{
	const void* const pClass = *reinterpret_cast<const void* const*>(static_cast<const uint8_t*>(pEnt) + PGF_OFF_SERVERCLASS);
	if (!pClass)
		return false;
	for (int i = 0; i < s_nClassCache; ++i)
	{
		if (s_classCache[i].pServerClass == pClass)
			return s_classCache[i].bProjectile;
	}
	const bool bProjectile = DTExtend_EntityHasSendTable(pEnt, "DT_Projectile");
	if (s_nClassCache < static_cast<int>(SDK_ARRAYSIZE(s_classCache)))
		s_classCache[s_nClassCache++] = { pClass, bProjectile };
	return bProjectile;
}

// One stage: friction decelerates horizontal speed by the launch's horizontal
// share and rising speed by the rest; gravity acts on z throughout.
static void GravityFlight_ApplyStage(const double flDt, const double flGravity, const double flFriction,
	float* vel, float* disp, const float* vLaunch)
{
	double flTime = flDt;
	const double flRise = vLaunch[2] > 0.0f ? vLaunch[2] : 0.0;
	const double flLaunchH = std::sqrt(static_cast<double>(vLaunch[0]) * vLaunch[0] + static_cast<double>(vLaunch[1]) * vLaunch[1]);
	const double flShareH = (flLaunchH + flRise > 0.0) ? flLaunchH / (flLaunchH + flRise) : 0.0;
	const double flFrictionH = flShareH * flFriction;
	const double flFrictionV = (1.0 - flShareH) * flFriction;

	const float vx = vel[0];
	const float vy = vel[1];
	const float flSpeedH = std::sqrt(vx * vx + vy * vy);
	if (flSpeedH > 0.0f)
	{
		double flMoveTime = flTime;
		double flNewSpeed = flSpeedH - flFrictionH * flTime;
		if (flNewSpeed < 0.0)
		{
			flNewSpeed = 0.0;
			flMoveTime = flSpeedH / (flFrictionH * flTime) * flTime;
		}
		const float flScale = static_cast<float>(flNewSpeed / flSpeedH);
		const float flDecel = static_cast<float>(flFrictionH * 0.5 * flMoveTime * flMoveTime);
		disp[0] += vx * static_cast<float>(flMoveTime) - (vx / flSpeedH) * flDecel;
		disp[1] += vy * static_cast<float>(flMoveTime) - (vy / flSpeedH) * flDecel;
		vel[0] = vx * flScale;
		vel[1] = vy * flScale;
	}

	const double vz = vel[2];
	double flZ;
	if (vz <= 0.0)
	{
		flZ = vz * flTime + disp[2];
	}
	else
	{
		const double flDecel = flFrictionV + flGravity;
		double flRiseTime = flTime;
		double flNewVz = vz - flDecel * flTime;
		if (flNewVz < 0.0)
		{
			flNewVz = 0.0;
			flRiseTime = vz / (flDecel * flTime) * flTime;
		}
		flTime -= flRiseTime;
		vel[2] = static_cast<float>(flNewVz / vz * vel[2]);
		flZ = vz * flRiseTime + disp[2] - flDecel * 0.5 * flRiseTime * flRiseTime;
	}
	disp[2] = static_cast<float>(flZ - flGravity * 0.5 * flTime * flTime);
	vel[2] = static_cast<float>(vel[2] - flTime * flGravity);
}

// Step [airTime - dt, airTime] across the stage boundaries.
static void GravityFlight_Step(const GravityFlight_s& f, const float flCurTime, const float flDt, float* vel, float* disp)
{
	const double flAir = static_cast<double>(flCurTime) - f.flLaunchTime;
	double flRemain = flDt;
	double flStage1Left = f.flStage1 - (flAir - flDt);
	double flStage2Left = (static_cast<double>(f.flStage1) + f.flStage2) - (flAir - flDt);

	if (flStage1Left > 0.0)
	{
		const double t = fmin(flStage1Left, flRemain);
		GravityFlight_ApplyStage(t, f.flGravity[0], f.flFriction[0], vel, disp, f.vLaunch);
		flRemain -= t;
		flStage2Left -= t;
	}
	if (flStage2Left > 0.0 && flRemain > 0.0)
	{
		const double t = fmin(flStage2Left, flRemain);
		GravityFlight_ApplyStage(t, f.flGravity[1], f.flFriction[1], vel, disp, f.vLaunch);
		flRemain -= t;
	}
	if (flRemain > 0.0)
		GravityFlight_ApplyStage(flRemain, f.flGravity[2], f.flFriction[2], vel, disp, f.vLaunch);
}

static GravityFlight_s* GravityFlight_Lookup(void* pEnt, const float* vAbsVel, const float flCurTime, const float flDt)
{
	const uint32_t hEnt = SDKEntityState_GetHandle(pEnt).m_Index;
	GravityFlight_s& f = s_flights[hEnt & (NUM_ENT_ENTRIES - 1)];
	if (f.hEnt == hEnt)
		return f.bFlies ? &f : nullptr;

	f = GravityFlight_s();
	f.hEnt = hEnt;

	const uint8_t* const pBytes = static_cast<const uint8_t*>(pEnt);
	const uint32_t hWeapon = *reinterpret_cast<const uint32_t*>(pBytes + PGF_OFF_WEAPON);
	const void* const pWeapon = SDKEntityState_Resolve(SDKEntityHandle(hWeapon), ESide::Server);
	if (!pWeapon || !DTExtend_EntityHasSendTable(pWeapon, "DT_WeaponX"))
		return nullptr;

	const uint32_t nModBits = *reinterpret_cast<const uint32_t*>(pBytes + PGF_OFF_MODBITS);
	WeaponKVS21Flight_t kv;
	WeaponKVS21Ext_GetFlight(pWeapon, nModBits, &kv);
	if (!kv.Uses())
		return nullptr;

	const float flSvGravity = GravityFlight_SvGravity();
	const float flBaseScale = (*reinterpret_cast<float(__fastcall* const*)(void*)>(
		*reinterpret_cast<const uintptr_t*>(pEnt) + PGF_VT_GRAVITYSCALE))(pEnt);

	f.bFlies = true;
	f.flGravity[0] = flSvGravity * flBaseScale;
	f.flGravity[1] = flSvGravity * kv.Get(WeaponS21Flight_e::GRAVITY_SCALE_2);
	f.flGravity[2] = flSvGravity * kv.Get(WeaponS21Flight_e::GRAVITY_SCALE_FINAL);
	f.flFriction[0] = kv.Get(WeaponS21Flight_e::AIR_FRICTION);
	f.flFriction[1] = kv.Get(WeaponS21Flight_e::AIR_FRICTION_2);
	f.flFriction[2] = kv.Get(WeaponS21Flight_e::AIR_FRICTION_FINAL);
	f.flStage1 = kv.Get(WeaponS21Flight_e::GRAVITY_SCALE_TIME_2);
	f.flStage2 = kv.Get(WeaponS21Flight_e::GRAVITY_SCALE_TIME_FINAL);
	f.vLaunch[0] = vAbsVel[0];
	f.vLaunch[1] = vAbsVel[1];
	f.vLaunch[2] = vAbsVel[2];

	const int nTimeOff = DTExtend_FindNativePropOffset(pEnt, "m_projectileCreationTime");
	const float flCreated = nTimeOff > 0 ? *reinterpret_cast<const float*>(pBytes + nTimeOff) : -1.0f;
	const bool bCreatedValid = std::isfinite(flCreated) && flCreated > 0.0f && flCreated <= flCurTime;
	f.flLaunchTime = bCreatedValid ? flCreated : flCurTime - flDt;

	const LONG n = InterlockedIncrement(&s_nLogged);
	if (n == 1 || (bridge_projectile_gravity_flight_diag.GetBool() && (n <= 64 || (n % 256) == 0)))
	{
		Msg(eDLL_T::SERVER, "[GRAV-FLIGHT] #%ld %.64s mods 0x%X launch %.0f %.0f %.0f age %.3f%s | g %.0f/%.0f/%.0f fric %.0f/%.0f/%.0f stages %.2f+%.2f\n",
			n, static_cast<const char*>(pWeapon) + PGF_WEAPON_OFF_NAME, nModBits,
			f.vLaunch[0], f.vLaunch[1], f.vLaunch[2], flCurTime - f.flLaunchTime, bCreatedValid ? "" : " (no creation time)",
			f.flGravity[0], f.flGravity[1], f.flGravity[2], f.flFriction[0], f.flFriction[1], f.flFriction[2],
			f.flStage1, f.flStage2);
	}
	return &f;
}

static void __fastcall Hook_PhysicsAddGravityMove(void* pEnt, float* pMove, float flDt)
{
	if (!pEnt || !gpGlobals || !bridge_projectile_gravity_flight.GetBool() || !GravityFlight_IsProjectile(pEnt))
	{
		v_PhysicsAddGravityMove(pEnt, pMove, flDt);
		return;
	}

	uint8_t* const pBytes = static_cast<uint8_t*>(pEnt);
	if (*reinterpret_cast<const uint32_t*>(pBytes + PGF_OFF_EFLAGS) & 0x1000)
		v_CalcAbsoluteVelocity(pEnt);

	const float* const pAbsVel = reinterpret_cast<const float*>(pBytes + PGF_OFF_ABSVEL);
	const float vStart[3] = { pAbsVel[0], pAbsVel[1], pAbsVel[2] };
	const float* const pBaseVel = reinterpret_cast<const float*>(pBytes + PGF_OFF_BASEVEL);
	const float vBase[3] = { pBaseVel[0], pBaseVel[1], pBaseVel[2] };
	const bool bOnGround = (*reinterpret_cast<const uint32_t*>(pBytes + PGF_OFF_FLAGS) & 1) != 0;
	const float flCurTime = gpGlobals->curTime;

	const GravityFlight_s* const pFlight = GravityFlight_Lookup(pEnt, vStart, flCurTime, flDt);

	// The engine move keeps its base-velocity bookkeeping and velocity clamp.
	v_PhysicsAddGravityMove(pEnt, pMove, flDt);
	if (!pFlight)
		return;

	float vel[3] = { vStart[0], vStart[1], vStart[2] };
	float disp[3] = { 0.0f, 0.0f, 0.0f };
	GravityFlight_Step(*pFlight, flCurTime, flDt, vel, disp);
	if (!std::isfinite(vel[0] + vel[1] + vel[2] + disp[0] + disp[1] + disp[2]))
		return;

	pMove[0] = disp[0] + vBase[0] * flDt;
	pMove[1] = disp[1] + vBase[1] * flDt;
	if (bOnGround)
		return;

	pMove[2] = disp[2] + vBase[2] * flDt;
	v_SetAbsVelocity(pEnt, vel);
}

//-----------------------------------------------------------------------------
//-----------------------------------------------------------------------------
void VProjectileGravityFlight::GetAdr(void) const
{
	LogFunAdr("CBaseEntity::PhysicsAddGravityMove", v_PhysicsAddGravityMove);
	LogFunAdr("CBaseEntity::CalcAbsoluteVelocity", v_CalcAbsoluteVelocity);
	LogFunAdr("CBaseEntity::SetAbsVelocity", v_SetAbsVelocity);
}

//-----------------------------------------------------------------------------
//-----------------------------------------------------------------------------
void VProjectileGravityFlight::GetFun(void) const
{
	// Server half: reads m_iEFlags (+0x230) for the dirty abs-velocity bit.
	CMemory move = Module_FindPattern(g_GameDll,
		"48 8B C4 48 89 58 08 48 89 70 10 48 89 78 18 55 48 8D 68 A1 48 81 EC D0 00 00 00 "
		"0F 29 70 E8 48 8B F9 8B 89 30 02 00 00 48 8B F2");
	if (!move)
	{
		Warning(eDLL_T::SERVER, "[GRAV-FLIGHT] PhysicsAddGravityMove unresolved -- staged projectile flight is off\n");
		return;
	}

	CMemory calcAbsVel = move.Offset(0x56);
	CMemory setAbsVel = move.Offset(0x19D);
	if (*calcAbsVel.RCast<const uint8_t*>() != 0xE8 || *setAbsVel.RCast<const uint8_t*>() != 0xE8)
	{
		Warning(eDLL_T::SERVER, "[GRAV-FLIGHT] PhysicsAddGravityMove call sites moved -- staged projectile flight is off\n");
		return;
	}

	calcAbsVel.FollowNearCallSelf().GetPtr(v_CalcAbsoluteVelocity);
	setAbsVel.FollowNearCallSelf().GetPtr(v_SetAbsVelocity);
	move.GetPtr(v_PhysicsAddGravityMove);
}

//-----------------------------------------------------------------------------
//-----------------------------------------------------------------------------
void VProjectileGravityFlight::Detour(const bool bAttach) const
{
	if (v_PhysicsAddGravityMove)
		DetourSetup(&v_PhysicsAddGravityMove, &Hook_PhysicsAddGravityMove, bAttach);
}
