//=============================================================================//
//
// Purpose: raise the dedi's precached weapon type cap from 255 to S21's 511.
//
//=============================================================================//
#ifndef WEAPON_TYPE_GROW_H
#define WEAPON_TYPE_GROW_H

#include "thirdparty/detours/include/idetour.h"

class VWeaponTypeGrow : public IDetour
{
	virtual void GetAdr(void) const;
	virtual void GetFun(void) const;
	virtual void GetVar(void) const { }
	virtual void GetCon(void) const { }
	virtual void Detour(const bool bAttach) const;
};

#endif // WEAPON_TYPE_GROW_H
