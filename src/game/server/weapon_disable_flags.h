//=============================================================================//
//
// Purpose: compute the player's weapon disable mask the way the S30 client
// does. See weapon_disable_flags.cpp.
//
//=============================================================================//
#ifndef WEAPON_DISABLE_FLAGS_H
#define WEAPON_DISABLE_FLAGS_H

#include "thirdparty/detours/include/idetour.h"

///////////////////////////////////////////////////////////////////////////////
class VWeaponDisableFlags : public IDetour
{
	virtual void GetAdr(void) const;
	virtual void GetFun(void) const;
	virtual void GetVar(void) const { }
	virtual void GetCon(void) const { }
	virtual void Detour(const bool bAttach) const;
};
///////////////////////////////////////////////////////////////////////////////

#endif // WEAPON_DISABLE_FLAGS_H
