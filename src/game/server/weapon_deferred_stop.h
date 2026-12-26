//=============================================================================//
//
// Purpose: DT_WeaponX.m_fireDeferredStopsStartTime for the S30 client.
//
// The S30 client queues the stop of anim-event sounds started on a weapon and
// runs them on a weapon it does not predict only when this networked time moves
// past the last one it handled. The dedi has no such field, so other players'
// weapon loops never stopped. The dedi stamps it where the client runs the same
// stops for its own weapon: every weapon state change, custom activity end, and
// owner death.
//
//=============================================================================//
#ifndef WEAPON_DEFERRED_STOP_H
#define WEAPON_DEFERRED_STOP_H

// Called before the native SetWeaponState with the state about to be set.
void WeaponDeferredStop_OnSetWeaponState(void* pWeapon, unsigned int nNewState);
void WeaponDeferredStop_OnCustomActivityFinished(void* pWeapon);
void WeaponDeferredStop_OnOwnerDeath(void* pPlayer);

float WeaponDeferredStop_GetTime(const void* pWeapon);

#endif // WEAPON_DEFERRED_STOP_H
