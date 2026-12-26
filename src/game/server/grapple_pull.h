//=============================================================================//
//
// Purpose: grapple pull skips a hook whose anchor or owner entity is gone.
//
//=============================================================================//
#ifndef GRAPPLE_PULL_H
#define GRAPPLE_PULL_H

#include "thirdparty/detours/include/idetour.h"

///////////////////////////////////////////////////////////////////////////////
class VGrapplePull : public IDetour
{
	virtual void GetAdr(void) const;
	virtual void GetFun(void) const;
	virtual void GetVar(void) const { }
	virtual void GetCon(void) const { }
	virtual void Detour(const bool bAttach) const;
};
///////////////////////////////////////////////////////////////////////////////

#endif // GRAPPLE_PULL_H
