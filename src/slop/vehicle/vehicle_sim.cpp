//=============================================================================//
//
// Purpose: wheeled vehicle dynamics core.
//
//=============================================================================//
#if !defined(VEHICLE_SIM_STANDALONE)
#include "core/stdafx.h"
#endif // !VEHICLE_SIM_STANDALONE
#include "vehicle_sim.h"

#include <cmath>
#include <cstdio>
#include <cstring>

namespace
{

constexpr float kPi = 3.14159265f;
constexpr float kGravity = 9.81f;
constexpr float kAirDensity = 1.225f;
constexpr float kRadPerSecToRpm = 60.0f / (2.0f * kPi);
// Below this contact speed the tire bristles carry the damping the slip terms lose.
constexpr float kLowSpeed = 3.0f;
// Normalised combined slip the tire state may hold at a standstill and at speed.
constexpr float kWindupCap = 1.5f;
constexpr float kSlideCap = 25.0f;
constexpr float kHullSlop = 0.005f;
// Share of a penetration the position-only correction removes per substep.
constexpr float kSplitFactor = 0.3f;
// Tire deflection, as a share of its radius, at which the carcass bottoms on the rim.
constexpr float kRimDeflection = 0.15f;
// Ticks a wheel keeps its last contact plane while its traces fail.
constexpr int kContactMemoryTicks = 6;
// Gap within which a rim contact is already solved, so a fast approach cannot skip past it.
constexpr float kRimMargin = 0.02f;
// Lean wheel queries: ticks between full fans, and how close a ray must land to the known plane.
constexpr int kLeanTicks = 3;
constexpr float kSmoothNormalDot = 0.998f;
constexpr float kSmoothPlaneGap = 0.015f;
// Hull rays reach this far past their point; a miss lets the point skip up to kHullMaxSkip ticks.
constexpr float kHullMargin = 0.4f;
constexpr int kHullMaxSkip = 8;
constexpr float kMaxCorrection = 2.0f;
constexpr int kContactIterations = 6;
constexpr float kSleepSpeed = 0.05f;
constexpr float kSleepTime = 1.0f;
constexpr float kWakeCheckInterval = 0.5f;
// Angled wheel rays fan this far either side of straight down to catch steps.
constexpr float kWheelRayAngle = 0.61f;
// Automatic box: seconds between shifts it chooses, acceleration (m/s^2) the next gear must still offer, and
// the share of engine torque left through a power shift.
constexpr float kGearHold = 1.0f;
constexpr float kUpshiftReserve = 0.3f;
constexpr float kKickdownDecel = 0.5f;
constexpr float kShiftTorqueDip = 0.7f;
// Traction control: slip (in peak slips) past which the engine is trimmed; how far (m/s) a wheel may turn ahead
// of its axle partner over the ground before it is braked, the brake share per m/s past that, and its slew rate.
constexpr float kTcsSlip = 1.5f;
constexpr float kTcsSpread = 1.0f;
constexpr float kTcsMinSpin = 0.5f;
constexpr float kTcsGain = 0.3f;
constexpr float kTcsRate = 6.0f;
constexpr float kTcsTrimRate = 4.0f;
constexpr float kTcsTrimRelease = 1.5f;

inline VehVec3 Vec(float x, float y, float z) { return { x, y, z }; }
inline VehVec3 operator+(const VehVec3& a, const VehVec3& b) { return { a.x + b.x, a.y + b.y, a.z + b.z }; }
inline VehVec3 operator-(const VehVec3& a, const VehVec3& b) { return { a.x - b.x, a.y - b.y, a.z - b.z }; }
inline VehVec3 operator-(const VehVec3& a) { return { -a.x, -a.y, -a.z }; }
inline VehVec3 operator*(const VehVec3& a, float s) { return { a.x * s, a.y * s, a.z * s }; }
inline VehVec3& operator+=(VehVec3& a, const VehVec3& b) { a.x += b.x; a.y += b.y; a.z += b.z; return a; }
inline float Dot(const VehVec3& a, const VehVec3& b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
inline VehVec3 Cross(const VehVec3& a, const VehVec3& b) { return { a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x }; }
inline float Length(const VehVec3& a) { return sqrtf(Dot(a, a)); }
inline float Clamp(float v, float lo, float hi) { return v < lo ? lo : (v > hi ? hi : v); }
inline float Sign(float v) { return v < 0.0f ? -1.0f : 1.0f; }

inline VehVec3 Normalize(const VehVec3& a, const VehVec3& fallback)
{
	const float len = Length(a);
	return len > 1e-6f ? a * (1.0f / len) : fallback;
}

inline bool Finite(const VehVec3& v)
{
	return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z);
}

inline VehVec3 Rotate(const VehQuat& q, const VehVec3& v)
{
	const VehVec3 u = { q.x, q.y, q.z };
	const VehVec3 t = Cross(u, v) * 2.0f;
	return v + t * q.w + Cross(u, t);
}

inline VehVec3 RotateInv(const VehQuat& q, const VehVec3& v)
{
	return Rotate({ q.w, -q.x, -q.y, -q.z }, v);
}

inline VehQuat QuatNormalize(const VehQuat& q)
{
	const float len = sqrtf(q.w * q.w + q.x * q.x + q.y * q.y + q.z * q.z);
	if (!(len > 1e-6f))
		return { 1.0f, 0.0f, 0.0f, 0.0f };
	const float s = 1.0f / len;
	return { q.w * s, q.x * s, q.y * s, q.z * s };
}

inline VehQuat QuatFromYaw(float yaw)
{
	return { cosf(yaw * 0.5f), 0.0f, 0.0f, sinf(yaw * 0.5f) };
}

struct Frame
{
	VehVec3 forward, left, up;
};

inline Frame BodyFrame(const VehicleState& s)
{
	return { Rotate(s.orientation, Vec(1, 0, 0)), Rotate(s.orientation, Vec(0, 1, 0)), Rotate(s.orientation, Vec(0, 0, 1)) };
}

inline VehVec3 ModelToWorld(const VehicleDef& def, const VehicleState& s, const VehVec3& p)
{
	return s.position + Rotate(s.orientation, p - def.centerOfMass);
}

// World-space inverse inertia applied to a vector.
inline VehVec3 InvInertia(const VehicleDef& def, const VehicleState& s, const VehVec3& v)
{
	const VehVec3 b = RotateInv(s.orientation, v);
	return Rotate(s.orientation, Vec(b.x / def.inertia.x, b.y / def.inertia.y, b.z / def.inertia.z));
}

inline VehVec3 PointVelocity(const VehicleState& s, const VehVec3& p)
{
	return s.velocity + Cross(s.angularVelocity, p - s.position);
}

inline VehVec3 HubBind(const VehicleDef& def, int wheel)
{
	const VehAxleDef& a = def.axles[wheel / 2];
	return Vec(a.x, (wheel & 1) ? -a.halfTrack : a.halfTrack, a.hubZ);
}

//-----------------------------------------------------------------------------
// driveline topology: one internal node per user diff plus one per driven axle
//-----------------------------------------------------------------------------
struct DriveNode
{
	VehDiffSettings settings;
	float split;
	int child[2];          // >= 0 node, < 0 is -(wheel + 1)
	int wheelCount;
	int wheels[VEH_MAX_WHEELS];
	float coef[VEH_MAX_WHEELS]; // wheel speed weight seen from this node's input
};

struct Driveline
{
	int nodeCount;
	DriveNode nodes[VEH_MAX_DIFFS + VEH_MAX_AXLES];
	int order[VEH_MAX_DIFFS + VEH_MAX_AXLES]; // children before parents
	int orderCount;
	int root;
	int wheelCount;
	int wheels[VEH_MAX_WHEELS];
	float coef[VEH_MAX_WHEELS]; // per unit gearbox output ratio
};

void CollectSubtree(Driveline& dl, int node, float scale, int* pCount, int* pWheels, float* pCoef)
{
	const DriveNode& n = dl.nodes[node];
	for (int c = 0; c < 2; ++c)
	{
		const float share = c == 0 ? n.split : 1.0f - n.split;
		const int child = n.child[c];
		if (child < 0)
		{
			pWheels[*pCount] = -child - 1;
			pCoef[*pCount] = scale * share;
			++*pCount;
		}
		else
			CollectSubtree(dl, child, scale * share, pCount, pWheels, pCoef);
	}
}

void PostOrder(const Driveline& dl, int node, int* pOrder, int* pCount)
{
	for (int c = 0; c < 2; ++c)
	{
		if (dl.nodes[node].child[c] >= 0)
			PostOrder(dl, dl.nodes[node].child[c], pOrder, pCount);
	}
	pOrder[(*pCount)++] = node;
}

// Rebuilt from the def every tick; it is small and keeps the def flat.
bool BuildDriveline(const VehicleDef& def, Driveline& dl)
{
	memset(&dl, 0, sizeof(dl));
	int axleNode[VEH_MAX_AXLES];
	for (int a = 0; a < def.axleCount; ++a)
	{
		axleNode[a] = -1;
		if (!def.axles[a].driven)
			continue;
		DriveNode& n = dl.nodes[def.diffCount + dl.nodeCount];
		n.settings = def.axles[a].diff;
		n.split = 0.5f;
		n.child[0] = -(a * 2 + 0) - 1;
		n.child[1] = -(a * 2 + 1) - 1;
		axleNode[a] = def.diffCount + dl.nodeCount;
		++dl.nodeCount;
	}
	dl.nodeCount += def.diffCount;

	auto resolve = [&](int encoded) -> int
	{
		if (encoded >= 0)
			return encoded < def.diffCount ? encoded : -1000;
		const int axle = -encoded - 1;
		return (axle < def.axleCount && axleNode[axle] >= 0) ? axleNode[axle] : -1000;
	};

	// every node hangs off exactly one parent, so subtrees never share wheels
	int parents[VEH_MAX_DIFFS + VEH_MAX_AXLES] = {};
	for (int d = 0; d < def.diffCount; ++d)
	{
		DriveNode& n = dl.nodes[d];
		n.settings = def.diffs[d].settings;
		n.split = def.diffs[d].split;
		n.child[0] = resolve(def.diffs[d].childA);
		n.child[1] = resolve(def.diffs[d].childB);
		// children must come after their parent, which also rules out cycles
		for (int c = 0; c < 2; ++c)
		{
			if (n.child[c] == -1000 || (n.child[c] < def.diffCount && n.child[c] <= d) || ++parents[n.child[c]] > 1)
				return false;
		}
	}

	dl.root = resolve(def.rootDiff);
	if (dl.root < 0 || parents[dl.root] != 0)
		return false;

	for (int i = 0; i < dl.nodeCount; ++i)
	{
		DriveNode& n = dl.nodes[i];
		n.wheelCount = 0;
		CollectSubtree(dl, i, 1.0f, &n.wheelCount, n.wheels, n.coef);
	}
	PostOrder(dl, dl.root, dl.order, &dl.orderCount);
	dl.wheelCount = dl.nodes[dl.root].wheelCount;
	memcpy(dl.wheels, dl.nodes[dl.root].wheels, sizeof(dl.wheels));
	memcpy(dl.coef, dl.nodes[dl.root].coef, sizeof(dl.coef));
	// every driven axle must hang off the root
	for (int a = 0; a < def.axleCount; ++a)
	{
		if (!def.axles[a].driven)
			continue;
		bool found = false;
		for (int k = 0; k < dl.wheelCount; ++k)
			found |= dl.wheels[k] / 2 == a;
		if (!found)
			return false;
	}
	return true;
}

float EngineCurve(const VehEngineDef& e, float rpm)
{
	if (rpm <= e.curveRpm[0])
		return e.curveTorque[0];
	for (int i = 1; i < e.curveCount; ++i)
	{
		if (rpm <= e.curveRpm[i])
		{
			const float t = (rpm - e.curveRpm[i - 1]) / (e.curveRpm[i] - e.curveRpm[i - 1]);
			return e.curveTorque[i - 1] + (e.curveTorque[i] - e.curveTorque[i - 1]) * t;
		}
	}
	return e.curveTorque[e.curveCount - 1];
}

float EngineFriction(const VehEngineDef& e, float rpm)
{
	const float t = Clamp((rpm - e.idleRpm) / (e.redlineRpm - e.idleRpm), 0.0f, 1.0f);
	return e.frictionTorque + (e.brakingTorque - e.frictionTorque) * t;
}

float GearRatio(const VehicleDef& def, int gear)
{
	if (gear > 0)
		return def.gearbox.ratios[gear - 1] * def.gearbox.finalDrive;
	if (gear < 0)
		return -def.gearbox.reverseRatio * def.gearbox.finalDrive;
	return 0.0f;
}

// Pump (engine side) and turbine (gearbox side) torque of a torque converter. Below the coupling point the
// pump absorbs capacity * pump^2 and the stator multiplies it at the turbine; above it the fluid couples 1:1
// and the torque fades to zero at equal speeds, then reverses when the wheels drive the engine.
void ConverterTorque(const VehGearboxDef& gb, float pump, float turbine, float* pPump, float* pTurbine, float* pRatio)
{
	const float c = gb.couplingPoint;
	const float sr = turbine / fmaxf(pump, 1.0f);
	*pRatio = sr;
	if (sr <= 1.0f)
	{
		const float shape = sr < c ? 1.0f : (1.0f - sr) / (1.0f - c);
		const float t = gb.converterCapacity * pump * pump * shape;
		const float multiply = sr < c ? gb.stallTorqueRatio + (1.0f - gb.stallTorqueRatio) * fmaxf(sr, 0.0f) / c : 1.0f;
		*pPump = t;
		*pTurbine = t * multiply;
		return;
	}
	const float t = -gb.converterCapacity * turbine * turbine * fminf((sr - 1.0f) / (1.0f - c), 1.0f);
	*pPump = t;
	*pTurbine = t;
}

// Normalised combined-slip curve; peak 1 at s = 1.
inline float TireCurve(const VehTireDef& t, float s)
{
	return sinf(t.shapeC * atanf(t.shapeB * s));
}

//-----------------------------------------------------------------------------
// contacts
//-----------------------------------------------------------------------------
struct WheelGeometry
{
	VehVec3 hubBind;   // world, travel 0
	VehVec3 forward;   // wheel heading, steered
	VehVec3 axle;      // wheel spin axis (left)
};

WheelGeometry GetWheelGeometry(const VehicleDef& def, const VehicleState& s, const Frame& f, int wheel)
{
	WheelGeometry g;
	g.hubBind = ModelToWorld(def, s, HubBind(def, wheel));
	const float steer = s.wheels[wheel].steer;
	g.forward = f.forward * cosf(steer) + f.left * sinf(steer);
	g.axle = f.left * cosf(steer) - f.forward * sinf(steer);
	return g;
}

// Hub travel at which the tire cylinder rests on the plane; false when the plane is too steep to carry it.
bool TravelOnPlane(const WheelGeometry& g, const VehVec3& up, float radius, float halfWidth, const VehVec3& point,
	const VehVec3& normal, float* pTravel)
{
	const float nu = Dot(normal, up);
	if (nu < 0.2f)
		return false;
	const float na = Dot(normal, g.axle);
	const float reach = radius * sqrtf(Clamp(1.0f - na * na, 0.0f, 1.0f)) + halfWidth * fabsf(na);
	*pTravel = (reach + Dot(normal, point - g.hubBind)) / nu;
	return true;
}

// Hub travel at which the wheel circle passes through an edge point.
bool TravelOnPoint(const WheelGeometry& g, const VehVec3& up, float radius, const VehVec3& point, float* pTravel)
{
	const VehVec3 d = g.hubBind - point;
	const float b = Dot(up, d);
	const float disc = b * b - Dot(d, d) + radius * radius;
	if (disc < 0.0f)
		return false;
	*pTravel = -b + sqrtf(disc);
	return true;
}

// Highest hub travel at which the tire touches any of its samples, with the sample and the normal it pushes along.
bool EnvelopeTravel(const VehicleDef& def, const VehWheelState& w, const WheelGeometry& g, const VehVec3& up, int wheel,
	float* pTravel, VehVec3* pPoint, VehVec3* pNormal)
{
	const float radius = def.freeRadius[wheel];
	const float halfWidth = def.axles[wheel / 2].tire.width * 0.5f;
	bool found = false;
	for (int k = 0; k < w.sampleCount; ++k)
	{
		float travel;
		VehVec3 normal = w.sampleNormal[k];
		if (w.sampleEdgeMask & (1u << k))
		{
			if (!TravelOnPoint(g, up, radius, w.samplePoint[k], &travel))
				continue;
			normal = Normalize(g.hubBind + up * travel - w.samplePoint[k], up);
		}
		else if (!TravelOnPlane(g, up, radius, halfWidth, w.samplePoint[k], normal, &travel))
			continue;
		if (!found || travel > *pTravel)
		{
			found = true;
			*pTravel = travel;
			*pPoint = w.samplePoint[k];
			*pNormal = normal;
		}
	}
	return found;
}

// Rays start inside the wheel well, at the top of the tire with the suspension fully compressed, so a
// mound under the wheel never puts the start in solid. They fan through the tread at full droop:
// straight down, fore and aft along the tread, and at both tire shoulders. A fore or aft ray that hits
// a steep face probes down just past it for the obstacle's top edge.
void QueryWheel(const VehicleDef& def, VehicleState& s, const Frame& f, int wheel, IVehicleWorld& world)
{
	const VehAxleDef& axle = def.axles[wheel / 2];
	const float radius = def.freeRadius[wheel];
	const float halfWidth = axle.tire.width * 0.5f;
	const float bump = axle.suspension.bump;
	const float droop = axle.suspension.droop;
	VehWheelState& w = s.wheels[wheel];
	const WheelGeometry g = GetWheelGeometry(def, s, f, wheel);
	const VehVec3 top = g.hubBind + f.up * (bump + radius + 0.05f);
	const VehVec3 lowHub = g.hubBind - f.up * droop;

	int count = 0;
	uint32_t edges = 0;
	VehVec3 points[VEH_WHEEL_SAMPLES], normals[VEH_WHEEL_SAMPLES];
	VehVec3 ground[VEH_WHEEL_RAYS], groundNormal[VEH_WHEEL_RAYS];
	int groundCount = 0;
	bool centreMissed = false;
	bool irregular = false;

	// On one even surface the centre ray and the leading arc ray confirm the plane; anything that disagrees
	// with it, and every few ticks regardless, gets the full fan.
	const int lead = Dot(s.velocity, g.forward) >= 0.0f ? 1 : 2;
	if (w.smooth && w.hasContact && w.leanTicks < kLeanTicks)
	{
		bool agree = true;
		for (int pass = 0; pass < 2 && agree; ++pass)
		{
			const int r = pass == 0 ? 0 : lead;
			const VehVec3 along = r == 2 ? g.forward * -1.0f : g.forward;
			const VehVec3 target = r == 0 ? lowHub - f.up * radius
				: lowHub + (f.up * -cosf(kWheelRayAngle) + along * sinf(kWheelRayAngle)) * radius;
			const VehVec3 dir = Normalize(target - top, f.up * -1.0f);
			VehHit hit;
			agree = world.Trace(top, top + dir * (Length(target - top) + 0.15f), hit) &&
				Dot(hit.normal, w.contactNormal) > kSmoothNormalDot &&
				fabsf(Dot(hit.point - w.contactPoint, w.contactNormal)) < kSmoothPlaneGap;
			if (agree)
			{
				points[count] = hit.point;
				normals[count] = hit.normal;
				++count;
			}
		}
		if (agree)
		{
			++w.leanTicks;
			w.contactAge = 0;
			w.sampleCount = count;
			w.sampleEdgeMask = 0;
			for (int k = 0; k < count; ++k)
			{
				w.samplePoint[k] = points[k];
				w.sampleNormal[k] = normals[k];
			}
			return;
		}
		count = 0;
	}

	for (int r = 0; r < VEH_WHEEL_RAYS && count < VEH_WHEEL_SAMPLES; ++r)
	{
		VehVec3 start = top, target;
		VehVec3 along = g.forward;
		if (r == 0)
			target = lowHub - f.up * radius;
		else if (r <= 2)
		{
			along = r == 1 ? g.forward : g.forward * -1.0f;
			target = lowHub + (f.up * -cosf(kWheelRayAngle) + along * sinf(kWheelRayAngle)) * radius;
		}
		else
		{
			const VehVec3 side = g.axle * (r == 3 ? halfWidth * 0.8f : -halfWidth * 0.8f);
			start = top + side;
			target = lowHub + side - f.up * radius;
		}
		const VehVec3 dir = Normalize(target - start, f.up * -1.0f);
		const float length = Length(target - start) + 0.15f;
		VehHit hit;
		if (!world.Trace(start, start + dir * length, hit))
		{
			centreMissed |= r == 0;
			continue;
		}

		const bool steep = Dot(hit.normal, f.up) < 0.6f;
		irregular |= steep;
		if (!steep)
		{
			ground[groundCount] = hit.point;
			groundNormal[groundCount] = hit.normal;
			++groundCount;
		}
		else if (r == 1 || r == 2)
		{
			// an obstacle face across the tread: the tire must roll over its top edge
			points[count] = hit.point;
			normals[count] = hit.normal;
			edges |= 1u << count;
			++count;
			if (count < VEH_WHEEL_SAMPLES)
			{
				const VehVec3 inside = hit.point + along * 0.03f;
				const VehVec3 from = inside + f.up * Dot(top - inside, f.up);
				VehHit edge;
				if (world.Trace(from, inside - f.up * 0.02f, edge) && Dot(edge.normal, f.up) > 0.3f)
				{
					points[count] = edge.point - along * 0.03f;
					normals[count] = edge.normal;
					edges |= 1u << count;
					++count;
				}
			}
		}
		else
		{
			points[count] = hit.point;
			normals[count] = hit.normal;
			edges |= 1u << count;
			++count;
		}
	}

	// The carcass bridges ground features shorter than its footprint, so the ground under the tread enters as one
	// least-squares plane through its hits rather than as whichever ridge stands highest this tick.
	if (groundCount > 0 && count < VEH_WHEEL_SAMPLES)
	{
		VehVec3 centre = Vec(0, 0, 0), avgNormal = Vec(0, 0, 0);
		for (int k = 0; k < groundCount; ++k)
		{
			centre += ground[k] * (1.0f / groundCount);
			avgNormal += groundNormal[k];
		}
		VehVec3 normal = Normalize(avgNormal, f.up);
		if (groundCount >= 3)
		{
			float sxx = 0, sxy = 0, syy = 0, sxz = 0, syz = 0;
			for (int k = 0; k < groundCount; ++k)
			{
				const VehVec3 d = ground[k] - centre;
				const float x = Dot(d, g.forward), y = Dot(d, g.axle), z = Dot(d, f.up);
				sxx += x * x; sxy += x * y; syy += y * y; sxz += x * z; syz += y * z;
			}
			// slopes the samples cannot resolve (all along one line) come from the surface normals instead
			const float nu = fmaxf(Dot(normal, f.up), 0.2f);
			float bx = -Dot(normal, g.forward) / nu, by = -Dot(normal, g.axle) / nu;
			const float det = sxx * syy - sxy * sxy;
			if (det > 1e-4f)
			{
				bx = (sxz * syy - syz * sxy) / det;
				by = (syz * sxx - sxz * sxy) / det;
			}
			else if (sxx > 1e-3f)
				bx = sxz / sxx;
			else if (syy > 1e-3f)
				by = syz / syy;
			normal = Normalize(f.up - g.forward * bx - g.axle * by, f.up);
		}
		points[count] = centre;
		normals[count] = normal;
		++count;
	}

	// A trace that fails (a seam, a start inside a mesh) must not drop a wheel that was on the ground a moment
	// ago; the last samples stand in until the traces agree again.
	const bool recent = w.hasContact && w.contactAge < kContactMemoryTicks;
	if (recent && (centreMissed || count == 0))
	{
		for (int k = 0; k < w.sampleCount && count < VEH_WHEEL_SAMPLES; ++k)
		{
			points[count] = w.samplePoint[k];
			normals[count] = w.sampleNormal[k];
			if (w.sampleEdgeMask & (1u << k))
				edges |= 1u << count;
			++count;
		}
		++w.contactAge;
	}
	else
		w.contactAge = 0;

	w.sampleCount = count;
	w.sampleEdgeMask = edges;
	for (int k = 0; k < count; ++k)
	{
		w.samplePoint[k] = points[k];
		w.sampleNormal[k] = normals[k];
	}
	w.smooth = groundCount > 1 && !irregular && !centreMissed && w.contactAge == 0;
	for (int k = 1; k < groundCount && w.smooth; ++k)
	{
		w.smooth = Dot(groundNormal[k], groundNormal[0]) > kSmoothNormalDot &&
			fabsf(Dot(ground[k] - ground[0], groundNormal[0])) < kSmoothPlaneGap;
	}
	w.leanTicks = 0;
	float travel;
	VehVec3 point, normal;
	w.hasContact = EnvelopeTravel(def, w, g, f.up, wheel, &travel, &point, &normal) && travel > -droop - radius;
	if (w.hasContact)
	{
		w.contactPoint = point;
		w.contactNormal = normal;
	}
}

// Each ray runs from the centre of mass through its hull point and on past it. A miss proves the point has that
// much room, so it is not traced again until it could have moved that far.
void QueryHull(const VehicleDef& def, VehicleState& s, IVehicleWorld& world)
{
	s.hullContactCount = 0;
	for (int i = 0; i < def.hullPointCount; ++i)
	{
		if (s.hullSkip[i] > 0)
		{
			--s.hullSkip[i];
			continue;
		}
		const VehVec3 p = ModelToWorld(def, s, def.hullPoints[i]);
		const VehVec3 toPoint = p - s.position;
		const float reach = Length(toPoint);
		const VehVec3 dir = Normalize(toPoint, Vec(0, 0, -1));
		VehHit hit;
		if (!world.Trace(s.position, p + dir * kHullMargin, hit))
		{
			const float speed = Length(PointVelocity(s, p));
			const float ticks = kHullMargin / fmaxf(speed * VEH_TICK, 1e-3f) - 1.0f;
			s.hullSkip[i] = static_cast<uint8_t>(Clamp(ticks, 0.0f, static_cast<float>(kHullMaxSkip)));
			continue;
		}
		if (hit.fraction * (reach + kHullMargin) > reach)
			continue;
		VehHullContact& c = s.hullContacts[s.hullContactCount++];
		c.point = i;
		c.planePoint = hit.point;
		c.normal = hit.normal;
	}
}

void QueryContacts(const VehicleDef& def, VehicleState& s, IVehicleWorld& world)
{
	const Frame f = BodyFrame(s);
	for (int i = 0; i < def.wheelCount; ++i)
		QueryWheel(def, s, f, i, world);
	QueryHull(def, s, world);
}

//-----------------------------------------------------------------------------
// body impulses: the sprung body moves along its own up axis on its own, while
// across that axis the unsprung masses ride with it
//-----------------------------------------------------------------------------
inline VehVec3 LinearResponse(const VehicleDef& def, const VehVec3& up, const VehVec3& impulse)
{
	const float along = Dot(impulse, up);
	return up * (along / def.sprungMass) + (impulse - up * along) * (1.0f / def.mass);
}

void ApplyImpulse(const VehicleDef& def, VehicleState& s, const VehVec3& up, const VehVec3& point, const VehVec3& impulse)
{
	s.velocity += LinearResponse(def, up, impulse);
	s.angularVelocity += InvInertia(def, s, Cross(point - s.position, impulse));
}

float EffectiveMass(const VehicleDef& def, const VehicleState& s, const VehVec3& up, const VehVec3& point, const VehVec3& dir)
{
	const VehVec3 r = point - s.position;
	const float k = Dot(LinearResponse(def, up, dir), dir) + Dot(Cross(InvInertia(def, s, Cross(r, dir)), r), dir);
	return k > 1e-9f ? 1.0f / k : 0.0f;
}

struct Constraint
{
	VehVec3 point;     // world
	VehVec3 normal;
	float depth;
	float friction;
	float accumulated;
	float accumulatedT[2];
	VehVec3 tangent[2];
	int wheel;         // rim contact of this wheel, -1 for the hull
};

// Wheel-side travel and its rate, read from the axle's degrees of freedom.
inline void SideTravel(const VehicleDef& def, const VehicleState& s, int wheel, float* pTravel, float* pVel)
{
	const int a = wheel / 2;
	if (!def.axles[a].solid)
	{
		*pTravel = s.wheels[wheel].travel;
		*pVel = s.wheels[wheel].travelVel;
		return;
	}
	const float arm = (wheel & 1) ? -def.axles[a].halfTrack : def.axles[a].halfTrack;
	*pTravel = s.axles[a].heave + arm * s.axles[a].roll;
	*pVel = s.axles[a].heaveVel + arm * s.axles[a].rollVel;
}

// Moves one wheel side of an axle by `delta` travel and `deltaVel` rate, leaving the other side where it is.
inline void ShiftSide(const VehicleDef& def, VehicleState& s, int wheel, float delta, float deltaVel)
{
	const int a = wheel / 2;
	if (!def.axles[a].solid)
	{
		s.wheels[wheel].travel += delta;
		s.wheels[wheel].travelVel += deltaVel;
		return;
	}
	const float arm = (wheel & 1) ? -def.axles[a].halfTrack : def.axles[a].halfTrack;
	s.axles[a].heave += delta * 0.5f;
	s.axles[a].roll += delta * 0.5f / arm;
	s.axles[a].heaveVel += deltaVel * 0.5f;
	s.axles[a].rollVel += deltaVel * 0.5f / arm;
}

// Rate change of one wheel side per unit impulse there.
inline float SideMobility(const VehicleDef& def, int wheel)
{
	const int a = wheel / 2;
	if (!def.axles[a].solid)
		return 1.0f / def.wheelMass[wheel];
	const float t = def.axles[a].halfTrack;
	return 1.0f / def.axleMass[a] + t * t / def.axleRollInertia[a];
}

// Impulse `j` (positive pushes the wheel side up) on one wheel side of an axle.
inline void SideImpulse(const VehicleDef& def, VehicleState& s, int wheel, float j)
{
	const int a = wheel / 2;
	if (!def.axles[a].solid)
	{
		s.wheels[wheel].travelVel += j / def.wheelMass[wheel];
		return;
	}
	const float arm = (wheel & 1) ? -def.axles[a].halfTrack : def.axles[a].halfTrack;
	s.axles[a].heaveVel += j / def.axleMass[a];
	s.axles[a].rollVel += j * arm / def.axleRollInertia[a];
}

inline float BumpStopForce(const VehicleDef& def, int spring, const VehSuspensionDef& susp, float travel)
{
	const float start = susp.bump - susp.bumpStopLength;
	if (travel <= start)
		return 0.0f;
	const float x = (travel - start) / susp.bumpStopLength;
	return def.springRate[spring] * 6.0f * susp.bumpStopLength * x * x;
}

// Distance from the steering reference line to the axle that sets the turn: the steered axle farthest from it
// (front or rear steer alike), or the farthest axle when none steers (tracks).
float SteerBase(const VehicleDef& def)
{
	float base = 0.0f;
	bool steered = false;
	for (int a = 0; a < def.axleCount; ++a)
	{
		if (def.axles[a].steer == 0.0f)
			continue;
		base = fmaxf(base, fabsf(def.axles[a].x - def.steerRefX));
		steered = true;
	}
	if (!steered)
	{
		for (int a = 0; a < def.axleCount; ++a)
			base = fmaxf(base, fabsf(def.axles[a].x - def.steerRefX));
	}
	return base;
}

// Backing up, the same steer swings a tracked vehicle's nose the other way. A pivot that creeps a little
// backwards must not flip the turn, so only reverse input or a real roll back counts.
float SkidSteerDir(const VehicleState& s, float speed)
{
	return s.input.forward < -0.05f || (speed < -2.0f && s.input.forward <= 0.05f) ? -1.0f : 1.0f;
}

// Driving aids, applied only while wheels touch the ground and in proportion to how many do:
//  stability   leans the body back toward the ground under it once it tips past the deadzone, and damps the rock
//  turn assist pulls the yaw rate onto the path the front wheels steer (a spin or a plough both get corrected);
//              the handbrake switches it off so the tail can still be thrown out
//  downforce   presses the body onto its springs, growing with the square of speed
void DrivingAids(const VehicleDef& def, const VehicleState& s, const Frame& f, VehVec3& force, VehVec3& torque)
{
	const float assist = s.input.assist;
	if (!(assist > 0.0f))
		return;
	int grounded = 0;
	VehVec3 groundUp = Vec(0.0f, 0.0f, 0.0f);
	for (int i = 0; i < def.wheelCount; ++i)
	{
		if (s.wheels[i].grounded)
		{
			++grounded;
			groundUp += s.wheels[i].contactNormal;
		}
	}
	if (grounded == 0)
		return;
	const float share = assist * static_cast<float>(grounded) / def.wheelCount;
	groundUp = Normalize(groundUp, Vec(0.0f, 0.0f, 1.0f));
	// a wheel against a wall or a curb face reports that face; lean toward the sky instead
	if (groundUp.z < 0.5f)
		groundUp = Vec(0.0f, 0.0f, 1.0f);

	if (def.stability > 0.0f)
	{
		const VehVec3 lean = Cross(f.up, groundUp);
		auto past = [&](float e) { return Sign(e) * fmaxf(fabsf(asinf(Clamp(e, -1.0f, 1.0f))) - def.stabilityDeadzone, 0.0f); };
		const float roll = past(Dot(lean, f.forward));
		const float pitch = past(Dot(lean, f.left));
		const float rollRate = Dot(s.angularVelocity, f.forward);
		const float pitchRate = Dot(s.angularVelocity, f.left);
		// pitch gets half: a vehicle cresting a hill should still nose over
		const float aRoll = def.stability * roll - def.stabilityDamping * rollRate;
		const float aPitch = 0.5f * (def.stability * pitch - def.stabilityDamping * pitchRate);
		torque += (f.forward * (aRoll * def.inertia.x) + f.left * (aPitch * def.inertia.y)) * share;
	}

	const float speed = Dot(s.velocity, f.forward);
	if (def.turnAssist > 0.0f && !s.input.handbrake)
	{
		const float wheelbase = fmaxf(SteerBase(def), 0.5f);
		const int rear = def.axleCount - 1;
		const float rearAngle = def.axles[rear].steer == 0.0f ? s.wheels[rear * 2].steer : 0.0f;
		float target = speed * (tanf(s.steerAngle) - tanf(rearAngle)) / wheelbase;
		// tracks turn at a rate, not along a radius; backing up, the same steer swings the nose the other way
		if (def.skidSteer > 0.0f)
			target = Clamp(s.input.steer, -1.0f, 1.0f) * def.skidTurnRate * SkidSteerDir(s, speed);
		const float yawRate = Dot(s.angularVelocity, f.up);
		const float alpha = Clamp(def.turnAssist * (target - yawRate), -def.turnAssistMax, def.turnAssistMax);
		torque += f.up * (alpha * def.inertia.z * share);
	}

	if (def.downforce > 0.0f && def.topSpeed > 0.0f)
	{
		const float v = speed / def.topSpeed;
		force += f.up * (-def.downforce * def.mass * kGravity * def.gravityScale * v * v * share);
	}
}

// Even wheels are the left belt. Every wheel on a belt turns at the belt's speed; the steering unit then
// pushes the belts towards the speed difference that turns the hull at skidTurnRate, up to its torque.
void CoupleTracks(const VehicleDef& def, const VehicleState& s, const Frame& f, float* spinFree, float h)
{
	float inertia[2] = {}, momentum[2] = {}, brake[2] = {};
	float radius = 0.0f, halfTrack = 0.0f;
	for (int i = 0; i < def.wheelCount; ++i)
	{
		const VehAxleDef& axle = def.axles[i / 2];
		const int side = i & 1;
		inertia[side] += axle.tire.inertia;
		momentum[side] += axle.tire.inertia * spinFree[i];
		brake[side] += axle.brakeTorque;
		radius += axle.tire.radius / def.wheelCount;
		halfTrack += axle.halfTrack / def.wheelCount;
	}
	if (inertia[0] <= 0.0f || inertia[1] <= 0.0f || radius <= 0.0f)
		return;
	float spin[2] = { momentum[0] / inertia[0], momentum[1] / inertia[1] };

	const float dir = SkidSteerDir(s, Dot(s.velocity, f.forward));
	const float steer = def.maxSteer > 0.0f ? Clamp(s.steerAngle / def.maxSteer, -1.0f, 1.0f) : Clamp(s.input.steer, -1.0f, 1.0f);
	const float want = s.input.parked ? 0.0f : steer * dir * def.skidTurnRate * 2.0f * halfTrack / radius;
	float impulse = (want - (spin[1] - spin[0])) / (1.0f / inertia[0] + 1.0f / inertia[1]);
	const float cap = h * def.skidSteer * fminf(brake[0], brake[1]);
	impulse = Clamp(impulse, -cap, cap);
	spin[1] += impulse / inertia[1];
	spin[0] -= impulse / inertia[0];

	// pivoting with the pedals released: the brakes hold the belts' common speed, so the hull turns in place
	if (fabsf(s.input.forward) <= 0.05f && fabsf(s.input.steer) > 0.05f && !s.input.parked)
	{
		const float total = inertia[0] + inertia[1];
		const float common = (inertia[0] * spin[0] + inertia[1] * spin[1]) / total;
		const float hold = h * (brake[0] + brake[1]) / total;
		const float cut = Clamp(common, -hold, hold);
		spin[0] -= cut;
		spin[1] -= cut;
	}
	for (int i = 0; i < def.wheelCount; ++i)
		spinFree[i] = spin[i & 1];
}

void Substep(const VehicleDef& def, const Driveline& dl, VehicleState& s, float h, float throttle, float brake, bool handbrake)
{
	const Frame f = BodyFrame(s);
	const VehVec3 up = f.up;
	const float g = kGravity * def.gravityScale;
	const VehVec3 gravity = Vec(0.0f, 0.0f, -g);
	const float gravityUp = Dot(gravity, up);
	VehVec3 force = gravity * def.sprungMass;
	VehVec3 torque = Vec(0.0f, 0.0f, 0.0f);

	// unsprung weight across the body axis rides on the body
	for (int a = 0; a < def.axleCount; ++a)
		force += (gravity - up * gravityUp) * def.axleMass[a];

	float travel[VEH_MAX_WHEELS], travelVel[VEH_MAX_WHEELS], contactTravel[VEH_MAX_WHEELS], nuOf[VEH_MAX_WHEELS];
	float tireUp[VEH_MAX_WHEELS];     // tire force along the body axis, carried by the unsprung mass
	VehVec3 hubPoint[VEH_MAX_WHEELS], patch[VEH_MAX_WHEELS];
	WheelGeometry geo[VEH_MAX_WHEELS];

	// tires: normal force from the compliant carcass, then slip forces from that load
	for (int i = 0; i < def.wheelCount; ++i)
	{
		VehWheelState& w = s.wheels[i];
		const VehAxleDef& axle = def.axles[i / 2];
		const VehTireDef& tire = axle.tire;
		SideTravel(def, s, i, &travel[i], &travelVel[i]);
		w.travel = travel[i];
		geo[i] = GetWheelGeometry(def, s, f, i);
		hubPoint[i] = geo[i].hubBind + up * travel[i];
		patch[i] = hubPoint[i] - up * def.freeRadius[i];
		contactTravel[i] = -1e9f;
		nuOf[i] = 1.0f;
		tireUp[i] = 0.0f;
		w.grounded = false;
		w.load = 0.0f;
		w.deflection = 0.0f;
		w.forceLong = 0.0f;
		w.forceLat = 0.0f;

		float uc;
		VehVec3 samplePoint;
		if (w.hasContact && EnvelopeTravel(def, w, geo[i], up, i, &uc, &samplePoint, &w.contactNormal))
		{
			const VehVec3& n = w.contactNormal;
			const float nu = fmaxf(Dot(n, up), 0.2f);
			contactTravel[i] = uc;
			nuOf[i] = nu;
			const float deflection = (uc - travel[i]) * nu;
			if (deflection > 0.0f)
			{
				const VehVec3 hubVel = PointVelocity(s, hubPoint[i]) + up * travelVel[i];
				const float rate = -Dot(n, hubVel);
				w.deflection = deflection;
				// past the rim the carcass is solid; the rim contact constraint carries the rest
				const float carcass = fminf(deflection, kRimDeflection * def.freeRadius[i]);
				w.load = fmaxf(0.0f, def.tireStiffness[i] * carcass + def.tireDamping[i] * rate);
				w.grounded = true;
			}
		}

		if (!w.grounded)
		{
			w.slipLong *= 0.9f;
			w.slipLat *= 0.9f;
			continue;
		}

		const VehVec3& n = w.contactNormal;
		const VehVec3 contact = hubPoint[i] - n * (def.freeRadius[i] - w.deflection);
		patch[i] = contact;
		const VehVec3 tLong = Normalize(geo[i].forward - n * Dot(n, geo[i].forward), f.forward);
		const VehVec3 tLat = Cross(n, tLong);
		const VehVec3 v = PointVelocity(s, contact);
		const float vx = Dot(v, tLong);
		const float vy = Dot(v, tLat);
		const float wheelSpeed = w.spin * tire.radius;

		const float avx = fabsf(vx);
		w.slipLong = (w.slipLong + h * (wheelSpeed - vx) / tire.relaxLong) / (1.0f + h * avx / tire.relaxLong);
		w.slipLat = (w.slipLat + h * -vy / tire.relaxLat) / (1.0f + h * avx / tire.relaxLat);
		w.slipLong = Clamp(w.slipLong, -1.0f, 10.0f);
		w.slipLat = Clamp(w.slipLat, -1.5f, 1.5f);
		// At a crawl the slip state is tread deflection; past the force peak the tread slides instead of
		// winding up further, so an impact cannot store a push the tire releases later.
		const float fade = Clamp(1.0f - avx / kLowSpeed, 0.0f, 1.0f);
		{
			const float px = w.slipLong / tire.peakSlipRatio;
			const float py = w.slipLat / tanf(tire.peakSlipAngle);
			const float wound = sqrtf(px * px + py * py);
			const float cap = kWindupCap + (kSlideCap - kWindupCap) * (1.0f - fade);
			if (wound > cap)
			{
				w.slipLong *= cap / wound;
				w.slipLat *= cap / wound;
			}
		}

		const float nominal = def.staticLoad[i];
		const float scale = Clamp(1.0f - tire.loadSensitivity * (w.load / nominal - 1.0f), 0.4f, 1.3f);
		const float muX = tire.muLong * scale;
		const float muY = tire.muLat * scale;
		const float sx = w.slipLong / tire.peakSlipRatio;
		const float sy = w.slipLat / tanf(tire.peakSlipAngle);
		const float sn = sqrtf(sx * sx + sy * sy);
		const float k = sn > 1e-6f ? TireCurve(tire, sn) / sn : tire.shapeB * tire.shapeC;
		float fx = muX * w.load * k * sx;
		float fy = muY * w.load * k * sy;

		// Low-speed bristle damping, capped to what the wheel and its share of the body can take
		// in one explicit step. A brake-locked wheel takes no spin, so only the body bounds it.
		if (fade > 0.0f && w.load > 0.0f)
		{
			const float bodyMass = fmaxf(nominal / g, 1.0f);
			const float stiffX = muX * w.load * tire.shapeB * tire.shapeC / (tire.peakSlipRatio * tire.relaxLong);
			const float stiffY = muY * w.load * tire.shapeB * tire.shapeC / (tanf(tire.peakSlipAngle) * tire.relaxLat);
			const bool locked = w.spin == 0.0f && w.brakeTorque > 0.0f;
			const float capX = 0.8f / (h * (1.0f / bodyMass + (locked ? 0.0f : tire.radius * tire.radius / tire.inertia)));
			const float capY = 0.8f * bodyMass / h;
			const float cx = fminf(2.0f * sqrtf(stiffX * bodyMass), capX) * fade;
			const float cy = fminf(2.0f * sqrtf(stiffY * bodyMass), capY) * fade;
			fx -= cx * (vx - wheelSpeed);
			fy -= cy * vy;
		}

		// friction ellipse
		const float ex = fx / fmaxf(muX * w.load, 1e-3f);
		const float ey = fy / fmaxf(muY * w.load, 1e-3f);
		const float e = sqrtf(ex * ex + ey * ey);
		if (e > 1.0f)
		{
			fx /= e;
			fy /= e;
		}
		w.forceLong = fx;
		w.forceLat = fy;

		// along the suspension axis the force lifts the wheel; across it the links carry it into the body
		const VehVec3 groundForce = n * w.load + tLong * fx + tLat * fy;
		tireUp[i] = Dot(groundForce, up);
		const VehVec3 across = groundForce - up * tireUp[i];
		force += across;
		torque += Cross(contact - s.position, across);
	}

	// springs, dampers, anti-roll bars and bump stops: equal and opposite on body and axle
	float wheelForce[VEH_MAX_WHEELS] = {};   // net suspension force pushing each wheel side down (independent)
	float seatForce[VEH_MAX_WHEELS] = {};    // solid axle: spring force at each seat
	float stopForce[VEH_MAX_WHEELS] = {};    // solid axle: bump stop at each wheel side
	for (int a = 0; a < def.axleCount; ++a)
	{
		const VehAxleDef& axle = def.axles[a];
		const VehSuspensionDef& susp = axle.suspension;
		float springTravel[2], springVel[2];
		for (int side = 0; side < 2; ++side)
		{
			const int i = a * 2 + side;
			if (axle.solid)
			{
				const float arm = side ? -axle.springHalfTrack : axle.springHalfTrack;
				springTravel[side] = s.axles[a].heave + arm * s.axles[a].roll;
				springVel[side] = s.axles[a].heaveVel + arm * s.axles[a].rollVel;
			}
			else
			{
				springTravel[side] = travel[i];
				springVel[side] = travelVel[i];
			}
		}
		// a walking beam shares one spring between the axles of its group, side by side
		float sharedTravel[2] = { springTravel[0], springTravel[1] };
		if (axle.bogie >= 0)
		{
			for (int side = 0; side < 2; ++side)
			{
				float sum = 0.0f;
				int n = 0;
				for (int b = 0; b < def.axleCount; ++b)
				{
					if (def.axles[b].bogie != axle.bogie)
						continue;
					const float arm = side ? -def.axles[b].springHalfTrack : def.axles[b].springHalfTrack;
					sum += def.axles[b].solid ? s.axles[b].heave + arm * s.axles[b].roll : s.wheels[b * 2 + side].travel;
					++n;
				}
				sharedTravel[side] = sum / n;
			}
		}
		const float roll = susp.antiRoll * (springTravel[0] - springTravel[1]);
		for (int side = 0; side < 2; ++side)
		{
			const int i = a * 2 + side;
			const float spring = def.springPreload[i] + def.springRate[i] * sharedTravel[side] +
				springVel[side] * (springVel[side] > 0.0f ? def.damperBump[i] : def.damperRebound[i]) + (side ? -roll : roll);
			const float stop = BumpStopForce(def, i, susp, travel[i]);
			if (axle.solid)
			{
				seatForce[i] = spring;
				stopForce[i] = stop;
				const VehVec3 seat = ModelToWorld(def, s, Vec(axle.x, side ? -axle.springHalfTrack : axle.springHalfTrack, axle.hubZ)) +
					up * springTravel[side];
				force += up * (spring + stop);
				torque += Cross(seat - s.position, up * spring) + Cross(hubPoint[i] - s.position, up * stop);
			}
			else
			{
				wheelForce[i] = spring + stop;
				force += up * wheelForce[i];
				torque += Cross(hubPoint[i] - s.position, up * wheelForce[i]);
			}
		}
	}

	// driveline: an implicit clutch couples the engine to the wheels' spin, then each
	// locking differential pulls its two sides together up to its torque capacity
	float spinFree[VEH_MAX_WHEELS];
	for (int i = 0; i < def.wheelCount; ++i)
	{
		const VehTireDef& tire = def.axles[i / 2].tire;
		spinFree[i] = s.wheels[i].spin - h * s.wheels[i].forceLong * tire.radius / tire.inertia;
		s.wheels[i].driveTorque = 0.0f;
	}

	const VehEngineDef& engine = def.engine;
	const float ratio = GearRatio(def, s.gear);
	float clutchTorque = 0.0f;
	float engineTorque;
	{
		const float rpm = s.engineSpin * kRadPerSecToRpm;
		float gas = throttle;
		const float idleFloor = engine.idleRpm * 1.05f;
		if (rpm < idleFloor)
			gas = fmaxf(gas, Clamp((idleFloor - rpm) / (engine.idleRpm * 0.1f), 0.0f, 1.0f));
		if (rpm > engine.redlineRpm)
			gas = 0.0f;
		engineTorque = gas * EngineCurve(engine, rpm) - (1.0f - gas) * EngineFriction(engine, rpm);
	}

	if (ratio != 0.0f && s.clutch > 0.0f)
	{
		float spinIn = 0.0f, accel = 0.0f, invInertia = 0.0f;
		for (int k = 0; k < dl.wheelCount; ++k)
		{
			const int i = dl.wheels[k];
			const float c = dl.coef[k] * ratio;
			const float inertia = def.axles[i / 2].tire.inertia;
			spinIn += c * s.wheels[i].spin;
			accel += c * (spinFree[i] - s.wheels[i].spin) / h;
			invInertia += c * c / inertia;
		}
		// torque that brings engine and gearbox input to one speed by the end of the step
		const float lock = (s.engineSpin - spinIn + h * (engineTorque / engine.inertia - accel)) /
			(h * (1.0f / engine.inertia + invInertia));
		float outputTorque;
		if (def.gearbox.converter && !s.lockup)
		{
			float turbineTorque;
			ConverterTorque(def.gearbox, s.engineSpin, spinIn, &clutchTorque, &turbineTorque, &s.converterRatio);
			clutchTorque *= s.clutch;
			turbineTorque *= s.clutch;
			// past the coupling point the fluid cannot drive one side past the other within a step
			if (s.converterRatio >= def.gearbox.couplingPoint && clutchTorque * lock > 0.0f && fabsf(clutchTorque) > fabsf(lock))
				clutchTorque = turbineTorque = lock;
			outputTorque = turbineTorque;
			s.clutchLocked = false;
		}
		else
		{
			const float capacity = def.gearbox.clutchTorque * s.clutch;
			clutchTorque = Clamp(lock, -capacity, capacity);
			outputTorque = clutchTorque;
			s.clutchLocked = fabsf(lock) <= capacity;
			s.converterRatio = s.engineSpin > 1.0f ? spinIn / s.engineSpin : 0.0f;
		}
		for (int k = 0; k < dl.wheelCount; ++k)
		{
			const int i = dl.wheels[k];
			const float t = dl.coef[k] * ratio * outputTorque;
			s.wheels[i].driveTorque = t;
			spinFree[i] += h * t / def.axles[i / 2].tire.inertia;
		}
	}
	else
		s.clutchLocked = false;

	s.engineSpin += h * (engineTorque - clutchTorque) / engine.inertia;
	s.engineSpin = Clamp(s.engineSpin, 0.0f, engine.redlineRpm * 1.1f / kRadPerSecToRpm);
	s.engineRpm = s.engineSpin * kRadPerSecToRpm;

	for (int pass = 0; pass < 2; ++pass)
	{
		for (int o = 0; o < dl.orderCount; ++o)
		{
			const DriveNode& node = dl.nodes[dl.order[o]];
			if (node.settings.type == VEH_DIFF_OPEN)
				continue;
			float spin[2] = {}, invInertia[2] = {};
			int first[2], count[2];
			// the subtree wheel list is child a's wheels followed by child b's
			const int countA = node.child[0] < 0 ? 1 : dl.nodes[node.child[0]].wheelCount;
			first[0] = 0; count[0] = countA;
			first[1] = countA; count[1] = node.wheelCount - countA;
			for (int c = 0; c < 2; ++c)
			{
				const float share = c == 0 ? node.split : 1.0f - node.split;
				for (int k = first[c]; k < first[c] + count[c]; ++k)
				{
					const int i = node.wheels[k];
					const float rel = node.coef[k] / share;
					spin[c] += rel * spinFree[i];
					invInertia[c] += rel * rel / def.axles[i / 2].tire.inertia;
				}
			}
			float lock = (spin[0] - spin[1]) / (h * (invInertia[0] + invInertia[1]));
			if (node.settings.type == VEH_DIFF_LSD)
			{
				float input = 0.0f;
				for (int k = 0; k < node.wheelCount; ++k)
					input += fabsf(s.wheels[node.wheels[k]].driveTorque);
				const float capacity = node.settings.preload + node.settings.bias * input;
				lock = Clamp(lock, -capacity, capacity);
			}
			for (int c = 0; c < 2; ++c)
			{
				const float share = c == 0 ? node.split : 1.0f - node.split;
				const float t = c == 0 ? -lock : lock;
				for (int k = first[c]; k < first[c] + count[c]; ++k)
				{
					const int i = node.wheels[k];
					const float rel = node.coef[k] / share;
					spinFree[i] += h * rel * t / def.axles[i / 2].tire.inertia;
				}
			}
		}
	}

	if (def.skidSteer > 0.0f)
		CoupleTracks(def, s, f, spinFree, h);

	// brakes and rolling resistance are friction: they can stop a wheel but never reverse it
	for (int i = 0; i < def.wheelCount; ++i)
	{
		VehWheelState& w = s.wheels[i];
		const VehAxleDef& axle = def.axles[i / 2];
		float brakeTorque = brake * axle.brakeTorque;
		// a locking wheel turns slower than the ground under it, whichever way the vehicle rolls
		const float travelDir = Dot(s.velocity, f.forward);
		if (def.abs && brakeTorque > 0.0f && w.grounded && fabsf(travelDir) > 2.0f &&
			w.slipLong * Sign(travelDir) < -axle.tire.peakSlipRatio * 1.3f)
			brakeTorque *= 0.25f;
		if (handbrake)
			brakeTorque = fmaxf(brakeTorque, axle.handbrakeTorque);
		brakeTorque = fmaxf(brakeTorque, w.tcsBrake * axle.brakeTorque);
		w.brakeTorque = brakeTorque;
		const float friction = brakeTorque + axle.tire.rollingResistance * w.load * axle.tire.radius;
		const float stop = h * friction / axle.tire.inertia;
		const float spin = spinFree[i];
		w.spin = fabsf(spin) <= stop ? 0.0f : spin - Sign(spin) * stop;
		w.angle += w.spin * h;
		if (w.angle > 2.0f * kPi * 1024.0f || w.angle < -2.0f * kPi * 1024.0f)
			w.angle = fmodf(w.angle, 2.0f * kPi);
	}

	// aero
	const float speed = Length(s.velocity);
	force += s.velocity * (-0.5f * kAirDensity * def.dragArea * speed);

	// self-righting in the air
	bool anyGrounded = false;
	for (int i = 0; i < def.wheelCount; ++i)
		anyGrounded |= s.wheels[i].grounded;
	if (!anyGrounded && def.airControl > 0.0f && s.hullContactCount == 0)
	{
		const VehVec3 axis = Cross(up, Vec(0, 0, 1));
		const VehVec3 tumble = s.angularVelocity - up * Dot(s.angularVelocity, up);
		const VehVec3 b = RotateInv(s.orientation, axis * def.airControl - tumble * (2.0f * sqrtf(def.airControl)));
		torque += Rotate(s.orientation, Vec(b.x * def.inertia.x, b.y * def.inertia.y, 0.0f));
	}
	DrivingAids(def, s, f, force, torque);

	// body
	float hubVelUp[VEH_MAX_WHEELS];
	for (int i = 0; i < def.wheelCount; ++i)
		hubVelUp[i] = Dot(PointVelocity(s, hubPoint[i]), up);
	s.velocity += LinearResponse(def, up, force * h);
	{
		const VehVec3 wb = RotateInv(s.orientation, s.angularVelocity);
		const VehVec3 lb = Vec(wb.x * def.inertia.x, wb.y * def.inertia.y, wb.z * def.inertia.z);
		const VehVec3 gyro = Rotate(s.orientation, Cross(wb, lb));
		s.angularVelocity += InvInertia(def, s, torque - gyro) * h;
	}

	// unsprung masses move relative to the body, so the body's own acceleration at the hub appears as a
	// fictitious force on them
	float frameAccel[VEH_MAX_WHEELS];
	for (int i = 0; i < def.wheelCount; ++i)
		frameAccel[i] = (Dot(PointVelocity(s, hubPoint[i]), up) - hubVelUp[i]) / h;
	for (int a = 0; a < def.axleCount; ++a)
	{
		const VehAxleDef& axle = def.axles[a];
		const int l = a * 2, r = a * 2 + 1;
		if (axle.solid)
		{
			const float heaveForce = tireUp[l] + tireUp[r] - seatForce[l] - seatForce[r] - stopForce[l] - stopForce[r];
			const float rollTorque = axle.halfTrack * (tireUp[l] - tireUp[r] - stopForce[l] + stopForce[r]) -
				axle.springHalfTrack * (seatForce[l] - seatForce[r]);
			const float frameHeave = 0.5f * (frameAccel[l] + frameAccel[r]);
			const float frameRoll = (frameAccel[l] - frameAccel[r]) / (2.0f * axle.halfTrack);
			VehAxleState& as = s.axles[a];
			as.heaveVel += h * (heaveForce / def.axleMass[a] + gravityUp - frameHeave);
			as.rollVel += h * (rollTorque / def.axleRollInertia[a] - frameRoll);
			as.heave += h * as.heaveVel;
			as.roll += h * as.rollVel;
		}
		else
		{
			for (int i = l; i <= r; ++i)
			{
				VehWheelState& w = s.wheels[i];
				w.travelVel += h * ((tireUp[i] - wheelForce[i]) / def.wheelMass[i] + gravityUp - frameAccel[i]);
				w.travel += h * w.travelVel;
			}
		}
	}

	// travel limits and rim contact: inelastic impulses between the wheel and the body, positions projected
	Constraint cons[VEH_MAX_HULL_POINTS + VEH_MAX_WHEELS];
	int consCount = 0;
	for (int i = 0; i < def.wheelCount; ++i)
	{
		const VehSuspensionDef& susp = def.axles[i / 2].suspension;
		float u, uv;
		SideTravel(def, s, i, &u, &uv);
		const VehVec3 hub = geo[i].hubBind + up * u;

		// The tire carcass bottoms out on the rim. Along the suspension axis the wheel gives way; across it
		// (a rock face, a kerb) the push goes into the body. Positions are corrected the same way.
		if (contactTravel[i] > -1e8f)
		{
			const VehVec3& n = s.wheels[i].contactNormal;
			const float nU = Dot(n, up);
			const float rim = (contactTravel[i] - u) * nuOf[i] - kRimDeflection * def.freeRadius[i];
			if (rim > -kRimMargin)
			{
				const float lift = rim > 0.0f ? fminf(rim * fmaxf(nU, 0.0f), fmaxf(susp.bump - u, 0.0f)) : 0.0f;
				ShiftSide(def, s, i, lift, 0.0f);
				SideTravel(def, s, i, &u, &uv);
				Constraint& k = cons[consCount++];
				k.point = patch[i];
				k.normal = n;
				k.depth = rim - lift * nU;
				k.friction = 0.0f;
				k.wheel = i;
			}
		}

		const float limit = u > susp.bump ? susp.bump : (u < -susp.droop ? -susp.droop : u);
		if (limit != u)
		{
			ShiftSide(def, s, i, limit - u, 0.0f);
			const float closing = limit == susp.bump ? uv : -uv;
			if (closing > 0.0f)
			{
				const float bodyMob = 1.0f / fmaxf(EffectiveMass(def, s, up, hub, up), 1e-3f);
				const float j = closing / (SideMobility(def, i) + bodyMob);
				const float dir = limit == susp.bump ? 1.0f : -1.0f;
				SideImpulse(def, s, i, -j * dir);
				ApplyImpulse(def, s, up, hub, up * (j * dir));
			}
		}
		SideTravel(def, s, i, &s.wheels[i].travel, &uv);
		if (!def.axles[i / 2].solid)
			s.wheels[i].travelVel = uv;
	}

	// hull contacts: velocities solved without a bias, penetration removed by position only
	for (int c = 0; c < s.hullContactCount; ++c)
	{
		const VehHullContact& hc = s.hullContacts[c];
		const VehVec3 p = ModelToWorld(def, s, def.hullPoints[hc.point]);
		const float depth = Dot(hc.normal, hc.planePoint - p);
		if (depth < -0.02f)
			continue;
		Constraint& k = cons[consCount++];
		k.point = p;
		k.normal = hc.normal;
		k.depth = depth;
		k.friction = def.hullFriction;
		k.wheel = -1;
	}
	for (int c = 0; c < consCount; ++c)
	{
		Constraint& k = cons[c];
		k.accumulated = 0.0f;
		k.accumulatedT[0] = k.accumulatedT[1] = 0.0f;
		const VehVec3 ref = fabsf(k.normal.z) < 0.9f ? Vec(0, 0, 1) : Vec(1, 0, 0);
		k.tangent[0] = Normalize(Cross(k.normal, ref), Vec(1, 0, 0));
		k.tangent[1] = Cross(k.normal, k.tangent[0]);
	}
	for (int it = 0; it < kContactIterations && consCount; ++it)
	{
		for (int c = 0; c < consCount; ++c)
		{
			Constraint& k = cons[c];
			// a contact still apart may close by its gap this step, no more
			const float allowed = fminf(k.depth, 0.0f) / h;
			float vn = Dot(PointVelocity(s, k.point), k.normal);
			float mass;
			bool hubFree = false;
			float nU = 0.0f;
			VehVec3 bodyDir = k.normal;
			if (k.wheel >= 0)
			{
				float u, uv;
				SideTravel(def, s, k.wheel, &u, &uv);
				nU = Dot(k.normal, up);
				vn += nU * uv;
				hubFree = u < def.axles[k.wheel / 2].suspension.bump - 1e-4f;
				if (hubFree)
					bodyDir = k.normal - up * nU;
			}
			if (hubFree)
			{
				const VehVec3 r = k.point - s.position;
				const float bodyK = Dot(LinearResponse(def, up, bodyDir), bodyDir) + Dot(Cross(InvInertia(def, s, Cross(r, bodyDir)), r), bodyDir);
				const float kk = nU * nU * SideMobility(def, k.wheel) + bodyK;
				mass = kk > 1e-9f ? 1.0f / kk : 0.0f;
			}
			else
				mass = EffectiveMass(def, s, up, k.point, k.normal);
			float lambda = (allowed - vn) * mass;
			const float prev = k.accumulated;
			k.accumulated = fmaxf(prev + lambda, 0.0f);
			lambda = k.accumulated - prev;
			if (hubFree)
				SideImpulse(def, s, k.wheel, nU * lambda);
			ApplyImpulse(def, s, up, k.point, bodyDir * lambda);

			if (k.friction <= 0.0f || k.accumulated <= 0.0f)
				continue;
			for (int t = 0; t < 2; ++t)
			{
				const float vt = Dot(PointVelocity(s, k.point), k.tangent[t]);
				float lt = -vt * EffectiveMass(def, s, up, k.point, k.tangent[t]);
				const float limit = k.friction * k.accumulated;
				const float prevT = k.accumulatedT[t];
				k.accumulatedT[t] = Clamp(prevT + lt, -limit, limit);
				lt = k.accumulatedT[t] - prevT;
				ApplyImpulse(def, s, up, k.point, k.tangent[t] * lt);
			}
		}
	}

	// split impulse: a pseudo velocity that only moves the body out, never adds to its momentum
	VehicleState pseudo = s;
	pseudo.velocity = Vec(0, 0, 0);
	pseudo.angularVelocity = Vec(0, 0, 0);
	float pushed[VEH_MAX_HULL_POINTS + VEH_MAX_WHEELS] = {};
	for (int it = 0; it < kContactIterations && consCount; ++it)
	{
		for (int c = 0; c < consCount; ++c)
		{
			const Constraint& k = cons[c];
			const float target = fminf(kSplitFactor * fmaxf(k.depth - kHullSlop, 0.0f) / h, kMaxCorrection);
			if (target <= 0.0f)
				continue;
			const float vn = Dot(pseudo.velocity + Cross(pseudo.angularVelocity, k.point - s.position), k.normal);
			float lambda = (target - vn) * EffectiveMass(def, s, up, k.point, k.normal);
			const float prev = pushed[c];
			pushed[c] = fmaxf(prev + lambda, 0.0f);
			lambda = pushed[c] - prev;
			pseudo.velocity += LinearResponse(def, up, k.normal * lambda);
			pseudo.angularVelocity += InvInertia(def, s, Cross(k.point - s.position, k.normal * lambda));
		}
	}

	s.position += (s.velocity + pseudo.velocity) * h;
	const VehVec3 w = s.angularVelocity + pseudo.angularVelocity;
	const VehQuat& q = s.orientation;
	const VehQuat dq = { -w.x * q.x - w.y * q.y - w.z * q.z, w.x * q.w + w.y * q.z - w.z * q.y,
		-w.x * q.z + w.y * q.w + w.z * q.x, w.x * q.y - w.y * q.x + w.z * q.w };
	s.orientation = QuatNormalize({ q.w + dq.w * 0.5f * h, q.x + dq.x * 0.5f * h, q.y + dq.y * 0.5f * h, q.z + dq.z * 0.5f * h });
}

//-----------------------------------------------------------------------------
// driver controls
//-----------------------------------------------------------------------------
float WheelRpm(const VehicleDef& def, const Driveline& dl, const VehicleState& s, int gear)
{
	const float ratio = GearRatio(def, gear);
	float spin = 0.0f;
	for (int k = 0; k < dl.wheelCount; ++k)
		spin += dl.coef[k] * ratio * s.wheels[dl.wheels[k]].spin;
	return spin * kRadPerSecToRpm;
}

void Controls(const VehicleDef& def, const Driveline& dl, VehicleState& s, float* pThrottle, float* pBrake)
{
	const VehicleInput& in = s.input;
	const float speed = VehSim_ForwardSpeed(s);
	const float pedal = Clamp(in.forward, -1.0f, 1.0f);
	float throttle = 0.0f, brake = 0.0f;
	int want = s.gear;

	// A pedal against the motion brakes only out of the opposite gear; rolling back in drive, the
	// engine pulls forward like any automatic.
	if (pedal > 0.05f)
	{
		if (speed < -1.0f && s.gear < 0)
			brake = pedal;
		else
		{
			throttle = pedal;
			if (s.gear <= 0)
				want = 1;
		}
	}
	else if (pedal < -0.05f)
	{
		if (speed > 1.0f && s.gear > 0)
			brake = -pedal;
		else
		{
			throttle = -pedal;
			want = -1;
		}
	}
	else if (fabsf(speed) < def.autoHoldSpeed)
		s.holding = true;
	else if (!s.holding)
		brake = def.coastBrake;
	if (fabsf(pedal) > 0.05f)
		s.holding = false;
	// a tracked vehicle turns on the spot: steering alone, the steering unit counter-rotates the belts
	if (def.skidSteer > 0.0f && fabsf(pedal) <= 0.05f && fabsf(in.steer) > 0.05f && !in.parked)
	{
		throttle = fabsf(in.steer) * def.pivotThrottle;
		brake = 0.0f;
		s.holding = false;
		if (s.gear <= 0)
			want = 1;
	}
	if (def.throttleRate > 0.0f)
	{
		s.throttleRamp = fminf(throttle, s.throttleRamp + def.throttleRate * VEH_TICK);
		throttle = s.throttleRamp;
	}
	if (s.holding || in.parked)
		brake = 1.0f;

	const VehGearboxDef& gb = def.gearbox;
	auto shift = [&](int gear)
	{
		s.gear = gear;
		s.shiftTimer = gb.shiftTime;
		s.gearTimer = kGearHold;
		s.lockup = false;
	};
	if ((want < 0 && s.gear >= 0) || (want > 0 && s.gear <= 0))
		shift(want);
	s.gearTimer = fmaxf(s.gearTimer - VEH_TICK, 0.0f);

	const Frame f = BodyFrame(s);
	int drivenGrounded = 0;
	float driveRadius = 0.0f;
	for (int k = 0; k < dl.wheelCount; ++k)
	{
		drivenGrounded += s.wheels[dl.wheels[k]].grounded ? 1 : 0;
		driveRadius += def.axles[dl.wheels[k] / 2].tire.radius / dl.wheelCount;
	}
	// what holds the vehicle back: grade, drag and rolling resistance. Modelled, not measured from the tires,
	// which read low every time rough ground unloads a wheel.
	float roadLoad = def.mass * kGravity * def.gravityScale * f.forward.z + 0.5f * kAirDensity * def.dragArea * speed * fabsf(speed);
	for (int i = 0; i < def.wheelCount; ++i)
		roadLoad += def.axles[i / 2].tire.rollingResistance * s.wheels[i].load;
	auto pull = [&](int gear, float rpm)
	{
		return EngineCurve(def.engine, Clamp(rpm, def.engine.idleRpm, def.engine.redlineRpm)) * fabsf(GearRatio(def, gear)) / driveRadius;
	};

	// automatic box: it upshifts only into a gear that still pulls against the load, and kicks down when the
	// lower gear pulls clearly harder; never in the air, where wheel speed says nothing about the road
	if (s.gear > 0 && s.shiftTimer <= 0.0f && drivenGrounded * 2 >= dl.wheelCount)
	{
		const float rpm = WheelRpm(def, dl, s, s.gear);
		const float upper = s.gear < gb.gearCount ? WheelRpm(def, dl, s, s.gear + 1) : 0.0f;
		const float lower = s.gear > 1 ? WheelRpm(def, dl, s, s.gear - 1) : 0.0f;
		if (s.gear < gb.gearCount && throttle > 0.0f && rpm > gb.upshiftRpm && s.gearTimer <= 0.0f &&
			upper > gb.downshiftRpm * 1.15f && pull(s.gear + 1, upper) > roadLoad * 1.1f + def.mass * kUpshiftReserve)
			shift(s.gear + 1);
		else if (s.gear > 1 && lower < gb.upshiftRpm * 0.95f && (rpm < gb.downshiftRpm ||
			(throttle > 0.9f && s.gearTimer <= 0.0f && s.accel < -kKickdownDecel && pull(s.gear - 1, lower) > pull(s.gear, rpm) * 1.2f)))
			shift(s.gear - 1);
	}

	if (s.gear > 0 && speed > def.topSpeed)
		throttle = 0.0f;
	if (s.gear < 0 && -speed > def.reverseSpeed)
		throttle = 0.0f;

	// Traction control. On a driven axle the wheel turning clearly faster over the ground than its partner (a
	// lifted or unloaded wheel) is braked, so the differential sends the torque to the partner. When every driven
	// wheel on the ground slips, the engine is trimmed instead.
	{
		const float yawRate = Dot(s.angularVelocity, f.up);
		const float dir = s.gear < 0 ? -1.0f : 1.0f;
		float leastSlip = 1e9f;
		for (int a = 0; a < def.axleCount; ++a)
		{
			const VehAxleDef& axle = def.axles[a];
			float excess[2];
			for (int side = 0; side < 2; ++side)
			{
				const VehWheelState& w = s.wheels[a * 2 + side];
				const float vx = speed - yawRate * (side ? -axle.halfTrack : axle.halfTrack);
				excess[side] = (w.spin * axle.tire.radius - vx) * dir;
				// in peak slips past the limit; at a crawl a slip ratio means nothing, so a spin floor stands in
				const float peak = fmaxf(axle.tire.peakSlipRatio * fabsf(vx), kTcsMinSpin);
				if (axle.driven && w.grounded)
					leastSlip = fminf(leastSlip, excess[side] / peak - kTcsSlip);
			}
			for (int side = 0; side < 2; ++side)
			{
				VehWheelState& w = s.wheels[a * 2 + side];
				const float ahead = excess[side] - excess[side ^ 1] - kTcsSpread;
				// skid steering runs the tracks at different speeds on purpose; traction control would undo the turn
				const float target = def.tcs && def.skidSteer <= 0.0f && axle.driven && throttle > 0.0f && excess[side] > 0.0f && ahead > 0.0f ?
					Clamp(ahead * kTcsGain, 0.0f, 0.6f) : 0.0f;
				w.tcsBrake += Clamp(target - w.tcsBrake, -kTcsRate * VEH_TICK, kTcsRate * VEH_TICK);
			}
		}
		// the trim eases in and out so the tires sit near their peak instead of cycling past it
		const float trim = def.tcs && throttle > 0.0f && leastSlip > 0.0f && leastSlip < 1e8f ? Clamp(leastSlip * 0.5f, 0.0f, 0.7f) : 0.0f;
		s.tcsTrim += Clamp(trim - s.tcsTrim, -kTcsTrimRelease * VEH_TICK, kTcsTrimRate * VEH_TICK);
		throttle *= 1.0f - s.tcsTrim;
	}

	if (gb.converter)
	{
		// the converter never disconnects: a shift is a short torque dip, and the lockup clutch closes once
		// the converter has nearly coupled in a high enough gear
		if (s.shiftTimer > 0.0f)
		{
			s.shiftTimer -= VEH_TICK;
			throttle *= kShiftTorqueDip;
		}
		const bool locking = s.gear >= gb.lockupGear && s.shiftTimer <= 0.0f && s.engineRpm > def.engine.idleRpm * 1.3f;
		s.lockup = locking && (s.lockup || s.converterRatio > 0.92f);
		// at a standstill with the pedals off the converter idles in neutral, so the vehicle does not creep
		const bool neutralIdle = throttle <= 0.0f && fabsf(speed) < def.autoHoldSpeed * 2.0f;
		s.clutch = s.gear == 0 || neutralIdle ? 0.0f : 1.0f;
	}
	else if (s.shiftTimer > 0.0f)
	{
		s.shiftTimer -= VEH_TICK;
		throttle = 0.0f;
		s.clutch = 0.0f;
	}
	else if (s.gear == 0)
		s.clutch = 0.0f;
	else
	{
		// off throttle the clutch only closes once the engine is turning fast enough to brake, so idle never creeps
		const float lo = throttle > 0.0f ? def.engine.idleRpm * 0.95f : gb.clutchEngageRpm * 0.85f;
		const float t = Clamp((s.engineRpm - lo) / (gb.clutchEngageRpm - lo), 0.0f, 1.0f);
		s.clutch = t * t * (3.0f - 2.0f * t);
	}

	// steering: rate limited, its range shrinking with speed
	float limit = def.maxSteer / (1.0f + fabsf(speed) / def.steerSpeedFalloff);
	if (def.lateralLimit > 0.0f && fabsf(speed) > 1.0f)
	{
		// the steady-state angle that turns at the limit: a keyboard's full lock stays a usable turn at speed
		const float wheelbase = SteerBase(def);
		limit = fminf(limit, atanf(wheelbase * def.lateralLimit * kGravity * def.gravityScale / (speed * speed)));
	}
	const float target = Clamp(in.steer, -1.0f, 1.0f) * limit;
	const float step = def.steerRate * VEH_TICK;
	s.steerAngle += Clamp(target - s.steerAngle, -step, step);

	*pThrottle = throttle;
	*pBrake = brake;
}

void SteerWheels(const VehicleDef& def, VehicleState& s)
{
	const float t = tanf(s.steerAngle);
	for (int a = 0; a < def.axleCount; ++a)
	{
		const VehAxleDef& axle = def.axles[a];
		for (int side = 0; side < 2; ++side)
		{
			float angle = s.steerAngle * axle.steer;
			if (axle.steer != 0.0f && fabsf(t) > 1e-4f)
			{
				// turn centre on the reference line at radius L / tan(steer)
				const float base = (axle.x - def.steerRefX);
				const float radius = SteerBase(def) / t;
				const float y = side == 0 ? axle.halfTrack : -axle.halfTrack;
				const float ideal = atanf(base / (radius - y));
				angle = angle + (ideal - angle) * def.ackermann;
			}
			s.wheels[a * 2 + side].steer = angle;
		}
	}

	// a long vehicle tightens its turn at a crawl by steering the rear axle the other way
	const int rear = def.axleCount - 1;
	if (def.rearSteer > 0.0f && rear > 0 && def.axles[rear].steer == 0.0f && def.rearSteerFade > 0.0f)
	{
		const float fade = Clamp(1.0f - fabsf(VehSim_ForwardSpeed(s)) / def.rearSteerFade, 0.0f, 1.0f);
		const float angle = -s.steerAngle * def.rearSteer * fade * Clamp(s.input.assist, 0.0f, 2.0f);
		s.wheels[rear * 2].steer = angle;
		s.wheels[rear * 2 + 1].steer = angle;
	}
}

} // namespace

//-----------------------------------------------------------------------------
// public
//-----------------------------------------------------------------------------
bool VehSim_Prepare(VehicleDef& def, char* pszError, int nErrorSize)
{
	auto fail = [&](const char* what)
	{
		if (pszError && nErrorSize > 0)
			snprintf(pszError, nErrorSize, "%s", what);
		return false;
	};

	if (!(def.mass > 0.0f) || !(def.inertia.x > 0.0f) || !(def.inertia.y > 0.0f) || !(def.inertia.z > 0.0f))
		return fail("mass and inertia must be positive");
	if (!(def.gravityScale > 0.0f && def.gravityScale <= 4.0f) || !(def.dragArea >= 0.0f) || !(def.hullFriction >= 0.0f) ||
		!(def.airControl >= 0.0f && def.airControl <= 20.0f) || !(def.autoHoldSpeed >= 0.0f) || !(def.coastBrake >= 0.0f && def.coastBrake <= 1.0f))
		return fail("gravityScale, dragArea, hullFriction, airControl, autoHold or coastBrake out of range");
	if (!(def.stability >= 0.0f && def.stability <= 200.0f) || !(def.stabilityDeadzone >= 0.0f && def.stabilityDeadzone <= 1.2f) ||
		!(def.stabilityDamping >= 0.0f && def.stabilityDamping <= 50.0f) || !(def.turnAssist >= 0.0f && def.turnAssist <= 50.0f) ||
		!(def.turnAssistMax >= 0.0f && def.turnAssistMax <= 30.0f) || !(def.rearSteer >= 0.0f && def.rearSteer <= 1.0f) ||
		!(def.rearSteerFade >= 0.0f && def.rearSteerFade <= 50.0f) || !(def.downforce >= 0.0f && def.downforce <= 2.0f) ||
		!(def.skidSteer >= 0.0f && def.skidSteer <= 1.0f) || !(def.skidTurnRate >= 0.0f && def.skidTurnRate <= 6.0f) ||
		!(def.pivotThrottle >= 0.0f && def.pivotThrottle <= 1.0f) || !(def.throttleRate >= 0.0f && def.throttleRate <= 100.0f))
		return fail("handling aids out of range");
	if (!(def.boundsMin.x < def.boundsMax.x) || !(def.boundsMin.y < def.boundsMax.y) || !(def.boundsMin.z < def.boundsMax.z))
		return fail("bounds are empty");
	// Plausible-vehicle limits keep the explicit integrator inside its stable range.
	const VehVec3 size = def.boundsMax - def.boundsMin;
	if (!(def.mass >= 50.0f && def.mass <= 200000.0f) || size.x > 150.0f || size.y > 80.0f || size.z > 60.0f)
		return fail("mass or size outside 50..200000 kg / 150 m");
	auto inside = [&](const VehVec3& p) { return p.x >= def.boundsMin.x && p.x <= def.boundsMax.x && p.y >= def.boundsMin.y &&
		p.y <= def.boundsMax.y && p.z >= def.boundsMin.z && p.z <= def.boundsMax.z; };
	if (!inside(def.centerOfMass))
		return fail("centre of mass outside the bounds");
	const float inertia[3] = { def.inertia.x, def.inertia.y, def.inertia.z };
	for (const float i : inertia)
	{
		if (!(i >= def.mass * 0.1f && i <= def.mass * 3000.0f))
			return fail("inertia implausible for the mass");
	}
	for (int i = 0; i < def.hullPointCount; ++i)
	{
		const VehVec3 p = def.hullPoints[i];
		if (Length(p - def.centerOfMass) > 120.0f)
			return fail("hull point too far from the body");
	}
	if (def.axleCount < 2 || def.axleCount > VEH_MAX_AXLES)
		return fail("need 2..6 axles");
	if (def.hullPointCount < 0 || def.hullPointCount > VEH_MAX_HULL_POINTS || def.poseCount < 0 || def.poseCount > VEH_MAX_POSES)
		return fail("too many hull points or poses");
	def.wheelCount = def.axleCount * 2;

	for (int a = 0; a < def.axleCount; ++a)
	{
		VehAxleDef& axle = def.axles[a];
		VehTireDef& t = axle.tire;
		const VehSuspensionDef& s = axle.suspension;
		if (!(t.radius > 0.05f) || !(t.inertia > 0.0f) || !(t.muLong > 0.0f) || !(t.muLat > 0.0f) ||
			!(t.peakSlipRatio > 0.01f) || !(t.peakSlipAngle > 0.01f) || !(t.relaxLong > 0.01f) || !(t.relaxLat > 0.01f) ||
			!(t.slideFactor > 0.05f && t.slideFactor < 1.0f) || !(t.width > 0.01f && t.width <= 2.0f) ||
			!(t.verticalStiffness >= 0.0f && t.verticalStiffness <= 1.0e8f) || !(t.verticalDamping >= 0.0f && t.verticalDamping <= 2.0f))
			return fail("bad tire");
		if (!(axle.unsprungMass >= 0.0f) || !(axle.springHalfTrack >= 0.0f))
			return fail("bad unsprung mass or spring seats");
		if (!(s.droop >= 0.0f) || !(s.bump > 0.0f) || !(s.frequency > 0.1f) || !(s.bumpStopLength > 0.0f) || s.bumpStopLength > s.bump ||
			!(s.dampBump >= 0.0f) || !(s.dampRebound >= 0.0f) || !(s.antiRoll >= 0.0f))
			return fail("bad suspension");
		if (!(t.peakSlipAngle < 1.4f) || !(t.loadSensitivity >= 0.0f && t.loadSensitivity <= 1.0f) || !(t.rollingResistance >= 0.0f) ||
			!(t.radius <= 3.0f) || !(t.inertia <= 2000.0f) || !(t.muLong <= 5.0f) || !(t.muLat <= 5.0f) || !(t.relaxLong <= 5.0f) || !(t.relaxLat <= 5.0f))
			return fail("bad tire");
		if (!(s.frequency <= 10.0f) || !(s.dampBump <= 3.0f) || !(s.dampRebound <= 3.0f) || !(s.droop <= 2.0f) || !(s.bump <= 2.0f) ||
			!(axle.halfTrack <= 40.0f) || fabsf(axle.x - def.centerOfMass.x) > 75.0f || fabsf(axle.hubZ - def.centerOfMass.z) > 30.0f)
			return fail("suspension or axle outside plausible limits");
		if (!(axle.brakeTorque >= 0.0f) || !(axle.handbrakeTorque >= 0.0f) || !(axle.diff.preload >= 0.0f) || !(axle.diff.bias >= 0.0f))
			return fail("brake and diff torques must not be negative");
		if (!(axle.halfTrack > 0.0f))
			return fail("bad track");
		t.shapeC = 2.0f - 2.0f * asinf(t.slideFactor) / kPi;
		t.shapeB = tanf(kPi / (2.0f * t.shapeC));
		if (axle.bogie >= VEH_MAX_AXLES)
			return fail("bad bogie");
	}

	// static axle loads: each walking beam is one support, equal-stiffness supports share by lever
	const float weight = def.mass * kGravity * def.gravityScale;
	float supportX[VEH_MAX_AXLES];
	int supportOf[VEH_MAX_AXLES];
	int supportCount = 0;
	for (int a = 0; a < def.axleCount; ++a)
	{
		supportOf[a] = -1;
		for (int b = 0; b < a && def.axles[a].bogie >= 0; ++b)
		{
			if (def.axles[b].bogie == def.axles[a].bogie)
				supportOf[a] = supportOf[b];
		}
		if (supportOf[a] < 0)
			supportOf[a] = supportCount++;
	}
	if (supportCount < 2)
		return fail("all axles share one walking beam");
	float axlesIn[VEH_MAX_AXLES] = {};
	for (int j = 0; j < supportCount; ++j)
		supportX[j] = 0.0f;
	for (int a = 0; a < def.axleCount; ++a)
	{
		supportX[supportOf[a]] += def.axles[a].x;
		axlesIn[supportOf[a]] += 1.0f;
	}
	float mean = 0.0f;
	for (int j = 0; j < supportCount; ++j)
	{
		supportX[j] /= axlesIn[j];
		mean += supportX[j] / supportCount;
	}
	float spread = 0.0f;
	for (int j = 0; j < supportCount; ++j)
		spread += (supportX[j] - mean) * (supportX[j] - mean);
	if (!(spread > 1e-4f))
		return fail("axles coincide");

	const float g = kGravity * def.gravityScale;
	const float h = VEH_TICK / VEH_SUBSTEPS;
	float unsprung = 0.0f;
	for (int a = 0; a < def.axleCount; ++a)
	{
		VehAxleDef& axle = def.axles[a];
		const int j = supportOf[a];
		float load = weight * (1.0f / supportCount + (supportX[j] - mean) * (def.centerOfMass.x - mean) / spread);
		load = fmaxf(load, weight * 0.05f) / axlesIn[j];
		const float leftShare = Clamp(0.5f + def.centerOfMass.y / (2.0f * axle.halfTrack), 0.1f, 0.9f);

		const float axleMass = axle.unsprungMass > 0.0f ? axle.unsprungMass : 0.12f * load / g;
		if (axleMass > 0.45f * load / g)
			return fail("unsprung mass is most of its axle's load");
		if (axle.solid)
		{
			if (axle.springHalfTrack <= 0.0f)
				axle.springHalfTrack = 0.75f * axle.halfTrack;
			if (axle.springHalfTrack < 0.05f || axle.springHalfTrack > axle.halfTrack)
				return fail("solid axle spring seats must sit inside the track");
		}
		def.axleMass[a] = axleMass;
		// beam with most of its mass in the hubs and brakes at either end
		def.axleRollInertia[a] = 0.8f * axleMass * axle.halfTrack * axle.halfTrack;
		unsprung += axleMass;

		for (int side = 0; side < 2; ++side)
		{
			const int i = a * 2 + side;
			const float l = load * (side == 0 ? leftShare : 1.0f - leftShare);
			def.staticLoad[i] = l;
			def.wheelMass[i] = axle.solid ? 1.0f / SideMobility(def, i) : 0.5f * axleMass;

			const float sprungLoad = l - 0.5f * axleMass * g;
			const float sprung = sprungLoad / g;
			const float omega = 2.0f * kPi * axle.suspension.frequency;
			def.springPreload[i] = sprungLoad;
			def.springRate[i] = sprung * omega * omega;
			const float critical = 2.0f * sqrtf(def.springRate[i] * sprung);
			def.damperBump[i] = critical * axle.suspension.dampBump;
			def.damperRebound[i] = critical * axle.suspension.dampRebound;

			const VehTireDef& t = axle.tire;
			def.tireStiffness[i] = t.verticalStiffness > 0.0f ? t.verticalStiffness : l / (0.04f * t.radius);
			if (l / def.tireStiffness[i] > 0.25f * t.radius)
				return fail("tire too soft for its load");
			def.tireDamping[i] = 2.0f * t.verticalDamping * sqrtf(def.tireStiffness[i] * def.wheelMass[i]);
			def.freeRadius[i] = t.radius + l / def.tireStiffness[i];

			// the wheel's own bounce on tire and spring must stay inside the explicit step's stable range
			const float m = def.wheelMass[i];
			const float stiff = def.tireStiffness[i] + def.springRate[i] + axle.suspension.antiRoll;
			const float damp = def.tireDamping[i] + fmaxf(def.damperBump[i], def.damperRebound[i]);
			if (sqrtf(stiff / m) * h > 0.7f || damp * h / m > 0.7f)
				return fail("unsprung mass too light for its tire and spring rates");
		}
	}
	def.sprungMass = def.mass - unsprung;
	if (def.sprungMass < 0.4f * def.mass)
		return fail("unsprung masses outweigh the body");

	const VehEngineDef& e = def.engine;
	if (e.curveCount < 2 || e.curveCount > VEH_MAX_CURVE || !(e.inertia > 0.0f) || !(e.idleRpm > 100.0f) || !(e.redlineRpm > e.idleRpm))
		return fail("bad engine");
	def.maxTorque = 0.0f;
	for (int i = 0; i < e.curveCount; ++i)
	{
		if (i > 0 && !(e.curveRpm[i] > e.curveRpm[i - 1]))
			return fail("engine curve rpm must rise");
		if (!(e.curveTorque[i] >= 0.0f && e.curveTorque[i] <= 200000.0f))
			return fail("engine curve torque out of range");
		def.maxTorque = fmaxf(def.maxTorque, e.curveTorque[i]);
	}
	const VehGearboxDef& gb = def.gearbox;
	if (!(e.frictionTorque >= 0.0f) || !(e.brakingTorque >= 0.0f) || !(e.inertia >= 0.01f && e.inertia <= 100.0f) || !(e.redlineRpm <= 30000.0f))
		return fail("engine friction, inertia or redline out of range");
	if (gb.gearCount < 1 || gb.gearCount > VEH_MAX_GEARS || !(gb.finalDrive > 0.0f) || !(gb.reverseRatio > 0.0f) || !(gb.shiftTime >= 0.0f) ||
		!(gb.clutchTorque > 0.0f) || !(gb.clutchEngageRpm > e.idleRpm) || !(gb.upshiftRpm > gb.downshiftRpm))
		return fail("bad gearbox");
	for (int i = 0; i < gb.gearCount; ++i)
	{
		if (!(gb.ratios[i] > 0.0f))
			return fail("gear ratios must be positive");
	}
	if (gb.converter)
	{
		if (!(gb.stallRpm > e.idleRpm * 1.2f && gb.stallRpm < e.redlineRpm) || !(gb.stallTorqueRatio >= 1.0f && gb.stallTorqueRatio <= 4.0f) ||
			!(gb.couplingPoint >= 0.5f && gb.couplingPoint <= 0.95f) || gb.lockupGear < 1)
			return fail("bad converter");
		// at stall the pump absorbs the engine's full-throttle torque at the stall speed
		const float stall = gb.stallRpm / kRadPerSecToRpm;
		def.gearbox.converterCapacity = EngineCurve(e, gb.stallRpm) / (stall * stall);
		if (!(def.gearbox.converterCapacity > 0.0f))
			return fail("engine makes no torque at the converter stall speed");
	}
	for (int d = 0; d < def.diffCount; ++d)
	{
		if (!(def.diffs[d].split > 0.0f && def.diffs[d].split < 1.0f))
			return fail("diff split must be inside (0, 1)");
		if (!(def.diffs[d].settings.preload >= 0.0f) || !(def.diffs[d].settings.bias >= 0.0f))
			return fail("diff torques must not be negative");
	}

	Driveline dl;
	if (def.diffCount < 0 || def.diffCount > VEH_MAX_DIFFS || !BuildDriveline(def, dl) || dl.root < 0)
		return fail("driveline does not reach every driven axle from the root");

	if (!(def.steerRate > 0.0f) || !(def.steerSpeedFalloff > 0.0f) || !(def.topSpeed > 0.0f) || !(def.reverseSpeed > 0.0f) ||
		!(def.lateralLimit >= 0.0f && def.lateralLimit <= 3.0f))
		return fail("bad steering or speed limits");
	if (SteerBase(def) < 0.1f)
		return fail("steered axle sits on the steering reference line");

	for (int p = 0; p < def.poseCount; ++p)
	{
		const VehPoseDef& pose = def.poses[p];
		if (pose.wheelCount < 0 || pose.wheelCount > VEH_MAX_POSE_WHEELS)
			return fail("bad pose wheel list");
		for (int k = 0; k < pose.wheelCount; ++k)
		{
			if (pose.wheels[k] < 0 || pose.wheels[k] >= def.wheelCount)
				return fail("pose names a wheel the vehicle does not have");
		}
		if ((pose.source == VEH_POSE_SPIN || pose.source == VEH_POSE_SUSPENSION || pose.source == VEH_POSE_STEER) && pose.wheelCount == 0)
			return fail("wheel pose without wheels");
		if ((pose.source == VEH_POSE_SUSPENSION || pose.source == VEH_POSE_SPIN) && !(pose.max > pose.min))
			return fail("pose range is empty");
	}
	return true;
}

void VehSim_Reset(const VehicleDef& def, VehicleState& state, const VehVec3& origin, float yaw)
{
	memset(&state, 0, sizeof(state));
	state.orientation = QuatFromYaw(yaw);
	state.position = origin + Rotate(state.orientation, def.centerOfMass);
	state.engineSpin = def.engine.idleRpm / kRadPerSecToRpm;
	state.engineRpm = def.engine.idleRpm;
	state.gear = 1;
}

void VehSim_Wake(VehicleState& state)
{
	state.asleep = false;
	state.sleepTimer = 0.0f;
}

void VehSim_Tick(const VehicleDef& def, VehicleState& state, IVehicleWorld& world)
{
	const VehicleInput& in = state.input;
	const bool idle = (fabsf(in.forward) < 0.05f && fabsf(in.steer) < 0.05f && !in.handbrake) || in.parked;
	if (state.asleep)
	{
		if (!idle)
			VehSim_Wake(state);
		else
		{
			state.wakeCheckTimer -= VEH_TICK;
			if (state.wakeCheckTimer > 0.0f)
				return;
			state.wakeCheckTimer = kWakeCheckInterval;
			QueryContacts(def, state, world);
			const Frame f = BodyFrame(state);
			for (int i = 0; i < def.wheelCount; ++i)
			{
				const VehWheelState& w = state.wheels[i];
				float travel = 0.0f;
				const WheelGeometry g = GetWheelGeometry(def, state, f, i);
				VehVec3 point, normal;
				const bool touching = w.hasContact && EnvelopeTravel(def, w, g, f.up, i, &travel, &point, &normal);
				if ((w.grounded != touching) || (touching && fabsf((travel - w.travel) * Dot(normal, f.up) - w.deflection) > 0.01f))
				{
					VehSim_Wake(state);
					break;
				}
			}
			if (state.asleep)
				return;
		}
	}

	Driveline dl;
	BuildDriveline(def, dl);
	float throttle, brake;
	Controls(def, dl, state, &throttle, &brake);
	SteerWheels(def, state);
	state.throttle = throttle;
	state.brake = brake;

	QueryContacts(def, state, world);
	const float h = VEH_TICK / VEH_SUBSTEPS;
	for (int i = 0; i < VEH_SUBSTEPS; ++i)
		Substep(def, dl, state, h, throttle, brake, in.handbrake);
	const float speed = VehSim_ForwardSpeed(state);
	state.accel += ((speed - state.lastSpeed) / VEH_TICK - state.accel) * 0.05f;
	state.lastSpeed = speed;

	int grounded = 0;
	for (int i = 0; i < def.wheelCount; ++i)
		grounded += state.wheels[i].grounded ? 1 : 0;
	bool still = Length(state.velocity) < kSleepSpeed && Length(state.angularVelocity) < kSleepSpeed;
	for (int i = 0; i < def.wheelCount; ++i)
		still &= fabsf(state.wheels[i].travelVel) < kSleepSpeed;
	for (int a = 0; a < def.axleCount; ++a)
		still &= fabsf(state.axles[a].heaveVel) < kSleepSpeed && fabsf(state.axles[a].rollVel) < kSleepSpeed;
	if (idle && still && grounded * 2 >= def.wheelCount)
	{
		state.sleepTimer += VEH_TICK;
		if (state.sleepTimer >= kSleepTime)
		{
			state.asleep = true;
			state.wakeCheckTimer = kWakeCheckInterval;
			state.velocity = Vec(0, 0, 0);
			state.angularVelocity = Vec(0, 0, 0);
			for (int i = 0; i < def.wheelCount; ++i)
			{
				state.wheels[i].spin = 0.0f;
				state.wheels[i].travelVel = 0.0f;
			}
			for (int a = 0; a < def.axleCount; ++a)
			{
				state.axles[a].heaveVel = 0.0f;
				state.axles[a].rollVel = 0.0f;
			}
		}
	}
	else
		state.sleepTimer = 0.0f;
}

void VehSim_GetModelTransform(const VehicleDef& def, const VehicleState& state, VehVec3& origin, VehVec3& forward, VehVec3& left, VehVec3& up)
{
	const Frame f = BodyFrame(state);
	forward = f.forward;
	left = f.left;
	up = f.up;
	origin = state.position - Rotate(state.orientation, def.centerOfMass);
}

float VehSim_ForwardSpeed(const VehicleState& state)
{
	return Dot(state.velocity, Rotate(state.orientation, Vec(1, 0, 0)));
}

float VehSim_Pitch(const VehicleState& state)
{
	return asinf(Clamp(Rotate(state.orientation, Vec(1, 0, 0)).z, -1.0f, 1.0f)) * 180.0f / kPi;
}

bool VehSim_IsFlipped(const VehicleState& state)
{
	return Rotate(state.orientation, Vec(0, 0, 1)).z < 0.3f;
}

void VehSim_Upright(const VehicleDef& def, VehicleState& state)
{
	const VehVec3 f = Rotate(state.orientation, Vec(1, 0, 0));
	const float yaw = (fabsf(f.x) + fabsf(f.y)) > 1e-3f ? atan2f(f.y, f.x) : 0.0f;
	const VehVec3 origin = state.position - Rotate(state.orientation, def.centerOfMass);
	const VehicleInput input = state.input;
	VehSim_Reset(def, state, origin + Vec(0.0f, 0.0f, 1.0f), yaw);
	state.input = input;
}

void VehSim_GetPoses(const VehicleDef& def, const VehicleState& state, float* pOut)
{
	for (int p = 0; p < def.poseCount; ++p)
	{
		const VehPoseDef& pose = def.poses[p];
		float value = 0.0f;
		switch (pose.source)
		{
		case VEH_POSE_STEER:
			for (int k = 0; k < pose.wheelCount; ++k)
			{
				const float a = state.wheels[pose.wheels[k]].steer;
				if (fabsf(a) > fabsf(value))
					value = a;
			}
			value *= 180.0f / kPi;
			break;
		case VEH_POSE_SPIN:
			for (int k = 0; k < pose.wheelCount; ++k)
				value += state.wheels[pose.wheels[k]].angle;
			value /= pose.wheelCount * 2.0f * kPi * (pose.max - pose.min);
			value -= floorf(value);
			break;
		case VEH_POSE_SUSPENSION:
			for (int k = 0; k < pose.wheelCount; ++k)
				value += state.wheels[pose.wheels[k]].travel;
			value = value / pose.wheelCount * VEH_INCHES_PER_METER;
			value = Clamp((value - pose.min) / (pose.max - pose.min), 0.0f, 1.0f);
			break;
		case VEH_POSE_SPEED:
			value = Clamp(fabsf(VehSim_ForwardSpeed(state)) / def.topSpeed, 0.0f, 1.0f);
			break;
		case VEH_POSE_RPM:
			value = Clamp(state.engineRpm / def.engine.redlineRpm, 0.0f, 1.0f);
			break;
		case VEH_POSE_SCRIPT:
			break;
		}
		pOut[p] = std::isfinite(value) ? value : 0.0f;
	}
}
