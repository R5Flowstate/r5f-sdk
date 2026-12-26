//=============================================================================//
//
// Purpose: aim trainer strafe classifier (see aimtrainer_strafe.h).
//
//=============================================================================//
#include "aimtrainer_strafe.h"

#include <cmath>
#include <cstring>

static constexpr double kPi = 3.14159265358979323846;
// Below this sideways speed, units a second, nobody is strafing.
static constexpr double kMoveMin = 60.0;
// A target leg shorter than this is a wobble, not a strafe.
static constexpr double kMinLeg = 0.12;
// A reversal the player has not answered within this is missed.
static constexpr double kReactWindow = 0.6;
// Faster than this between two samples is a teleport or respawn.
static constexpr double kMaxSpeed = 2500.0;
static constexpr double kMaxFrameTime = 0.1;
// Wish direction counts as a strafe input once this much of it is sideways.
static constexpr double kWishSideShare = 0.25;
static constexpr double kWishMin = 0.1;

static int Sign(double v)
{
	return v > 0.0 ? 1 : (v < 0.0 ? -1 : 0);
}

static int StatIndex(AimTStrafeStat_t e)
{
	return static_cast<int>(e);
}

CAimTStrafe::CAimTStrafe(void)
{
	Reset(AimTStrafeWant_t::NONE);
}

void CAimTStrafe::Reset(AimTStrafeWant_t eWant)
{
	m_eWant = eWant;
	m_eState = AimTStrafeState_t::NONE;
	m_nPrev = 0;
	memset(m_Prev, 0, sizeof(m_Prev));
	m_flPrevTime = 0.0;
	m_bHasPrev = false;
	m_bFocus = false;
	m_nFocusId = 0;
	m_flFocusX = m_flFocusY = 0.0;
	m_flVelX = m_flVelY = 0.0;
	m_bHasVel = false;
	m_nLegDir = 0;
	m_flLegStart = 0.0;
	m_flLegLastTime = 0.0;
	m_flLegLastVt = 0.0;
	m_flLastVt = 0.0;
	m_bHasEye = false;
	m_flEyeX = m_flEyeY = 0.0;
	m_nWishSign = 0;
	m_bPending = false;
	m_flPendingTime = 0.0;
	m_nPendingSign = 0;
	m_flStreak = 0.0;
	memset(m_Stats, 0, sizeof(m_Stats));
	m_flReactSum = 0.0;
	memset(m_ReactHist, 0, sizeof(m_ReactHist));
	m_flLateralSum = 0.0;
	m_flMovingTime = 0.0;
	m_nLog = 0;
	memset(m_LogTime, 0, sizeof(m_LogTime));
	memset(m_LogReact, 0, sizeof(m_LogReact));
	memset(m_RingTime, 0, sizeof(m_RingTime));
	memset(m_RingSign, 0, sizeof(m_RingSign));
	m_nRingHead = 0;
	m_nRingCount = 0;
}

void CAimTStrafe::Sample(double flTime, const AimTStrafeTarget* pTargets, int nTargets)
{
	if (!pTargets || nTargets < 0)
		nTargets = 0;
	if (nTargets > AIMT_STRAFE_MAX_TARGETS)
		nTargets = AIMT_STRAFE_MAX_TARGETS;

	int nBest = -1;
	double flBest = 0.0;
	if (m_bHasEye)
	{
		for (int i = 0; i < nTargets; i++)
		{
			if (!pTargets[i].scored)
				continue;
			const double dx = pTargets[i].x - m_flEyeX;
			const double dy = pTargets[i].y - m_flEyeY;
			const double d = dx * dx + dy * dy;
			if (nBest < 0 || d < flBest)
			{
				nBest = i;
				flBest = d;
			}
		}
	}

	if (nBest < 0)
	{
		m_bFocus = false;
		m_bHasVel = false;
		m_nLegDir = 0;
	}
	else
	{
		const AimTStrafeTarget& t = pTargets[nBest];
		if (!m_bFocus || t.id != m_nFocusId)
			m_nLegDir = 0;
		m_bFocus = true;
		m_nFocusId = t.id;
		m_flFocusX = t.x;
		m_flFocusY = t.y;
		m_bHasVel = false;

		const double dt = flTime - m_flPrevTime;
		if (m_bHasPrev && dt > 1e-4)
		{
			for (int i = 0; i < m_nPrev; i++)
			{
				if (m_Prev[i].id != t.id)
					continue;
				const double dx = t.x - m_Prev[i].x;
				const double dy = t.y - m_Prev[i].y;
				if (sqrt(dx * dx + dy * dy) <= kMaxSpeed * dt + 1.0)
				{
					m_flVelX = dx / dt;
					m_flVelY = dy / dt;
					m_bHasVel = true;
				}
				break;
			}
		}

		const double ax = t.x - m_flEyeX;
		const double ay = t.y - m_flEyeY;
		const double len = sqrt(ax * ax + ay * ay);
		if (len < 1.0)
			m_bHasVel = false;

		if (m_bHasVel)
		{
			const double vt = m_flVelX * (ay / len) - m_flVelY * (ax / len);
			const int nDir = fabs(vt) >= kMoveMin ? Sign(vt) : 0;
			if (nDir != 0)
			{
				if (m_nLegDir == 0)
				{
					m_nLegDir = nDir;
					m_flLegStart = flTime;
				}
				else if (nDir != m_nLegDir)
				{
					// The crossing lies between the leg's last strong sample and this one.
					double flCross = flTime;
					const double flSpan = m_flLegLastVt - vt;
					if (fabs(flSpan) > 1e-9)
						flCross = m_flLegLastTime + (flTime - m_flLegLastTime) * (m_flLegLastVt / flSpan);
					if (flCross < m_flLegLastTime)
						flCross = m_flLegLastTime;
					if (flCross > flTime)
						flCross = flTime;
					if (flCross - m_flLegStart >= kMinLeg)
						Reversal(flCross, nDir);
					m_nLegDir = nDir;
					m_flLegStart = flCross;
				}
				m_flLegLastTime = flTime;
				m_flLegLastVt = vt;
			}
			m_flLastVt = vt;
		}
	}

	m_nPrev = nTargets;
	for (int i = 0; i < nTargets; i++)
		m_Prev[i] = pTargets[i];
	m_flPrevTime = flTime;
	m_bHasPrev = true;
}

void CAimTStrafe::Reversal(double flTime, int nNewDir)
{
	m_Stats[StatIndex(AimTStrafeStat_t::REVERSALS)] += 1.0;
	if (m_bPending)
	{
		m_Stats[StatIndex(AimTStrafeStat_t::MISSED)] += 1.0;
		Log(m_flPendingTime, -1.0);
	}
	m_bPending = true;
	m_flPendingTime = flTime;
	m_nPendingSign = m_eWant == AimTStrafeWant_t::ANTI ? -nNewDir : nNewDir;

	// The player may already have answered between the crossing and this sample:
	// find where the run of matching inputs that reaches the newest cmd began.
	int nStart = -1;
	for (int k = 0; k < m_nRingCount; k++)
	{
		const int i = (m_nRingHead - 1 - k + AIMT_STRAFE_CMD_HISTORY) % AIMT_STRAFE_CMD_HISTORY;
		if (m_RingSign[i] != m_nPendingSign)
			break;
		nStart = i;
	}
	if (nStart >= 0)
	{
		const double flAt = m_RingTime[nStart] > flTime ? m_RingTime[nStart] : flTime;
		Answer(flAt);
	}
}

void CAimTStrafe::Answer(double flCmdTime)
{
	const double flReact = (flCmdTime - m_flPendingTime) * 1000.0;
	m_Stats[StatIndex(AimTStrafeStat_t::CAUGHT)] += 1.0;
	m_flReactSum += flReact;
	int nBucket = static_cast<int>(flReact / 10.0);
	if (nBucket < 0)
		nBucket = 0;
	if (nBucket >= AIMT_STRAFE_REACT_BUCKETS)
		nBucket = AIMT_STRAFE_REACT_BUCKETS - 1;
	m_ReactHist[nBucket]++;
	Log(m_flPendingTime, flReact);
	m_bPending = false;
}

void CAimTStrafe::Log(double flTime, double flReactMs)
{
	if (m_nLog >= 8)
		return;
	m_LogTime[m_nLog] = flTime;
	m_LogReact[m_nLog] = flReactMs;
	m_nLog++;
}

int CAimTStrafe::TakeReversalLog(double* pTime, double* pReactMs, int nMax)
{
	int n = m_nLog < nMax ? m_nLog : nMax;
	for (int i = 0; i < n; i++)
	{
		pTime[i] = m_LogTime[i];
		pReactMs[i] = m_LogReact[i];
	}
	m_nLog = 0;
	return n;
}

AimTStrafeState_t CAimTStrafe::Cmd(double flCmdTime, double flFrameTime, double flEyeX, double flEyeY,
	double flYawDeg, double flForward, double flSide)
{
	double ft = flFrameTime;
	if (!(ft > 0.0))
		ft = 0.0;
	if (ft > kMaxFrameTime)
		ft = kMaxFrameTime;

	bool bMoved = false;
	double pvx = 0.0, pvy = 0.0;
	if (m_bHasEye && ft > 0.0)
	{
		const double dx = flEyeX - m_flEyeX;
		const double dy = flEyeY - m_flEyeY;
		if (sqrt(dx * dx + dy * dy) <= kMaxSpeed * ft + 1.0)
		{
			pvx = dx / ft;
			pvy = dy / ft;
			bMoved = true;
		}
	}
	m_flEyeX = flEyeX;
	m_flEyeY = flEyeY;
	m_bHasEye = true;

	if (!m_bFocus || !m_bHasVel)
	{
		m_eState = AimTStrafeState_t::NONE;
		return m_eState;
	}

	const double ax = m_flFocusX - flEyeX;
	const double ay = m_flFocusY - flEyeY;
	const double len = sqrt(ax * ax + ay * ay);
	if (len < 1.0)
	{
		m_eState = AimTStrafeState_t::NONE;
		return m_eState;
	}
	const double fx = ax / len, fy = ay / len;
	const double rx = fy, ry = -fx;

	const double yaw = flYawDeg * kPi / 180.0;
	const double wx = cos(yaw) * flForward + sin(yaw) * flSide;
	const double wy = sin(yaw) * flForward - cos(yaw) * flSide;
	const double wishLen = sqrt(wx * wx + wy * wy);
	const double wishSide = wx * rx + wy * ry;
	int nWishSign = 0;
	if (wishLen > kWishMin && fabs(wishSide) >= kWishSideShare * wishLen)
		nWishSign = Sign(wishSide);
	if (nWishSign != 0)
	{
		if (m_nWishSign != 0 && nWishSign != m_nWishSign)
			m_Stats[StatIndex(AimTStrafeStat_t::SWITCHES)] += 1.0;
		m_nWishSign = nWishSign;
	}

	m_RingTime[m_nRingHead] = flCmdTime;
	m_RingSign[m_nRingHead] = nWishSign;
	m_nRingHead = (m_nRingHead + 1) % AIMT_STRAFE_CMD_HISTORY;
	if (m_nRingCount < AIMT_STRAFE_CMD_HISTORY)
		m_nRingCount++;

	if (m_bPending)
	{
		if (flCmdTime - m_flPendingTime > kReactWindow)
		{
			m_Stats[StatIndex(AimTStrafeStat_t::MISSED)] += 1.0;
			Log(m_flPendingTime, -1.0);
			m_bPending = false;
		}
		else if (flCmdTime >= m_flPendingTime && nWishSign == m_nPendingSign)
			Answer(flCmdTime);
	}

	if (!bMoved)
		return m_eState;

	const double vt = m_flVelX * rx + m_flVelY * ry;
	const double pl = pvx * rx + pvy * ry;
	const double pr = pvx * fx + pvy * fy;
	const double speed = sqrt(pvx * pvx + pvy * pvy);
	const bool bTargetStrafing = fabs(vt) >= kMoveMin;

	AimTStrafeState_t e;
	if (speed < kMoveMin)
		e = AimTStrafeState_t::IDLE;
	else if (fabs(pl) < fabs(pr))
		e = AimTStrafeState_t::RADIAL;
	else if (!bTargetStrafing)
		e = AimTStrafeState_t::NEUTRAL;
	else if (Sign(pl) == Sign(vt))
		e = AimTStrafeState_t::MIRROR;
	else
		e = AimTStrafeState_t::ANTI;
	m_eState = e;

	m_Stats[StatIndex(AimTStrafeStat_t::ACTIVE_TIME)] += ft;
	if (bTargetStrafing)
		m_Stats[StatIndex(AimTStrafeStat_t::STRAFE_TIME)] += ft;
	switch (e)
	{
	case AimTStrafeState_t::IDLE:    m_Stats[StatIndex(AimTStrafeStat_t::IDLE_TIME)] += ft; break;
	case AimTStrafeState_t::RADIAL:  m_Stats[StatIndex(AimTStrafeStat_t::RADIAL_TIME)] += ft; break;
	case AimTStrafeState_t::NEUTRAL: m_Stats[StatIndex(AimTStrafeStat_t::NEUTRAL_TIME)] += ft; break;
	case AimTStrafeState_t::MIRROR:
		m_Stats[StatIndex(AimTStrafeStat_t::MIRROR_TIME)] += ft;
		m_Stats[StatIndex(AimTStrafeStat_t::MIRROR_DIST)] += fabs(pl) * ft;
		break;
	case AimTStrafeState_t::ANTI:
		m_Stats[StatIndex(AimTStrafeStat_t::ANTI_TIME)] += ft;
		m_Stats[StatIndex(AimTStrafeStat_t::ANTI_DIST)] += fabs(pl) * ft;
		break;
	default: break;
	}
	if (speed >= kMoveMin)
	{
		m_flLateralSum += fabs(pl) * ft;
		m_flMovingTime += ft;
	}

	const AimTStrafeState_t eWanted = m_eWant == AimTStrafeWant_t::ANTI ? AimTStrafeState_t::ANTI : AimTStrafeState_t::MIRROR;
	const AimTStrafeState_t eWrong = eWanted == AimTStrafeState_t::ANTI ? AimTStrafeState_t::MIRROR : AimTStrafeState_t::ANTI;
	if (m_bPending && e == eWrong)
		m_Stats[StatIndex(AimTStrafeStat_t::WRONG_WAY_TIME)] += ft;
	if (e == eWanted)
	{
		m_flStreak += ft;
		if (m_flStreak > m_Stats[StatIndex(AimTStrafeStat_t::BEST_STREAK)])
			m_Stats[StatIndex(AimTStrafeStat_t::BEST_STREAK)] = m_flStreak;
	}
	else if (bTargetStrafing)
		m_flStreak = 0.0;

	return e;
}

double CAimTStrafe::Stat(AimTStrafeStat_t eStat) const
{
	const int nCaught = static_cast<int>(m_Stats[StatIndex(AimTStrafeStat_t::CAUGHT)]);
	switch (eStat)
	{
	case AimTStrafeStat_t::REACT_MEAN_MS:
		return nCaught > 0 ? m_flReactSum / nCaught : 0.0;
	case AimTStrafeStat_t::REACT_MEDIAN_MS:
	case AimTStrafeStat_t::REACT_P90_MS:
	{
		if (nCaught <= 0)
			return 0.0;
		const double flShare = eStat == AimTStrafeStat_t::REACT_MEDIAN_MS ? 0.5 : 0.9;
		const int nWant = static_cast<int>(ceil(flShare * nCaught));
		int nSeen = 0;
		for (int i = 0; i < AIMT_STRAFE_REACT_BUCKETS; i++)
		{
			nSeen += m_ReactHist[i];
			if (nSeen >= nWant)
				return i * 10.0 + 5.0;
		}
		return AIMT_STRAFE_REACT_BUCKETS * 10.0;
	}
	case AimTStrafeStat_t::LATERAL_SPEED:
		return m_flMovingTime > 0.0 ? m_flLateralSum / m_flMovingTime : 0.0;
	case AimTStrafeStat_t::SYNC:
	{
		const double flDen = m_Stats[StatIndex(AimTStrafeStat_t::STRAFE_TIME)];
		if (flDen <= 0.0)
			return 0.0;
		const AimTStrafeStat_t eNum = m_eWant == AimTStrafeWant_t::ANTI ? AimTStrafeStat_t::ANTI_TIME : AimTStrafeStat_t::MIRROR_TIME;
		const double v = m_Stats[StatIndex(eNum)] / flDen;
		return v > 1.0 ? 1.0 : v;
	}
	case AimTStrafeStat_t::WANT:
		return static_cast<double>(static_cast<int>(m_eWant));
	default:
		break;
	}
	const int i = StatIndex(eStat);
	if (i < 0 || i >= StatIndex(AimTStrafeStat_t::COUNT))
		return 0.0;
	return m_Stats[i];
}
