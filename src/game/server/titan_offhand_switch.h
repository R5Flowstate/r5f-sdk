//=============================================================================//
//
// Purpose: let a titan switch to its offhand weapons. See
// titan_offhand_switch.cpp.
//
//=============================================================================//
#ifndef TITAN_OFFHAND_SWITCH_H
#define TITAN_OFFHAND_SWITCH_H

#include "thirdparty/detours/include/idetour.h"

///////////////////////////////////////////////////////////////////////////////
class VTitanOffhandSwitch : public IDetour
{
	virtual void GetAdr(void) const;
	virtual void GetFun(void) const;
	virtual void GetVar(void) const { }
	virtual void GetCon(void) const { }
	virtual void Detour(const bool bAttach) const;
};
///////////////////////////////////////////////////////////////////////////////

#endif // TITAN_OFFHAND_SWITCH_H
