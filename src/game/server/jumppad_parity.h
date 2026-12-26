//=============================================================================//
//
// Purpose: Jump-pad parity on the dedi -- per-command touch, launch gates, and
// the launch state the pad scripts set, on the command the client predicts it.
//
//=============================================================================//
#ifndef JUMPPAD_PARITY_H
#define JUMPPAD_PARITY_H

#include "thirdparty/detours/include/idetour.h"

// JumpPad launch pass -- ctx+8 is the CPlayer, ctx+16 the CMoveData.
inline int64_t (*JumpPad__ApplyLaunchPass)(void* pCtx) = nullptr;

// Start and end of CGameMovement::PlayerMove for one command; the PlayerMove hook's owner calls both.
void JumpPad_OnPlayerMoveBegin(void* pCtx);
void JumpPad_OnPlayerMoveEnd(void* pCtx);

// A jump pad or gravity cannon launched the player on this command.
void JumpPad_OnLauncherLaunched(void* pPlayer);

// Every DispatchSpawn; a trigger-cylinder spawn makes the pad registry rescan the entity list.
void JumpPad_OnEntitySpawned(void* pEnt);
// Edicts of the triggers the mover's collision overlaps where it stands, at most nMax.
// -1 when the engine's touch enumeration is unresolved or the mover has no edict.
int JumpPad_OverlappedTriggers(void* pMover, uint16_t* pOut, int nMax);
bool JumpPad_IsHeavyCylinder(const void* pEnt);

///////////////////////////////////////////////////////////////////////////////
class VJumpPadParity : public IDetour
{
	virtual void GetAdr(void) const
	{
		LogFunAdr("JumpPad::ApplyLaunchPass", JumpPad__ApplyLaunchPass);
	}
	virtual void GetFun(void) const;
	virtual void GetVar(void) const { }
	virtual void GetCon(void) const { }
	virtual void Detour(const bool bAttach) const;
};
///////////////////////////////////////////////////////////////////////////////

#endif // JUMPPAD_PARITY_H
