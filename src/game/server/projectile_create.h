//=============================================================================//
//
// Purpose: script grenade/missile fire returns null instead of creating into a
//          full edict table.
//
//=============================================================================//
#ifndef PROJECTILE_CREATE_H
#define PROJECTILE_CREATE_H

#include "thirdparty/detours/include/idetour.h"

///////////////////////////////////////////////////////////////////////////////
class VProjectileCreate : public IDetour
{
	virtual void GetAdr(void) const;
	virtual void GetFun(void) const;
	virtual void GetVar(void) const { }
	virtual void GetCon(void) const { }
	virtual void Detour(const bool bAttach) const;
};
///////////////////////////////////////////////////////////////////////////////

#endif // PROJECTILE_CREATE_H
