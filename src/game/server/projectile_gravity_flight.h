//=============================================================================//
//
// Purpose: staged projectile flight (projectile_gravity_scale_2/_final,
//          projectile_air_friction*) on the dedi physics-toss move.
//
//=============================================================================//
#ifndef PROJECTILE_GRAVITY_FLIGHT_H
#define PROJECTILE_GRAVITY_FLIGHT_H

#include "thirdparty/detours/include/idetour.h"

///////////////////////////////////////////////////////////////////////////////
class VProjectileGravityFlight : public IDetour
{
	virtual void GetAdr(void) const;
	virtual void GetFun(void) const;
	virtual void GetVar(void) const { }
	virtual void GetCon(void) const { }
	virtual void Detour(const bool bAttach) const;
};
///////////////////////////////////////////////////////////////////////////////

#endif // PROJECTILE_GRAVITY_FLIGHT_H
