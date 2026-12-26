//=============================================================================//
//
// Purpose: SearchForNewTouchingEntity tests only its own trigger.
//
//=============================================================================//
#ifndef TRIGGER_SEARCH_H
#define TRIGGER_SEARCH_H

#include "thirdparty/detours/include/idetour.h"

///////////////////////////////////////////////////////////////////////////////
class VTriggerSearch : public IDetour
{
	virtual void GetAdr(void) const;
	virtual void GetFun(void) const;
	virtual void GetVar(void) const;
	virtual void GetCon(void) const { }
	virtual void Detour(const bool bAttach) const;
};
///////////////////////////////////////////////////////////////////////////////

#endif // TRIGGER_SEARCH_H
