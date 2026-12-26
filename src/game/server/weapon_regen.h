//=============================================================================//
//
// Purpose: S21/S30 regen keys the dedicated server's regen does not read:
// forced delay, per-clip rate, direct-to-stockpile and idle-only.
//
//=============================================================================//
#ifndef WEAPON_REGEN_H
#define WEAPON_REGEN_H

#include "thirdparty/detours/include/idetour.h"

// Regen for offhand slots 6 and 7, which the engine's 6-slot weapon frame never
// visits; call inside the player's weapon frame.
void WeaponRegen_TickExtendedOffhands(void* pPlayer);

///////////////////////////////////////////////////////////////////////////////
class VWeaponRegen : public IDetour
{
	virtual void GetAdr(void) const;
	virtual void GetFun(void) const;
	virtual void GetVar(void) const { }
	virtual void GetCon(void) const { }
	virtual void Detour(const bool bAttach) const;
};
///////////////////////////////////////////////////////////////////////////////

#endif // WEAPON_REGEN_H
