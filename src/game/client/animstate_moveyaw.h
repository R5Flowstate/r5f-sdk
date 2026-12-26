//=============================================================================//
//
// Purpose: keep the animstate's velocity move_yaw off parented riders.
//
//=============================================================================//
#ifndef ANIMSTATE_MOVEYAW_CLIENT_H
#define ANIMSTATE_MOVEYAW_CLIENT_H

#include "thirdparty/detours/include/idetour.h"

///////////////////////////////////////////////////////////////////////////////
class VAnimStateMoveYaw : public IDetour
{
	virtual void GetAdr(void) const;
	virtual void GetFun(void) const;
	virtual void GetVar(void) const { }
	virtual void GetCon(void) const { }
	virtual void Detour(const bool bAttach) const;
};
///////////////////////////////////////////////////////////////////////////////

#endif // ANIMSTATE_MOVEYAW_CLIENT_H
