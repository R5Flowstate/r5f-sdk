//=============================================================================//
//
// Purpose: the engine's touch-link pool grows instead of failing when full.
//
//=============================================================================//
#ifndef TOUCHLINK_POOL_H
#define TOUCHLINK_POOL_H

#include "thirdparty/detours/include/idetour.h"

///////////////////////////////////////////////////////////////////////////////
class VTouchLinkPool : public IDetour
{
	virtual void GetAdr(void) const;
	virtual void GetFun(void) const { }
	virtual void GetVar(void) const;
	virtual void GetCon(void) const { }
	virtual void Detour(const bool bAttach) const;
};
///////////////////////////////////////////////////////////////////////////////

#endif // TOUCHLINK_POOL_H
