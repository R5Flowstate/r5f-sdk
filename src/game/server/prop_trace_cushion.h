#ifndef PROP_TRACE_CUSHION_H
#define PROP_TRACE_CUSHION_H

#include "thirdparty/detours/include/idetour.h"

//=============================================================================//
//
// Purpose: one contact cushion, not two, on traces against prop collision.
//
//=============================================================================//
class VPropTraceCushion : public IDetour
{
	virtual void GetAdr(void) const { }
	virtual void GetFun(void) const;
	virtual void GetVar(void) const { }
	virtual void GetCon(void) const { }
	virtual void Detour(const bool bAttach) const;
};

#endif // PROP_TRACE_CUSHION_H
