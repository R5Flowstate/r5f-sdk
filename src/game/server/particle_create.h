//=============================================================================//
//
// Purpose: a failed info_particle_system create in
//          StartParticleEffectOnEntityWithPos_ReturnEntity raises a script error
//          instead of dereferencing null.
//
//=============================================================================//
#ifndef PARTICLE_CREATE_H
#define PARTICLE_CREATE_H

#include "thirdparty/detours/include/idetour.h"

///////////////////////////////////////////////////////////////////////////////
class VParticleCreateGuard : public IDetour
{
	virtual void GetAdr(void) const;
	virtual void GetFun(void) const;
	virtual void GetVar(void) const { }
	virtual void GetCon(void) const { }
	virtual void Detour(const bool bAttach) const;
};
///////////////////////////////////////////////////////////////////////////////

#endif // PARTICLE_CREATE_H
