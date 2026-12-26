//=============================================================================//
//
// Purpose: dedi half of the jump rise hold (game/shared/jump_rise_hold.h).
//
//=============================================================================//
#include "core/stdafx.h"

#include "tier1/cvar.h"
#include "game/server/gameinterface.h"
#include "game/shared/jump_rise_hold.h"
#include "jump_rise_hold.h"

static const JumpRiseHoldLayout_t s_layout =
{
	0x3C4,  // m_hGroundEntity
	0x6230, // m_bHasJumpedSinceTouchedGround
	0x6218, // m_flTimeLastJumped
	0x662C, // up direction
	0x130,  // CMoveData velocity
};

static ConVar sv_jump_rise_hold("sv_jump_rise_hold", "0.1", FCVAR_RELEASE | FCVAR_REPLICATED,
	"Seconds after a jump during which a rising player cannot be re-grounded. 0 = retail (frame-rate dependent slidehop sticking).",
	true, 0.f, true, 0.5f);

static ConVar bridge_jump_rise_hold_diag("bridge_jump_rise_hold_diag", "0", FCVAR_DEVELOPMENTONLY,
	"[JUMP-RISE] log each hold on the dedi.");

bool JumpRiseHold_ShouldHold(void* ctx)
{
	const float flNow = gpGlobals ? gpGlobals->curTime : 0.0f;
	if (!JumpRiseHold_Decide(reinterpret_cast<uintptr_t>(ctx), s_layout, flNow, sv_jump_rise_hold.GetFloat()))
		return false;

	if (bridge_jump_rise_hold_diag.GetBool())
		Msg(eDLL_T::SERVER, "[JUMP-RISE] t=%.4f hold\n", flNow);
	return true;
}
