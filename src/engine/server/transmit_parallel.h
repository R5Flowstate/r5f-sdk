//=============================================================================//
//
// Purpose: snapshot transmit pass on the engine job workers.
//
// Once per snapshot the server tests every edict for which clients may see it
// (a 16-byte client mask per edict), then folds child masks into their parents.
// Each edict test writes only its own mask and its own cached team mask, so
// sv_parallel_transmit 1 splits the edicts over the job pool; an edict whose
// test runs entity code stays on the frame thread.
//
//=============================================================================//
#ifndef TRANSMIT_PARALLEL_H
#define TRANSMIT_PARALLEL_H

#include "thirdparty/detours/include/idetour.h"

///////////////////////////////////////////////////////////////////////////////
class VTransmitPass : public IDetour
{
	virtual void GetAdr(void) const;
	virtual void GetFun(void) const;
	virtual void GetVar(void) const { }
	virtual void GetCon(void) const { }
	virtual void Detour(const bool bAttach) const;
};
///////////////////////////////////////////////////////////////////////////////

#endif // TRANSMIT_PARALLEL_H
