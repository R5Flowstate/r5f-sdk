//=============================================================================//
//
// Purpose: recoil practice scoring. Pure functions over the per-shot samples so
// the client HUD and the dedi score compute the same numbers.
//
// Every angle is in degrees, x = pitch (positive looks down), y = yaw.
//
//=============================================================================//
#ifndef GAME_SHARED_RECOIL_PRACTICE_MATH_H
#define GAME_SHARED_RECOIL_PRACTICE_MATH_H

#include <cmath>

static constexpr int RP_MAX_SHOTS = 64;
static constexpr int RP_MIN_SCORED_SHOTS = 3;
static constexpr int RP_MAX_LAG_SHOTS = 3;
static constexpr float RP_FAR_DISTANCE = 1000.0f;
static constexpr float RP_MIN_AXIS_TRAVEL = 0.5f;   // degrees of summed kick before an axis is scored

enum RpShotFlags_t
{
	RP_SHOT_PARTIAL_RESET = 1 << 0,   // first shot of a spray whose pattern had not decayed to row 0
	RP_SHOT_ACCUM_SNAP    = 1 << 1,   // the kick itself moved the accumulator (burst start or start_max clamp)
	RP_SHOT_HAS_TARGET    = 1 << 2,   // m_flTarget is the anchor entity's origin at this shot
	RP_SHOT_NO_PATTERN    = 1 << 3,
};

struct RpShot_t
{
	float m_flOrigin[3];     // attack origin
	float m_flAim[2];        // attack angles the bullet left with, spread excluded
	float m_flCmd[2];        // usercmd view angles, the mouse
	float m_flTarget[3];     // anchor entity origin at this shot (RP_SHOT_HAS_TARGET)
	float m_flSoft[2];       // soft kick this shot added to the punch angle
	float m_flPerm[2];       // aim-drift accumulator delta this shot
	int   m_nRow;
	int   m_nFlags;
};

struct RpAnchor_t
{
	bool  m_bValid;
	bool  m_bEntity;         // m_flPoint is relative to the anchor entity's origin
	float m_flPoint[3];      // world point, or offset from the entity origin
};

struct RpStats_t
{
	int   m_nShots;           // shots scored (shot 0 is the reference)
	float m_flControl;        // 0..1 over both axes; -1 when the spray had too little kick to score
	float m_flControlPitch;   // -1 when this axis had too little kick
	float m_flControlYaw;
	float m_flPullPitch;      // share of the kick the mouse took back: 0 hands off, 1 exact, >1 over-pull
	float m_flPullYaw;
	float m_flOnTarget;       // fraction of scored shots inside the hitbox cone
	float m_flBiasPitch;      // 1 - pull: +1 hands off, 0 perfect, -1 pulled twice the recoil
	float m_flBiasYaw;
	float m_flJitter;         // RMS residual around its linear trend, degrees
	int   m_nLagShots;        // how many shots the mouse trails the recoil
	float m_flRecoilPitch;    // total recoil travel over the spray, degrees
	float m_flRecoilYaw;
	float m_flDistance;       // anchor distance at the first shot, 0 when none
	float m_flCross[2];       // per scored axis: sum of compensation x recoil, so sprays pool by kick
	float m_flRecoilSq[2];    // per scored axis: sum of recoil squared
};

inline float RP_AngleDiff(const float flA, const float flB)
{
	float d = fmodf(flA - flB, 360.0f);
	if (d > 180.0f)
		d -= 360.0f;
	else if (d < -180.0f)
		d += 360.0f;
	return d;
}

inline void RP_DirToAngles(const float flDir[3], float* pflPitch, float* pflYaw)
{
	const float flFlat = sqrtf(flDir[0] * flDir[0] + flDir[1] * flDir[1]);
	*pflYaw = atan2f(flDir[1], flDir[0]) * (180.0f / 3.14159265f);
	*pflPitch = atan2f(-flDir[2], flFlat) * (180.0f / 3.14159265f);
}

inline void RP_AnchorPoint(const RpShot_t& shot, const RpAnchor_t& anchor, float out[3])
{
	for (int k = 0; k < 3; k++)
		out[k] = anchor.m_flPoint[k] + ((anchor.m_bEntity && (shot.m_nFlags & RP_SHOT_HAS_TARGET)) ? shot.m_flTarget[k] : 0.0f);
}

// Where shot i should have gone to stay on the anchor, seen from where the
// shooter stood at shot i. Without an anchor the expected aim never moves.
inline void RP_ExpectedAim(const RpShot_t& shot, const RpShot_t& first, const RpAnchor_t& anchor,
	float* pflPitch, float* pflYaw)
{
	if (!anchor.m_bValid)
	{
		*pflPitch = first.m_flAim[0];
		*pflYaw = first.m_flAim[1];
		return;
	}
	float pt[3];
	RP_AnchorPoint(shot, anchor, pt);
	const float dir[3] = { pt[0] - shot.m_flOrigin[0], pt[1] - shot.m_flOrigin[1], pt[2] - shot.m_flOrigin[2] };
	if (dir[0] * dir[0] + dir[1] * dir[1] + dir[2] * dir[2] < 1.0f)
	{
		*pflPitch = first.m_flAim[0];
		*pflYaw = first.m_flAim[1];
		return;
	}
	RP_DirToAngles(dir, pflPitch, pflYaw);
}

// Residual e_i (what missed the anchor) and recoil r_i (what the engine added
// over the mouse since the first shot). Strafing, crouching and target motion
// move the expected aim, so they land in neither.
inline void RP_Decompose(const RpShot_t* pShots, int nShots, const RpAnchor_t& anchor,
	float (*pResidual)[2], float (*pRecoil)[2])
{
	if (nShots <= 0)
		return;
	const RpShot_t& first = pShots[0];

	float flExp0[2];
	RP_ExpectedAim(first, first, anchor, &flExp0[0], &flExp0[1]);
	// The anchor is traced along shot 0, so its expected aim matches shot 0 up to
	// trace precision; remove that offset so shot 0 is exactly the reference.
	const float flBias[2] = { RP_AngleDiff(first.m_flAim[0], flExp0[0]), RP_AngleDiff(first.m_flAim[1], flExp0[1]) };
	const float flBase[2] = { RP_AngleDiff(first.m_flAim[0], first.m_flCmd[0]), RP_AngleDiff(first.m_flAim[1], first.m_flCmd[1]) };

	for (int i = 0; i < nShots; i++)
	{
		const RpShot_t& s = pShots[i];
		float flExp[2];
		RP_ExpectedAim(s, first, anchor, &flExp[0], &flExp[1]);
		for (int a = 0; a < 2; a++)
		{
			pResidual[i][a] = RP_AngleDiff(s.m_flAim[a], flExp[a]) - flBias[a];
			pRecoil[i][a] = RP_AngleDiff(s.m_flAim[a], s.m_flCmd[a]) - flBase[a];
		}
	}
}

inline float RP_Clamp01(const float f)
{
	return f < 0.0f ? 0.0f : (f > 1.0f ? 1.0f : f);
}

inline void RP_Evaluate(const RpShot_t* pShots, int nShots, const RpAnchor_t& anchor, float flHitRadius,
	RpStats_t* pOut)
{
	RpStats_t& st = *pOut;
	st = RpStats_t{};
	if (!pShots || nShots <= 0)
		return;
	if (nShots > RP_MAX_SHOTS)
		nShots = RP_MAX_SHOTS;

	float e[RP_MAX_SHOTS][2];
	float r[RP_MAX_SHOTS][2];
	RP_Decompose(pShots, nShots, anchor, e, r);

	if (anchor.m_bValid)
	{
		float pt[3];
		RP_AnchorPoint(pShots[0], anchor, pt);
		const float d[3] = { pt[0] - pShots[0].m_flOrigin[0], pt[1] - pShots[0].m_flOrigin[1], pt[2] - pShots[0].m_flOrigin[2] };
		st.m_flDistance = sqrtf(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
	}
	const float flDist = st.m_flDistance > 1.0f ? st.m_flDistance : RP_FAR_DISTANCE;
	const float flCone = atanf(flHitRadius / flDist) * (180.0f / 3.14159265f);

	float flRec[2] = { 0.0f, 0.0f };
	int nOn = 0;
	for (int i = 1; i < nShots; i++)
	{
		for (int a = 0; a < 2; a++)
			flRec[a] += fabsf(r[i][a]);
		const float flE = sqrtf(e[i][0] * e[i][0] + e[i][1] * e[i][1]);
		if (flE <= flCone)
			nOn++;
	}

	st.m_nShots = nShots - 1;
	st.m_flRecoilPitch = flRec[0];
	st.m_flRecoilYaw = flRec[1];
	if (st.m_nShots < RP_MIN_SCORED_SHOTS)
		return;

	// Pull is the least-squares gain of the compensation (recoil minus residual)
	// onto the recoil, so misses unrelated to the kick -- tracking error, hand
	// noise -- do not correlate with it and drop out of the score.
	float flCr[2] = { 0.0f, 0.0f }, flRr[2] = { 0.0f, 0.0f };
	for (int i = 1; i < nShots; i++)
	{
		for (int a = 0; a < 2; a++)
		{
			flCr[a] += (r[i][a] - e[i][a]) * r[i][a];
			flRr[a] += r[i][a] * r[i][a];
		}
	}
	float* const pControl[2] = { &st.m_flControlPitch, &st.m_flControlYaw };
	float* const pPull[2] = { &st.m_flPullPitch, &st.m_flPullYaw };
	float* const pBias[2] = { &st.m_flBiasPitch, &st.m_flBiasYaw };
	float flCrAll = 0.0f, flRrAll = 0.0f;
	for (int a = 0; a < 2; a++)
	{
		if (flRec[a] < RP_MIN_AXIS_TRAVEL || flRr[a] <= 0.0f)
		{
			*pControl[a] = -1.0f;
			*pPull[a] = -1.0f;
			continue;
		}
		*pPull[a] = flCr[a] / flRr[a];
		*pControl[a] = RP_Clamp01(1.0f - fabsf(1.0f - *pPull[a]));
		*pBias[a] = 1.0f - *pPull[a];
		st.m_flCross[a] = flCr[a];
		st.m_flRecoilSq[a] = flRr[a];
		flCrAll += flCr[a];
		flRrAll += flRr[a];
	}
	st.m_flControl = flRrAll > 0.0f ? RP_Clamp01(1.0f - fabsf(1.0f - flCrAll / flRrAll)) : -1.0f;
	st.m_flOnTarget = static_cast<float>(nOn) / static_cast<float>(st.m_nShots);

	// Jitter: RMS of the residual around its least-squares line, per axis.
	float flJit = 0.0f;
	for (int a = 0; a < 2; a++)
	{
		float sx = 0, sy = 0, sxx = 0, sxy = 0;
		const float n = static_cast<float>(st.m_nShots);
		for (int i = 1; i < nShots; i++)
		{
			const float x = static_cast<float>(i);
			sx += x; sy += e[i][a]; sxx += x * x; sxy += x * e[i][a];
		}
		const float den = n * sxx - sx * sx;
		const float b = den != 0.0f ? (n * sxy - sx * sy) / den : 0.0f;
		const float c = (sy - b * sx) / n;
		for (int i = 1; i < nShots; i++)
		{
			const float d = e[i][a] - (b * static_cast<float>(i) + c);
			flJit += d * d;
		}
	}
	st.m_flJitter = sqrtf(flJit / static_cast<float>(st.m_nShots));

	// Lag: the shift k that best lines the mouse-plus-tracking up against the
	// recoil k shots earlier. Reported only when it clearly beats no shift.
	float flBestErr = 0.0f;
	for (int k = 0; k <= RP_MAX_LAG_SHOTS; k++)
	{
		float flSum = 0.0f;
		int nUsed = 0;
		for (int i = 1 + k; i < nShots; i++)
		{
			for (int a = 0; a < 2; a++)
			{
				const float comp = e[i][a] - r[i][a];   // mouse minus tracking demand
				flSum += fabsf(comp + r[i - k][a]);
			}
			nUsed++;
		}
		if (nUsed < RP_MIN_SCORED_SHOTS)
			break;
		flSum /= static_cast<float>(nUsed);
		if (k == 0)
			flBestErr = flSum;
		else if (flSum < flBestErr * 0.8f)
		{
			flBestErr = flSum;
			st.m_nLagShots = k;
		}
	}
}

#endif // GAME_SHARED_RECOIL_PRACTICE_MATH_H
