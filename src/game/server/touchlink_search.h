//=============================================================================//
//
// Purpose: touch-link lookup resumes where the entity's last lookup ended.
//
//=============================================================================//
#ifndef TOUCHLINK_SEARCH_H
#define TOUCHLINK_SEARCH_H

#include "thirdparty/detours/include/idetour.h"

///////////////////////////////////////////////////////////////////////////////
class VTouchLinkSearch : public IDetour
{
	virtual void GetAdr(void) const;
	virtual void GetFun(void) const;
	virtual void GetVar(void) const;
	virtual void GetCon(void) const { }
	virtual void Detour(const bool bAttach) const;
};
///////////////////////////////////////////////////////////////////////////////

#endif // TOUCHLINK_SEARCH_H
