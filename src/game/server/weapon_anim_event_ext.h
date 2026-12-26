//=============================================================================//
//
// Purpose: weapon animation events the dedi's event list lacks. The client's
// models carry them; registering the names lets the dedi resolve and dispatch
// them to the weapon's script callback on the same animation frame.
//
//=============================================================================//
#ifndef WEAPON_ANIM_EVENT_EXT_H
#define WEAPON_ANIM_EVENT_EXT_H

#include "thirdparty/detours/include/idetour.h"

// True when the event was one of ours and has been handled.
bool WeaponAnimEventExt_Handle(void* pWeapon, int nEventId);

///////////////////////////////////////////////////////////////////////////////
class VWeaponAnimEventExt : public IDetour
{
	virtual void GetAdr(void) const;
	virtual void GetFun(void) const;
	virtual void GetVar(void) const { }
	virtual void GetCon(void) const { }
	virtual void Detour(const bool bAttach) const;
};
///////////////////////////////////////////////////////////////////////////////

#endif // WEAPON_ANIM_EVENT_EXT_H
