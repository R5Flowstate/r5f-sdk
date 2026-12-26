//=============================================================================//
//
// Purpose: Keep the script GetEntByIndex lookup on a live entity.
//
//=============================================================================//
#ifndef ENGINE_SERVER_ENT_INDEX_CLAMP_H
#define ENGINE_SERVER_ENT_INDEX_CLAMP_H

#include "thirdparty/detours/include/idetour.h"

class VEntIndexClamp : public IDetour
{
	virtual void GetAdr(void) const;
	virtual void GetFun(void) const;
	virtual void GetVar(void) const { }
	virtual void GetCon(void) const { }
	virtual void Detour(const bool bAttach) const;
};

#endif // ENGINE_SERVER_ENT_INDEX_CLAMP_H
