//=============================================================================//
//
// Purpose: server grapple viewmodel-anim probe. Logs whether the grapple fire
// and the detach reselect start the first-person proxy's grapple sequence,
// and which gate term stopped them when they do not.
//
//=============================================================================//
#ifndef GRAPPLE_ANIM_PROBE_H
#define GRAPPLE_ANIM_PROBE_H

#include "thirdparty/detours/include/idetour.h"

// Grapple fire: (player, direction). Starts the proxy's grapple start/idle sequence.
inline char (*CPlayer__GrappleFire)(void* pPlayer, float* pDir) = nullptr;

// Grapple detach: resets the attach state, then replays or stops the proxy anim.
inline void (*CPlayer__GrappleDetach)(void* pPlayer, float* pVec, char bFlag) = nullptr;

///////////////////////////////////////////////////////////////////////////////
class VGrappleAnimProbe : public IDetour
{
	virtual void GetAdr(void) const
	{
		LogFunAdr("CPlayer::GrappleFire", CPlayer__GrappleFire);
		LogFunAdr("CPlayer::GrappleDetach", CPlayer__GrappleDetach);
	}
	virtual void GetFun(void) const;
	virtual void GetVar(void) const { }
	virtual void GetCon(void) const { }
	virtual void Detour(const bool bAttach) const;
};
///////////////////////////////////////////////////////////////////////////////

#endif // GRAPPLE_ANIM_PROBE_H
