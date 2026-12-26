#ifndef CORE_S30_PAK_PRELOAD_S30_H
#define CORE_S30_PAK_PRELOAD_S30_H
//=============================================================================//
//
// Purpose: loads the paks named in paks\Win64\preload.rson once the engine's
// common paks are in, and keeps them loaded across level changes.
//
//=============================================================================//

bool S30PakPreload_Install(void);

// Issues the SDK and preload.rson paks if the job frame has not yet, then blocks until
// they finish. Main thread, before menus that name their RUIs. False when a pak failed to load.
bool S30PakPreload_WaitSdkPaks(void);

// Asks for one more pak by flat file name (paks\Win64\<name>), loaded the same way
// as the preload list but not re-issued after the engine unloads it. Any thread;
// the load is issued from the pak job frame. False when refused or the list is full.
bool S30PakPreload_RequestExtra(const char* pszFlatName);
// 1 loaded, 0 queued or loading, -1 failed, unloaded or never requested.
int S30PakPreload_ExtraStatus(const char* pszFlatName);
// Extra paks currently queued, loading or loaded.
int S30PakPreload_ExtraActive(void);

#endif // CORE_S30_PAK_PRELOAD_S30_H
