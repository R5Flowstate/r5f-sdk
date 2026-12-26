//=============================================================================//
//
// Purpose: slide physics settings the dedicated server's movement code never
// read: slideGravityScale with the uphill/downhill multipliers on the slide
// slope push in StartGravity, and slideAccelForwardFrac / slideAccelSideFrac on
// the sliding Accelerate. Both are injected at the exact client term so the
// server integrates the same floats.
//
//=============================================================================//
#ifndef SLIDE_PHYSICS_H
#define SLIDE_PHYSICS_H

#include "thirdparty/detours/include/idetour.h"

class CPlayer;

void SlidePhysics_PreRunCommand(CPlayer* pPlayer);
void SlidePhysics_LevelShutdown(void);

///////////////////////////////////////////////////////////////////////////////
class VSlidePhysics : public IDetour
{
	virtual void GetAdr(void) const;
	virtual void GetFun(void) const { }
	virtual void GetVar(void) const;
	virtual void GetCon(void) const { }
	virtual void Detour(const bool bAttach) const;
};
///////////////////////////////////////////////////////////////////////////////

#endif // SLIDE_PHYSICS_H
