//=============================================================================//
//
// Purpose: S3 FullNoClipMove step shared by the S30 client predictor and the
// S3 dedi, so both produce the same float bits for the same inputs.
//
// Expressions and order mirror S3 FullNoClipMove : engine
// AngleVectors, normalize fwd/right, reciprocal wishdir, Accelerate, inline
// friction with the double control max, origin clamp +-65535.
//
//=============================================================================//
#ifndef S30_NOCLIP_STEP_H
#define S30_NOCLIP_STEP_H

#include <cstdint>
#include <math.h>

#pragma float_control(precise, on, push)
#pragma fp_contract(off)

typedef void (*S30AngleVectorsFn_t)(const float* ang, float* fwd, float* right, float* up);

struct S30NoClipState_t
{
	float ang[3];
	float forwardmove;
	float sidemove;
	float upmove;
	float origin[3];
	float velocity[3];
	float frametime;
	float surfaceFriction;
	bool dead;
	bool hovering;
};

// factor/accel are the dedi's PlayerMove case-9 values (sv_noclipspeed family
// x sv_maxspeed 320, sv_noclipaccelerate family); the client pins the same
// constants.
inline void S30NoClip_Step(S30NoClipState_t& s, const float factor, const float accel,
	S30AngleVectorsFn_t pfnAngleVectors)
{
	const float kMaxSpeed = 320.0f;
	const float kFriction = 4.0f;
	const float kEps = 1.0e-6f;

	const float maxSpeed = factor * kMaxSpeed;

	float fwd[3] = { 0.0f, 0.0f, 0.0f };
	float right[3] = { 0.0f, 0.0f, 0.0f };
	float upv[3] = { 0.0f, 0.0f, 0.0f };
	pfnAngleVectors(s.ang, fwd, right, upv);

	const float fwdMove = (factor * s.forwardmove) * kMaxSpeed;
	const float sideMove = (factor * s.sidemove) * kMaxSpeed;
	const float upMove = factor * s.upmove;

	const float fwdLen = sqrtf(((fwd[0] * fwd[0] + fwd[1] * fwd[1]) + fwd[2] * fwd[2]));
	const float invF = 1.0f / fmaxf(fwdLen, kEps);
	const float rightLen = sqrtf(((right[0] * right[0] + right[1] * right[1]) + right[2] * right[2]));
	const float invR = 1.0f / fmaxf(rightLen, kEps);

	float wish[3];
	wish[0] = (right[0] * invR) * sideMove + (fwd[0] * invF) * fwdMove;
	wish[1] = (right[1] * invR) * sideMove + (fwd[1] * invF) * fwdMove;
	wish[2] = ((right[2] * invR) * sideMove + (fwd[2] * invF) * fwdMove) + upMove;

	const float wishSpeedRaw = sqrtf(((wish[0] * wish[0] + wish[1] * wish[1]) + wish[2] * wish[2]));
	const float invWish = 1.0f / fmaxf(wishSpeedRaw, kEps);
	float wishdir[3] = { wish[0] * invWish, wish[1] * invWish, wish[2] * invWish };
	float wishSpeed = wishSpeedRaw;
	if (wishSpeed > maxSpeed)
	{
		const float scale = maxSpeed / wishSpeed;
		wish[0] *= scale;
		wish[1] *= scale;
		wish[2] *= scale;
		wishSpeed = maxSpeed;
	}

	if (accel > 0.0f)
	{
		if (!s.dead && !s.hovering)
		{
			const float velSq = ((s.velocity[0] * s.velocity[0] + s.velocity[1] * s.velocity[1])
				+ s.velocity[2] * s.velocity[2]);
			const float capSq = fmaxf(velSq, wishSpeed * wishSpeed);
			const float add = wishSpeed - (((wishdir[0] * s.velocity[0]) + (wishdir[1] * s.velocity[1]))
				+ (wishdir[2] * s.velocity[2]));
			if (add > 0.0f)
			{
				const float accelSpeed = fminf(add, (accel * s.frametime) * s.surfaceFriction);
				float vx = (wishdir[0] * accelSpeed) + s.velocity[0];
				float vy = (wishdir[1] * accelSpeed) + s.velocity[1];
				float vz = (wishdir[2] * accelSpeed) + s.velocity[2];
				const float newSq = ((vx * vx + vy * vy) + vz * vz);
				if (newSq > capSq)
				{
					const float sc = sqrtf(capSq / newSq);
					vx = sc * vx;
					vy = sc * vy;
					vz = sc * vz;
				}
				s.velocity[0] = vx;
				s.velocity[1] = vy;
				s.velocity[2] = vz;
			}
		}

		const float speed = sqrtf(((s.velocity[0] * s.velocity[0] + s.velocity[1] * s.velocity[1])
			+ s.velocity[2] * s.velocity[2]));
		if (speed < 1.0f)
		{
			s.velocity[0] = 0.0f;
			s.velocity[1] = 0.0f;
			s.velocity[2] = 0.0f;
			return;
		}

		const double dControlA = (double)maxSpeed * 0.25;
		const double dControlB = (double)speed;
		const float control = (float)(dControlA > dControlB ? dControlA : dControlB);
		const float sf = s.surfaceFriction * kFriction;
		const float drop = (sf * control) * s.frametime;
		float remain = speed - drop;
		if (remain < 0.0f)
			remain = 0.0f;
		const float scale = remain / speed;
		s.velocity[0] *= scale;
		s.velocity[1] *= scale;
		s.velocity[2] *= scale;
	}
	else
	{
		s.velocity[0] = wish[0];
		s.velocity[1] = wish[1];
		s.velocity[2] = wish[2];
	}

	for (int i = 0; i < 3; ++i)
	{
		float v = s.frametime * s.velocity[i] + s.origin[i];
		if (v >= -65535.0f)
			v = fminf(65535.0f, v);
		else
			v = -65535.0f;
		s.origin[i] = v;
	}

	if (accel < 0.0f)
	{
		s.velocity[0] = 0.0f;
		s.velocity[1] = 0.0f;
		s.velocity[2] = 0.0f;
	}
}

#pragma float_control(pop)

#endif // S30_NOCLIP_STEP_H
