//=============================================================================//
//
// Purpose: script ViewPunch on a player as predicted server events, the way
// the S30 client expects a server punch (PredSVEvent raw angle / raw angle
// velocity), applied on both sides at the usercmd whose ack passes it.
//
//=============================================================================//
#ifndef PRED_SERVER_EVENTS_H
#define PRED_SERVER_EVENTS_H

#include "thirdparty/detours/include/idetour.h"

///////////////////////////////////////////////////////////////////////////////
class VPredServerEvents : public IDetour
{
	virtual void GetAdr(void) const;
	virtual void GetFun(void) const;
	virtual void GetVar(void) const { }
	virtual void GetCon(void) const { }
	virtual void Detour(const bool bAttach) const;
};
///////////////////////////////////////////////////////////////////////////////

#endif // PRED_SERVER_EVENTS_H
