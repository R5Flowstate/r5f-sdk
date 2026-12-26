//=============================================================================//
//
// Purpose: drivable vehicles on the dedicated server. Script creates the prop and
//          seats players; this file owns the simulation and moves the prop.
//
//=============================================================================//
#include "core/stdafx.h"
#include "tier0/dbg.h"
#include "tier1/convar.h"
#include "mathlib/mathlib.h"
#include "public/bspflags.h"
#include "public/game/shared/in_buttons.h"
#include "engine/enginetrace.h"
#include "game/shared/util_shared.h"
#include "game/shared/usercmd.h"
#include "game/shared/sdk_entity_state.h"
#include "game/shared/vscript_gamedll_defs.h"
#include "game/shared/edict_dirty.h"
#include "game/server/baseentity.h"
#include "game/server/player.h"
#include "game/server/poseparam_ext.h"
#include "game/server/translocation.h"
#include "game/server/trigger_cannon.h"
#include "game/server/vscript_server.h"
#include "pluginsystem/modsystem.h"
#include "vscript/languages/squirrel_re/include/sqvm.h"
#include "vscript/languages/squirrel_re/vsquirrel.h"
#include "vscript/languages/squirrel_re/include/squirrel.h"
#include "vehicle_pack.h"
#include "halo_vehicle_defs.h"
#include "halo_vehicle_sim.h"
#include "slop/vehicle/vehicle_defs.h"
#include "slop/vehicle/vehicle_sim.h"

#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "game/server/game_globals.h"

static ConVar vehicle_sim_max("vehicle_sim_max", "16", FCVAR_RELEASE,
	"Maximum simulated vehicles alive at once.", true, 0.f, true, 64.f);
static ConVar vehicle_sim_debug("vehicle_sim_debug", "0", FCVAR_RELEASE,
	"Log vehicle state once per vehicle_sim_debug_rate; 2 also logs every hop with what caused it.");
static ConVar vehicle_sim_trace_mask("vehicle_sim_trace_mask", "0", FCVAR_RELEASE,
	"World a wheeled vehicle collides with: 0 player solid, 1 solid without player clips, 2 NPC world static.", true, 0.f, true, 2.f);
static ConVar vehicle_sim_debug_rate("vehicle_sim_debug_rate", "1.0", FCVAR_RELEASE,
	"Seconds between [VEH-PACK] debug lines.", true, 0.05f, true, 10.f);
static ConVar vehicle_assist("vehicle_assist", "1", FCVAR_RELEASE,
	"Scales every driving aid a wheeled vehicle definition sets (stability, turn assist, rear steer, downforce); 0 is pure physics.", true, 0.f, true, 2.f);
static ConVar vehicle_sim_look_clamp("vehicle_sim_look_clamp", "30", FCVAR_RELEASE,
	"Degrees the driver may steer the body away from its own heading.", true, 0.f, true, 180.f);

static constexpr int kMaxVehicles = 64;
static constexpr int kMaxDefs = 16;
static constexpr int kMaxSubsteps = 3;
static constexpr int kMaxWheeledSteps = 4;
static constexpr float kTick = 1.0f / HALO_TICKS_PER_SECOND;
// Usercmd move axes arrive either normalised or scaled to this full-speed value.
static constexpr float kFullMove = 450.0f;
static constexpr float kSphereProbeDiagonal = 0.70710678f;

struct VehicleDefEntry_t
{
	char name[32];
	// Wheeled definitions run on the vehicle dynamics core; the rest on the Halo sim.
	bool wheeled;
	HaloVehicleDef def;
	VehicleDef wheeledDef;
};

// Model pose parameters the sim drives, in VehiclePack_PoseValues order.
static const char* const s_poseNames[] =
	{ "steering", "wheel", "wheel_rear", "susp_lb", "susp_lf", "susp_rb", "susp_rf", "velocity" };
static constexpr int kPoseCount = sizeof(s_poseNames) / sizeof(s_poseNames[0]);
// Wheel spin is a looping 0..1 fraction; it blends the short way round.
static constexpr int kPoseWheel = 1;
static constexpr int kPoseWheelRear = 2;

// Turret model pose parameters: aim yaw/pitch in degrees, barrel spin as a looping 0..1 turn.
static const char* const s_turretPoseNames[] = { "aim_yaw", "aim_pitch", "barrel_spin" };
static constexpr int kTurretPoseCount = sizeof(s_turretPoseNames) / sizeof(s_turretPoseNames[0]);
// H3 chaingun seat pitch range and barrel spin-up/down times.
static constexpr float kTurretPitchMin = -19.0f;
static constexpr float kTurretPitchMax = 35.0f;
static constexpr float kBarrelSpinUpSeconds = 1.0f;
static constexpr float kBarrelSpinDownSeconds = 1.5f;
// Barrel turns per second at the 15 rps cap (six barrels).
static constexpr float kBarrelMaxTurnsPerSecond = 2.5f;
static constexpr float kGunnerClearance = 150.0f;  // inches past the turret before the aim ray may hit
static constexpr float kGunnerRange = 16000.0f;

// What the wheeled vehicle's traces ran into, for vehicle_sim_debug.
struct WheeledTraceStats_t
{
	int traces;
	int failed;      // started in solid
	int playerClip;
	int entities;    // anything but the world
	char lastEntity[48];
};

struct VehiclePackEntry_t
{
	bool used;
	int defIndex;
	SDKEntityHandle prop;
	SDKEntityHandle seats[VEHICLE_SEAT_COUNT];
	HaloVehicleState state;
	// The state before the last 30 Hz step: every server tick renders between the two.
	HaloVehicleState prevState;
	int poseIndex[kPoseCount];
	float accumulator;
	float lastLog;

	float inputForward;
	float inputLeft;
	HaloVec3 inputFacing;
	uint32_t inputControl;

	SDKEntityHandle turret;
	int turretPoseIndex[kTurretPoseCount];
	HaloVec3 gunnerAim;        // world-space view direction of the gunner
	Vector3D gunnerTarget;     // inches: what the gunner's camera crosshair is on
	bool hasGunnerTarget;
	bool gunnerFiring;
	float barrelSpin;          // [0, 1) turn
	float barrelRate;          // [0, 1] of the full spin rate
	float turretYaw;           // degrees, vehicle space
	float turretPitch;

	VehicleState wheeled;
	VehicleState wheeledPrev;
	int wheeledPoseIndex[VEH_MAX_POSES];
	float scriptPose[VEH_MAX_POSES];
	// script hold: full brakes and no drive input (doors still moving)
	bool hold;
	WheeledTraceStats_t traceStats;
};

static std::vector<VehicleDefEntry_t> s_defs;
static VehiclePackEntry_t s_vehicles[kMaxVehicles];
static bool s_bFirstTickLogged = false;

//-----------------------------------------------------------------------------
// units
//-----------------------------------------------------------------------------
static inline Vector3D ToInches(const HaloVec3& v)
{
	return Vector3D(v.i * HALO_WU_TO_INCHES, v.j * HALO_WU_TO_INCHES, v.k * HALO_WU_TO_INCHES);
}

static inline HaloVec3 ToWorldUnits(const Vector3D& v)
{
	return { v.x / HALO_WU_TO_INCHES, v.y / HALO_WU_TO_INCHES, v.z / HALO_WU_TO_INCHES };
}

static inline bool IsFiniteVec(const HaloVec3& v)
{
	return std::isfinite(v.i) && std::isfinite(v.j) && std::isfinite(v.k);
}

// Pitch/yaw/roll in degrees from an orthonormal forward/up pair (Source convention).
static void BasisToAngles(const HaloVec3& f, const HaloVec3& u, float out[3])
{
	const float xy = sqrtf(f.i * f.i + f.j * f.j);
	if (xy > 0.001f)
	{
		const HaloVec3 left = { u.j * f.k - u.k * f.j, u.k * f.i - u.i * f.k, u.i * f.j - u.j * f.i };
		const float upZ = left.j * f.i - left.i * f.j;
		out[0] = RAD2DEG(atan2f(-f.k, xy));
		out[1] = RAD2DEG(atan2f(f.j, f.i));
		out[2] = RAD2DEG(atan2f(left.k, upZ));
	}
	else
	{
		out[0] = RAD2DEG(atan2f(-f.k, xy));
		out[1] = RAD2DEG(atan2f(-u.i, u.j));
		out[2] = 0.0f;
	}
}

static HaloVec3 AnglesToForward(const QAngle& a)
{
	const float p = DEG2RAD(a.x), y = DEG2RAD(a.y);
	return { cosf(p) * cosf(y), cosf(p) * sinf(y), -sinf(p) };
}

static Vector3D VehiclePack_ModelPoint(const HaloVehicleDef& def, const HaloVehicleState& state, const HaloVec3& pointInches)
{
	HaloVec3 origin;
	HaloSim_GetModelOrigin(def, state, origin);
	const HaloVec3& f = state.forward;
	const HaloVec3& u = state.up;
	const HaloVec3 l = { u.j * f.k - u.k * f.j, u.k * f.i - u.i * f.k, u.i * f.j - u.j * f.i };
	const HaloVec3& p = pointInches;
	return Vector3D(origin.i * HALO_WU_TO_INCHES + f.i * p.i + l.i * p.j + u.i * p.k,
		origin.j * HALO_WU_TO_INCHES + f.j * p.i + l.j * p.j + u.j * p.k,
		origin.k * HALO_WU_TO_INCHES + f.k * p.i + l.k * p.j + u.k * p.k);
}

// The gunner aims with a third-person camera that rides the seat's camera track, well above and
// behind the gun; the turret has to turn onto what that camera's centre ray hits, not run parallel
// to the view.
static bool VehiclePack_GunnerTarget(CPlayer* pPlayer, const QAngle& view, const VehiclePackEntry_t& e, Vector3D& out)
{
	const HaloVehicleDef& def = s_defs[e.defIndex].def;
	const HaloCameraTrackDef& cam = def.gunnerCamera;
	if (cam.count < 2 || !CPlayer__EyePosition || !g_pEngineTraceServer)
		return false;

	Vector3D eye;
	if (!CPlayer__EyePosition(pPlayer, &eye))
		return false;

	const float pitch = view.x < -cam.pitchLimit ? -cam.pitchLimit : (view.x > cam.pitchLimit ? cam.pitchLimit : view.x);
	int i = 0;
	while (i < cam.count - 2 && pitch < cam.pitch[i + 1])
		++i;
	const float span = cam.pitch[i] - cam.pitch[i + 1];
	float a = span > 0.0f ? (cam.pitch[i] - pitch) / span : 0.0f;
	a = a < 0.0f ? 0.0f : (a > 1.0f ? 1.0f : a);
	const float fwd = cam.forward[i] + (cam.forward[i + 1] - cam.forward[i]) * a;
	const float up = cam.up[i] + (cam.up[i + 1] - cam.up[i]) * a + cam.pivotUp;

	const float yaw = DEG2RAD(view.y);
	const Vector3D camera(eye.x + cosf(yaw) * fwd, eye.y + sinf(yaw) * fwd, eye.z + up);
	const HaloVec3 d = AnglesToForward(view);
	const Vector3D dir(d.i, d.j, d.k);

	// Start the ray past the vehicle so the gunner, the gun and the hull cannot block it.
	const Vector3D pivot = VehiclePack_ModelPoint(def, e.state, cam.aimPivot);
	const Vector3D toPivot = pivot - camera;
	const float along = toPivot.x * dir.x + toPivot.y * dir.y + toPivot.z * dir.z;
	const Vector3D start = camera + dir * ((along > 0.0f ? along : 0.0f) + kGunnerClearance);
	const Vector3D end = start + dir * kGunnerRange;

	void* const pProp = SDKEntityState_Resolve(e.prop, ESide::Server);
	Ray_t ray;
	ray.Init(start, end, 0x3f800000, 0);
	trace_t tr;
	memset(&tr, 0, sizeof(tr));
	tr.fraction = 1.0f;
	CTraceFilterSimple filter(reinterpret_cast<const IHandleEntity*>(pProp), 0);
	g_pEngineTraceServer->TraceRayFiltered(ray, TRACE_MASK_SHOT, &filter, &tr);
	if (!std::isfinite(tr.fraction))
		return false;
	out = start + dir * (kGunnerRange * (tr.startsolid ? 1.0f : tr.fraction));
	return true;
}

//-----------------------------------------------------------------------------
// world queries over the server trace
//-----------------------------------------------------------------------------
class CHaloWorld : public IHaloWorld
{
public:
	explicit CHaloWorld(const void* pIgnore) : m_pIgnore(pIgnore) { }

	bool TestVector(const HaloVec3& point, const HaloVec3& vector, HaloTraceHit& hit) override
	{
		trace_t tr;
		if (!Trace(ToInches(point), ToInches({ point.i + vector.i, point.j + vector.j, point.k + vector.k }), tr))
			return false;
		hit.t = tr.fraction;
		hit.point = ToWorldUnits(tr.endpos);
		hit.plane.n = { tr.plane.normal.x, tr.plane.normal.y, tr.plane.normal.z };
		hit.plane.d = hit.plane.n.i * hit.point.i + hit.plane.n.j * hit.point.j + hit.plane.n.k * hit.point.k;
		hit.volatileSurface = false;
		return true;
	}

	// Nearest surface within the sphere, from probes along the axes and the lower diagonals.
	bool SphereContact(const HaloVec3& center, float radius, HaloSphereContact& contact) override
	{
		static const HaloVec3 kDirs[] =
		{
			{ 0, 0, -1 }, { 1, 0, 0 }, { -1, 0, 0 }, { 0, 1, 0 }, { 0, -1, 0 }, { 0, 0, 1 },
			{ kSphereProbeDiagonal, 0, -kSphereProbeDiagonal }, { -kSphereProbeDiagonal, 0, -kSphereProbeDiagonal },
			{ 0, kSphereProbeDiagonal, -kSphereProbeDiagonal }, { 0, -kSphereProbeDiagonal, -kSphereProbeDiagonal },
		};

		bool found = false;
		float bestDepth = 0.0f;
		for (const HaloVec3& d : kDirs)
		{
			const HaloVec3 end = { center.i + d.i * radius, center.j + d.j * radius, center.k + d.k * radius };
			trace_t tr;
			if (!Trace(ToInches(center), ToInches(end), tr))
				continue;

			const HaloVec3 n = { tr.plane.normal.x, tr.plane.normal.y, tr.plane.normal.z };
			const HaloVec3 p = ToWorldUnits(tr.endpos);
			const float distance = (center.i - p.i) * n.i + (center.j - p.j) * n.j + (center.k - p.k) * n.k;
			const float depth = radius - distance;
			if (depth > 0.0f && (!found || depth > bestDepth))
			{
				found = true;
				bestDepth = depth;
				contact.depth = depth;
				contact.plane.n = n;
				contact.plane.d = n.i * p.i + n.j * p.j + n.k * p.k;
				contact.volatileSurface = false;
			}
		}
		return found;
	}

	float WaterDepth(const HaloVec3& point) override
	{
		(void)point;
		return 0.0f;
	}

private:
	bool Trace(const Vector3D& start, const Vector3D& end, trace_t& tr)
	{
		if (!g_pEngineTraceServer)
			return false;
		Ray_t ray;
		ray.Init(start, end, 0x3f800000, 0);
		memset(&tr, 0, sizeof(tr));
		tr.fraction = 1.0f;
		CTraceFilterSimple filter(reinterpret_cast<const IHandleEntity*>(m_pIgnore), 0);
		g_pEngineTraceServer->TraceRayFiltered(ray, TRACE_MASK_PLAYERSOLID_BRUSHONLY, &filter, &tr);
		// Front faces only: a ray that starts in solid reports no hit.
		if (tr.startsolid || tr.allsolid)
			return false;
		return tr.fraction < 1.0f;
	}

	const void* m_pIgnore;
};

class CWheeledClassnameAccess : public CBaseEntity
{
public:
	using CBaseEntity::m_iClassname;
	using CBaseEntity::m_entIndex;
};

// The wheeled core's world: the server's solid trace, in metres.
class CWheeledWorld : public IVehicleWorld
{
public:
	CWheeledWorld(const void* pIgnore, WheeledTraceStats_t* pStats) : m_pIgnore(pIgnore), m_pStats(pStats) { }

	bool Trace(const VehVec3& start, const VehVec3& end, VehHit& hit) override
	{
		if (!g_pEngineTraceServer)
			return false;
		const Vector3D a(start.x * VEH_INCHES_PER_METER, start.y * VEH_INCHES_PER_METER, start.z * VEH_INCHES_PER_METER);
		const Vector3D b(end.x * VEH_INCHES_PER_METER, end.y * VEH_INCHES_PER_METER, end.z * VEH_INCHES_PER_METER);
		Ray_t ray;
		ray.Init(a, b, 0x3f800000, 0);
		trace_t tr;
		memset(&tr, 0, sizeof(tr));
		tr.fraction = 1.0f;
		CTraceFilterSimple filter(reinterpret_cast<const IHandleEntity*>(m_pIgnore), 0);
		static const unsigned int s_masks[] = { TRACE_MASK_PLAYERSOLID_BRUSHONLY, TRACE_MASK_SOLID_BRUSHONLY, TRACE_MASK_NPCWORLDSTATIC };
		g_pEngineTraceServer->TraceRayFiltered(ray, s_masks[Clamp(vehicle_sim_trace_mask.GetInt(), 0, 2)], &filter, &tr);
		if (m_pStats)
		{
			++m_pStats->traces;
			if (tr.startsolid || tr.allsolid)
				++m_pStats->failed;
			else if (tr.fraction < 1.0f)
			{
				if (tr.contents & CONTENTS_PLAYERCLIP)
					++m_pStats->playerClip;
				const CWheeledClassnameAccess* pHit = reinterpret_cast<const CWheeledClassnameAccess*>(tr.hit_entity);
				if (pHit && pHit->m_entIndex != 0)
				{
					++m_pStats->entities;
					const char* pszClass = STRING(pHit->m_iClassname);
					strncpy_s(m_pStats->lastEntity, sizeof(m_pStats->lastEntity), pszClass ? pszClass : "?", _TRUNCATE);
				}
			}
		}
		if (tr.startsolid || tr.allsolid || !(tr.fraction < 1.0f) || !std::isfinite(tr.fraction))
			return false;
		hit.fraction = tr.fraction;
		hit.point = { tr.endpos.x / VEH_INCHES_PER_METER, tr.endpos.y / VEH_INCHES_PER_METER, tr.endpos.z / VEH_INCHES_PER_METER };
		hit.normal = { tr.plane.normal.x, tr.plane.normal.y, tr.plane.normal.z };
		return true;
	}

private:
	const void* m_pIgnore;
	WheeledTraceStats_t* m_pStats;
};

//-----------------------------------------------------------------------------
// definitions
//-----------------------------------------------------------------------------
// Wheeled vehicles fall with everything else in the world: sv_gravity, inches/s^2 -> m/s^2.
static float VehiclePack_WorldGravity(void)
{
	static ConVar* s_pGravity = nullptr;
	if (!s_pGravity && g_pCVar)
		s_pGravity = g_pCVar->FindVar("sv_gravity");
	const float g = (s_pGravity ? s_pGravity->GetFloat() : 750.0f) / VEH_INCHES_PER_METER;
	return std::isfinite(g) && g >= 1.0f && g <= 39.0f ? g : 750.0f / VEH_INCHES_PER_METER;
}
static bool VehiclePack_IsSafeName(const char* pszName)
{
	const size_t n = strlen(pszName);
	if (n == 0 || n >= sizeof(VehicleDefEntry_t::name))
		return false;
	for (size_t i = 0; i < n; ++i)
	{
		const char c = pszName[i];
		if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_'))
			return false;
	}
	return true;
}

// "<ns>__<def>" reads scripts/<ns>/<def>.json from the enabled mod owning <ns>; a bare
// name reads scripts/cafefps_vehiclepack/<name>.json from the first enabled mod that has it.
// Empty when no mod has it.
static void VehiclePack_ReadDefText(const char* pszName, std::string& text)
{
	text.clear();
	CModSystem* const pModSystem = ModSystem();
	if (!pModSystem)
		return;

	const char* const pszSep = strstr(pszName, "__");
	const std::string nameSpace = pszSep ? std::string(pszName, static_cast<size_t>(pszSep - pszName)) : std::string();
	const std::string relPath = pszSep
		? "scripts/" + nameSpace + "/" + std::string(pszSep + 2) + ".json"
		: std::string("scripts/cafefps_vehiclepack/") + pszName + ".json";
	if (pszSep && (nameSpace.empty() || pszSep[2] == '\0'))
		return;

	for (const CModSystem::ModInstance_t* pMod : pModSystem->GetResolvedModList())
	{
		if (!pMod || !pMod->IsEnabled())
			continue;
		if (pszSep && V_stricmp(pMod->nameSpace.String(), nameSpace.c_str()) != 0)
			continue;
		const std::string path = std::string(pMod->GetBasePath().String()) + relPath;
		FILE* f = fopen(path.c_str(), "rb");
		if (!f)
			continue;
		char buf[4096];
		size_t n;
		while ((n = fread(buf, 1, sizeof(buf), f)) > 0 && text.size() <= HALO_DEF_MAX_JSON_BYTES)
			text.append(buf, n);
		fclose(f);
		return;
	}
}

static int VehiclePack_LoadDef(const char* pszName)
{
	for (size_t i = 0; i < s_defs.size(); ++i)
	{
		if (strcmp(s_defs[i].name, pszName) == 0)
			return static_cast<int>(i);
	}
	if (s_defs.size() >= kMaxDefs || !VehiclePack_IsSafeName(pszName))
		return -1;

	std::string text;
	VehiclePack_ReadDefText(pszName, text);
	if (text.empty())
	{
		Warning(eDLL_T::SERVER, "[VEH-PACK] no definition for '%s' in any enabled mod\n", pszName);
		return -1;
	}

	VehicleDefEntry_t entry = {};
	char error[256];
	entry.wheeled = VehDefs_IsWheeled(text.data(), text.size());
	const bool parsed = entry.wheeled ? VehDefs_Parse(text.data(), text.size(), entry.wheeledDef, error, sizeof(error), VehiclePack_WorldGravity())
		: HaloDefs_Parse(text.data(), text.size(), entry.def, error, sizeof(error));
	if (!parsed)
	{
		Warning(eDLL_T::SERVER, "[VEH-PACK] definition '%s' rejected: %s\n", pszName, error);
		return -1;
	}
	strncpy_s(entry.name, sizeof(entry.name), pszName, _TRUNCATE);
	s_defs.push_back(entry);
	if (entry.wheeled)
		Msg(eDLL_T::SERVER, "[VEH-PACK] loaded definition '%s' (wheeled, %d wheels, %.0f kg)\n",
			pszName, entry.wheeledDef.wheelCount, entry.wheeledDef.mass);
	else
		Msg(eDLL_T::SERVER, "[VEH-PACK] loaded definition '%s' (type %d, %d mass points)\n",
			pszName, entry.def.type, entry.def.physics.massPointCount);
	return static_cast<int>(s_defs.size() - 1);
}

// Re-reads every loaded wheeled definition so a tuning edit takes effect without a map change. A definition
// that no longer parses keeps its old values; vehicles whose wheel layout changed are set upright in place.
static void CC_VehicleReloadDefs(const CCommand& args)
{
	int reloaded = 0;
	for (size_t i = 0; i < s_defs.size(); ++i)
	{
		VehicleDefEntry_t& d = s_defs[i];
		if (!d.wheeled)
			continue;
		std::string text;
		VehiclePack_ReadDefText(d.name, text);
		VehicleDef fresh = {};
		char error[256];
		if (text.empty() || !VehDefs_IsWheeled(text.data(), text.size()) ||
			!VehDefs_Parse(text.data(), text.size(), fresh, error, sizeof(error), VehiclePack_WorldGravity()))
		{
			Warning(eDLL_T::SERVER, "[VEH-PACK] reload '%s' failed, keeping the old definition: %s\n", d.name, text.empty() ? "file missing" : error);
			continue;
		}
		const bool layout = fresh.wheelCount != d.wheeledDef.wheelCount || fresh.axleCount != d.wheeledDef.axleCount;
		d.wheeledDef = fresh;
		++reloaded;
		if (!layout)
			continue;
		for (VehiclePackEntry_t& e : s_vehicles)
		{
			if (e.used && e.defIndex == static_cast<int>(i))
				VehSim_Upright(d.wheeledDef, e.wheeled);
		}
	}
	Msg(eDLL_T::SERVER, "[VEH-PACK] reloaded %d wheeled definition(s)\n", reloaded);
}
static ConCommand vehicle_reload_defs("vehicle_reload_defs", CC_VehicleReloadDefs,
	"Re-read every loaded wheeled vehicle definition from its mod JSON.", FCVAR_GAMEDLL | FCVAR_CHEAT);

//-----------------------------------------------------------------------------
// registry
//-----------------------------------------------------------------------------
static VehiclePackEntry_t* VehiclePack_FindByProp(const void* pProp)
{
	if (!pProp)
		return nullptr;
	const SDKEntityHandle h = SDKEntityState_GetHandle(pProp);
	if (!h.IsValid())
		return nullptr;
	for (VehiclePackEntry_t& e : s_vehicles)
	{
		if (e.used && e.prop == h)
			return &e;
	}
	return nullptr;
}

static VehiclePackEntry_t* VehiclePack_FindBySeated(const void* pPlayer, int* pSeat)
{
	if (!pPlayer)
		return nullptr;
	const SDKEntityHandle h = SDKEntityState_GetHandle(pPlayer);
	if (!h.IsValid())
		return nullptr;
	for (VehiclePackEntry_t& e : s_vehicles)
	{
		if (!e.used)
			continue;
		for (int s = 0; s < VEHICLE_SEAT_COUNT; ++s)
		{
			if (e.seats[s] == h)
			{
				if (pSeat)
					*pSeat = s;
				return &e;
			}
		}
	}
	return nullptr;
}

static int VehiclePack_Count(void)
{
	int n = 0;
	for (const VehiclePackEntry_t& e : s_vehicles)
		n += e.used ? 1 : 0;
	return n;
}

// Inbound hull probe: fires at the body from outside along a model-space axis
// with an UNFILTERED engine trace, so it reports what the engine built for this
// prop (vcollide/entity box), not what our sim thinks. Returns the hit fraction
// (expect ~0.62 when the hull covers that face), 1.0 on a clean miss, negative
// when the ray starts inside solid or there is no trace backend.
static float VehiclePack_ProbeHull(const HaloVec3& originWu, const HaloVec3& axisWu, float boundWu)
{
	if (!g_pEngineTraceServer)
		return -2.0f;
	const HaloVec3 fromWu = { originWu.i + axisWu.i * (boundWu + 0.8f),
		originWu.j + axisWu.j * (boundWu + 0.8f), originWu.k + axisWu.k * (boundWu + 0.8f) };
	const HaloVec3 toWu = { originWu.i + axisWu.i * (boundWu - 0.5f),
		originWu.j + axisWu.j * (boundWu - 0.5f), originWu.k + axisWu.k * (boundWu - 0.5f) };
	const Vector3D from(fromWu.i * HALO_WU_TO_INCHES, fromWu.j * HALO_WU_TO_INCHES, fromWu.k * HALO_WU_TO_INCHES);
	const Vector3D to(toWu.i * HALO_WU_TO_INCHES, toWu.j * HALO_WU_TO_INCHES, toWu.k * HALO_WU_TO_INCHES);
	Ray_t ray;
	ray.Init(from, to, 0x3f800000, 0);
	trace_t tr;
	memset(&tr, 0, sizeof(tr));
	tr.fraction = 1.0f;
	CTraceFilterSimple filter(nullptr, 0);
	g_pEngineTraceServer->TraceRayFiltered(ray, TRACE_MASK_SHOT, &filter, &tr);
	if (tr.startsolid || tr.allsolid)
		return -1.0f;
	return tr.fraction;
}

// [steering deg, wheel, wheel_rear, susp_lb, susp_lf, susp_rb, susp_rf, velocity]
static void VehiclePack_PoseValues(const HaloVehicleDef& def, const HaloVehicleState& state, float out[kPoseCount])
{
	HaloVehiclePose pose;
	HaloSim_GetPose(def, state, pose);

	if (def.type == HALO_VEHICLE_ALIEN_FIGHTER)
	{
		// Fighters bank from yaw rate; the overlay screen spans 30 degrees each way.
		const HaloVec3& w = state.angularVelocity;
		const HaloVec3& u = state.up;
		const float yawRate = w.i * u.i + w.j * u.j + w.k * u.k;
		const float rate = def.turnRate > 0.0f ? yawRate / def.turnRate : 0.0f;
		out[0] = (rate < -1.0f ? -1.0f : (rate > 1.0f ? 1.0f : rate)) * 30.0f;
	}
	else
		out[0] = RAD2DEG(pose.steering);

	out[1] = pose.wheelPosition;
	out[2] = pose.wheelPositionRear;
	for (int i = 0; i < 4; ++i)
		out[3 + i] = i < def.suspensionCount ? pose.suspension[i] : 0.0f;
	out[7] = pose.speedFraction;
}

// The same layout for a wheeled vehicle, filled from its definition's poses by name.
static void VehiclePack_WheeledPoseValues(const VehicleDef& def, const VehicleState& state, float out[kPoseCount])
{
	float values[VEH_MAX_POSES];
	VehSim_GetPoses(def, state, values);
	for (int i = 0; i < kPoseCount; ++i)
	{
		out[i] = 0.0f;
		for (int p = 0; p < def.poseCount; ++p)
		{
			if (strcmp(def.poses[p].name, s_poseNames[i]) == 0)
				out[i] = values[p];
		}
	}
	out[7] = Min(fabsf(VehSim_ForwardSpeed(state)) / def.topSpeed, 1.0f);
}

static void VehiclePack_EntryPoseValues(const VehiclePackEntry_t& e, float out[kPoseCount])
{
	const VehicleDefEntry_t& d = s_defs[e.defIndex];
	if (d.wheeled)
		VehiclePack_WheeledPoseValues(d.wheeledDef, e.wheeled, out);
	else
		VehiclePack_PoseValues(d.def, e.state, out);
}

// Steering overlay span (degrees each way) that maps onto a full driver lean.
static constexpr float kJeepLeanRangeDeg = 35.0f;
static constexpr float kFighterLeanRangeDeg = 30.0f;

bool VehiclePack_GetRiderLean(const void* pPlayer, float* pLean)
{
	int seat = -1;
	const VehiclePackEntry_t* const e = VehiclePack_FindBySeated(pPlayer, &seat);
	if (!e || !pLean)
		return false;

	*pLean = 0.0f;
	if (seat != VEHICLE_SEAT_DRIVER || e->defIndex < 0 || e->defIndex >= static_cast<int>(s_defs.size()))
		return true;

	const HaloVehicleDef& def = s_defs[e->defIndex].def;
	float pose[kPoseCount];
	VehiclePack_EntryPoseValues(*e, pose);
	const float range = !s_defs[e->defIndex].wheeled && def.type == HALO_VEHICLE_ALIEN_FIGHTER ? kFighterLeanRangeDeg : kJeepLeanRangeDeg;
	*pLean = Min(Max(-pose[0] / range, -1.0f), 1.0f);
	return true;
}

static HaloVec3 VehiclePack_Lerp(const HaloVec3& a, const HaloVec3& b, const float t)
{
	return { a.i + (b.i - a.i) * t, a.j + (b.j - a.j) * t, a.k + (b.k - a.k) * t };
}

static bool VehiclePack_Normalize(HaloVec3& v)
{
	const float len = sqrtf(v.i * v.i + v.j * v.j + v.k * v.k);
	if (!(len > 1e-6f))
		return false;
	v = { v.i / len, v.j / len, v.k / len };
	return true;
}

static void VehiclePack_ResolvePoses(VehiclePackEntry_t& e, void* pProp)
{
	char line[256];
	int n = 0;
	for (int i = 0; i < kPoseCount; ++i)
	{
		e.poseIndex[i] = PoseParamExt_Lookup(pProp, s_poseNames[i]);
		n += snprintf(line + n, sizeof(line) - n, " %s=%d", s_poseNames[i], e.poseIndex[i]);
		if (n >= static_cast<int>(sizeof(line)))
			break;
	}
	Msg(eDLL_T::SERVER, "[VEH-PACK] '%s' pose params%s\n", s_defs[e.defIndex].name, line);
}

static void VehiclePack_ResolveWheeledPoses(VehiclePackEntry_t& e, void* pProp)
{
	const VehicleDef& def = s_defs[e.defIndex].wheeledDef;
	char line[512];
	int n = 0;
	line[0] = '\0';
	for (int p = 0; p < def.poseCount; ++p)
	{
		e.wheeledPoseIndex[p] = PoseParamExt_Lookup(pProp, def.poses[p].name);
		if (n < static_cast<int>(sizeof(line)))
			n += snprintf(line + n, sizeof(line) - n, " %s=%d", def.poses[p].name, e.wheeledPoseIndex[p]);
	}
	Msg(eDLL_T::SERVER, "[VEH-PACK] '%s' pose params%s\n", s_defs[e.defIndex].name, line);
}

static HaloVec3 VehiclePack_FromVeh(const VehVec3& v)
{
	return { v.x, v.y, v.z };
}

static constexpr ptrdiff_t kEntOffNetworkedFlags = 0xD8;   // DT_BaseEntity m_networkedFlags
static constexpr int kNetworkedFlagPusher = 0x80;
static constexpr ptrdiff_t kEntOffCoordinateFrame = 0x400; // m_rgflCoordinateFrame, matrix3x4

// Moves the prop the way a pusher's own simulate does: players standing on it ride
// along, players in its path are shoved clear, and every player near it records its
// transform per command, which is what the client predicts against.
static void VehiclePack_MoveProp(void* pProp, const float flOrigin[3], const float flAngles[3], const float flVel[3])
{
	const uint8_t* const pBytes = static_cast<const uint8_t*>(pProp);
	const bool bPusher = v_CBaseEntity_SimplePushOtherEntities &&
		(*reinterpret_cast<const int*>(pBytes + kEntOffNetworkedFlags) & kNetworkedFlagPusher) != 0;

	alignas(16) uint8_t oldFrame[0x30];
	if (bPusher)
	{
		TriggerPass_EnsureAbsOrigin(pProp);
		memcpy(oldFrame, pBytes + kEntOffCoordinateFrame, sizeof(oldFrame));
	}

	Translocation_SetAbsOrigin3(pProp, flOrigin);
	Translocation_SetAbsAngles3(pProp, flAngles);
	Translocation_SetAbsVelocity3(pProp, flVel);

	if (!bPusher)
		return;
	TriggerPass_EnsureAbsOrigin(pProp);
	if (memcmp(oldFrame, pBytes + kEntOffCoordinateFrame, sizeof(oldFrame)) == 0)
		return;
	v_CBaseEntity_SimplePushOtherEntities(pProp, oldFrame, pBytes + kEntOffCoordinateFrame);

	static bool s_bFirstPushLogged = false;
	if (!s_bFirstPushLogged)
	{
		s_bFirstPushLogged = true;
		Msg(eDLL_T::SERVER, "[VEH-PACK] first pusher move: riders carry and nearby players record the vehicle per command\n");
	}
}

// Renders the wheeled vehicle `alpha` of the way from the previous step to the current one.
static void VehiclePack_WriteWheeledProp(VehiclePackEntry_t& e, void* pProp, const float alpha)
{
	const VehicleDef& def = s_defs[e.defIndex].wheeledDef;
	VehVec3 o0, f0, l0, u0, o1, f1, l1, u1;
	VehSim_GetModelTransform(def, e.wheeledPrev, o0, f0, l0, u0);
	VehSim_GetModelTransform(def, e.wheeled, o1, f1, l1, u1);
	const HaloVec3 origin = VehiclePack_Lerp(VehiclePack_FromVeh(o0), VehiclePack_FromVeh(o1), alpha);
	HaloVec3 forward = VehiclePack_Lerp(VehiclePack_FromVeh(f0), VehiclePack_FromVeh(f1), alpha);
	HaloVec3 up = VehiclePack_Lerp(VehiclePack_FromVeh(u0), VehiclePack_FromVeh(u1), alpha);
	const float d = forward.i * up.i + forward.j * up.j + forward.k * up.k;
	up = { up.i - forward.i * d, up.j - forward.j * d, up.k - forward.k * d };
	if (!VehiclePack_Normalize(forward) || !VehiclePack_Normalize(up))
	{
		forward = VehiclePack_FromVeh(f1);
		up = VehiclePack_FromVeh(u1);
	}
	if (!IsFiniteVec(origin) || !IsFiniteVec(forward) || !IsFiniteVec(up))
		return;

	const float flOrigin[3] = { origin.i * VEH_INCHES_PER_METER, origin.j * VEH_INCHES_PER_METER, origin.k * VEH_INCHES_PER_METER };
	float flAngles[3];
	BasisToAngles(forward, up, flAngles);
	const VehVec3& v = e.wheeled.velocity;
	const float flVel[3] = { v.x * VEH_INCHES_PER_METER, v.y * VEH_INCHES_PER_METER, v.z * VEH_INCHES_PER_METER };
	VehiclePack_MoveProp(pProp, flOrigin, flAngles, flVel);

	float prev[VEH_MAX_POSES], cur[VEH_MAX_POSES];
	VehSim_GetPoses(def, e.wheeledPrev, prev);
	VehSim_GetPoses(def, e.wheeled, cur);
	for (int p = 0; p < def.poseCount; ++p)
	{
		if (e.wheeledPoseIndex[p] < 0)
			continue;
		if (def.poses[p].source == VEH_POSE_SCRIPT)
		{
			PoseParamExt_Set(pProp, e.wheeledPoseIndex[p], e.scriptPose[p]);
			continue;
		}
		float delta = cur[p] - prev[p];
		if (def.poses[p].source == VEH_POSE_SPIN)
		{
			delta -= floorf(delta + 0.5f);
			const float value = prev[p] + delta * alpha;
			PoseParamExt_Set(pProp, e.wheeledPoseIndex[p], value - floorf(value));
		}
		else
			PoseParamExt_Set(pProp, e.wheeledPoseIndex[p], prev[p] + delta * alpha);
	}
}

// Renders the vehicle `alpha` of the way from the previous 30 Hz step to the current one,
// so a 60/120 Hz server moves it every tick instead of in 30 Hz jumps.
static void VehiclePack_WriteProp(VehiclePackEntry_t& e, void* pProp, const float alpha)
{
	const HaloVehicleDef& def = s_defs[e.defIndex].def;
	HaloVehicleState view = e.state;
	view.position = VehiclePack_Lerp(e.prevState.position, e.state.position, alpha);
	view.forward = VehiclePack_Lerp(e.prevState.forward, e.state.forward, alpha);
	view.up = VehiclePack_Lerp(e.prevState.up, e.state.up, alpha);
	// Re-orthonormalise the blended basis; fall back to the current step if it degenerates.
	const float d = view.forward.i * view.up.i + view.forward.j * view.up.j + view.forward.k * view.up.k;
	view.up = { view.up.i - view.forward.i * d, view.up.j - view.forward.j * d, view.up.k - view.forward.k * d };
	if (!VehiclePack_Normalize(view.forward) || !VehiclePack_Normalize(view.up))
	{
		view.forward = e.state.forward;
		view.up = e.state.up;
	}

	HaloVec3 origin;
	HaloSim_GetModelOrigin(def, view, origin);
	if (!IsFiniteVec(origin) || !IsFiniteVec(view.forward) || !IsFiniteVec(view.up))
		return;

	const Vector3D o = ToInches(origin);
	const float flOrigin[3] = { o.x, o.y, o.z };
	float flAngles[3];
	BasisToAngles(view.forward, view.up, flAngles);
	const Vector3D vel = ToInches(e.state.translationalVelocity);
	const float flVel[3] = { vel.x * HALO_TICKS_PER_SECOND, vel.y * HALO_TICKS_PER_SECOND, vel.z * HALO_TICKS_PER_SECOND };

	VehiclePack_MoveProp(pProp, flOrigin, flAngles, flVel);

	float prev[kPoseCount], cur[kPoseCount];
	VehiclePack_PoseValues(def, e.prevState, prev);
	VehiclePack_PoseValues(def, e.state, cur);
	for (int i = 0; i < kPoseCount; ++i)
	{
		if (e.poseIndex[i] < 0)
			continue;
		float delta = cur[i] - prev[i];
		if (i == kPoseWheel || i == kPoseWheelRear)
		{
			delta -= floorf(delta + 0.5f);
			float v = prev[i] + delta * alpha;
			PoseParamExt_Set(pProp, e.poseIndex[i], v - floorf(v));
		}
		else
			PoseParamExt_Set(pProp, e.poseIndex[i], prev[i] + delta * alpha);
	}

	void* const pTurret = e.turret.IsValid() ? SDKEntityState_Resolve(e.turret, ESide::Server) : nullptr;
	if (!pTurret)
		return;

	// Gunner aim in the interpolated vehicle frame; the chaingun aims a full circle.
	if (e.seats[VEHICLE_SEAT_GUNNER].IsValid())
	{
		const HaloVec3& f = view.forward;
		const HaloVec3& u = view.up;
		const HaloVec3 l = { u.j * f.k - u.k * f.j, u.k * f.i - u.i * f.k, u.i * f.j - u.j * f.i };
		HaloVec3 a = e.gunnerAim;
		if (e.hasGunnerTarget)
		{
			HaloVehicleState frame = view;
			const Vector3D pivot = VehiclePack_ModelPoint(def, frame, def.gunnerCamera.aimPivot);
			HaloVec3 toTarget = { e.gunnerTarget.x - pivot.x, e.gunnerTarget.y - pivot.y, e.gunnerTarget.z - pivot.z };
			if (VehiclePack_Normalize(toTarget))
				a = toTarget;
		}
		const float lf = a.i * f.i + a.j * f.j + a.k * f.k;
		const float ll = a.i * l.i + a.j * l.j + a.k * l.k;
		const float lu = a.i * u.i + a.j * u.j + a.k * u.k;
		const float pitch = RAD2DEG(atan2f(lu, sqrtf(lf * lf + ll * ll)));
		e.turretYaw = RAD2DEG(atan2f(ll, lf));
		e.turretPitch = pitch < kTurretPitchMin ? kTurretPitchMin : (pitch > kTurretPitchMax ? kTurretPitchMax : pitch);
	}
	const float values[kTurretPoseCount] = { e.turretYaw, e.turretPitch, e.barrelSpin };
	for (int i = 0; i < kTurretPoseCount; ++i)
	{
		if (e.turretPoseIndex[i] >= 0)
			PoseParamExt_Set(pTurret, e.turretPoseIndex[i], values[i]);
	}
}

static void VehiclePack_AuthorRiders(const VehiclePackEntry_t& e, const float dt)
{
	for (int s = 0; s < VEHICLE_SEAT_COUNT; ++s)
	{
		void* const pRider = e.seats[s].IsValid() ? SDKEntityState_Resolve(e.seats[s], ESide::Server) : nullptr;
		if (!pRider)
			continue;
		PoseParamExt_AuthorRiderMoveYaw(pRider, dt);
		// The gunner's seat turns with the turret, so the body only pitches with the gun.
		if (s == VEHICLE_SEAT_GUNNER)
			PoseParamExt_AuthorRiderAim(pRider, 0.0f, -e.turretPitch);
	}
}

// A hop: the body gained upward speed in one tick or every wheel left the ground. Logs what pushed it.
static void VehiclePack_LogHop(const VehiclePackEntry_t& e, const VehicleDef& def)
{
	const VehicleState& prev = e.wheeledPrev;
	const VehicleState& st = e.wheeled;
	int before = 0, after = 0;
	for (int i = 0; i < def.wheelCount; ++i)
	{
		before += prev.wheels[i].grounded ? 1 : 0;
		after += st.wheels[i].grounded ? 1 : 0;
	}
	const float kick = st.velocity.z - prev.velocity.z;
	if (!(kick > 0.6f || (before >= 3 && after == 0)))
		return;
	char wheels[256];
	int n = 0;
	for (int i = 0; i < def.wheelCount && n < static_cast<int>(sizeof(wheels)); ++i)
	{
		const VehWheelState& w = st.wheels[i];
		n += snprintf(wheels + n, sizeof(wheels) - n, " w%d[g%d dfl=%.0fmm load=%.0fkN n.z=%.2f age=%d]", i, w.grounded ? 1 : 0,
			w.deflection * 1000.0f, w.load * 0.001f, w.contactNormal.z, w.contactAge);
	}
	char hull[256];
	int m = 0;
	hull[0] = '\0';
	for (int c = 0; c < st.hullContactCount && m < static_cast<int>(sizeof(hull)); ++c)
	{
		const VehHullContact& hc = st.hullContacts[c];
		m += snprintf(hull + m, sizeof(hull) - m, " p%d(n=%.2f %.2f %.2f)", hc.point, hc.normal.x, hc.normal.y, hc.normal.z);
	}
	Msg(eDLL_T::SERVER, "[VEH-HOP] '%s' speed=%.1f km/h vz %.2f -> %.2f grounded %d -> %d%s hull:%s\n", s_defs[e.defIndex].name,
		VehSim_ForwardSpeed(st) * 3.6f, prev.velocity.z, st.velocity.z, before, after, wheels, hull);
}

static void VehiclePack_StepWheeled(VehiclePackEntry_t& e, void* pProp, const float dt)
{
	const VehicleDef& def = s_defs[e.defIndex].wheeledDef;
	CWheeledWorld world(pProp, &e.traceStats);
	e.accumulator = fminf(e.accumulator + dt, VEH_TICK * kMaxWheeledSteps);

	const bool driver = e.seats[VEHICLE_SEAT_DRIVER].IsValid() && !e.hold;
	VehicleInput& in = e.wheeled.input;
	in.forward = driver ? e.inputForward : 0.0f;
	in.steer = driver ? e.inputLeft : 0.0f;
	in.handbrake = driver && (e.inputControl & HALO_CONTROL_JUMP) != 0;
	in.parked = !driver;
	in.assist = vehicle_assist.GetFloat();

	int steps = 0;
	while (e.accumulator >= VEH_TICK && steps < kMaxWheeledSteps)
	{
		e.accumulator -= VEH_TICK;
		++steps;
		const VehicleState lastGood = e.wheeled;
		e.wheeledPrev = e.wheeled;
		VehSim_Tick(def, e.wheeled, world);
		if (vehicle_sim_debug.GetInt() >= 2)
			VehiclePack_LogHop(e, def);
		const VehVec3& p = e.wheeled.position;
		const VehVec3& v = e.wheeled.velocity;
		const VehVec3& w = e.wheeled.angularVelocity;
		if (!std::isfinite(p.x + p.y + p.z + v.x + v.y + v.z + w.x + w.y + w.z))
		{
			e.wheeled = lastGood;
			e.wheeled.velocity = { 0.0f, 0.0f, 0.0f };
			e.wheeled.angularVelocity = { 0.0f, 0.0f, 0.0f };
			Warning(eDLL_T::SERVER, "[VEH-PACK] non-finite state on '%s' -- reset to last good\n", s_defs[e.defIndex].name);
		}
		if (!s_bFirstTickLogged)
		{
			s_bFirstTickLogged = true;
			Msg(eDLL_T::SERVER, "[VEH-PACK] first simulation tick ('%s', wheeled)\n", s_defs[e.defIndex].name);
		}
	}

	const float alpha = e.accumulator / VEH_TICK;
	VehiclePack_WriteWheeledProp(e, pProp, alpha < 0.0f ? 0.0f : (alpha > 1.0f ? 1.0f : alpha));

	if (vehicle_sim_debug.GetBool() && gpGlobals->curTime - e.lastLog > vehicle_sim_debug_rate.GetFloat())
	{
		e.lastLog = gpGlobals->curTime;
		const VehicleState& st = e.wheeled;
		int grounded = 0;
		for (int i = 0; i < def.wheelCount; ++i)
			grounded += st.wheels[i].grounded ? 1 : 0;
		WheeledTraceStats_t& ts = e.traceStats;
		Msg(eDLL_T::SERVER, "[VEH-PACK] '%s' pos=(%.0f %.0f %.0f) speed=%.1f km/h vz=%.2f pitch=%.0f gear=%d rpm=%.0f converter=%.2f lockup=%d tcs=%.2f throttle=%.2f brake=%.2f steer=%.1f grounded=%d/%d hull=%d asleep=%d in=(%.2f %.2f) traces=%d failed=%d playerclip=%d entity=%d(%s) mask=%d\n",
			s_defs[e.defIndex].name, st.position.x * VEH_INCHES_PER_METER, st.position.y * VEH_INCHES_PER_METER,
			st.position.z * VEH_INCHES_PER_METER, VehSim_ForwardSpeed(st) * 3.6f, st.velocity.z, VehSim_Pitch(st), st.gear, st.engineRpm,
			st.converterRatio, st.lockup ? 1 : 0, st.tcsTrim, st.throttle, st.brake,
			RAD2DEG(st.steerAngle), grounded, def.wheelCount, st.hullContactCount, st.asleep ? 1 : 0,
			e.inputForward, e.inputLeft, ts.traces, ts.failed, ts.playerClip, ts.entities, ts.lastEntity, vehicle_sim_trace_mask.GetInt());
		ts = WheeledTraceStats_t{};
	}
}

void VehiclePack_Frame(void)
{
	if (!gpGlobals)
		return;
	const float dt = gpGlobals->frameTime;
	if (!(dt > 0.0f) || dt > 1.0f)
		return;

	for (VehiclePackEntry_t& e : s_vehicles)
	{
		if (!e.used)
			continue;

		void* const pProp = SDKEntityState_Resolve(e.prop, ESide::Server);
		if (!pProp)
		{
			e = VehiclePackEntry_t{};
			continue;
		}

		for (int s = 0; s < VEHICLE_SEAT_COUNT; ++s)
		{
			if (e.seats[s].IsValid() && !SDKEntityState_Resolve(e.seats[s], ESide::Server))
				e.seats[s] = SDKEntityHandle();
		}

		if (s_defs[e.defIndex].wheeled)
		{
			VehiclePack_StepWheeled(e, pProp, dt);
			VehiclePack_AuthorRiders(e, dt);
			continue;
		}

		const HaloVehicleDef& def = s_defs[e.defIndex].def;
		CHaloWorld world(pProp);
		e.accumulator = fminf(e.accumulator + dt, kTick * kMaxSubsteps);

		int steps = 0;
		while (e.accumulator >= kTick && steps < kMaxSubsteps)
		{
			e.accumulator -= kTick;
			++steps;

			e.state.driverPresent = e.seats[VEHICLE_SEAT_DRIVER].IsValid();
			e.state.gunnerPresent = e.seats[VEHICLE_SEAT_GUNNER].IsValid();
			e.state.throttleForward = e.inputForward;
			e.state.throttleLeft = e.inputLeft;
			e.state.desiredFacing = e.inputFacing;
			e.state.controlFlags = e.inputControl;

			const HaloVehicleState lastGood = e.state;
			e.prevState = e.state;
			HaloSim_Tick(def, e.state, world);
			if (!IsFiniteVec(e.state.position) || !IsFiniteVec(e.state.translationalVelocity) ||
				!IsFiniteVec(e.state.angularVelocity))
			{
				e.state = lastGood;
				e.state.translationalVelocity = { 0, 0, 0 };
				e.state.angularVelocity = { 0, 0, 0 };
				Warning(eDLL_T::SERVER, "[VEH-PACK] non-finite state on '%s' -- reset to last good\n", s_defs[e.defIndex].name);
			}

			if (!s_bFirstTickLogged)
			{
				s_bFirstTickLogged = true;
				Msg(eDLL_T::SERVER, "[VEH-PACK] first simulation tick ('%s')\n", s_defs[e.defIndex].name);
			}
		}

		const bool firing = e.gunnerFiring && e.seats[VEHICLE_SEAT_GUNNER].IsValid();
		e.barrelRate = firing ? fminf(1.0f, e.barrelRate + dt / kBarrelSpinUpSeconds)
			: fmaxf(0.0f, e.barrelRate - dt / kBarrelSpinDownSeconds);
		e.barrelSpin += e.barrelRate * kBarrelMaxTurnsPerSecond * dt;
		e.barrelSpin -= floorf(e.barrelSpin);

		const float alpha = e.accumulator / kTick;
		VehiclePack_WriteProp(e, pProp, alpha < 0.0f ? 0.0f : (alpha > 1.0f ? 1.0f : alpha));
		VehiclePack_AuthorRiders(e, dt);

		if (vehicle_sim_debug.GetBool() && gpGlobals->curTime - e.lastLog > vehicle_sim_debug_rate.GetFloat())
		{
			e.lastLog = gpGlobals->curTime;
			const HaloVec3& fwd = e.state.forward;
			const HaloVec3& vel = e.state.translationalVelocity;
			HaloVehiclePose pose;
			HaloSim_GetPose(s_defs[e.defIndex].def, e.state, pose);
			const float yawVeh = RAD2DEG(atan2f(fwd.j, fwd.i));
			const float yawIn = RAD2DEG(atan2f(e.inputFacing.j, e.inputFacing.i));
			const float yawVel = RAD2DEG(atan2f(vel.j, vel.i));
			HaloVec3 originWu;
			HaloSim_GetModelOrigin(s_defs[e.defIndex].def, e.state, originWu);
			const HaloVec3 leftWu = { e.state.up.j * fwd.k - e.state.up.k * fwd.j,
				e.state.up.k * fwd.i - e.state.up.i * fwd.k, e.state.up.i * fwd.j - e.state.up.j * fwd.i };
			const HaloVec3 negFwd = { -fwd.i, -fwd.j, -fwd.k };
			const HaloVec3 negLeft = { -leftWu.i, -leftWu.j, -leftWu.k };
			const HaloVehicleDef& probeDef = s_defs[e.defIndex].def;
			const float hullNose = VehiclePack_ProbeHull(originWu, fwd, probeDef.boundsMax.i);
			const float hullTail = VehiclePack_ProbeHull(originWu, negFwd, -probeDef.boundsMin.i);
			const float hullLeft = VehiclePack_ProbeHull(originWu, leftWu, probeDef.boundsMax.j);
			const float hullRight = VehiclePack_ProbeHull(originWu, negLeft, -probeDef.boundsMin.j);
			Msg(eDLL_T::SERVER, "[VEH-PACK] '%s' pos=(%.0f %.0f %.0f) speed=%.1f in/s veh_speed=%.3f turn=%.2f up_k=%.2f grounded=0x%X driver=%d in=(%.2f %.2f) facing=(%.2f %.2f %.2f) rest=%d yaw_veh=%.0f yaw_in=%.0f yaw_vel=%.0f slip=%.0f clamp=%.0f hull=(nose%.2f tail%.2f left%.2f right%.2f) pose=(steer%.1f wheel%.2f susp%.2f %.2f %.2f %.2f)\n",
				s_defs[e.defIndex].name, e.state.position.i * HALO_WU_TO_INCHES, e.state.position.j * HALO_WU_TO_INCHES,
				e.state.position.k * HALO_WU_TO_INCHES,
				sqrtf(vel.i * vel.i + vel.j * vel.j) * HALO_WU_TO_INCHES * HALO_TICKS_PER_SECOND,
				e.state.speed, e.state.turn, e.state.up.k, e.state.groundedMassPointFlags,
				e.state.driverPresent ? 1 : 0, e.inputForward, e.inputLeft,
				e.inputFacing.i, e.inputFacing.j, e.inputFacing.k, (e.state.objectFlags & HALO_OBJ_AT_REST) ? 1 : 0,
				yawVeh, yawIn, yawVel, yawVeh - yawVel, vehicle_sim_look_clamp.GetFloat(),
				hullNose, hullTail, hullLeft, hullRight,
				RAD2DEG(pose.steering), pose.wheelPosition,
				pose.suspension[0], pose.suspension[1], pose.suspension[2], pose.suspension[3]);
		}
	}
}

void VehiclePack_OnRunCommand(CPlayer* pPlayer, CUserCmd* pCmd)
{
	if (!pPlayer || !pCmd)
		return;

	int seat = -1;
	VehiclePackEntry_t* const e = VehiclePack_FindBySeated(pPlayer, &seat);
	if (!e)
		return;

	if (seat == VEHICLE_SEAT_DRIVER)
	{
		auto axis = [](float v)
		{
			if (!std::isfinite(v))
				return 0.0f;
			if (fabsf(v) > 1.0f)
				v /= kFullMove;
			return v < -1.0f ? -1.0f : (v > 1.0f ? 1.0f : v);
		};

		e->inputForward = axis(pCmd->forwardmove);
		// Usercmd side axis is positive to the right; the sim's is positive to the left.
		e->inputLeft = -axis(pCmd->sidemove);

		QAngle view = pCmd->viewangles;
		if (std::isfinite(view.x) && std::isfinite(view.y))
		{
			view.x = view.x < -89.0f ? -89.0f : (view.x > 89.0f ? 89.0f : view.x);

			// The steering servo points the body at desiredFacing and has authority
			// over the whole +-60 deg wheel range. CE/H3 only ever drive it from a
			// cockpit camera locked to the body, so the offset stays small. Ours is a
			// free-look chase camera, so bound the yaw offset here: an unclamped
			// absolute view angle lets the body aim far off its own axis and the
			// vehicle crabs sideways across the player's view.
			const float bodyYaw = RAD2DEG(atan2f(e->state.forward.j, e->state.forward.i));
			float delta = view.y - bodyYaw;
			while (delta > 180.0f)
				delta -= 360.0f;
			while (delta < -180.0f)
				delta += 360.0f;
			const float flLimit = vehicle_sim_look_clamp.GetFloat();
			if (delta > flLimit)
				delta = flLimit;
			else if (delta < -flLimit)
				delta = -flLimit;
			view.y = bodyYaw + delta;
			e->inputFacing = AnglesToForward(view);
		}
		e->inputControl = ((pCmd->buttons & IN_JUMP) ? HALO_CONTROL_JUMP : 0u) |
			((pCmd->buttons & IN_SPEED) ? HALO_CONTROL_BOOST : 0u);
	}
	else if (seat == VEHICLE_SEAT_GUNNER)
	{
		const QAngle& view = pCmd->viewangles;
		if (std::isfinite(view.x) && std::isfinite(view.y))
			e->gunnerAim = AnglesToForward(view);
		e->hasGunnerTarget = VehiclePack_GunnerTarget(pPlayer, view, *e, e->gunnerTarget);
		e->gunnerFiring = (pCmd->buttons & IN_ATTACK) != 0;
	}

	// The sim moves the player with the vehicle; the player's own movement is off.
	pCmd->forwardmove = 0.0f;
	pCmd->sidemove = 0.0f;
	pCmd->upmove = 0.0f;
	pCmd->buttons &= ~(IN_JUMP | IN_DUCK | IN_SPEED | IN_FORWARD | IN_BACK | IN_MOVELEFT | IN_MOVERIGHT);
}

void VehiclePack_LevelShutdown(void)
{
	for (VehiclePackEntry_t& e : s_vehicles)
		e = VehiclePackEntry_t{};
}

//-----------------------------------------------------------------------------
// script natives
//-----------------------------------------------------------------------------
static void* VehiclePack_EntityFromStack(HSQUIRRELVM v, SQInteger idx)
{
	const SQObjectPtr& o = stack_get(v, idx);
	if (sq_isnull(o) || o._type != OT_ENTITY || !o._unVal.pInstance)
		return nullptr;
	void* const p = *reinterpret_cast<void**>(reinterpret_cast<uintptr_t>(o._unVal.pInstance) + 0x50);
	if (!p)
		return nullptr;
	if (SDKEntityState_Resolve(SDKEntityState_GetHandle(p), ESide::Server) != p)
		return nullptr;
	return p;
}

static bool VehiclePack_VectorFromStack(HSQUIRRELVM v, SQInteger idx, Vector3D& out)
{
	const SQVector3D* pVec = nullptr;
	if (SQ_FAILED(sq_getvector(v, idx, &pVec)) || !pVec)
		return false;
	out = Vector3D(pVec->x, pVec->y, pVec->z);
	return std::isfinite(out.x) && std::isfinite(out.y) && std::isfinite(out.z) &&
		fabsf(out.x) < 1.0e6f && fabsf(out.y) < 1.0e6f && fabsf(out.z) < 1.0e6f;
}

// VehiclePack_Register(entity prop, string def, vector origin, vector angles) -> bool
static SQRESULT ServerScript_VehicleSimRegister(HSQUIRRELVM v)
{
	void* const pProp = VehiclePack_EntityFromStack(v, 2);
	const SQChar* pszDef = nullptr;
	Vector3D origin, angles;
	bool ok = false;

	if (pProp && SQ_SUCCEEDED(sq_getstring(v, 3, &pszDef)) && pszDef &&
		VehiclePack_VectorFromStack(v, 4, origin) && VehiclePack_VectorFromStack(v, 5, angles) &&
		!VehiclePack_FindByProp(pProp) && VehiclePack_Count() < vehicle_sim_max.GetInt())
	{
		const int defIndex = VehiclePack_LoadDef(pszDef);
		const SDKEntityHandle h = SDKEntityState_GetHandle(pProp);
		if (defIndex >= 0 && h.IsValid())
		{
			for (VehiclePackEntry_t& e : s_vehicles)
			{
				if (e.used)
					continue;
				e = VehiclePackEntry_t{};
				e.used = true;
				e.defIndex = defIndex;
				e.prop = h;
				const float yaw = DEG2RAD(angles.y);
				const HaloVec3 forward = { cosf(yaw), sinf(yaw), 0.0f };
				const VehicleDefEntry_t& d = s_defs[defIndex];
				Vector3D boundsMin, boundsMax;
				if (d.wheeled)
				{
					const VehVec3 at = { origin.x / VEH_INCHES_PER_METER, origin.y / VEH_INCHES_PER_METER, origin.z / VEH_INCHES_PER_METER };
					VehSim_Reset(d.wheeledDef, e.wheeled, at, yaw);
					e.wheeledPrev = e.wheeled;
					for (int& idx : e.wheeledPoseIndex)
						idx = -1;
					VehiclePack_ResolveWheeledPoses(e, pProp);
					const VehVec3& lo = d.wheeledDef.boundsMin;
					const VehVec3& hi = d.wheeledDef.boundsMax;
					boundsMin = Vector3D(lo.x, lo.y, lo.z) * VEH_INCHES_PER_METER;
					boundsMax = Vector3D(hi.x, hi.y, hi.z) * VEH_INCHES_PER_METER;
				}
				else
				{
					HaloSim_Reset(d.def, e.state, ToWorldUnits(origin), forward, { 0.0f, 0.0f, 1.0f });
					e.prevState = e.state;
					VehiclePack_ResolvePoses(e, pProp);
					boundsMin = ToInches(d.def.boundsMin);
					boundsMax = ToInches(d.def.boundsMax);
				}
				e.inputFacing = forward;
				e.gunnerAim = forward;
				for (int& idx : e.turretPoseIndex)
					idx = -1;
				ok = true;
				// The dedi prop inherits a degenerate box; publish the authored
				// model-space bounds so the retail client culls and traces it.
				if (v_CBaseEntity_SetPusher)
					v_CBaseEntity_SetPusher(pProp, true);
				if (CCollisionProperty* const pColl = reinterpret_cast<CBaseEntity*>(pProp)->CollisionProp())
				{
					pColl->SetBounds(boundsMin, boundsMax);
					pColl->AllowMantle();
					MarkEntityEdictDirty(pProp);
					const int nNetFlags = *reinterpret_cast<const int*>(static_cast<const uint8_t*>(pProp) + kEntOffNetworkedFlags);
					Msg(eDLL_T::SERVER, "[VEH-PACK] registered '%s' at (%.0f %.0f %.0f) yaw %.0f bounds=(%.0f %.0f %.0f)-(%.0f %.0f %.0f) pusher=%d mantle=1\n",
						pszDef, origin.x, origin.y, origin.z, angles.y,
						boundsMin.x, boundsMin.y, boundsMin.z, boundsMax.x, boundsMax.y, boundsMax.z,
						(nNetFlags & kNetworkedFlagPusher) ? 1 : 0);
				}
				else
				{
					Warning(eDLL_T::SERVER, "[VEH-PACK] registered '%s' with no CollisionProp -- bounds unpublished\n", pszDef);
				}
				break;
			}
		}
	}

	sq_pushbool(v, ok ? SQTrue : SQFalse);
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

// VehiclePack_SetSeat(entity prop, int seat, entity player /* null frees it */) -> bool
static SQRESULT ServerScript_VehicleSimSetSeat(HSQUIRRELVM v)
{
	VehiclePackEntry_t* const e = VehiclePack_FindByProp(VehiclePack_EntityFromStack(v, 2));
	SQInteger seat = -1;
	sq_getinteger(v, 3, &seat);
	void* const pPlayer = VehiclePack_EntityFromStack(v, 4);
	bool ok = false;

	if (e && seat >= 0 && seat < VEHICLE_SEAT_COUNT)
	{
		if (!pPlayer)
		{
			e->seats[seat] = SDKEntityHandle();
			if (seat == VEHICLE_SEAT_DRIVER)
			{
				e->inputForward = 0.0f;
				e->inputLeft = 0.0f;
				e->inputControl = 0;
			}
			else if (seat == VEHICLE_SEAT_GUNNER)
				e->gunnerFiring = false;
			ok = true;
		}
		else if (!e->seats[seat].IsValid() && !VehiclePack_FindBySeated(pPlayer, nullptr))
		{
			e->seats[seat] = SDKEntityState_GetHandle(pPlayer);
			e->state.objectFlags &= ~HALO_OBJ_AT_REST;
			VehSim_Wake(e->wheeled);
			ok = e->seats[seat].IsValid();
		}
	}

	sq_pushbool(v, ok ? SQTrue : SQFalse);
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

// VehiclePack_GetSeatOf(entity player) -> int, -1 when not seated
static SQRESULT ServerScript_VehicleSimGetSeatOf(HSQUIRRELVM v)
{
	int seat = -1;
	VehiclePack_FindBySeated(VehiclePack_EntityFromStack(v, 2), &seat);
	sq_pushinteger(v, seat);
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

// VehiclePack_IsVehicle(entity prop) -> bool
static SQRESULT ServerScript_VehicleSimIsVehicle(HSQUIRRELVM v)
{
	sq_pushbool(v, VehiclePack_FindByProp(VehiclePack_EntityFromStack(v, 2)) ? SQTrue : SQFalse);
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

// VehiclePack_IsFlipped(entity prop) -> bool
static SQRESULT ServerScript_VehicleSimIsFlipped(HSQUIRRELVM v)
{
	const VehiclePackEntry_t* const e = VehiclePack_FindByProp(VehiclePack_EntityFromStack(v, 2));
	const bool flipped = e && (s_defs[e->defIndex].wheeled ? VehSim_IsFlipped(e->wheeled) : HaloSim_IsFlipped(e->state));
	sq_pushbool(v, flipped ? SQTrue : SQFalse);
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

// VehiclePack_Flip(entity prop) -> bool: rolls a flipped vehicle back onto its wheels
static SQRESULT ServerScript_VehicleSimFlip(HSQUIRRELVM v)
{
	VehiclePackEntry_t* const e = VehiclePack_FindByProp(VehiclePack_EntityFromStack(v, 2));
	bool ok = false;
	if (e && s_defs[e->defIndex].wheeled)
	{
		if (VehSim_IsFlipped(e->wheeled))
		{
			VehSim_Upright(s_defs[e->defIndex].wheeledDef, e->wheeled);
			e->wheeledPrev = e->wheeled;
			ok = true;
		}
	}
	else if (e && HaloSim_IsFlipped(e->state))
	{
		// Roll toward whichever side is lower.
		const HaloVec3& f = e->state.forward;
		const HaloVec3& u = e->state.up;
		const float leftZ = u.i * f.j - u.j * f.i;
		HaloSim_StartUpending(e->state, leftZ > 0.0f ? 1 : 2);
		ok = true;
	}
	sq_pushbool(v, ok ? SQTrue : SQFalse);
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

// VehiclePack_GetSpeed(entity prop) -> float, inches per second
static SQRESULT ServerScript_VehicleSimGetSpeed(HSQUIRRELVM v)
{
	const VehiclePackEntry_t* const e = VehiclePack_FindByProp(VehiclePack_EntityFromStack(v, 2));
	float speed = 0.0f;
	if (e && s_defs[e->defIndex].wheeled)
	{
		const VehVec3& vel = e->wheeled.velocity;
		speed = sqrtf(vel.x * vel.x + vel.y * vel.y + vel.z * vel.z) * VEH_INCHES_PER_METER;
	}
	else if (e)
	{
		const HaloVec3& vel = e->state.translationalVelocity;
		speed = sqrtf(vel.i * vel.i + vel.j * vel.j + vel.k * vel.k) * HALO_WU_TO_INCHES * HALO_TICKS_PER_SECOND;
	}
	sq_pushfloat(v, speed);
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

// VehiclePack_GetPose(entity prop) -> array<float>:
// [steering deg, wheel, wheel_rear, susp_lb, susp_lf, susp_rb, susp_rf, velocity]
static SQRESULT ServerScript_VehicleSimGetPose(HSQUIRRELVM v)
{
	const VehiclePackEntry_t* const e = VehiclePack_FindByProp(VehiclePack_EntityFromStack(v, 2));
	float out[kPoseCount] = {};
	if (e)
		VehiclePack_EntryPoseValues(*e, out);

	sq_newarray(v, 0);
	for (const float f : out)
	{
		sq_pushfloat(v, f);
		sq_arrayappend(v, -2);
	}
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

// VehiclePack_SetTurret(entity prop, entity turret) -> bool: the gunner seat aims this prop
static SQRESULT ServerScript_VehicleSimSetTurret(HSQUIRRELVM v)
{
	VehiclePackEntry_t* const e = VehiclePack_FindByProp(VehiclePack_EntityFromStack(v, 2));
	void* const pTurret = VehiclePack_EntityFromStack(v, 3);
	bool ok = false;
	if (e && pTurret && pTurret != SDKEntityState_Resolve(e->prop, ESide::Server))
	{
		e->turret = SDKEntityState_GetHandle(pTurret);
		ok = e->turret.IsValid();
		char line[128];
		int n = 0;
		for (int i = 0; i < kTurretPoseCount; ++i)
		{
			e->turretPoseIndex[i] = PoseParamExt_Lookup(pTurret, s_turretPoseNames[i]);
			n += snprintf(line + n, sizeof(line) - n, " %s=%d", s_turretPoseNames[i], e->turretPoseIndex[i]);
			if (n >= static_cast<int>(sizeof(line)))
				break;
		}
		Msg(eDLL_T::SERVER, "[VEH-PACK] '%s' turret pose params%s\n", s_defs[e->defIndex].name, line);
	}
	sq_pushbool(v, ok ? SQTrue : SQFalse);
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

// VehiclePack_GetBoost(entity prop) -> float, the [0, 1] boost envelope
static SQRESULT ServerScript_VehicleSimGetBoost(HSQUIRRELVM v)
{
	const VehiclePackEntry_t* const e = VehiclePack_FindByProp(VehiclePack_EntityFromStack(v, 2));
	sq_pushfloat(v, (e && !s_defs[e->defIndex].wheeled) ? e->state.boost : 0.0f);
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

// VehiclePack_GetBarrelRate(entity prop) -> float, the [0, 1] turret spin-up
static SQRESULT ServerScript_VehicleSimGetBarrelRate(HSQUIRRELVM v)
{
	const VehiclePackEntry_t* const e = VehiclePack_FindByProp(VehiclePack_EntityFromStack(v, 2));
	sq_pushfloat(v, e ? e->barrelRate : 0.0f);
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

// VehicleSim_SetPose(entity prop, string pose, float value) -> bool: drives a definition pose whose
// source is "script" (a lift, a door); the value is clamped to the pose's range
static SQRESULT ServerScript_VehicleSimSetPose(HSQUIRRELVM v)
{
	VehiclePackEntry_t* const e = VehiclePack_FindByProp(VehiclePack_EntityFromStack(v, 2));
	const SQChar* pszPose = nullptr;
	SQFloat value = 0.0f;
	bool ok = false;
	if (e && s_defs[e->defIndex].wheeled && SQ_SUCCEEDED(sq_getstring(v, 3, &pszPose)) && pszPose
		&& SQ_SUCCEEDED(sq_getfloat(v, 4, &value)) && std::isfinite(value))
	{
		const VehicleDef& def = s_defs[e->defIndex].wheeledDef;
		for (int p = 0; p < def.poseCount; ++p)
		{
			if (def.poses[p].source != VEH_POSE_SCRIPT || strcmp(def.poses[p].name, pszPose) != 0)
				continue;
			e->scriptPose[p] = Clamp(static_cast<float>(value), def.poses[p].min, def.poses[p].max);
			ok = true;
			break;
		}
	}
	sq_pushbool(v, ok ? SQTrue : SQFalse);
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

// VehicleSim_SetHold(entity prop, bool hold) -> bool: while held the vehicle brakes fully and ignores
// its driver's drive input
static SQRESULT ServerScript_VehicleSimSetHold(HSQUIRRELVM v)
{
	VehiclePackEntry_t* const e = VehiclePack_FindByProp(VehiclePack_EntityFromStack(v, 2));
	SQBool hold = SQFalse;
	bool ok = false;
	if (e && SQ_SUCCEEDED(sq_getbool(v, 3, &hold)))
	{
		if (e->hold != (hold != SQFalse))
			Msg(eDLL_T::SERVER, "[VEH-PACK] '%s' hold %s\n", s_defs[e->defIndex].name, hold ? "on" : "off");
		e->hold = hold != SQFalse;
		ok = true;
	}
	sq_pushbool(v, ok ? SQTrue : SQFalse);
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

// VehicleSim_GetDriveInput(entity prop) -> vector: the driver's drive axes from the last usercmd
// (x forward, y left, each -1..1), read even while the vehicle is held; zero without a driver
static SQRESULT ServerScript_VehicleSimGetDriveInput(HSQUIRRELVM v)
{
	const VehiclePackEntry_t* const e = VehiclePack_FindByProp(VehiclePack_EntityFromStack(v, 2));
	const bool driver = e && e->seats[VEHICLE_SEAT_DRIVER].IsValid();
	const SQVector3D input(driver ? e->inputForward : 0.0f, driver ? e->inputLeft : 0.0f, 0.0f);
	sq_pushvector(v, &input);
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

// VehiclePack_Unregister(entity prop): stops simulating; seats are freed
static SQRESULT ServerScript_VehicleSimUnregister(HSQUIRRELVM v)
{
	VehiclePackEntry_t* const e = VehiclePack_FindByProp(VehiclePack_EntityFromStack(v, 2));
	if (e)
		*e = VehiclePackEntry_t{};
	sq_pushbool(v, e ? SQTrue : SQFalse);
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

void VehiclePack_RegisterServerNatives(CSquirrelVM* s)
{
	if (!s)
		return;
	Script_RegisterFuncNamed(s, "VehicleSim_Register", "Server_Script_VehicleSim_Register",
		"Starts simulating a vehicle prop from a mod definition: <ns>__<def> reads scripts/<ns>/<def>.json, a bare name scripts/cafefps_vehiclepack/<name>.json", "bool",
		"entity prop, string def, vector origin, vector angles", false, ServerScript_VehicleSimRegister);
	Script_RegisterFuncNamed(s, "VehicleSim_SetSeat", "Server_Script_VehicleSim_SetSeat",
		"Puts a player in a vehicle seat (0 driver, 1 gunner, 2 passenger); null frees it", "bool",
		"entity prop, int seat, entity player", false, ServerScript_VehicleSimSetSeat);
	Script_RegisterFuncNamed(s, "VehicleSim_GetSeatOf", "Server_Script_VehicleSim_GetSeatOf",
		"Seat the player occupies, -1 when not in a vehicle", "int",
		"entity player", false, ServerScript_VehicleSimGetSeatOf);
	Script_RegisterFuncNamed(s, "VehicleSim_IsVehicle", "Server_Script_VehicleSim_IsVehicle",
		"True when the prop is a simulated vehicle", "bool",
		"entity prop", false, ServerScript_VehicleSimIsVehicle);
	Script_RegisterFuncNamed(s, "VehicleSim_IsFlipped", "Server_Script_VehicleSim_IsFlipped",
		"True when the vehicle is upside down", "bool",
		"entity prop", false, ServerScript_VehicleSimIsFlipped);
	Script_RegisterFuncNamed(s, "VehicleSim_Flip", "Server_Script_VehicleSim_Flip",
		"Rolls a flipped vehicle back onto its wheels", "bool",
		"entity prop", false, ServerScript_VehicleSimFlip);
	Script_RegisterFuncNamed(s, "VehicleSim_GetSpeed", "Server_Script_VehicleSim_GetSpeed",
		"Vehicle speed in inches per second", "float",
		"entity prop", false, ServerScript_VehicleSimGetSpeed);
	Script_RegisterFuncNamed(s, "VehicleSim_GetPose", "Server_Script_VehicleSim_GetPose",
		"Overlay pose values: steering deg, wheel, wheel_rear, susp_lb, susp_lf, susp_rb, susp_rf, velocity", "array<float>",
		"entity prop", false, ServerScript_VehicleSimGetPose);
	Script_RegisterFuncNamed(s, "VehicleSim_SetPose", "Server_Script_VehicleSim_SetPose",
		"Sets a definition pose whose source is script (a lift, a door), clamped to its range", "bool",
		"entity prop, string pose, float value", false, ServerScript_VehicleSimSetPose);
	Script_RegisterFuncNamed(s, "VehicleSim_SetHold", "Server_Script_VehicleSim_SetHold",
		"While held the vehicle brakes fully and ignores its driver's drive input", "bool",
		"entity prop, bool hold", false, ServerScript_VehicleSimSetHold);
	Script_RegisterFuncNamed(s, "VehicleSim_GetDriveInput", "Server_Script_VehicleSim_GetDriveInput",
		"Driver's drive axes from the last usercmd (x forward, y left), zero without a driver", "vector",
		"entity prop", false, ServerScript_VehicleSimGetDriveInput);
	Script_RegisterFuncNamed(s, "VehicleSim_SetTurret", "Server_Script_VehicleSim_SetTurret",
		"Gives the vehicle a turret prop the gunner seat aims", "bool",
		"entity prop, entity turret", false, ServerScript_VehicleSimSetTurret);
	Script_RegisterFuncNamed(s, "VehicleSim_GetBoost", "Server_Script_VehicleSim_GetBoost",
		"Boost envelope, 0 when not boosting and 1 at full boost", "float",
		"entity prop", false, ServerScript_VehicleSimGetBoost);
	Script_RegisterFuncNamed(s, "VehicleSim_GetBarrelRate", "Server_Script_VehicleSim_GetBarrelRate",
		"Turret barrel spin-up, 0 idle and 1 at full rate", "float",
		"entity prop", false, ServerScript_VehicleSimGetBarrelRate);
	Script_RegisterFuncNamed(s, "VehicleSim_Unregister", "Server_Script_VehicleSim_Unregister",
		"Stops simulating the vehicle and frees its seats", "bool",
		"entity prop", false, ServerScript_VehicleSimUnregister);
	Msg(eDLL_T::SERVER, "[VEH-PACK] server natives registered\n");
}

void VVehiclePack::GetFun(void) const
{
	// The trigger and projectile vcalls ahead of the pusher-list edit pin the server body.
	Module_FindPattern(g_GameDll,
		"40 53 56 48 81 EC 28 01 00 00 48 8B 01 0F B6 DA 48 8B F1 FF 90 B8 02 00 00 84 C0 74 15")
		.GetPtr(v_CBaseEntity_SetPusher);
	// 0x1608 frame probe; the client half enumerates with a different frame.
	Module_FindPattern(g_GameDll,
		"48 89 4C 24 08 55 53 57 41 55 48 8D AC 24 ?? ?? ?? ?? B8 08 16 00 00 E8 ?? ?? ?? ?? 48 2B E0 48 8D 85 ?? ?? ?? ?? 49 8B F8")
		.GetPtr(v_CBaseEntity_SimplePushOtherEntities);

	if (!v_CBaseEntity_SetPusher)
		Warning(eDLL_T::SERVER, "[VEH-PACK] SetPusher pattern unresolved -- vehicles are not pushers: standing on a moving one mispredicts\n");
	if (!v_CBaseEntity_SimplePushOtherEntities)
		Warning(eDLL_T::SERVER, "[VEH-PACK] SimplePushOtherEntities pattern unresolved -- moving vehicles do not carry or push players\n");
}
