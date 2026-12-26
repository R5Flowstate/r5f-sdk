#ifndef CORE_S30_TRIGGER_CANNON_S30_H
#define CORE_S30_TRIGGER_CANNON_S30_H
//=============================================================================//
//
// Purpose: gravity-cannon air-control lock, predicted to match the dedi.
//
//=============================================================================//

bool S30TriggerCannon_Install(void);
// Registers bridge_trigger_cannon_lock and _max_time. Needs the engine's ICvar.
void S30TriggerCannon_RegisterConVars(void);

#endif // CORE_S30_TRIGGER_CANNON_S30_H
