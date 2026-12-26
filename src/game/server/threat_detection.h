//=============================================================================//
//
// Purpose: threat detection listener pass on the engine job workers.
//
// Once a tick the engine gathers every threatening entity, then walks each
// listener (a player's threat indicator state) against all of them with a
// line-of-sight trace per candidate: listeners x threats, on one job worker
// while the frame thread waits for it. Each listener only writes its own
// record, so sv_parallel_threats 1 runs the listeners across the job pool.
//
//=============================================================================//
#ifndef THREAT_DETECTION_H
#define THREAT_DETECTION_H

#include "thirdparty/detours/include/idetour.h"

///////////////////////////////////////////////////////////////////////////////
class VThreatDetection : public IDetour
{
	virtual void GetAdr(void) const;
	virtual void GetFun(void) const;
	virtual void GetVar(void) const { }
	virtual void GetCon(void) const { }
	virtual void Detour(const bool bAttach) const;
};
///////////////////////////////////////////////////////////////////////////////

#endif // THREAT_DETECTION_H
