//=============================================================================//
//
// Purpose: give the dedi's shared movement code the S30 client's defaults for
// the dev-only convars that gate it. See movement_gate_parity.cpp.
//
//=============================================================================//
#ifndef MOVEMENT_GATE_PARITY_H
#define MOVEMENT_GATE_PARITY_H

#include "thirdparty/detours/include/idetour.h"

///////////////////////////////////////////////////////////////////////////////
class VMovementGateParity : public IDetour
{
	virtual void GetAdr(void) const;
	virtual void GetFun(void) const;
	virtual void GetVar(void) const { }
	virtual void GetCon(void) const { }
	virtual void Detour(const bool bAttach) const;
};
///////////////////////////////////////////////////////////////////////////////

#endif // MOVEMENT_GATE_PARITY_H
