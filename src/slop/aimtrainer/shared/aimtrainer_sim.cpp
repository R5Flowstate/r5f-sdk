//=============================================================================//
//
// Purpose: aim trainer target placement and ball motion, seeded per run.
//
//=============================================================================//
#include "aimtrainer_sim.h"

#include <cmath>
#include <cstdlib>
#include <cstring>
#include <map>

static constexpr double kPi = 3.14159265358979323846;
static constexpr double kBallBaseRadius = 16.0;
static constexpr double kShapeRatioMax = 4.0;
static constexpr double kCapStretchMin = 0.333;
static constexpr double kCapStretchMax = 2.0;
static constexpr double kGravity = 600.0;
static constexpr double kBounceRestitution = 0.85;
static constexpr double kOrbitMinRadius = 32.0;
static constexpr double kOrbitFraction = 0.9;
static constexpr double kLeadMin = 0.05;
static constexpr double kLeadMax = 0.2;
static constexpr double kSubstep = 0.025;
static constexpr double kPopcornGravity = 750.0;
static constexpr double kPopcornSideways = 0.6;
static constexpr double kReactDiagonal = 0.1;
static constexpr double kSpiralRadiusFraction = 0.15;
static constexpr double kSpiralHeightFraction = 0.1;
static constexpr double kSpiralPush = 2.0;
// A skydiver starts this share of the way from the player to its landing point.
static constexpr double kSkydiveInward = 0.5;
// Advance never integrates more than this much time in one call.
static constexpr double kMaxCatchUp = 2.0;

enum
{
	STREAM_SPAWN = 0,
	STREAM_MOTION = 1,
};

static AimTSimVec V(double x, double y, double z) { return AimTSimVec{ x, y, z }; }
static AimTSimVec Add(const AimTSimVec& a, const AimTSimVec& b) { return V(a.x + b.x, a.y + b.y, a.z + b.z); }
static AimTSimVec Sub(const AimTSimVec& a, const AimTSimVec& b) { return V(a.x - b.x, a.y - b.y, a.z - b.z); }
static AimTSimVec Mul(const AimTSimVec& a, double s) { return V(a.x * s, a.y * s, a.z * s); }
static double Len(const AimTSimVec& a) { return sqrt(a.x * a.x + a.y * a.y + a.z * a.z); }
static double Clamp(double v, double lo, double hi) { return v < lo ? lo : (v > hi ? hi : v); }
static int ClampI(int v, int lo, int hi) { return v < lo ? lo : (v > hi ? hi : v); }
static AimTSimVec ClampBox(const AimTSimVec& p, const AimTSimVec& lo, const AimTSimVec& hi)
{
	return V(Clamp(p.x, lo.x, hi.x), Clamp(p.y, lo.y, hi.y), Clamp(p.z, lo.z, hi.z));
}
static AimTSimVec FlatDir(const AimTSimVec& v)
{
	const double len = sqrt(v.x * v.x + v.y * v.y);
	if (len < 0.001)
		return V(1.0, 0.0, 0.0);
	return V(v.x / len, v.y / len, 0.0);
}
static AimTSimVec YawForward(double flYawDeg)
{
	const double r = flYawDeg * kPi / 180.0;
	return V(cos(r), sin(r), 0.0);
}
static AimTSimVec YawRight(double flYawDeg)
{
	const double r = flYawDeg * kPi / 180.0;
	return V(sin(r), -cos(r), 0.0);
}
static double YawOf(const AimTSimVec& v)
{
	if (v.x == 0.0 && v.y == 0.0)
		return 0.0;
	return atan2(v.y, v.x) * 180.0 / kPi;
}

static uint64_t SplitMix64(uint64_t x)
{
	x += 0x9E3779B97F4A7C15ull;
	x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9ull;
	x = (x ^ (x >> 27)) * 0x94D049BB133111EBull;
	return x ^ (x >> 31);
}

//-----------------------------------------------------------------------------
// Canonical scenario text
//-----------------------------------------------------------------------------
typedef std::map<std::string, std::map<std::string, std::string>> Sections_t;

static bool ParseSections(const char* pszText, size_t nLen, Sections_t& out, std::string& szErr)
{
	std::string text(pszText, nLen);
	size_t pos = 0;
	std::string section;
	bool first = true;
	while (pos <= text.size())
	{
		size_t end = text.find('\n', pos);
		if (end == std::string::npos)
			end = text.size();
		std::string line = text.substr(pos, end - pos);
		pos = end + 1;
		if (!line.empty() && line.back() == '\r')
			line.pop_back();
		if (first)
		{
			first = false;
			if (line != "r5sce 1")
			{
				szErr = "canonical text must start with r5sce 1";
				return false;
			}
			continue;
		}
		if (line.size() >= 2 && line.front() == '[' && line.back() == ']')
		{
			section = line.substr(1, line.size() - 2);
			out[section];
			continue;
		}
		const size_t eq = line.find('=');
		if (eq != std::string::npos)
			out[section][line.substr(0, eq)] = line.substr(eq + 1);
		if (end == text.size())
			break;
	}
	return true;
}

static const std::string* Find(const Sections_t& s, const std::string& sec, const char* key)
{
	const auto it = s.find(sec);
	if (it == s.end())
		return nullptr;
	const auto kt = it->second.find(key);
	return kt == it->second.end() ? nullptr : &kt->second;
}

static double Num(const Sections_t& s, const std::string& sec, const char* key, double def)
{
	const std::string* v = Find(s, sec, key);
	if (!v || v->empty())
		return def;
	char* end = nullptr;
	const double d = strtod(v->c_str(), &end);
	return (end && *end == '\0' && std::isfinite(d)) ? d : def;
}

static std::string Str(const Sections_t& s, const std::string& sec, const char* key, const char* def)
{
	const std::string* v = Find(s, sec, key);
	return v ? *v : std::string(def);
}

static bool Flag(const Sections_t& s, const std::string& sec, const char* key, bool def)
{
	const std::string* v = Find(s, sec, key);
	return v ? *v == "1" : def;
}

static std::vector<std::string> Split(const std::string& text, char sep)
{
	std::vector<std::string> out;
	size_t start = 0;
	while (start <= text.size())
	{
		size_t end = text.find(sep, start);
		if (end == std::string::npos)
			end = text.size();
		std::string item = text.substr(start, end - start);
		const size_t a = item.find_first_not_of(" \t");
		const size_t b = item.find_last_not_of(" \t");
		out.push_back(a == std::string::npos ? std::string() : item.substr(a, b - a + 1));
		if (end == text.size())
			break;
		start = end + 1;
	}
	return out;
}

// The targets script's IsNumber: digits with at most one dot, no sign, 1 to 10 characters.
static bool IsPlainNumber(const std::string& s)
{
	if (s.empty() || s.size() > 10)
		return false;
	int dots = 0, digits = 0;
	for (const char c : s)
	{
		if (c == '.')
			++dots;
		else if (c >= '0' && c <= '9')
			++digits;
		else
			return false;
	}
	return dots <= 1 && digits > 0;
}

static bool IsFloatToken(const std::string& s)
{
	if (s.empty() || s.size() > 16)
		return false;
	char* end = nullptr;
	const double d = strtod(s.c_str(), &end);
	return end && *end == '\0' && std::isfinite(d);
}

static std::vector<AimTSimVec> PointList(const std::string& text, size_t nMax)
{
	std::vector<AimTSimVec> out;
	const std::vector<std::string> items = Split(text, ';');
	if (items.empty() || items.size() > nMax)
		return out;
	for (const std::string& item : items)
	{
		const std::vector<std::string> c = Split(item, ',');
		if (c.size() != 3)
			return std::vector<AimTSimVec>();
		double v[3];
		for (int i = 0; i < 3; ++i)
		{
			if (!IsFloatToken(c[i]))
				return std::vector<AimTSimVec>();
			v[i] = strtod(c[i].c_str(), nullptr);
			if (v[i] < -65536.0 || v[i] > 65536.0)
				return std::vector<AimTSimVec>();
		}
		out.push_back(V(v[0], v[1], v[2]));
	}
	return out;
}

static int ShieldPool(int tier)
{
	if (tier <= 0)
		return 0;
	if (tier == 1)
		return 50;
	if (tier == 2)
		return 75;
	if (tier == 4)
		return 125;
	return 100;
}

// Half extents of a shaped ball: horizontal radius covers depth and width, z is height.
static AimTSimVec ShapeHalf(int shape, double size, double w, double h)
{
	const double b = kBallBaseRadius;
	double d = b * size, wd = b * size, top = b * size;
	if (shape == 1 || shape == 2)
	{
		const double lo = w < h ? w : h;
		const double sw = Clamp(w / lo, 1.0, kShapeRatioMax);
		const double sh = Clamp(h / lo, 1.0, kShapeRatioMax);
		const double m = size * lo;
		const double depth = shape == 1 ? b : 0.2 * b;
		d = depth * m;
		wd = b * sw * m;
		top = b * sh * m;
	}
	else if (shape == 3)
	{
		const double m = size * w;
		const double sh = Clamp((2.0 * h / w - 0.5) / 1.5, kCapStretchMin, kCapStretchMax);
		d = b * m;
		wd = b * m;
		top = (b * (1.5 * sh - 0.5) + b) * m;
	}
	else if (shape == 4)
	{
		const double m = size * w;
		const double sh = Clamp(1.0 + (79.2 * h / w - 79.2) / 57.6, kCapStretchMin, kCapStretchMax);
		d = 0.75 * b * m;
		wd = 0.75 * b * m;
		top = (48.0 + 28.8 * (sh - 1.0)) * m;
	}
	const double xy = sqrt(d * d + wd * wd);
	return V(xy, xy, top);
}

static AimTSimMotion_t MotionOf(AimTSimKind_t kind, const std::string& m)
{
	if (kind == AimTSimKind_t::BALL)
	{
		if (m == "skydive")
			return AimTSimMotion_t::SKYDIVE;
		static const char* const kNames[] = { "static", "linear", "bounce", "orbit", "popcorn", "run", "react", "pattern", "spiral", "float", "route" };
		for (int i = 0; i < 11; ++i)
		{
			if (m == kNames[i])
				return static_cast<AimTSimMotion_t>(i);
		}
		return AimTSimMotion_t::STATIC;
	}
	return m == "strafe" ? AimTSimMotion_t::STRAFE : AimTSimMotion_t::STATIC;
}

bool AimTSim_ParseScenario(const char* pszText, size_t nLen, AimTSimScenario& out, std::string& szErr)
{
	Sections_t s;
	if (!ParseSections(pszText, nLen, s, szErr))
		return false;

	const std::string S = "Scenario";
	out.timeLimit = Num(s, S, "time_limit", 60.0);
	out.timeRefilledByKill = Num(s, S, "time_refilled_by_kill", 0.0);
	out.scoreToWin = Num(s, S, "score_to_win", 0.0);
	out.endAfterKills = static_cast<int>(Num(s, S, "end_after_kills", 0.0));
	out.timescale = Num(s, S, "timescale", 1.0);
	out.challenge = Str(s, S, "mode", "challenge") != "freeplay";
	out.room = Str(s, S, "room", "here");

	out.loadout.weapon = "mp_weapon_volt_smg";
	out.loadout.mods.clear();
	out.loadout.damageScale = 1.0;
	out.loadout.headshotMult = 1.0;
	const std::string playerRef = Str(s, S, "player", "");
	if (!playerRef.empty())
	{
		const std::string loadRef = Str(s, "Player." + playerRef, "loadout", "");
		if (!loadRef.empty())
		{
			const std::string L = "Loadout." + loadRef;
			out.loadout.weapon = Str(s, L, "weapon", "mp_weapon_volt_smg");
			const std::string mods = Str(s, L, "mods", "");
			if (!mods.empty())
				out.loadout.mods = Split(mods, ',');
			out.loadout.damageScale = Num(s, L, "damage_scale", 1.0);
			out.loadout.headshotMult = Num(s, L, "headshot_mult", 1.0);
		}
	}

	out.slots.clear();
	const std::string bots = Str(s, S, "bots", "");
	if (bots.empty())
		return true;
	int botIndex = 0;
	for (const std::string& entry : Split(bots, ','))
	{
		const size_t colon = entry.rfind(':');
		const std::string name = colon == std::string::npos ? entry : entry.substr(0, colon);
		int count = colon == std::string::npos ? 1 : atoi(entry.substr(colon + 1).c_str());
		const std::string B = "Bot." + name;

		AimTSimSlotDef d;
		d.botIndex = botIndex++;
		const std::string kind = Str(s, B, "kind", "ball");
		d.kind = kind == "dummy" ? AimTSimKind_t::DUMMY : kind == "strafer" ? AimTSimKind_t::STRAFER : kind == "legend" ? AimTSimKind_t::LEGEND : AimTSimKind_t::BALL;
		const std::string motion = Str(s, B, "motion", "static");
		d.motion = MotionOf(d.kind, motion);
		const std::string respawn = Str(s, B, "respawn", "instant");
		d.respawn = respawn == "delay" ? 1 : respawn == "never" ? 2 : 0;
		d.respawnDelay = Clamp(Num(s, B, "respawn_delay", 1.0), 0.0, 30.0);
		d.size = Clamp(Num(s, B, "size", 1.0), 0.25, 4.0);
		const std::string shape = Str(s, B, "shape", "sphere");
		d.shape = shape == "box" ? 1 : shape == "plate" ? 2 : shape == "capsule" ? 3 : shape == "humanoid" ? 4 : 0;
		d.width = Clamp(Num(s, B, "width", 1.0), 0.25, 4.0);
		d.height = Clamp(Num(s, B, "height", 1.0), 0.25, 4.0);
		d.speed = Clamp(Num(s, B, "speed", 300.0), 0.0, 1000.0);
		d.speedRandom = Clamp(Num(s, B, "speed_random", 0.0), 0.0, 0.9);
		d.reverseTime = Clamp(Num(s, B, "reverse_time", 0.0), 0.0, 10.0);
		d.lifetime = Clamp(Num(s, B, "lifetime", 0.0), 0.0, 30.0);
		d.diveHeight = Clamp(Num(s, B, "dive_height", 3000.0), 200.0, 10000.0);
		d.health = ClampI(static_cast<int>(Num(s, B, "health", 100.0)), 1, 1000);
		d.shieldPool = ShieldPool(ClampI(static_cast<int>(Num(s, B, "shield", 0.0)), 0, 4));
		d.god = Flag(s, B, "god", false);
		d.scored = !Flag(s, B, "score_disabled", false);
		d.spawnGroup = ClampI(static_cast<int>(Num(s, B, "spawn_group", 0.0)), 0, 8);
		if (d.motion == AimTSimMotion_t::ROUTE)
		{
			d.route = PointList(Str(s, B, "route", ""), AIMT_SIM_MAX_ROUTE);
			if (d.route.size() < 2)
				d.motion = AimTSimMotion_t::STATIC;
		}

		bool strafe = true;
		const std::string dodge = Str(s, B, "dodge", "");
		if (!dodge.empty())
			strafe = Flag(s, "Dodge." + dodge, "strafe", true);
		const bool strafeKind = d.kind == AimTSimKind_t::STRAFER || d.kind == AimTSimKind_t::LEGEND || motion == "strafe";
		if (d.kind != AimTSimKind_t::BALL)
			d.motion = (strafeKind && strafe) ? AimTSimMotion_t::STRAFE : AimTSimMotion_t::STATIC;

		d.volume = AimTSimVolume_t::ROOM;
		d.aroundNear = 600.0;
		d.aroundFar = 1400.0;
		d.frontDist = d.frontWidth = d.frontHeight = 0.0;
		const std::string vol = Str(s, B, "spawn_volume", "room");
		if (vol.compare(0, 7, "points:") == 0)
		{
			d.points = PointList(vol.substr(7), AIMT_SIM_MAX_POINTS);
			if (!d.points.empty())
				d.volume = AimTSimVolume_t::POINTS;
		}
		else if (vol.compare(0, 7, "around:") == 0)
		{
			const std::vector<std::string> ap = Split(vol.substr(7), ':');
			if (ap.size() == 2 && IsPlainNumber(ap[0]) && IsPlainNumber(ap[1]))
			{
				d.aroundNear = Clamp(atof(ap[0].c_str()), 100.0, 4000.0);
				d.aroundFar = Clamp(atof(ap[1].c_str()), d.aroundNear, 6000.0);
				d.volume = AimTSimVolume_t::AROUND;
			}
		}
		else if (vol.size() >= 7 && vol.compare(0, 6, "front:") == 0)
		{
			const std::vector<std::string> p = Split(vol.substr(6), ':');
			if (p.size() == 3 && IsPlainNumber(p[0]) && IsPlainNumber(p[1]) && IsPlainNumber(p[2]))
			{
				d.volume = AimTSimVolume_t::FRONT;
				d.frontDist = Clamp(atof(p[0].c_str()), 0.0, 8000.0);
				d.frontWidth = Clamp(atof(p[1].c_str()), 0.0, 8000.0);
				d.frontHeight = Clamp(atof(p[2].c_str()), 0.0, 4000.0);
			}
		}

		d.half = d.kind == AimTSimKind_t::BALL ? ShapeHalf(d.shape, d.size, d.width, d.height) : V(0.0, 0.0, 0.0);

		count = ClampI(count, 1, AIMT_SIM_MAX_SLOTS);
		const int room = AIMT_SIM_MAX_SLOTS - static_cast<int>(out.slots.size());
		if (count > room)
			count = room;
		if (count < 1)
			break;
		for (int k = 0; k < count; ++k)
			out.slots.push_back(d);
	}
	return true;
}

//-----------------------------------------------------------------------------
// Simulation
//-----------------------------------------------------------------------------
CAimTSim::CAimTSim(void)
	: m_nSeed(0)
	, m_RoomMins(V(0, 0, 0))
	, m_RoomMaxs(V(0, 0, 0))
	, m_RoomCenter(V(0, 0, 0))
{
}

bool CAimTSim::Init(uint64_t nSeed, const AimTSimScenario& scenario, const AimTSimVec& roomMins, const AimTSimVec& roomMaxs, const AimTSimVec& roomCenter)
{
	m_nSeed = nSeed;
	m_RoomMins = roomMins;
	m_RoomMaxs = roomMaxs;
	m_RoomCenter = roomCenter;
	m_Slots = scenario.slots;
	m_State.assign(m_Slots.size(), State_s());
	for (State_s& st : m_State)
	{
		memset(st.counters, 0, sizeof(st.counters));
		st.moving = false;
		st.speedNow = 0.0;
		st.speedScale = 1.0;
	}
	for (size_t i = 0; i < m_Slots.size(); ++i)
		m_State[i].speedNow = m_Slots[i].speed;
	return true;
}

const AimTSimSlotDef* CAimTSim::SlotDef(int nSlot) const
{
	if (nSlot < 0 || nSlot >= SlotCount())
		return nullptr;
	return &m_Slots[nSlot];
}

double CAimTSim::Rand(int nSlot, int nStream)
{
	if (nSlot < 0 || nSlot >= SlotCount() || nStream < 0 || nStream > 3)
		return 0.0;
	const uint64_t n = m_State[nSlot].counters[nStream]++;
	const uint64_t key = m_nSeed ^ (static_cast<uint64_t>(nSlot) << 48) ^ (static_cast<uint64_t>(nStream) << 40) ^ n;
	return static_cast<double>(SplitMix64(SplitMix64(key)) >> 11) * (1.0 / 9007199254740992.0);
}

void CAimTSim::SetSpeedScale(double flScale)
{
	const double s = Clamp(flScale, 0.1, 4.0);
	for (State_s& st : m_State)
		st.speedScale = s;
}

double CAimTSim::Range(int nSlot, int nStream, double flLo, double flHi)
{
	return flLo + (flHi - flLo) * Rand(nSlot, nStream);
}

double CAimTSim::NextReverse(int nSlot, double flNow)
{
	const AimTSimSlotDef& d = m_Slots[nSlot];
	if (d.reverseTime <= 0.0)
		return flNow + 1000000.0;
	return flNow + d.reverseTime * Range(nSlot, STREAM_MOTION, 0.5, 1.5);
}

bool CAimTSim::SpawnCandidate(int nSlot, const AimTSimVec& eye, const AimTSimVec& origin, double flEyeYaw, AimTSimVec& outPos)
{
	if (nSlot < 0 || nSlot >= SlotCount())
		return false;
	const AimTSimSlotDef& d = m_Slots[nSlot];
	State_s& st = m_State[nSlot];

	st.speedNow = d.speed;
	if (d.speedRandom > 0.0)
		st.speedNow = d.speed * Range(nSlot, STREAM_SPAWN, 1.0 - d.speedRandom, 1.0 + d.speedRandom);

	if (d.volume == AimTSimVolume_t::POINTS && !d.points.empty())
	{
		const int n = static_cast<int>(d.points.size());
		int idx = static_cast<int>(Rand(nSlot, STREAM_SPAWN) * n);
		if (idx >= n)
			idx = n - 1;
		outPos = d.points[idx];
	}
	else if (d.volume == AimTSimVolume_t::AROUND)
	{
		const double a = Rand(nSlot, STREAM_SPAWN) * 2.0 * kPi;
		const double r = Range(nSlot, STREAM_SPAWN, d.aroundNear, d.aroundFar);
		const AimTSimVec base = d.kind == AimTSimKind_t::BALL ? Add(eye, V(0.0, 0.0, Range(nSlot, STREAM_SPAWN, -80.0, 220.0))) : origin;
		outPos = Add(base, V(cos(a) * r, sin(a) * r, 0.0));
	}
	else if (d.volume == AimTSimVolume_t::FRONT)
	{
		const AimTSimVec fwd = YawForward(flEyeYaw);
		const AimTSimVec right = YawRight(flEyeYaw);
		const double u = Range(nSlot, STREAM_SPAWN, -0.5 * d.frontWidth, 0.5 * d.frontWidth);
		const double v = Range(nSlot, STREAM_SPAWN, -0.5 * d.frontHeight, 0.5 * d.frontHeight);
		outPos = Add(Add(Add(eye, Mul(fwd, d.frontDist)), Mul(right, u)), V(0.0, 0.0, v));
	}
	else
	{
		const double x = Range(nSlot, STREAM_SPAWN, m_RoomMins.x, m_RoomMaxs.x);
		const double y = Range(nSlot, STREAM_SPAWN, m_RoomMins.y, m_RoomMaxs.y);
		const double z = Range(nSlot, STREAM_SPAWN, m_RoomMins.z, m_RoomMaxs.z);
		outPos = V(x, y, z);
	}
	if (d.kind == AimTSimKind_t::BALL && d.motion == AimTSimMotion_t::ROUTE && !d.route.empty())
		outPos = d.route[0];
	return true;
}

AimTSimVec CAimTSim::PopcornLaunch(int nSlot, const AimTSimVec& pos, const AimTSimVec& owner)
{
	State_s& st = m_State[nSlot];
	const AimTSimVec toPlayer = FlatDir(Sub(owner, pos));
	const AimTSimVec side = V(-toPlayer.y, toPlayer.x, 0.0);
	AimTSimVec horiz = toPlayer;
	if (Rand(nSlot, STREAM_MOTION) < kPopcornSideways)
		horiz = Mul(side, Rand(nSlot, STREAM_MOTION) < 0.5 ? 1.0 : -1.0);
	const double rise = (st.hi.z - st.lo.z) * Range(nSlot, STREAM_MOTION, 0.6, 0.95);
	const double vz = sqrt(2.0 * kPopcornGravity * (rise > 1.0 ? rise : 1.0));
	return Add(Mul(horiz, st.speedNow * st.speedScale), V(0.0, 0.0, vz));
}

AimTSimVec CAimTSim::ReactDir(int nSlot, double flOwnerYaw)
{
	const AimTSimVec right = YawRight(flOwnerYaw);
	const AimTSimVec fwd = YawForward(flOwnerYaw);
	AimTSimVec dir = Mul(right, Range(nSlot, STREAM_MOTION, -1.0, 1.0));
	if (Rand(nSlot, STREAM_MOTION) < kReactDiagonal)
	{
		const double a = Range(nSlot, STREAM_MOTION, -0.8, 0.8);
		const double b = Range(nSlot, STREAM_MOTION, -0.6, 0.6);
		dir = Add(Mul(right, a), Mul(fwd, b));
	}
	return FlatDir(dir);
}

static bool Reflect(double& p, double& v, double lo, double hi, double e)
{
	if (p < lo)
	{
		p = lo + (lo - p);
		v = fabs(v) * e;
	}
	else if (p > hi)
	{
		p = hi - (p - hi);
		v = -fabs(v) * e;
	}
	p = Clamp(p, lo, hi);
	return true;
}

bool CAimTSim::MotionBegin(int nSlot, double flNow, const AimTSimVec& start, const AimTSimVec& owner, double flOwnerYaw, AimTSimVec& outPos)
{
	if (nSlot < 0 || nSlot >= SlotCount())
		return false;
	const AimTSimSlotDef& d = m_Slots[nSlot];
	State_s& st = m_State[nSlot];
	st.moving = false;
	outPos = start;
	if (d.kind != AimTSimKind_t::BALL || d.motion == AimTSimMotion_t::STATIC)
		return false;

	st.lo = Add(m_RoomMins, d.half);
	st.hi = Sub(m_RoomMaxs, d.half);
	if (st.lo.x > st.hi.x || st.lo.y > st.hi.y || st.lo.z > st.hi.z)
		return false;
	st.center = m_RoomCenter;
	st.pos = ClampBox(start, st.lo, st.hi);
	const double theta = Rand(nSlot, STREAM_MOTION) * 2.0 * kPi;
	st.vel = V(0.0, 0.0, 0.0);
	st.dir = Rand(nSlot, STREAM_MOTION) < 0.5 ? 1.0 : -1.0;
	st.phase = 0.0;
	st.phase2 = Rand(nSlot, STREAM_MOTION) * 2.0 * kPi;
	st.orbitR = 0.0;
	st.z0 = st.pos.z;
	st.waypoint = st.pos;
	st.pauseUntil = 0.0;
	st.nextChange = 0.0;
	st.corner = 0;
	st.corners.clear();
	st.bandMin = st.bandMax = 0.0;
	st.spiralCenter = st.pos;
	st.spiralR = st.spiralA = 0.0;
	st.simTime = flNow;
	st.nextReverse = NextReverse(nSlot, st.simTime);

	const AimTSimMotion_t m = d.motion;
	if (m == AimTSimMotion_t::LINEAR)
		st.vel = V(cos(theta), sin(theta), 0.0);
	else if (m == AimTSimMotion_t::BOUNCE)
		st.vel = Mul(V(cos(theta) * 0.8, sin(theta) * 0.8, 0.6), st.speedNow * st.speedScale);
	else if (m == AimTSimMotion_t::ORBIT)
	{
		const double halfX = (m_RoomMaxs.x - m_RoomMins.x) * 0.5;
		const double halfY = (m_RoomMaxs.y - m_RoomMins.y) * 0.5;
		const double cap = kOrbitFraction * (halfX < halfY ? halfX : halfY);
		const double dist = sqrt((st.center.x - st.pos.x) * (st.center.x - st.pos.x) + (st.center.y - st.pos.y) * (st.center.y - st.pos.y));
		st.orbitR = Clamp(dist, kOrbitMinRadius, cap);
		if (st.orbitR < 1.0)
			st.orbitR = 1.0;
		st.phase = YawOf(V(st.pos.x - st.center.x, st.pos.y - st.center.y, 0.0)) * kPi / 180.0;
	}
	else if (m == AimTSimMotion_t::POPCORN || m == AimTSimMotion_t::RUN || m == AimTSimMotion_t::REACT)
	{
		st.pos.z = st.lo.z;
		if (m == AimTSimMotion_t::POPCORN)
			st.vel = PopcornLaunch(nSlot, st.pos, owner);
		else if (m == AimTSimMotion_t::RUN)
			st.vel = V(cos(theta), sin(theta), 0.0);
		else
		{
			st.vel = ReactDir(nSlot, flOwnerYaw);
			const double d0 = sqrt((owner.x - st.pos.x) * (owner.x - st.pos.x) + (owner.y - st.pos.y) * (owner.y - st.pos.y));
			st.bandMin = Clamp(d0 * 0.5, 100.0, 2000.0);
			st.bandMax = Clamp(d0 * 1.5, st.bandMin + 100.0, 4000.0);
		}
		st.nextChange = st.simTime + Range(nSlot, STREAM_MOTION, 0.3, 1.2);
	}
	else if (m == AimTSimMotion_t::PATTERN)
	{
		const AimTSimVec c = Mul(Add(st.lo, st.hi), 0.5);
		const AimTSimVec right = YawRight(YawOf(Sub(c, owner)));
		const double hw = 0.45 * ((st.hi.x - st.lo.x) < (st.hi.y - st.lo.y) ? (st.hi.x - st.lo.x) : (st.hi.y - st.lo.y));
		const double hh = 0.45 * (st.hi.z - st.lo.z);
		const AimTSimVec up = V(0.0, 0.0, 1.0);
		st.corners.push_back(Add(Sub(c, Mul(right, hw)), Mul(up, hh)));
		st.corners.push_back(Sub(Add(c, Mul(right, hw)), Mul(up, hh)));
		st.corners.push_back(Add(Add(c, Mul(right, hw)), Mul(up, hh)));
		st.corners.push_back(Sub(Sub(c, Mul(right, hw)), Mul(up, hh)));
		for (AimTSimVec& corner : st.corners)
			corner = ClampBox(corner, st.lo, st.hi);
		int idx = static_cast<int>(Rand(nSlot, STREAM_MOTION) * 4.0);
		st.corner = idx > 3 ? 3 : idx;
	}
	else if (m == AimTSimMotion_t::SPIRAL)
	{
		const double span = (st.hi.x - st.lo.x) < (st.hi.y - st.lo.y) ? (st.hi.x - st.lo.x) : (st.hi.y - st.lo.y);
		st.spiralR = Clamp(kSpiralRadiusFraction * span, 24.0, 400.0);
		st.spiralA = kSpiralHeightFraction * (st.hi.z - st.lo.z);
		st.phase = theta;
	}
	else if (m == AimTSimMotion_t::FLOAT)
	{
		const double x = Range(nSlot, STREAM_MOTION, st.lo.x, st.hi.x);
		const double y = Range(nSlot, STREAM_MOTION, st.lo.y, st.hi.y);
		const double z = Range(nSlot, STREAM_MOTION, st.lo.z, st.hi.z);
		st.waypoint = V(x, y, z);
	}
	else if (m == AimTSimMotion_t::ROUTE)
	{
		st.corners = d.route;
		st.corner = st.corners.size() > 1 ? 1 : 0;
		st.pos = st.corners[0];
	}
	else if (m == AimTSimMotion_t::SKYDIVE)
	{
		// The spawn point is the landing spot; the dive starts above, closer to the player, and may sit above the room.
		st.waypoint = V(st.pos.x, st.pos.y, st.lo.z);
		st.pos = V(owner.x + (st.pos.x - owner.x) * kSkydiveInward, owner.y + (st.pos.y - owner.y) * kSkydiveInward, st.lo.z + d.diveHeight);
	}

	st.lastResume = flNow;
	st.lead = kLeadMax * 0.5;
	st.moving = true;
	outPos = st.pos;
	return true;
}

bool CAimTSim::Advance(int nSlot, double flNow, const AimTSimVec& owner, double flOwnerYaw, AimTSimVec& outPos, double& outLead)
{
	if (nSlot < 0 || nSlot >= SlotCount() || !m_State[nSlot].moving)
		return false;
	const AimTSimSlotDef& d = m_Slots[nSlot];
	State_s& st = m_State[nSlot];
	const AimTSimMotion_t m = d.motion;

	const double gap = flNow - st.lastResume;
	st.lastResume = flNow;
	if (gap > 0.0)
		st.lead = Clamp(gap, kLeadMin, kLeadMax);
	const double goal = flNow + st.lead;
	if (st.simTime < flNow)
		st.simTime = flNow;
	if (st.simTime < goal - kMaxCatchUp)
		st.simTime = goal - kMaxCatchUp;

	while (st.simTime < goal)
	{
		const double dt = (goal - st.simTime) < kSubstep ? (goal - st.simTime) : kSubstep;
		st.simTime += dt;
		const double speed = st.speedNow * st.speedScale;

		if (st.simTime >= st.nextReverse && m != AimTSimMotion_t::ROUTE)
		{
			st.dir = -st.dir;
			st.nextReverse = NextReverse(nSlot, st.simTime);
		}

		if (m == AimTSimMotion_t::ORBIT)
		{
			st.phase += st.dir * speed / st.orbitR * dt;
			st.pos = V(st.center.x + st.orbitR * cos(st.phase), st.center.y + st.orbitR * sin(st.phase), st.z0);
		}
		else if (m == AimTSimMotion_t::SPIRAL)
		{
			st.phase += st.dir * speed / st.spiralR * dt;
			st.phase2 += 0.5 * speed / st.spiralR * dt;
			const AimTSimVec ring = V(st.spiralR * cos(st.phase), st.spiralR * sin(st.phase), st.spiralA * sin(st.phase2));
			const AimTSimVec p = Add(st.spiralCenter, ring);
			const AimTSimVec pushed = ClampBox(p, Add(st.lo, V(st.spiralR, st.spiralR, st.spiralA)), Sub(st.hi, V(st.spiralR, st.spiralR, st.spiralA)));
			st.spiralCenter = Add(st.spiralCenter, Mul(Sub(pushed, p), Clamp(kSpiralPush * dt, 0.0, 1.0)));
			st.pos = ClampBox(Add(st.spiralCenter, ring), st.lo, st.hi);
		}
		else if (m == AimTSimMotion_t::ROUTE || m == AimTSimMotion_t::PATTERN)
		{
			const AimTSimVec to = Sub(st.corners[st.corner], st.pos);
			const double dist = Len(to);
			const double stepLen = speed * dt;
			if (dist <= stepLen || dist < 0.001)
			{
				st.pos = st.corners[st.corner];
				const int n = static_cast<int>(st.corners.size());
				if (m == AimTSimMotion_t::PATTERN)
					st.corner = (st.corner + 1) % n;
				else
				{
					int next = st.corner + static_cast<int>(st.dir);
					if (next < 0 || next >= n)
					{
						st.dir = -st.dir;
						next = st.corner + static_cast<int>(st.dir);
					}
					st.corner = ClampI(next, 0, n - 1);
				}
			}
			else
				st.pos = Add(st.pos, Mul(to, stepLen / dist));
		}
		else if (m == AimTSimMotion_t::SKYDIVE)
		{
			const AimTSimVec to = Sub(st.waypoint, st.pos);
			const double dist = Len(to);
			const double stepLen = speed * dt;
			if (dist <= stepLen || dist < 0.001)
				st.pos = st.waypoint;
			else
				st.pos = Add(st.pos, Mul(to, stepLen / dist));
		}
		else if (m == AimTSimMotion_t::FLOAT)
		{
			if (st.simTime < st.pauseUntil)
				continue;
			const AimTSimVec to = Sub(st.waypoint, st.pos);
			const double dist = Len(to);
			const double stepLen = speed * dt;
			if (dist <= stepLen || dist < 0.001)
			{
				st.pos = st.waypoint;
				const double x = Range(nSlot, STREAM_MOTION, st.lo.x, st.hi.x);
				const double y = Range(nSlot, STREAM_MOTION, st.lo.y, st.hi.y);
				const double z = Range(nSlot, STREAM_MOTION, st.lo.z, st.hi.z);
				st.waypoint = V(x, y, z);
				st.pauseUntil = st.simTime + Range(nSlot, STREAM_MOTION, 0.0, 0.25);
			}
			else
				st.pos = Add(st.pos, Mul(to, stepLen / dist));
		}
		else
		{
			if (m == AimTSimMotion_t::BOUNCE)
				st.vel.z -= kGravity * dt;
			else if (m == AimTSimMotion_t::POPCORN)
				st.vel.z -= kPopcornGravity * dt;

			if ((m == AimTSimMotion_t::RUN || m == AimTSimMotion_t::REACT) && st.simTime >= st.nextChange)
			{
				if (m == AimTSimMotion_t::RUN)
				{
					const double a = Rand(nSlot, STREAM_MOTION) * 2.0 * kPi;
					st.vel = V(cos(a), sin(a), 0.0);
				}
				else
					st.vel = ReactDir(nSlot, flOwnerYaw);
				st.nextChange = st.simTime + Range(nSlot, STREAM_MOTION, 0.3, 1.2);
			}

			AimTSimVec stepVel = st.vel;
			if (m == AimTSimMotion_t::LINEAR || m == AimTSimMotion_t::RUN || m == AimTSimMotion_t::REACT)
				stepVel = Mul(st.vel, speed);

			if (m == AimTSimMotion_t::REACT)
			{
				const double dd = sqrt((st.pos.x - owner.x) * (st.pos.x - owner.x) + (st.pos.y - owner.y) * (st.pos.y - owner.y));
				const AimTSimVec away = FlatDir(Sub(st.pos, owner));
				if (dd > st.bandMax)
					stepVel = Sub(stepVel, Mul(away, speed * 0.3));
				else if (dd < st.bandMin)
					stepVel = Add(stepVel, Mul(away, speed * 0.3));
			}

			st.pos = Add(st.pos, Mul(stepVel, dt));
			const double e = m == AimTSimMotion_t::BOUNCE ? kBounceRestitution : 1.0;
			Reflect(st.pos.x, st.vel.x, st.lo.x, st.hi.x, e);
			Reflect(st.pos.y, st.vel.y, st.lo.y, st.hi.y, e);

			if (m == AimTSimMotion_t::POPCORN)
			{
				if (st.pos.z <= st.lo.z && st.vel.z < 0.0)
				{
					st.pos.z = st.lo.z;
					st.vel = PopcornLaunch(nSlot, st.pos, owner);
				}
				else if (st.pos.z > st.hi.z)
				{
					st.pos.z = st.hi.z;
					st.vel.z = -fabs(st.vel.z);
				}
			}
			else if (m == AimTSimMotion_t::BOUNCE)
				Reflect(st.pos.z, st.vel.z, st.lo.z, st.hi.z, e);
			else
				st.pos.z = m == AimTSimMotion_t::LINEAR ? Clamp(st.pos.z, st.lo.z, st.hi.z) : st.lo.z;
		}
	}

	outPos = st.pos;
	outLead = st.lead;
	return true;
}
