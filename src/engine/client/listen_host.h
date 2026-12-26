//=============================================================================//
//
// Purpose: Runs the server engine inside the client process for a local match.
//
//=============================================================================//
#ifndef ENGINE_CLIENT_LISTEN_HOST_H
#define ENGINE_CLIENT_LISTEN_HOST_H

#ifndef DEDICATED

void ListenHost_Think(void);

// True when the next local server should run in this process.
bool ListenHost_Wanted(void);
bool ListenHost_IsAlive(void);
// This client is joined to its own in-process server.
bool ListenHost_IsOwnConnection(void);

// pszServerArgs follows the exe on the server's command line. Returns the server
// thread, signaled once the server has exited.
HANDLE ListenHost_Boot(const char* pszServerArgs, int nGamePort, int nRconPort, const char* pszRconPass, const char* pszReadyEvent);

// Runs a server console line once the host link is up, in order.
void ListenHost_QueueCommand(const char* pszLine);

#endif // !DEDICATED

#endif // !ENGINE_CLIENT_LISTEN_HOST_H
