//=============================================================================//
//
// Purpose: slide super-jump (player_slideSuperJumpEnabled, set by the
// "boosted_slide_jump" mod) for the dedicated server. The client jumps a second
// time after a slide-jump within the settings' activation window and cooldown;
// dedi has no such path, so the server twin accepts that press and sets the
// same vertical velocity.
//
//=============================================================================//
#ifndef SLIDE_SUPER_JUMP_H
#define SLIDE_SUPER_JUMP_H

#include "thirdparty/detours/include/idetour.h"

enum SlideSuperJumpBonus_e
{
	SSJ_BONUS_MAX_CLIMB = 0,      // slideSuperJumpAdditionalMaxClimbHeight, added to climbHeight
	SSJ_BONUS_VERT_CUTOFF = 1,    // slideSuperJumpAdditionalVerticalGainCutoff, added to verticalGainCutoff_wallrun
};

// Bonus height while the player's last jump was a slide super-jump, else 0.
// Called from code caves: no allocation, no logging.
float SlideSuperJump_ClimbBonus(const void* pPlayer, int nKind);

///////////////////////////////////////////////////////////////////////////////
class VSlideSuperJumpBridge : public IDetour
{
	virtual void GetAdr(void) const;
	virtual void GetFun(void) const;
	virtual void GetVar(void) const { }
	virtual void GetCon(void) const { }
	virtual void Detour(const bool bAttach) const;
};
///////////////////////////////////////////////////////////////////////////////

#endif // SLIDE_SUPER_JUMP_H
