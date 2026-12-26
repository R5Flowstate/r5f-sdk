#ifndef CORE_S30_MOD_SYNC_S30_H
#define CORE_S30_MOD_SYNC_S30_H
//=============================================================================//
//
// Purpose: a join or a replay runs with the two-sided mods of its server. The
// server names its set during signon (a replay carries the same messages). When
// that changes which mods are on, the join is left once and made again, so the
// menu VM and the level VM are both compiled for that set; the process keeps
// running and the saved mod list is untouched.
//
//=============================================================================//

// A connection starts: the last server's set is forgotten.
void S30ModSync_Reset(void);
// One replicated value from the server. True when it was one of the mod set parts.
bool S30ModSync_OnServerVar(const char* pszName, const char* pszValue);
// The server named the level. False: the mods that are on changed, so this join was
// dropped and is made again once the menu VM is rebuilt.
bool S30ModSync_OnLevel(void);
// The set arrived or changed after the level was named. False as above.
bool S30ModSync_OnLateSet(void);
// A menu VM is being created. Outside a rejoin the mask is lifted first, so a menu
// built after leaving a server carries every mod again.
void S30ModSync_OnUiVm(void);
// The new menu VM is up: a pending rejoin starts.
void S30ModSync_OnUiReady(void);
// Once a second: a rejoin whose menu VM never came is started anyway.
void S30ModSync_Pump(void);
// True from the drop until the rejoin connects; the menu shows it as connecting.
bool S30ModSync_IsRejoining(void);
// -moddev console command: re-read what can change and rebuild the menu VM, or
// leave and rejoin the current server so its level VM is built from disk again.
void S30ModSync_DevReload(void);

#endif // CORE_S30_MOD_SYNC_S30_H
