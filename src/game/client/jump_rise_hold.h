//=============================================================================//
//
// Purpose: client prediction twin of the jump rise hold
// (game/shared/jump_rise_hold.h); dedi half lives in game/server/armored_leap.cpp.
//
//=============================================================================//
#ifndef JUMP_RISE_HOLD_CLIENT_H
#define JUMP_RISE_HOLD_CLIENT_H

#include "thirdparty/detours/include/idetour.h"

///////////////////////////////////////////////////////////////////////////////
class VJumpRiseHoldClient : public IDetour
{
	virtual void GetAdr(void) const;
	virtual void GetFun(void) const;
	virtual void GetVar(void) const { }
	virtual void GetCon(void) const { }
	virtual void Detour(const bool bAttach) const;
};
///////////////////////////////////////////////////////////////////////////////

#endif // JUMP_RISE_HOLD_CLIENT_H
