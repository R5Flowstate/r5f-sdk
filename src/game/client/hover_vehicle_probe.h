//=============================================================================//
//
// Purpose: Client [HOVER-PRED] probe. See hover_vehicle_probe.cpp.
//
//=============================================================================//
#ifndef HOVER_VEHICLE_PROBE_H
#define HOVER_VEHICLE_PROBE_H

#include "thirdparty/detours/include/idetour.h"

///////////////////////////////////////////////////////////////////////////////
class VHoverVehicleProbe : public IDetour
{
	virtual void GetAdr(void) const;
	virtual void GetFun(void) const;
	virtual void GetVar(void) const { }
	virtual void GetCon(void) const { }
	virtual void Detour(const bool bAttach) const;
};
///////////////////////////////////////////////////////////////////////////////

#endif // HOVER_VEHICLE_PROBE_H
