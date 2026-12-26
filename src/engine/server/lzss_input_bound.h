//=============================================================================//
//
// Purpose: Publish the exact byte length of every compressed block that a bit
// reader copies out of the wire, so the LZSS detour bounds the decoder's source
// reads to what actually arrived instead of estimating.
//
//=============================================================================//
#ifndef ENGINE_SERVER_LZSS_INPUT_BOUND_H
#define ENGINE_SERVER_LZSS_INPUT_BOUND_H

#include "thirdparty/detours/include/idetour.h"

class VLZSSInputBound : public IDetour
{
	virtual void GetAdr(void) const;
	virtual void GetFun(void) const;
	virtual void GetVar(void) const { }
	virtual void GetCon(void) const { }
	virtual void Detour(const bool bAttach) const;
};

#endif // ENGINE_SERVER_LZSS_INPUT_BOUND_H
