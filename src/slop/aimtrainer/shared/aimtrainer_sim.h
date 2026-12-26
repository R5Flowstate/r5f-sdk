//=============================================================================//
//
// Purpose: aim trainer target placement and ball motion, seeded per run.
// Pure math with no engine dependency: the master server runs a line-for-line
// port of this file to rebuild every target position from the run's seed and
// the logged inputs. Any change here must land in r5fms src/aimt/sim.rs and
// the golden vectors in the same commit.
//
//=============================================================================//
#ifndef AIMTRAINER_SIM_H
#define AIMTRAINER_SIM_H

#include <cstdint>
#include <string>
#include <vector>

struct AimTSimVec
{
	double x, y, z;
};

enum class AimTSimMotion_t : uint8_t
{
	STATIC = 0,
	LINEAR,
	BOUNCE,
	ORBIT,
	POPCORN,
	RUN,
	REACT,
	PATTERN,
	SPIRAL,
	FLOAT,
	ROUTE,
	STRAFE,
	SKYDIVE,
};

enum class AimTSimVolume_t : uint8_t
{
	ROOM = 0,
	POINTS,
	AROUND,
	FRONT,
};

enum class AimTSimKind_t : uint8_t
{
	BALL = 0,
	DUMMY,
	STRAFER,
	LEGEND,
};

static constexpr int AIMT_SIM_MAX_SLOTS = 32;
static constexpr int AIMT_SIM_MAX_POINTS = 8;
static constexpr int AIMT_SIM_MAX_ROUTE = 48;

struct AimTSimSlotDef
{
	int botIndex;
	AimTSimKind_t kind;
	AimTSimMotion_t motion;
	AimTSimVolume_t volume;
	int shape;          // 0 sphere, 1 box, 2 plate, 3 capsule, 4 humanoid
	double size, width, height;
	double speed, speedRandom, reverseTime, lifetime;
	double diveHeight;  // skydive: height above the floor the dive starts at
	double aroundNear, aroundFar;
	double frontDist, frontWidth, frontHeight;
	int health, shieldPool;
	bool god, scored;
	int respawn;        // 0 instant, 1 delay, 2 never
	double respawnDelay;
	int spawnGroup;
	AimTSimVec half;    // hull half extents (shaped balls); dummies use their engine bounds
	std::vector<AimTSimVec> points;
	std::vector<AimTSimVec> route;
};

struct AimTSimLoadout
{
	std::string weapon;
	std::vector<std::string> mods;
	double damageScale;
	double headshotMult;
};

struct AimTSimScenario
{
	double timeLimit;
	double timeRefilledByKill;
	double scoreToWin;
	int endAfterKills;
	double timescale;
	bool challenge;
	std::string room;
	AimTSimLoadout loadout;
	std::vector<AimTSimSlotDef> slots;
};

// Parses canonical scenario text into the slot list the targets script builds.
bool AimTSim_ParseScenario(const char* pszText, size_t nLen, AimTSimScenario& out, std::string& szErr);

class CAimTSim
{
public:
	CAimTSim(void);

	bool Init(uint64_t nSeed, const AimTSimScenario& scenario, const AimTSimVec& roomMins, const AimTSimVec& roomMaxs, const AimTSimVec& roomCenter);

	int SlotCount(void) const { return static_cast<int>(m_Slots.size()); }
	const AimTSimSlotDef* SlotDef(int nSlot) const;

	// One spawn attempt: draws the slot's speed and a candidate point.
	bool SpawnCandidate(int nSlot, const AimTSimVec& eye, const AimTSimVec& origin, double flEyeYaw, AimTSimVec& outPos);
	// False when the slot does not move (static, AI targets, room smaller than the target).
	bool MotionBegin(int nSlot, double flNow, const AimTSimVec& start, const AimTSimVec& owner, double flOwnerYaw, AimTSimVec& outPos);
	bool Advance(int nSlot, double flNow, const AimTSimVec& owner, double flOwnerYaw, AimTSimVec& outPos, double& outLead);
	// Adaptive and Freeplay speed multiplier, 0.1 to 4.
	void SetSpeedScale(double flScale);

	double Rand(int nSlot, int nStream);

private:
	struct State_s
	{
		uint32_t counters[4];
		bool moving;
		double speedNow;
		double speedScale;
		AimTSimVec lo, hi, center;
		AimTSimVec pos, vel;
		double dir, phase, phase2, orbitR, z0;
		AimTSimVec waypoint;
		double pauseUntil, nextChange, nextReverse;
		int corner;
		std::vector<AimTSimVec> corners;
		double bandMin, bandMax;
		AimTSimVec spiralCenter;
		double spiralR, spiralA;
		double simTime, lastResume, lead;
	};

	double Range(int nSlot, int nStream, double flLo, double flHi);
	double NextReverse(int nSlot, double flNow);
	AimTSimVec PopcornLaunch(int nSlot, const AimTSimVec& pos, const AimTSimVec& owner);
	AimTSimVec ReactDir(int nSlot, double flOwnerYaw);

	uint64_t m_nSeed;
	AimTSimVec m_RoomMins, m_RoomMaxs, m_RoomCenter;
	std::vector<AimTSimSlotDef> m_Slots;
	std::vector<State_s> m_State;
};

#endif // AIMTRAINER_SIM_H
