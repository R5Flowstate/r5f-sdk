#ifndef CORE_S30_LAUNCHER_HANDOFF_S30_H
#define CORE_S30_LAUNCHER_HANDOFF_S30_H
//=============================================================================//
//
// Purpose: client -> launcher requests over the per-launch handoff pipe.
//
//=============================================================================//

// True when the launcher that started this client listens for handoff requests.
bool S30LauncherHandoff_IsAvailable(void);

// Asks the launcher to install what the server at host[:port] requires, then
// restart this client into it. The launcher resolves the requirements from the
// master-server listing and asks the player before downloading anything.
// At most one request per 3 s; the target is [0-9A-Za-z.:[]_-]{1,255}.
bool S30LauncherHandoff_RequestModJoin(const char* pszTarget);

// Tells the launcher which local match tick rate (20, 60 or 120) and cheats state (0 or 1)
// the player picked in the lobby, so its own picker shows and next sends the same.
bool S30LauncherHandoff_SendLocalOptions(int nTickRate, int nCheats);

#endif // CORE_S30_LAUNCHER_HANDOFF_S30_H
