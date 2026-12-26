//=============================================================================//
//
// Purpose: dedi weapon magazine probe. Logs every primary attack's clip
// before/after, every clip refill from FillClipAmmoFromStock with its caller,
// and any clip that rose between two shots with no refill in between.
//
//=============================================================================//
#ifndef WEAPON_CLIP_PROBE_H
#define WEAPON_CLIP_PROBE_H

int  WeaponClipProbe_GetClip(const void* pWeapon);
void WeaponClipProbe_OnPrimaryAttack(void* pWeapon, int clipBefore, char result);
void WeaponClipProbe_OnFillClip(void* pWeapon, int clipBefore, const void* pCaller);
void WeaponClipProbe_OnBusyPhase(void* pWeapon, bool bExit);
void WeaponClipProbe_OnReloadPromoted(const void* pWeapon);

#endif // WEAPON_CLIP_PROBE_H
