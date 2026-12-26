#ifndef CORE_S30_LISTEN_HOST_H
#define CORE_S30_LISTEN_HOST_H
//=============================================================================//
//
// Purpose: Runs the server engine inside the client process for a local match.
//
//=============================================================================//
#include <string>

bool S30ListenHost_IsAlive(void);
// No server has run in this process yet; there can only be one per process.
bool S30ListenHost_CanBoot(void);

// pszServerArgs follows the exe on the server's command line. Returns the server
// thread, signaled once the server has exited.
HANDLE S30ListenHost_Boot(const char* pszServerArgs, int nGamePort, int nRconPort, const char* pszRconPass, const char* pszReadyEvent);

// This client is joined to its own in-process server.
bool S30LocalLobby_IsOwnConnection(void);
// False when no in-process server runs; otherwise true, with why set when the switch was refused.
bool S30LocalLobby_SwitchLevel(const char* pszPlaylist, const char* pszMap, std::string& why);
// The player left the server without a join to follow: a local lobby that still runs is
// ready to be joined again.
void S30LocalLobby_OnLeft(void);
// UI init is done; starts the lobby once when auto-connect is on.
void S30LocalLobby_OnUiReady(void);
void S30LocalLobby_BootEarly(void);

#endif // CORE_S30_LISTEN_HOST_H
