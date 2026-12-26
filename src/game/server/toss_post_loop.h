//=============================================================================//
//
// Purpose: toss weapons with toss_has_post_loop. On the toss release event the
// weapon enters a post-toss loop state and replays ACT_VM_POST_TOSS_LOOP until
// script switches weapons, instead of ending the toss and lowering.
//
//=============================================================================//
#ifndef TOSS_POST_LOOP_H
#define TOSS_POST_LOOP_H

#include "thirdparty/detours/include/idetour.h"
#include "game/shared/weapstate_s3_to_s21.h"

constexpr int TOSS_POST_LOOP_STATE = WEAPSTATE_S3_POST_TOSS_LOOP;

// After the native AE_WPN_TOSS_RELEASE handler ran.
void TossPostLoop_OnTossRelease(void* pWeapon);

///////////////////////////////////////////////////////////////////////////////
class VTossPostLoop : public IDetour
{
	virtual void GetAdr(void) const;
	virtual void GetFun(void) const;
	virtual void GetVar(void) const { }
	virtual void GetCon(void) const { }
	virtual void Detour(const bool bAttach) const;
};
///////////////////////////////////////////////////////////////////////////////

#endif // TOSS_POST_LOOP_H
