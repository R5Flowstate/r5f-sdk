#ifndef CORE_S30_GAMEPLAY_S30_H
#define CORE_S30_GAMEPLAY_S30_H
//=============================================================================//
//
// Purpose: one entry point per boot stage for the gameplay features.
//
//=============================================================================//

// Early init: hooks and natives (natives must be queued before the VMs start).
void S30Gameplay_Install(void);
// Once the engine's ICvar is ready.
void S30Gameplay_RegisterConVars(void);
// SDK_Init: features that run their own thread.
void S30Gameplay_Start(void);

#endif // CORE_S30_GAMEPLAY_S30_H
