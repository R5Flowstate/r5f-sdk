#ifndef CORE_S30_NATIVES_H
#define CORE_S30_NATIVES_H
//=============================================================================//
//
// Purpose: the Flowstate CLIENT/UI script native families on S30.
//
// Each family queues its natives with S30Natives_Add; all of them run on the
// VM thread that calls them. Long work (HTTP, disk scans) runs on a worker and
// is polled by script.
//
//=============================================================================//

// Queues every family. Called once from S30Natives_Install.
void S30NativeFamilies_Register(void);
// Registers the script-read convars the families use. Call once ICvar is ready.
void S30NativeFamilies_RegisterConVars(void);
// The local lobby convars (local_lobby_s30); returns how many registered.
int S30NativeFamilies_RegisterLobbyConVars(void);

void S30NativesCore_Register(void);
void S30ServerList_Register(void);
void S30Eula_Register(void);
void S30LocalStore_Register(void);
void S30UpdateCheck_Register(void);
void S30AimTOnline_Register(void);
void S30LobbyModes_Register(void);
void S30ModManager_Register(void);
void S30LocalLobby_Register(void);
void S30AgentLink_Register(void);
void S30AgentLink_Install(void);
void S30MapEditPaks_Register(void);

// Chat mutes set by script, keyed on the SayText sender slot.
bool S30ChatMute_IsSlotMuted(int nSlot);

#endif // CORE_S30_NATIVES_H
