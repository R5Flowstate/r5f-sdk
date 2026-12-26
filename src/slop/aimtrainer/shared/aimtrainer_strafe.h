//=============================================================================//
//
// Purpose: aim trainer strafe classifier. Compares the player's sideways
// movement with the nearest scored target's, per usercmd, and measures how
// fast the player answers each change of the target's strafe direction.
// Pure math with no engine dependency: the master server runs a line-for-line
// port (r5fms src/aimt/strafe.rs) over the run record. Any change here must
// land there and in the golden vectors in the same commit.
//
//=============================================================================//
#ifndef AIMTRAINER_STRAFE_H
#define AIMTRAINER_STRAFE_H

#include <cstdint>

static constexpr int AIMT_STRAFE_MAX_TARGETS = 64;
static constexpr int AIMT_STRAFE_REACT_BUCKETS = 64;
static constexpr int AIMT_STRAFE_CMD_HISTORY = 128;

// Which side of the target's strafe the scenario asks for.
enum class AimTStrafeWant_t : int
{
	NONE = 0,
	MIRROR,
	ANTI,
};

enum class AimTStrafeState_t : int
{
	NONE = 0,       // no scored target with a known velocity
	IDLE,           // the player is not moving
	RADIAL,         // moving toward or away from the target more than sideways
	NEUTRAL,        // the target is not strafing
	MIRROR,         // strafing the same way as the target
	ANTI,           // strafing against it
};

// Script-visible stat ids. Append only; scripts and r5fms index these.
enum class AimTStrafeStat_t : int
{
	ACTIVE_TIME = 0,
	STRAFE_TIME,
	MIRROR_TIME,
	ANTI_TIME,
	IDLE_TIME,
	RADIAL_TIME,
	NEUTRAL_TIME,
	MIRROR_DIST,
	ANTI_DIST,
	REVERSALS,
	CAUGHT,
	MISSED,
	REACT_MEAN_MS,
	REACT_MEDIAN_MS,
	REACT_P90_MS,
	WRONG_WAY_TIME,
	SWITCHES,
	BEST_STREAK,
	LATERAL_SPEED,
	SYNC,
	WANT,

	COUNT
};

struct AimTStrafeTarget
{
	uint32_t id;
	double x, y;
	bool scored;
};

class CAimTStrafe
{
public:
	CAimTStrafe(void);

	void Reset(AimTStrafeWant_t eWant);

	// One sample of every live target, taken once per server frame after the
	// frame's usercmds ran.
	void Sample(double flTime, const AimTStrafeTarget* pTargets, int nTargets);
	// One usercmd after it ran: its command time, frametime, the eye after the
	// move, view yaw and the raw move inputs.
	AimTStrafeState_t Cmd(double flCmdTime, double flFrameTime, double flEyeX, double flEyeY,
		double flYawDeg, double flForward, double flSide);

	AimTStrafeState_t State(void) const { return m_eState; }
	double Stat(AimTStrafeStat_t eStat) const;
	// Fired reversal events since the last call, for the probe line.
	int TakeReversalLog(double* pTime, double* pReactMs, int nMax);

private:
	void Reversal(double flTime, int nNewDir);
	void Answer(double flCmdTime);
	void Log(double flTime, double flReactMs);

	AimTStrafeWant_t m_eWant;
	AimTStrafeState_t m_eState;

	// Last sample.
	int m_nPrev;
	AimTStrafeTarget m_Prev[AIMT_STRAFE_MAX_TARGETS];
	double m_flPrevTime;
	bool m_bHasPrev;

	// Focus target and its sideways motion.
	bool m_bFocus;
	uint32_t m_nFocusId;
	double m_flFocusX, m_flFocusY;
	double m_flVelX, m_flVelY;
	bool m_bHasVel;

	// Target strafe legs.
	int m_nLegDir;
	double m_flLegStart;
	double m_flLegLastTime, m_flLegLastVt;
	double m_flLastVt;

	// Player.
	bool m_bHasEye;
	double m_flEyeX, m_flEyeY;
	int m_nWishSign;

	// Recent cmds: command time and sideways input sign.
	double m_RingTime[AIMT_STRAFE_CMD_HISTORY];
	int m_RingSign[AIMT_STRAFE_CMD_HISTORY];
	int m_nRingHead;
	int m_nRingCount;

	// Open reversal the player has not answered yet.
	bool m_bPending;
	double m_flPendingTime;
	int m_nPendingSign;

	double m_flStreak;

	double m_Stats[static_cast<int>(AimTStrafeStat_t::COUNT)];
	double m_flReactSum;
	int m_ReactHist[AIMT_STRAFE_REACT_BUCKETS];
	double m_flLateralSum;
	double m_flMovingTime;

	int m_nLog;
	double m_LogTime[8];
	double m_LogReact[8];
};

#endif // AIMTRAINER_STRAFE_H
