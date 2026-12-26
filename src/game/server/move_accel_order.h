//=============================================================================//
//
// Purpose: ground-move order for the S30 client: friction before the
// acceleration lookup, so both sides pick the same acceleration.
//
//=============================================================================//
#ifndef MOVE_ACCEL_ORDER_H
#define MOVE_ACCEL_ORDER_H

#include "thirdparty/detours/include/idetour.h"

///////////////////////////////////////////////////////////////////////////////
class VMoveAccelOrder : public IDetour
{
	virtual void GetAdr(void) const;
	virtual void GetFun(void) const;
	virtual void GetVar(void) const { }
	virtual void GetCon(void) const { }
	virtual void Detour(const bool bAttach) const;
};
///////////////////////////////////////////////////////////////////////////////

#endif // MOVE_ACCEL_ORDER_H
