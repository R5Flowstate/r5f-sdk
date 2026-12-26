#ifndef CORE_S30_BRIDGE_HANDSHAKE_H
#define CORE_S30_BRIDGE_HANDSHAKE_H
//=============================================================================//
//
// Purpose: S3 dedi connection handshake for the S30 client.
//
//=============================================================================//

// `connect host[:port]`. Online, a join to a remote server first waits for the
// platform identity and mints a join token on a worker; the handshake starts
// when it arrives. Offline only loopback servers may be joined.
bool S30Bridge_Connect(const char* pszHostPort);
// A map name as the engine expects it. The engine builds pak and file paths from it.
bool S30Bridge_IsBareMapName(const char* pszName);
// As above with a join password (empty: none). The password is hashed at once.
bool S30Bridge_ConnectWithPassword(const char* pszHostPort, const char* pszPassword);
bool S30Bridge_TakeInternalConnect(void);
void S30Bridge_Disconnect(void);
// `bridge_left`, the last command a teardown queues: the engine has left that server.
void S30Bridge_OnLeft(void);
// The engine is about to leave its server for the main menu, whoever asked. Engine thread.
void S30Bridge_OnEngineLeave(void);
// The engine sent the dedi a datagram of its own, which was dropped: while the opening
// packet is unanswered, the bridge's goes out again.
void S30Bridge_OnEngineRequest(void);
// Demo replay (demo_play_s30): the engine's native connect to loopback on the port of
// "a.b.c.d:port", with no bridge socket; the recorded inbound stream is injected by the caller.
bool S30Bridge_BeginReplay(const char* pszHostPort);
void S30Bridge_EndReplay(void);
const char* S30Bridge_StateName(void);
// Last join refusal or failure for the UI; "" when the last join started.
void S30Bridge_LastError(char* pszOut, int nOut);
// True while a join waits for identity or its token.
bool S30Bridge_IsJoinPending(void);
// "ip:port" of the last join that got past parsing (any path: console, browser,
// launcher). False when none yet.
bool S30Bridge_LastConnectHost(char* pszOut, int nOut);
// Map and mode from the dedi's CONNACCEPT; "" when not connected.
void S30Bridge_AcceptedLevel(char* pszMap, int nMap, char* pszMode, int nMode);
// Playlist the dedi runs ([A-Za-z0-9_]{1,63}, else ignored); "" until signon names it.
void S30Bridge_SetPlaylist(const char* pszPlaylist);
void S30Bridge_AcceptedPlaylist(char* pszOut, int nOut);
// The dedi changed level with the client kept (signon walks again): track the new map.
void S30Bridge_SetLevel(const char* pszMap, const char* pszMode);

#endif // CORE_S30_BRIDGE_HANDSHAKE_H
