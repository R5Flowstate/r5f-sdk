//=============================================================================//
//
// Purpose: append or substitute sequences on a resident animrig's list at
//          virtual-model build time, from platform/rig_extend.txt and the
//          enabled mods' RigExtend files (row format: public/rig_extend_core.h).
//
//=============================================================================//
#ifndef DATACACHE_RIG_EXTEND_H
#define DATACACHE_RIG_EXTEND_H

#include "thirdparty/detours/include/idetour.h"

class VRigExtend : public IDetour
{
	virtual void GetAdr(void) const;
	virtual void GetFun(void) const;
	virtual void GetVar(void) const { }
	virtual void GetCon(void) const { }
	virtual void Detour(const bool bAttach) const;
};

#endif // DATACACHE_RIG_EXTEND_H
