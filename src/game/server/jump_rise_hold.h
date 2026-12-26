//=============================================================================//
//
// Purpose: dedi half of the jump rise hold (game/shared/jump_rise_hold.h);
// the client twin is game/client/jump_rise_hold.cpp.
//
//=============================================================================//
#ifndef JUMP_RISE_HOLD_H
#define JUMP_RISE_HOLD_H

// Sampled from VArmoredLeap's CategorizePosition hook. That class owns the only attach.
bool JumpRiseHold_ShouldHold(void* ctx);

#endif // JUMP_RISE_HOLD_H
