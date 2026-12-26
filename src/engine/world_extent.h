//=============================================================================//
//
// Purpose: run the engine world range at MAX_WORLD_COORD_FLOAT instead of the
// stock +/-65536 (map load gate, origin clamps and checks, collision bounds,
// cell origins, bitcoord width).
//
//=============================================================================//
#ifndef ENGINE_WORLD_EXTENT_H
#define ENGINE_WORLD_EXTENT_H

#include "thirdparty/detours/include/idetour.h"

// True once every engine site was rewritten; the dedi SendProp pass keys off this.
bool WorldExtent_IsRaised(void);
// The live world half-extent: MAX_WORLD_COORD_FLOAT once raised, MAX_COORD_FLOAT otherwise.
float WorldExtent_MaxCoord(void);

class VWorldExtent : public IDetour
{
	virtual void GetAdr(void) const;
	virtual void GetFun(void) const;
	virtual void GetVar(void) const;
	virtual void GetCon(void) const { }
	virtual void Detour(const bool bAttach) const;
};

#endif // ENGINE_WORLD_EXTENT_H
