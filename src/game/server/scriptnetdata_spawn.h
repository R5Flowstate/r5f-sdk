//=============================================================================//
//
// Purpose: script net data setup skips an owner whose net data entity was not
// created.
//
//=============================================================================//
#ifndef SCRIPTNETDATA_SPAWN_H
#define SCRIPTNETDATA_SPAWN_H

#include "thirdparty/detours/include/idetour.h"

///////////////////////////////////////////////////////////////////////////////
class VScriptNetDataSpawn : public IDetour
{
	virtual void GetAdr(void) const;
	virtual void GetFun(void) const;
	virtual void GetVar(void) const { }
	virtual void GetCon(void) const { }
	virtual void Detour(const bool bAttach) const;
};
///////////////////////////////////////////////////////////////////////////////

#endif // SCRIPTNETDATA_SPAWN_H
