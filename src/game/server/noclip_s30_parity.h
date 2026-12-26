//=============================================================================//
//
// Purpose: S30 noclip move parity on the S3 dedi (bit-identical FullNoClipMove).
//
//=============================================================================//
#ifndef NOCLIP_S30_PARITY_H
#define NOCLIP_S30_PARITY_H

#include "thirdparty/detours/include/idetour.h"

class VNoclipS30Parity : public IDetour
{
	virtual void GetAdr(void) const { }
	virtual void GetFun(void) const;
	virtual void GetVar(void) const { }
	virtual void GetCon(void) const { }
	virtual void Detour(const bool bAttach) const;
};

#endif // NOCLIP_S30_PARITY_H
