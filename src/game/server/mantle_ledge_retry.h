//=============================================================================//
//
// Purpose: the mantle ledge check retries its floor trace closer to the player
// when the first one lands on a surface too steep to stand on, as the client does.
//
//=============================================================================//
#ifndef MANTLE_LEDGE_RETRY_H
#define MANTLE_LEDGE_RETRY_H

#include "thirdparty/detours/include/idetour.h"

///////////////////////////////////////////////////////////////////////////////
class VMantleLedgeRetry : public IDetour
{
	virtual void GetAdr(void) const;
	virtual void GetFun(void) const;
	virtual void GetVar(void) const { }
	virtual void GetCon(void) const { }
	virtual void Detour(const bool bAttach) const;
};
///////////////////////////////////////////////////////////////////////////////

#endif // MANTLE_LEDGE_RETRY_H
