//=============================================================================//
//
// Purpose: parallel animation pass of the player post pass.
//
// The human player loop finishes every player with a post pass: own counters,
// frame advance, anim state update, then touch triggers, team transmit and
// the bone job. sv_parallel_postthink 1 runs the frame advance and anim state
// update of every player on the engine job workers ahead of the loop's post
// pass; the loop then runs each player's post pass with that block skipped.
// What the block reaches outside its own player takes the parallel-movement
// world lock.
//
//=============================================================================//
#ifndef PARALLEL_POSTTHINK_H
#define PARALLEL_POSTTHINK_H

#include "thirdparty/detours/include/idetour.h"

// The anim state update ran ahead for this animstate's player and its call in
// the post body is skipped. pReturn is the update's return address.
bool ParallelPostThink_SkipAnimState(const void* pAnimState, const void* pReturn);

// End of the think pass: [PT-DIGEST] line when sv_parallel_postthink_digest is on.
void ParallelPostThink_Digest(void);

// The human player loop returned: builds player bone caches when sv_parallel_bone_prefill is on.
void ParallelPostThink_AfterPlayerLoop(float flCurTime);

// End of the game frame: prefilled bone builds nobody used this tick are put back,
// and the prefill check runs when sv_parallel_bone_prefill_verify is on.
void ParallelPostThink_AfterGameFrame(void);

///////////////////////////////////////////////////////////////////////////////
class VParallelPostThink : public IDetour
{
	virtual void GetAdr(void) const;
	virtual void GetFun(void) const;
	virtual void GetVar(void) const;
	virtual void GetCon(void) const { }
	virtual void Detour(const bool bAttach) const;
};
///////////////////////////////////////////////////////////////////////////////

#endif // PARALLEL_POSTTHINK_H
