//=============================================================================//
//
// Purpose: engine-independent wheeled vehicle dynamics. A rigid sprung body on
//          N axles, each with its own unsprung mass (a solid beam that heaves
//          and rolls, or independent wheels), compliant tires with relaxation-
//          length slip, a clutch/gearbox/differential driveline and impulse
//          hull contacts. SI units, +z up.
//
//=============================================================================//
#ifndef VEHICLE_SIM_H
#define VEHICLE_SIM_H

#include <cstdint>

static constexpr int VEH_MAX_AXLES = 6;
static constexpr int VEH_MAX_WHEELS = VEH_MAX_AXLES * 2;
static constexpr int VEH_MAX_DIFFS = VEH_MAX_AXLES * 2;
static constexpr int VEH_MAX_GEARS = 12;
static constexpr int VEH_MAX_CURVE = 16;
static constexpr int VEH_MAX_HULL_POINTS = 32;
static constexpr int VEH_MAX_POSES = 16;
static constexpr int VEH_MAX_POSE_WHEELS = 4;
static constexpr int VEH_WHEEL_RAYS = 5;
// Ray hits plus edge probes a wheel keeps as its contact for the tick.
static constexpr int VEH_WHEEL_SAMPLES = 8;

static constexpr float VEH_TICK = 1.0f / 120.0f;
#if defined(VEH_SUBSTEPS_OVERRIDE)
static constexpr int VEH_SUBSTEPS = VEH_SUBSTEPS_OVERRIDE;
#else
static constexpr int VEH_SUBSTEPS = 4;
#endif
static constexpr float VEH_INCHES_PER_METER = 39.3700787f;

struct VehVec3
{
	float x, y, z;
};

struct VehQuat
{
	float w, x, y, z;
};

struct VehHit
{
	float fraction;
	VehVec3 point;
	VehVec3 normal;
};

// The only thing the core needs from the host: a solid-world ray in metres.
class IVehicleWorld
{
public:
	virtual ~IVehicleWorld() { }
	// Front faces only; false on a miss or a start in solid.
	virtual bool Trace(const VehVec3& start, const VehVec3& end, VehHit& hit) = 0;
};

enum VehDiffType_t : uint8_t
{
	VEH_DIFF_OPEN = 0,
	VEH_DIFF_LOCKED,
	VEH_DIFF_LSD,
};

enum VehPoseSource_t : uint8_t
{
	VEH_POSE_STEER = 0,   // degrees of the reference steer angle
	VEH_POSE_SPIN,        // wheel turns, wrapped to [0, 1)
	VEH_POSE_SUSPENSION,  // hub travel mapped from [min, max] inches to [0, 1]
	VEH_POSE_SPEED,       // forward speed over topSpeed, [0, 1]
	VEH_POSE_RPM,         // engine rpm over redline, [0, 1]
	VEH_POSE_SCRIPT,      // set by script (VehicleSim_SetPose), clamped to [min, max]
};

struct VehTireDef
{
	float radius;          // m, loaded radius at static load
	float width;           // m
	float inertia;         // kg m^2, wheel + hub + brake
	float verticalStiffness; // N/m; 0 picks one from the static load
	float verticalDamping; // damping ratio against the wheel's unsprung mass
	float muLong;
	float muLat;
	float loadSensitivity; // friction lost per unit of load above nominal
	float peakSlipRatio;
	float peakSlipAngle;   // rad
	float slideFactor;     // force at full slide over peak force
	float relaxLong;       // m
	float relaxLat;        // m
	float rollingResistance;
	// derived
	float shapeB, shapeC;
};

struct VehSuspensionDef
{
	float droop;           // m below the bind pose the hub may hang
	float bump;            // m above the bind pose the hub may rise
	float frequency;       // Hz, ride frequency of the sprung mass at static load
	float dampBump;        // damping ratio
	float dampRebound;
	float bumpStopLength;  // m of progressive stop before the hard limit
	float antiRoll;        // N/m of travel difference across the axle
};

struct VehDiffSettings
{
	VehDiffType_t type;
	float preload;         // N m always available to lock the sides
	float bias;            // extra lock torque per N m of input torque
};

struct VehAxleDef
{
	float x;               // m, body space
	float halfTrack;
	float hubZ;
	float steer;           // share of the steer angle, negative steers opposite
	float brakeTorque;     // N m per wheel at full brake
	float handbrakeTorque; // N m per wheel
	int bogie;             // axles sharing a group id share one walking-beam spring; -1 none
	bool driven;
	bool solid;            // one beam: the two wheels heave and roll together
	float unsprungMass;    // kg for the whole axle; 0 picks a share of its static load
	float springHalfTrack; // m, solid axle spring seats either side of centre
	VehDiffSettings diff;
	VehSuspensionDef suspension;
	VehTireDef tire;
};

struct VehDiffDef
{
	VehDiffSettings settings;
	float split;           // torque share of child a
	int childA, childB;    // >= 0 diff index, < 0 is -(axle + 1)
};

struct VehEngineDef
{
	float idleRpm;
	float redlineRpm;
	float inertia;         // kg m^2, flywheel + crank
	float frictionTorque;  // N m at idle, rises linearly to brakingTorque at redline
	float brakingTorque;
	int curveCount;
	float curveRpm[VEH_MAX_CURVE];
	float curveTorque[VEH_MAX_CURVE];
};

struct VehGearboxDef
{
	int gearCount;         // forward gears
	float ratios[VEH_MAX_GEARS];
	float reverseRatio;    // positive; the box negates it
	float finalDrive;
	float shiftTime;       // s with the clutch open
	float upshiftRpm;
	float downshiftRpm;
	float clutchTorque;    // N m capacity, fully engaged; with a converter, the lockup clutch
	float clutchEngageRpm; // auto clutch is fully closed at this engine speed
	// Torque converter in place of the launch clutch: shifts under power, multiplies torque at low turbine speed.
	bool converter;
	float stallRpm;        // engine speed the converter holds at full throttle with the turbine stopped
	float stallTorqueRatio;
	float couplingPoint;   // turbine/pump speed ratio where multiplication ends
	int lockupGear;        // lowest gear the lockup clutch may close in
	float converterCapacity; // derived: pump torque per (rad/s)^2 below the coupling point
};

struct VehPoseDef
{
	char name[32];
	VehPoseSource_t source;
	int wheelCount;
	int wheels[VEH_MAX_POSE_WHEELS];
	float min, max;        // inches for suspension; for spin, max - min wheel turns make one cycle (a track belt's loop)
};

struct VehicleDef
{
	float mass;            // whole vehicle, unsprung included
	VehVec3 centerOfMass;  // m, model space
	VehVec3 inertia;       // kg m^2 about the body axes
	VehVec3 boundsMin, boundsMax;
	float dragArea;        // Cd * A, m^2
	float gravityScale;
	float hullFriction;

	int axleCount;
	VehAxleDef axles[VEH_MAX_AXLES];
	int diffCount;
	VehDiffDef diffs[VEH_MAX_DIFFS];
	int rootDiff;          // same encoding as VehDiffDef children
	VehEngineDef engine;
	VehGearboxDef gearbox;

	float maxSteer;        // rad at the reference wheel
	float steerRate;       // rad/s
	float steerSpeedFalloff; // m/s at which the steer limit halves
	float ackermann;       // 0 parallel, 1 full Ackermann
	float steerRefX;       // m, the x the turn centre lies on
	float lateralLimit;    // g; full lock never asks for more cornering than this, 0 off

	float topSpeed;        // m/s, governor
	float reverseSpeed;    // m/s, governor
	bool abs, tcs;
	float autoHoldSpeed;   // m/s below which an idle vehicle brakes itself
	float coastBrake;      // share of the service brake applied off the pedals
	float airControl;      // rad/s^2 of self-righting in the air

	// Driving aids on top of the physics, each off at 0. They act through the body like any other force,
	// fade out as wheels leave the ground, and VehicleInput::assist scales them all.
	float stability;       // rad/s^2 per rad the body leans off the ground beyond stabilityDeadzone
	float stabilityDeadzone; // rad of lean left entirely to the suspension
	float stabilityDamping;  // rad/s^2 per rad/s of roll and pitch rate
	float turnAssist;      // 1/s, how fast the yaw rate is pulled onto the path the front wheels steer
	float turnAssistMax;   // rad/s^2 the turn assist may add
	float rearSteer;       // share of the steer angle the rear axle turns opposite at a crawl
	float rearSteerFade;   // m/s at which the rear steer is gone
	float downforce;       // share of the weight pressed onto the wheels at top speed
	// Tracks: no wheel steers; the wheels on a side share one belt and a steering unit drives the two belts
	// apart, counter-rotating them at a standstill.
	float skidSteer;       // steering unit torque per belt as a share of that side's service brake; 0 is a wheeled vehicle
	float skidTurnRate;    // rad/s of yaw the belts and the turn assist aim for at full steer
	float pivotThrottle;   // throttle at full steer with the pedals released
	float throttleRate;    // 1/s the throttle may rise (a heavy drive builds up its pull); 0 is instant

	int hullPointCount;
	VehVec3 hullPoints[VEH_MAX_HULL_POINTS];

	int poseCount;
	VehPoseDef poses[VEH_MAX_POSES];

	// derived by VehSim_Prepare
	int wheelCount;
	float sprungMass;
	float staticLoad[VEH_MAX_WHEELS];    // ground load
	float springPreload[VEH_MAX_WHEELS]; // per spring (wheel or solid-axle seat)
	float springRate[VEH_MAX_WHEELS];
	float damperBump[VEH_MAX_WHEELS];
	float damperRebound[VEH_MAX_WHEELS];
	float tireStiffness[VEH_MAX_WHEELS];
	float tireDamping[VEH_MAX_WHEELS];
	float freeRadius[VEH_MAX_WHEELS];    // unloaded
	float wheelMass[VEH_MAX_WHEELS];     // unsprung mass seen at the hub
	float axleMass[VEH_MAX_AXLES];
	float axleRollInertia[VEH_MAX_AXLES];
	float maxTorque;
};

struct VehWheelState
{
	float travel;          // m, hub above the bind pose
	float travelVel;
	float deflection;      // m, tire
	float spin;            // rad/s
	float angle;           // rad, accumulated roll
	float steer;           // rad
	float slipLong;        // relaxed slip ratio
	float slipLat;         // relaxed tan slip angle
	float load;            // N, ground normal force
	float forceLong, forceLat;
	float driveTorque, brakeTorque;
	float tcsBrake;        // [0, 1] of the service brake traction control holds on this wheel
	bool grounded;
	bool hasContact;
	int contactAge;        // ticks since the contact was last traced
	VehVec3 contactPoint;  // world, the sample carrying the wheel
	VehVec3 contactNormal;
	// Ground samples under the tire: planes (surface hits) and edges (points the tread rolls over).
	// The tire rides their upper envelope, which is how a real carcass bridges short bumps.
	int sampleCount;
	uint32_t sampleEdgeMask;
	bool smooth;           // last full fan found one plane: cheaper queries until the ground changes
	int leanTicks;
	VehVec3 samplePoint[VEH_WHEEL_SAMPLES];
	VehVec3 sampleNormal[VEH_WHEEL_SAMPLES];
};

// Solid axle beam relative to the body: heave of its centre and roll about the body's forward axis.
struct VehAxleState
{
	float heave, heaveVel;
	float roll, rollVel;
};

struct VehHullContact
{
	int point;
	VehVec3 planePoint;
	VehVec3 normal;
};

struct VehicleInput
{
	float forward;         // [-1, 1]
	float steer;           // [-1, 1], left positive
	bool handbrake;
	bool parked;           // no driver: full brakes, the vehicle never rolls away
	float assist;          // scales every driving aid; 1 as the definition sets them
};

struct VehicleState
{
	VehVec3 position;      // centre of mass, world
	VehQuat orientation;
	VehVec3 velocity;
	VehVec3 angularVelocity;

	VehWheelState wheels[VEH_MAX_WHEELS];
	VehAxleState axles[VEH_MAX_AXLES];
	int hullContactCount;
	VehHullContact hullContacts[VEH_MAX_HULL_POINTS];
	uint8_t hullSkip[VEH_MAX_HULL_POINTS]; // ticks a hull point is proven clear of the world

	float engineRpm;
	float engineSpin;      // rad/s
	int gear;              // -1 reverse, 0 neutral, 1..n
	float shiftTimer;
	float gearTimer;       // s before the box may shift again
	float accel;           // m/s^2 along the body, filtered
	float lastSpeed;
	float converterRatio;  // turbine / pump speed
	float tcsTrim;         // share of the throttle traction control leaves, 0 is none trimmed
	float throttleRamp;    // throttle the rise limit allows so far
	bool lockup;
	float clutch;          // [0, 1]
	float throttle, brake;
	float steerAngle;      // rad, reference wheel
	bool clutchLocked;
	bool holding;          // stopped with the pedals released; brakes stay on until a pedal moves

	float sleepTimer;
	bool asleep;
	float wakeCheckTimer;
	VehicleInput input;
};

// Validates ranges and fills the derived fields; false with a reason on failure.
bool VehSim_Prepare(VehicleDef& def, char* pszError, int nErrorSize);
// Places the model origin at `origin` (m) with the given yaw (rad), wheels at the bind pose.
void VehSim_Reset(const VehicleDef& def, VehicleState& state, const VehVec3& origin, float yaw);
// One VEH_TICK step.
void VehSim_Tick(const VehicleDef& def, VehicleState& state, IVehicleWorld& world);
void VehSim_Wake(VehicleState& state);

void VehSim_GetModelTransform(const VehicleDef& def, const VehicleState& state, VehVec3& origin, VehVec3& forward, VehVec3& left, VehVec3& up);
float VehSim_ForwardSpeed(const VehicleState& state);
// Degrees the nose points above the horizon.
float VehSim_Pitch(const VehicleState& state);
bool VehSim_IsFlipped(const VehicleState& state);
// Rights a flipped vehicle in place, a little above where it lies.
void VehSim_Upright(const VehicleDef& def, VehicleState& state);
// Pose values in VehicleDef::poses order; spin poses are wrapped to [0, 1).
void VehSim_GetPoses(const VehicleDef& def, const VehicleState& state, float* pOut);

#endif // VEHICLE_SIM_H
