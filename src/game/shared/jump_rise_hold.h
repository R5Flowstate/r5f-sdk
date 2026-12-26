//=============================================================================//
//
// Purpose: keeps a just-jumped, still-rising player airborne through
// CategorizePosition on both engines. A slidehop jump inside the anti-multi-jump
// window launches at 150 u/s; the airborne ground test runs once upward speed
// falls to 140, which takes 1/75 s and only 1.93 u of rise, inside the 2 u
// ground trace. Whether a frame lands in that gap depends on the frame rate, so
// the player re-grounded at 70-75, 143-150, 215-225 fps and so on.
//
//=============================================================================//
#ifndef SHARED_JUMP_RISE_HOLD_H
#define SHARED_JUMP_RISE_HOLD_H

#include <stdint.h>
#include <stddef.h>

struct JumpRiseHoldLayout_t
{
	ptrdiff_t plrGroundEntity;   // handle, -1 when airborne
	ptrdiff_t plrHasJumped;      // m_bHasJumpedSinceTouchedGround
	ptrdiff_t plrTimeLastJumped;
	ptrdiff_t plrUpDirection;
	ptrdiff_t mvVelocity;
};

static constexpr ptrdiff_t JUMPRISE_CTX_OFF_PLAYER   = 0x8;
static constexpr ptrdiff_t JUMPRISE_CTX_OFF_MOVEDATA = 0x10;

inline bool JumpRiseHold_Decide(const uintptr_t ctx, const JumpRiseHoldLayout_t& L,
	const float flNow, const float flWindow)
{
	if (!ctx || !(flWindow > 0.0f))
		return false;

	const uint8_t* const player = *reinterpret_cast<const uint8_t* const*>(ctx + JUMPRISE_CTX_OFF_PLAYER);
	const uint8_t* const mv = *reinterpret_cast<const uint8_t* const*>(ctx + JUMPRISE_CTX_OFF_MOVEDATA);
	if (!player || !mv)
		return false;

	if (*reinterpret_cast<const int32_t*>(player + L.plrGroundEntity) != -1 || !player[L.plrHasJumped])
		return false;

	const float flSinceJump = flNow - *reinterpret_cast<const float*>(player + L.plrTimeLastJumped);
	if (!(flSinceJump >= 0.0f && flSinceJump <= flWindow))
		return false;

	const float* const up = reinterpret_cast<const float*>(player + L.plrUpDirection);
	const float* const vel = reinterpret_cast<const float*>(mv + L.mvVelocity);
	return up[0] * vel[0] + up[1] * vel[1] + up[2] * vel[2] > 0.0f;
}

#endif // SHARED_JUMP_RISE_HOLD_H
