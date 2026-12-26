//=============================================================================//
//
// Purpose: weapon bodygroup anim events also reach the weapon's viewmodel.
//
//=============================================================================//
#ifndef WEAPON_BODYGROUP_EVENTS_H
#define WEAPON_BODYGROUP_EVENTS_H

#include "thirdparty/detours/include/idetour.h"

///////////////////////////////////////////////////////////////////////////////
class VWeaponBodygroupEvents : public IDetour
{
	virtual void GetAdr(void) const;
	virtual void GetFun(void) const;
	virtual void GetVar(void) const { }
	virtual void GetCon(void) const { }
	virtual void Detour(const bool bAttach) const;
};
///////////////////////////////////////////////////////////////////////////////

#endif // WEAPON_BODYGROUP_EVENTS_H
