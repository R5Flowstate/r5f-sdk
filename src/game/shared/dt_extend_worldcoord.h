//=============================================================================//
//
// Purpose: re-encode world-coordinate SendProps for the raised world range
// before every SendTable flatten.
//
//=============================================================================//
#ifndef DT_EXTEND_WORLDCOORD_H
#define DT_EXTEND_WORLDCOORD_H

#include "thirdparty/detours/include/idetour.h"

class VWorldCoordProps : public IDetour
{
	virtual void GetAdr(void) const;
	virtual void GetFun(void) const { }
	virtual void GetVar(void) const { }
	virtual void GetCon(void) const { }
	virtual void Detour(const bool bAttach) const;
};

#endif // DT_EXTEND_WORLDCOORD_H
