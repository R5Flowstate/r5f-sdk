//=============================================================================//
//
// Purpose: In-game mod manager. Script can ask; only the player approves.
//
//=============================================================================//
#ifndef ENGINE_CLIENT_MOD_MANAGER_H
#define ENGINE_CLIENT_MOD_MANAGER_H

#ifndef DEDICATED

class CSquirrelVM;
class CImguiSurface;

void ModManager_RegisterUIFunctions(CSquirrelVM* s);
CImguiSurface* ModManager_ConfirmSurface(void);

// Main thread. Approved changes move into mods/ only at these points.
void ModManager_MainThink(void);
void ModManager_OnConnect(bool bOwnLocalHost);
void ModManager_BeforeLocalHost(void);
// Before CModSystem::Init.
void ModManager_ApplyAtBoot(void);

#endif // !DEDICATED

#endif // !ENGINE_CLIENT_MOD_MANAGER_H
