//=============================================================================//
//
// Purpose: shot direction parity with the client: the salted spread seed, the
// spread_min_kick floor and the cone clamp.
//
//=============================================================================//
#ifndef BRIDGE_SPREAD_PARITY_H
#define BRIDGE_SPREAD_PARITY_H
#ifdef _WIN32
#pragma once
#endif

#include "thirdparty/detours/include/idetour.h"

///////////////////////////////////////////////////////////////////////////////
class VBridgeSpreadParity : public IDetour
{
	virtual void GetAdr(void) const;
	virtual void GetFun(void) const;
	virtual void GetVar(void) const { }
	virtual void GetCon(void) const { }
	virtual void Detour(const bool bAttach) const;
};
///////////////////////////////////////////////////////////////////////////////

#endif // BRIDGE_SPREAD_PARITY_H
