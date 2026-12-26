//=============================================================================//
//
// Purpose: server half of the airborne dodge rules around CGameMovement::Jump.
//
//=============================================================================//
#ifndef SERVER_DODGE_RULES_H
#define SERVER_DODGE_RULES_H

#include "thirdparty/detours/include/idetour.h"

// The client's m_dodgedInAir: dodged since leaving the ground, not a ground dodge.
bool DodgeRules_HasDodgedInAir(const void* pPlayer);

///////////////////////////////////////////////////////////////////////////////
class VDodgeRules : public IDetour
{
	virtual void GetAdr(void) const;
	virtual void GetFun(void) const;
	virtual void GetVar(void) const { }
	virtual void GetCon(void) const { }
	virtual void Detour(const bool bAttach) const;
};
///////////////////////////////////////////////////////////////////////////////

#endif // SERVER_DODGE_RULES_H
