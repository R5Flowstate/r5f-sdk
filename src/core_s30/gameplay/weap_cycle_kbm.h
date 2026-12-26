#ifndef CORE_S30_WEAP_CYCLE_KBM_S30_H
#define CORE_S30_WEAP_CYCLE_KBM_S30_H
//=============================================================================//
//
// Purpose: a mouse-wheel +weaponCycle takes the keyboard-and-mouse cycle path
// even while a gamepad is connected, so scrolling cycles weapons instead of
// hold-swapping to melee. Gamepad Y stays native. bridge_weap_cycle_kbm 0 = off.
//
//=============================================================================//

bool S30WeapCycleKbm_Install(void);
void S30WeapCycleKbm_RegisterConVars(void);

#endif // CORE_S30_WEAP_CYCLE_KBM_S30_H
