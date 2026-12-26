//=============================================================================//
//
// Purpose: "Visual clutter" setting (cl_visual_clutter). Minimal mode drops
// weapon muzzle flashes at the client weapon-FX funnels.
//
//=============================================================================//
#ifndef CLIENT_VISUAL_CLUTTER_H
#define CLIENT_VISUAL_CLUTTER_H

#include "thirdparty/detours/include/idetour.h"

// Merged PlayWeaponParticleEffect funnel: script PlayWeaponEffect* variants,
// viewmodel/worldmodel setup and the OnIdx resolve all bottom out here with
// plain effect names.
inline char(__fastcall* v_VisClutter_PlayWeaponFx)(int64_t, const char*, const char*, char, char, int, char, char, int) = nullptr;

// Anim-event weapon-FX dispatcher. a4 selects the event class; 18/20/115 is
// the weapon-FX branch (view+world name pair with a barrel selector).
inline char(__fastcall* v_VisClutter_AnimWeaponFx)(int64_t, int, int, int, int, void*, int64_t, int64_t) = nullptr;

///////////////////////////////////////////////////////////////////////////////
class VVisualClutter : public IDetour
{
	virtual void GetAdr(void) const
	{
		LogFunAdr("VisClutter_PlayWeaponFx", v_VisClutter_PlayWeaponFx);
		LogFunAdr("VisClutter_AnimWeaponFx", v_VisClutter_AnimWeaponFx);
	}
	virtual void GetFun(void) const;
	virtual void GetVar(void) const { }
	virtual void GetCon(void) const { }
	virtual void Detour(const bool bAttach) const;
};
///////////////////////////////////////////////////////////////////////////////

#endif // CLIENT_VISUAL_CLUTTER_H
