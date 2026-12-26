//=============================================================================//
//
// Purpose: persistence for item flavors added by mods. Each mod flavor gets the
// same pdef entries a stock flavor of its root has, cloned from that flavor
// with the id swapped; the extended pdef is blessed only through the stock one.
//
//=============================================================================//
#ifndef PERSISTENCE_MOD_FLAVORS_H
#define PERSISTENCE_MOD_FLAVORS_H

#include "thirdparty/detours/include/idetour.h"

class VPersistenceModFlavors : public IDetour
{
	virtual void GetAdr(void) const;
	virtual void GetFun(void) const;
	virtual void GetVar(void) const { }
	virtual void GetCon(void) const { }
	virtual void Detour(const bool bAttach) const;
};

#endif // PERSISTENCE_MOD_FLAVORS_H
