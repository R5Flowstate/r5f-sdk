//=============================================================================//
//
// Purpose: player trigger touch queries of the post pass, run ahead on the job
// workers.
//
//=============================================================================//
#ifndef TOUCH_PREFILL_H
#define TOUCH_PREFILL_H

#include "thirdparty/detours/include/idetour.h"

// Called once per tick at the first post wrapper of the human loop, with the
// first player index the loop is about to post.
void TouchPrefill_RunAhead(int nFirst, int nTick);

///////////////////////////////////////////////////////////////////////////////
class VTouchPrefill : public IDetour
{
	virtual void GetAdr(void) const;
	virtual void GetFun(void) const;
	virtual void GetVar(void) const;
	virtual void GetCon(void) const { }
	virtual void Detour(const bool bAttach) const;
};
///////////////////////////////////////////////////////////////////////////////

#endif // TOUCH_PREFILL_H
