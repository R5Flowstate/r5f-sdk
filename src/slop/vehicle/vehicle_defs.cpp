//=============================================================================//
//
// Purpose: wheeled vehicle definition JSON parser. Model geometry is in
//          inches, angles and speeds carry their unit in the key name, the
//          rest is SI.
//
//=============================================================================//
#if !defined(VEHICLE_SIM_STANDALONE)
#include "core/stdafx.h"
#else
#include "rapidjson/document.h"
#endif // !VEHICLE_SIM_STANDALONE
#include "vehicle_defs.h"

#include <cmath>
#include <cstdio>
#include <cstring>

namespace
{

constexpr float kMaxMagnitude = 1.0e7f;
constexpr float kInch = 1.0f / VEH_INCHES_PER_METER;
constexpr float kDeg = 3.14159265f / 180.0f;
constexpr float kKmh = 1.0f / 3.6f;

struct NamedValue_t
{
	const char* name;
	uint32_t value;
};

constexpr NamedValue_t kDiffTypes[] =
{
	{ "open", VEH_DIFF_OPEN },
	{ "locked", VEH_DIFF_LOCKED },
	{ "lsd", VEH_DIFF_LSD },
};

constexpr NamedValue_t kPoseSources[] =
{
	{ "steer", VEH_POSE_STEER },
	{ "spin", VEH_POSE_SPIN },
	{ "suspension", VEH_POSE_SUSPENSION },
	{ "speed", VEH_POSE_SPEED },
	{ "rpm", VEH_POSE_RPM },
	{ "script", VEH_POSE_SCRIPT },
};

class Reader
{
public:
	Reader(char* pszError, size_t nErrorSize) : m_pszError(pszError), m_nErrorSize(nErrorSize), m_bFailed(false) { }

	bool Failed(void) const { return m_bFailed; }

	bool Fail(const char* pszKey, const char* pszWhat)
	{
		if (!m_bFailed && m_pszError && m_nErrorSize)
			snprintf(m_pszError, m_nErrorSize, "'%s': %s", pszKey, pszWhat);
		m_bFailed = true;
		return false;
	}

	const rapidjson::Value* Find(const rapidjson::Value& obj, const char* pszKey)
	{
		if (!obj.IsObject())
			return nullptr;
		const rapidjson::Value::ConstMemberIterator it = obj.FindMember(pszKey);
		return it == obj.MemberEnd() ? nullptr : &it->value;
	}

	// Looks the key up in obj, then in the fallback object.
	const rapidjson::Value* Find2(const rapidjson::Value& obj, const rapidjson::Value* pFallback, const char* pszKey)
	{
		const rapidjson::Value* v = Find(obj, pszKey);
		return (v || !pFallback) ? v : Find(*pFallback, pszKey);
	}

	float Number(const rapidjson::Value* v, const char* pszKey, float flDefault, bool bRequired)
	{
		if (!v)
		{
			if (bRequired)
				Fail(pszKey, "missing");
			return flDefault;
		}
		if (!v->IsNumber())
		{
			Fail(pszKey, "not a number");
			return flDefault;
		}
		const double d = v->GetDouble();
		if (!std::isfinite(d) || fabs(d) > kMaxMagnitude)
		{
			Fail(pszKey, "out of range");
			return flDefault;
		}
		return static_cast<float>(d);
	}

	float Float(const rapidjson::Value& obj, const char* pszKey, float flDefault, bool bRequired, const rapidjson::Value* pFallback = nullptr)
	{
		return Number(Find2(obj, pFallback, pszKey), pszKey, flDefault, bRequired);
	}

	bool Bool(const rapidjson::Value& obj, const char* pszKey, bool bDefault)
	{
		const rapidjson::Value* v = Find(obj, pszKey);
		if (!v)
			return bDefault;
		if (!v->IsBool())
		{
			Fail(pszKey, "not a bool");
			return bDefault;
		}
		return v->GetBool();
	}

	int Floats(const rapidjson::Value& obj, const char* pszKey, float* pOut, int nMin, int nMax, bool bRequired)
	{
		const rapidjson::Value* v = Find(obj, pszKey);
		if (!v)
		{
			if (bRequired)
				Fail(pszKey, "missing");
			return 0;
		}
		if (!v->IsArray() || static_cast<int>(v->Size()) < nMin || static_cast<int>(v->Size()) > nMax)
		{
			Fail(pszKey, "wrong array size");
			return 0;
		}
		for (rapidjson::SizeType i = 0; i < v->Size(); ++i)
			pOut[i] = Number(&(*v)[i], pszKey, 0.0f, true);
		return static_cast<int>(v->Size());
	}

	VehVec3 Inches(const rapidjson::Value& obj, const char* pszKey, bool bRequired)
	{
		float v[3] = { 0.0f, 0.0f, 0.0f };
		Floats(obj, pszKey, v, 3, 3, bRequired);
		return { v[0] * kInch, v[1] * kInch, v[2] * kInch };
	}

	template<size_t N>
	uint32_t Enum(const rapidjson::Value* v, const char* pszKey, const NamedValue_t (&table)[N], uint32_t nDefault)
	{
		if (!v)
			return nDefault;
		if (v->IsString())
		{
			for (const NamedValue_t& entry : table)
			{
				if (strcmp(entry.name, v->GetString()) == 0)
					return entry.value;
			}
		}
		Fail(pszKey, "unknown value");
		return nDefault;
	}

	const rapidjson::Value* Array(const rapidjson::Value& obj, const char* pszKey, int nMax, bool bRequired)
	{
		const rapidjson::Value* v = Find(obj, pszKey);
		if (!v)
		{
			if (bRequired)
				Fail(pszKey, "missing");
			return nullptr;
		}
		if (!v->IsArray() || static_cast<int>(v->Size()) > nMax)
		{
			Fail(pszKey, "not an array or too many entries");
			return nullptr;
		}
		return v;
	}

private:
	char* m_pszError;
	size_t m_nErrorSize;
	bool m_bFailed;
};

// "axle:N" or "diff:N" in VehDiffDef child encoding.
bool ParseNodeRef(Reader& r, const rapidjson::Value* v, const char* pszKey, int* pOut)
{
	if (!v || !v->IsString())
		return r.Fail(pszKey, "missing node reference");
	int index = -1;
	if (sscanf_s(v->GetString(), "axle:%d", &index) == 1 && index >= 0 && index < VEH_MAX_AXLES)
		*pOut = -(index + 1);
	else if (sscanf_s(v->GetString(), "diff:%d", &index) == 1 && index >= 0 && index < VEH_MAX_DIFFS)
		*pOut = index;
	else
		return r.Fail(pszKey, "expected axle:N or diff:N");
	return true;
}

void ReadDiff(Reader& r, const rapidjson::Value& obj, VehDiffSettings& d)
{
	d.type = static_cast<VehDiffType_t>(r.Enum(r.Find(obj, "type"), "type", kDiffTypes, VEH_DIFF_OPEN));
	d.preload = r.Float(obj, "preload", 0.0f, false);
	d.bias = r.Float(obj, "bias", 0.0f, false);
}

void ReadAxle(Reader& r, const rapidjson::Value& obj, const rapidjson::Value* pTireDefault,
	const rapidjson::Value* pSuspDefault, VehAxleDef& a)
{
	a.x = r.Float(obj, "x", 0.0f, true) * kInch;
	a.halfTrack = r.Float(obj, "halfTrack", 0.0f, true) * kInch;
	a.hubZ = r.Float(obj, "hubZ", 0.0f, true) * kInch;
	a.steer = r.Float(obj, "steer", 0.0f, false);
	a.brakeTorque = r.Float(obj, "brakeTorque", 0.0f, true);
	a.handbrakeTorque = r.Float(obj, "handbrakeTorque", 0.0f, false);
	a.bogie = static_cast<int>(r.Float(obj, "bogie", -1.0f, false));
	a.driven = r.Bool(obj, "driven", false);
	a.solid = r.Bool(obj, "solid", false);
	a.unsprungMass = r.Float(obj, "unsprungMass", 0.0f, false);
	a.springHalfTrack = r.Float(obj, "springHalfTrack", 0.0f, false) * kInch;
	if (const rapidjson::Value* diff = r.Find(obj, "diff"))
		ReadDiff(r, *diff, a.diff);

	static const rapidjson::Value kEmpty(rapidjson::kObjectType);
	const rapidjson::Value* tire = r.Find(obj, "tire");
	const rapidjson::Value& t = tire ? *tire : kEmpty;
	VehTireDef& td = a.tire;
	td.radius = r.Float(t, "radius", 0.0f, true, pTireDefault) * kInch;
	td.width = r.Float(t, "width", td.radius * 0.45f * VEH_INCHES_PER_METER, false, pTireDefault) * kInch;
	td.verticalStiffness = r.Float(t, "verticalStiffness", 0.0f, false, pTireDefault);
	td.verticalDamping = r.Float(t, "verticalDamping", 0.1f, false, pTireDefault);
	td.inertia = r.Float(t, "inertia", 0.0f, true, pTireDefault);
	td.muLong = r.Float(t, "muLong", 0.0f, true, pTireDefault);
	td.muLat = r.Float(t, "muLat", 0.0f, true, pTireDefault);
	td.loadSensitivity = r.Float(t, "loadSensitivity", 0.0f, false, pTireDefault);
	td.peakSlipRatio = r.Float(t, "peakSlipRatio", 0.0f, true, pTireDefault);
	td.peakSlipAngle = r.Float(t, "peakSlipAngleDeg", 0.0f, true, pTireDefault) * kDeg;
	td.slideFactor = r.Float(t, "slideFactor", 0.0f, true, pTireDefault);
	td.relaxLong = r.Float(t, "relaxLong", 0.0f, true, pTireDefault);
	td.relaxLat = r.Float(t, "relaxLat", 0.0f, true, pTireDefault);
	td.rollingResistance = r.Float(t, "rollingResistance", 0.0f, false, pTireDefault);

	const rapidjson::Value* susp = r.Find(obj, "suspension");
	const rapidjson::Value& s = susp ? *susp : kEmpty;
	VehSuspensionDef& sd = a.suspension;
	sd.droop = r.Float(s, "droop", 0.0f, true, pSuspDefault) * kInch;
	sd.bump = r.Float(s, "bump", 0.0f, true, pSuspDefault) * kInch;
	sd.frequency = r.Float(s, "frequency", 0.0f, true, pSuspDefault);
	sd.dampBump = r.Float(s, "dampBump", 0.0f, true, pSuspDefault);
	sd.dampRebound = r.Float(s, "dampRebound", 0.0f, true, pSuspDefault);
	sd.bumpStopLength = r.Float(s, "bumpStop", 0.0f, true, pSuspDefault) * kInch;
	sd.antiRoll = r.Float(s, "antiRoll", 0.0f, false, pSuspDefault);
}

} // namespace

bool VehDefs_IsWheeled(const char* pszText, size_t nTextSize)
{
	if (!pszText || nTextSize == 0 || nTextSize > VEH_DEF_MAX_JSON_BYTES)
		return false;
	rapidjson::Document doc;
	doc.Parse(pszText, nTextSize);
	if (doc.HasParseError() || !doc.IsObject())
		return false;
	const rapidjson::Value::ConstMemberIterator it = doc.FindMember("framework");
	return it != doc.MemberEnd() && it->value.IsString() && strcmp(it->value.GetString(), "wheeled") == 0;
}

bool VehDefs_Parse(const char* pszText, size_t nTextSize, VehicleDef& def, char* pszError, size_t nErrorSize, float worldGravity)
{
	if (pszError && nErrorSize)
		pszError[0] = '\0';
	memset(&def, 0, sizeof(def));

	Reader r(pszError, nErrorSize);
	if (!pszText || nTextSize == 0 || nTextSize > VEH_DEF_MAX_JSON_BYTES)
		return r.Fail("file", "empty or too large");

	rapidjson::Document doc;
	doc.Parse(pszText, nTextSize);
	if (doc.HasParseError() || !doc.IsObject())
		return r.Fail("file", "invalid JSON");

	def.mass = r.Float(doc, "mass", 0.0f, true);
	def.centerOfMass = r.Inches(doc, "centerOfMass", true);
	def.boundsMin = r.Inches(doc, "boundsMin", true);
	def.boundsMax = r.Inches(doc, "boundsMax", true);
	float inertia[3] = { 0.0f, 0.0f, 0.0f };
	if (r.Floats(doc, "inertia", inertia, 3, 3, false) == 3)
		def.inertia = { inertia[0], inertia[1], inertia[2] };
	else
	{
		// solid box over the bounds
		const float lx = def.boundsMax.x - def.boundsMin.x;
		const float ly = def.boundsMax.y - def.boundsMin.y;
		const float lz = def.boundsMax.z - def.boundsMin.z;
		def.inertia = { def.mass / 12.0f * (ly * ly + lz * lz), def.mass / 12.0f * (lx * lx + lz * lz), def.mass / 12.0f * (lx * lx + ly * ly) };
	}
	def.dragArea = r.Float(doc, "dragArea", 0.0f, false);
	if (!std::isfinite(worldGravity) || worldGravity < 1.0f || worldGravity > 39.0f)
		return r.Fail("worldGravity", "out of range");
	def.gravityScale = r.Float(doc, "gravityScale", 1.0f, false) * worldGravity / 9.81f;
	def.hullFriction = r.Float(doc, "hullFriction", 0.5f, false);

	if (const rapidjson::Value* hull = r.Array(doc, "hullPoints", VEH_MAX_HULL_POINTS, false))
	{
		for (rapidjson::SizeType i = 0; i < hull->Size() && !r.Failed(); ++i)
		{
			float v[3] = { 0.0f, 0.0f, 0.0f };
			const rapidjson::Value& p = (*hull)[i];
			if (!p.IsArray() || p.Size() != 3)
				return r.Fail("hullPoints", "each point is [x, y, z]");
			for (int k = 0; k < 3; ++k)
				v[k] = r.Number(&p[k], "hullPoints", 0.0f, true);
			def.hullPoints[def.hullPointCount++] = { v[0] * kInch, v[1] * kInch, v[2] * kInch };
		}
	}

	const rapidjson::Value* tireDefault = r.Find(doc, "tire");
	const rapidjson::Value* suspDefault = r.Find(doc, "suspension");
	if (const rapidjson::Value* axles = r.Array(doc, "axles", VEH_MAX_AXLES, true))
	{
		for (rapidjson::SizeType i = 0; i < axles->Size() && !r.Failed(); ++i)
		{
			if (!(*axles)[i].IsObject())
				return r.Fail("axles", "each axle is an object");
			ReadAxle(r, (*axles)[i], tireDefault, suspDefault, def.axles[def.axleCount++]);
		}
	}

	if (const rapidjson::Value* diffs = r.Array(doc, "diffs", VEH_MAX_DIFFS, false))
	{
		for (rapidjson::SizeType i = 0; i < diffs->Size() && !r.Failed(); ++i)
		{
			const rapidjson::Value& d = (*diffs)[i];
			VehDiffDef& out = def.diffs[def.diffCount++];
			ReadDiff(r, d, out.settings);
			out.split = r.Float(d, "split", 0.5f, false);
			ParseNodeRef(r, r.Find(d, "a"), "a", &out.childA);
			ParseNodeRef(r, r.Find(d, "b"), "b", &out.childB);
		}
	}
	ParseNodeRef(r, r.Find(doc, "root"), "root", &def.rootDiff);

	static const rapidjson::Value kEmpty(rapidjson::kObjectType);
	const rapidjson::Value* engine = r.Find(doc, "engine");
	if (!engine)
		return r.Fail("engine", "missing");
	VehEngineDef& e = def.engine;
	e.idleRpm = r.Float(*engine, "idleRpm", 0.0f, true);
	e.redlineRpm = r.Float(*engine, "redlineRpm", 0.0f, true);
	e.inertia = r.Float(*engine, "inertia", 0.0f, true);
	e.frictionTorque = r.Float(*engine, "frictionTorque", 0.0f, true);
	e.brakingTorque = r.Float(*engine, "brakingTorque", 0.0f, true);
	if (const rapidjson::Value* curve = r.Array(*engine, "torque", VEH_MAX_CURVE, true))
	{
		for (rapidjson::SizeType i = 0; i < curve->Size() && !r.Failed(); ++i)
		{
			const rapidjson::Value& p = (*curve)[i];
			if (!p.IsArray() || p.Size() != 2)
				return r.Fail("torque", "each point is [rpm, Nm]");
			e.curveRpm[e.curveCount] = r.Number(&p[0], "torque", 0.0f, true);
			e.curveTorque[e.curveCount] = r.Number(&p[1], "torque", 0.0f, true);
			++e.curveCount;
		}
	}

	const rapidjson::Value* gearbox = r.Find(doc, "gearbox");
	if (!gearbox)
		return r.Fail("gearbox", "missing");
	VehGearboxDef& g = def.gearbox;
	g.gearCount = r.Floats(*gearbox, "ratios", g.ratios, 1, VEH_MAX_GEARS, true);
	g.reverseRatio = r.Float(*gearbox, "reverse", 0.0f, true);
	g.finalDrive = r.Float(*gearbox, "finalDrive", 0.0f, true);
	g.shiftTime = r.Float(*gearbox, "shiftTime", 0.0f, true);
	g.upshiftRpm = r.Float(*gearbox, "upshiftRpm", 0.0f, true);
	g.downshiftRpm = r.Float(*gearbox, "downshiftRpm", 0.0f, true);
	g.clutchTorque = r.Float(*gearbox, "clutchTorque", 0.0f, true);
	g.clutchEngageRpm = r.Float(*gearbox, "clutchEngageRpm", 0.0f, true);
	if (const rapidjson::Value* converter = r.Find(*gearbox, "converter"))
	{
		g.converter = true;
		g.stallRpm = r.Float(*converter, "stallRpm", 0.0f, true);
		g.stallTorqueRatio = r.Float(*converter, "torqueRatio", 2.0f, false);
		g.couplingPoint = r.Float(*converter, "couplingPoint", 0.85f, false);
		g.lockupGear = static_cast<int>(r.Float(*converter, "lockupGear", 2.0f, false));
	}

	const rapidjson::Value* steering = r.Find(doc, "steering");
	const rapidjson::Value& st = steering ? *steering : kEmpty;
	def.maxSteer = r.Float(st, "maxAngleDeg", 0.0f, true) * kDeg;
	def.steerRate = r.Float(st, "rateDegPerSec", 0.0f, true) * kDeg;
	def.steerSpeedFalloff = r.Float(st, "falloffKmh", 0.0f, true) * kKmh;
	def.ackermann = r.Float(st, "ackermann", 1.0f, false);
	def.steerRefX = r.Float(st, "referenceX", 0.0f, true) * kInch;
	def.lateralLimit = r.Float(st, "lateralLimitG", 0.0f, false);

	def.topSpeed = r.Float(doc, "topSpeedKmh", 0.0f, true) * kKmh;
	def.reverseSpeed = r.Float(doc, "reverseSpeedKmh", 0.0f, true) * kKmh;

	const rapidjson::Value* assists = r.Find(doc, "assists");
	const rapidjson::Value& as = assists ? *assists : kEmpty;
	def.abs = r.Bool(as, "abs", true);
	def.tcs = r.Bool(as, "tcs", true);
	def.autoHoldSpeed = r.Float(as, "autoHoldKmh", 3.0f, false) * kKmh;
	def.coastBrake = r.Float(as, "coastBrake", 0.0f, false);
	def.airControl = r.Float(as, "airControl", 0.0f, false);

	const rapidjson::Value* handling = r.Find(doc, "handling");
	const rapidjson::Value& hd = handling ? *handling : kEmpty;
	def.stability = r.Float(hd, "stability", 0.0f, false);
	def.stabilityDeadzone = r.Float(hd, "stabilityDeadzoneDeg", 8.0f, false) * kDeg;
	def.stabilityDamping = r.Float(hd, "stabilityDamping", 0.0f, false);
	def.turnAssist = r.Float(hd, "turnAssist", 0.0f, false);
	def.turnAssistMax = r.Float(hd, "turnAssistMax", 3.0f, false);
	def.rearSteer = r.Float(hd, "rearSteer", 0.0f, false);
	def.rearSteerFade = r.Float(hd, "rearSteerFadeKmh", 30.0f, false) * kKmh;
	def.downforce = r.Float(hd, "downforce", 0.0f, false);
	def.skidSteer = r.Float(hd, "skidSteer", 0.0f, false);
	def.skidTurnRate = r.Float(hd, "skidTurnRateDeg", 40.0f, false) * kDeg;
	def.pivotThrottle = r.Float(hd, "pivotThrottle", 0.5f, false);
	def.throttleRate = r.Float(hd, "throttleRate", 0.0f, false);

	if (const rapidjson::Value* poses = r.Array(doc, "poses", VEH_MAX_POSES, false))
	{
		for (rapidjson::SizeType i = 0; i < poses->Size() && !r.Failed(); ++i)
		{
			const rapidjson::Value& p = (*poses)[i];
			VehPoseDef& out = def.poses[def.poseCount++];
			const rapidjson::Value* name = r.Find(p, "name");
			if (!name || !name->IsString() || name->GetStringLength() == 0 || name->GetStringLength() >= sizeof(out.name))
				return r.Fail("poses", "name missing or too long");
			strncpy_s(out.name, sizeof(out.name), name->GetString(), _TRUNCATE);
			out.source = static_cast<VehPoseSource_t>(r.Enum(r.Find(p, "source"), "source", kPoseSources, VEH_POSE_STEER));
			float wheels[VEH_MAX_POSE_WHEELS];
			out.wheelCount = r.Floats(p, "wheels", wheels, 0, VEH_MAX_POSE_WHEELS, false);
			for (int k = 0; k < out.wheelCount; ++k)
				out.wheels[k] = static_cast<int>(wheels[k]);
			float range[2] = { 0.0f, 1.0f };
			r.Floats(p, "range", range, 2, 2, false);
			out.min = range[0];
			out.max = range[1];
		}
	}

	if (r.Failed())
		return false;

	// forces that hold the vehicle up or move its weight grow with gravity; damping ratios and frequencies do not
	const float gs = def.gravityScale;
	for (int a = 0; a < def.axleCount; ++a)
	{
		VehAxleDef& axle = def.axles[a];
		axle.brakeTorque *= gs;
		axle.handbrakeTorque *= gs;
		axle.diff.preload *= gs;
		axle.suspension.antiRoll *= gs;
		axle.tire.verticalStiffness *= gs;
	}
	for (int d = 0; d < def.diffCount; ++d)
		def.diffs[d].settings.preload *= gs;
	for (int i = 0; i < def.engine.curveCount; ++i)
		def.engine.curveTorque[i] *= gs;
	def.engine.frictionTorque *= gs;
	def.engine.brakingTorque *= gs;
	def.gearbox.clutchTorque *= gs;

	char error[192];
	if (!VehSim_Prepare(def, error, sizeof(error)))
		return r.Fail("definition", error);
	return true;
}
