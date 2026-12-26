//=============================================================================//
//
// Purpose: an undriven zipline rope steps at the 20 Hz think cadence.
//
//=============================================================================//
#ifndef ZIPLINE_ROPE_CADENCE_H
#define ZIPLINE_ROPE_CADENCE_H

#include "thirdparty/detours/include/idetour.h"

///////////////////////////////////////////////////////////////////////////////
class VZiplineRopeCadence : public IDetour
{
	virtual void GetAdr(void) const;
	virtual void GetFun(void) const;
	virtual void GetVar(void) const { }
	virtual void GetCon(void) const { }
	virtual void Detour(const bool bAttach) const;
};
///////////////////////////////////////////////////////////////////////////////

#endif // ZIPLINE_ROPE_CADENCE_H
