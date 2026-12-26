//=============================================================================//
//
// Purpose: sv_entity_census -- edict usage and the classes holding the slots.
//
//=============================================================================//
#ifndef ENTITY_CENSUS_H
#define ENTITY_CENSUS_H

#include "thirdparty/detours/include/idetour.h"

void EntityCensus_LogClasses(const int nTop);

///////////////////////////////////////////////////////////////////////////////
class VEntityCensus : public IDetour
{
	virtual void GetAdr(void) const { }
	virtual void GetFun(void) const { }
	virtual void GetVar(void) const { }
	virtual void GetCon(void) const;
	virtual void Detour(const bool bAttach) const { }
};
///////////////////////////////////////////////////////////////////////////////

#endif // ENTITY_CENSUS_H
