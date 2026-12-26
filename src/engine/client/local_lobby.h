//=============================================================================//
//
// Purpose: Hidden local lobby dedicated server owned by this client.
//
//=============================================================================//
#ifndef ENGINE_CLIENT_LOCAL_LOBBY_H
#define ENGINE_CLIENT_LOCAL_LOBBY_H

#ifndef DEDICATED

class CSquirrelVM;

void LocalLobby_Think(void);
void LocalLobby_Start(bool bConnect);
void LocalLobby_Stop(const char* pszReason);
// Host a map on the in-process server and join it.
void LocalLobby_HostMap(const char* pszMap);
void LocalLobby_OnConnectRequest(const char* pszHost);
void LocalLobby_OnSessionEnded(const char* pszReason);
const char* LocalLobby_GetState(void);
// The hidden server process exists (starting, running or stopping).
bool LocalLobby_HoldsServer(void);
bool LocalLobby_IsOwnHost(const char* pszHost);
const char* LocalLobby_GetReason(void);
void LocalLobby_RegisterUIFunctions(CSquirrelVM* s);

#endif // !DEDICATED

#endif // !ENGINE_CLIENT_LOCAL_LOBBY_H
