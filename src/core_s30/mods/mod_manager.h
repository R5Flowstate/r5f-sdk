#ifndef CORE_S30_MOD_MANAGER_H
#define CORE_S30_MOD_MANAGER_H
//=============================================================================//
//
// Purpose: in-game mod manager for the S30 client (natives: natives_s30.h).
//
//=============================================================================//

// Lands the installs, uninstalls and mod list the player approved last session.
// Call once in early init, before the mod list is read.
void S30ModManager_ApplyAtBoot(void);

#endif // CORE_S30_MOD_MANAGER_H
