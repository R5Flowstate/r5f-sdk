//=============================================================================//
//
// Purpose: pose S30-sourced sequences with the S30 codec on the dedi. The
//          dedi paks hold v7 re-encodes of the S30 sequences; their original
//          S30 animation sections ship in platform/anim_s30.bin, keyed by
//          aseq guid, and the per-anim CalcAnimation decodes from those so
//          dedi bone poses match the S30 client's.
//
//=============================================================================//
#ifndef DATACACHE_ANIM_S30_STORE_H
#define DATACACHE_ANIM_S30_STORE_H

#include "thirdparty/detours/include/idetour.h"

// While set (>= 0), CalcAnimation of nSequence on this thread evaluates at this cycle
// instead. Other sequences (autolayers) keep the cycle bone setup derived for them.
void AnimS30_SetCycleOverride(float flCycle, int nSequence = -1);

class VAnimS30Decode : public IDetour
{
	virtual void GetAdr(void) const;
	virtual void GetFun(void) const;
	virtual void GetVar(void) const { }
	virtual void GetCon(void) const { }
	virtual void Detour(const bool bAttach) const;
};

#endif // DATACACHE_ANIM_S30_STORE_H
