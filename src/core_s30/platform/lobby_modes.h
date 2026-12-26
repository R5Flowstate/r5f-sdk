#ifndef CORE_S30_LOBBY_MODES_H
#define CORE_S30_LOBBY_MODES_H
//=============================================================================//
//
// Purpose: the lobby mode catalog, for the local host. VM (main) thread only.
//
//=============================================================================//
#include <string>
#include <vector>

// Levels the server can load: one per server map VPK, mp_common giving mp_lobby. Any thread.
void S30LobbyModes_ServerMaps(std::vector<std::string>& out);

// True when the catalog offers this playlist on this map; why says otherwise.
bool S30LobbyModes_IsHostable(const char* pszPlaylist, const char* pszMap, std::string& why);
// "" when value is valid for the playlist's declared setting, else the reason.
std::string S30LobbyModes_CheckSetting(const char* pszPlaylist, const char* pszVar, const char* pszValue);
int S30LobbyModes_MaxPlayers(const char* pszPlaylist, int nFallback);
int S30LobbyModes_MaxTeams(const char* pszPlaylist, int nFallback);

#endif // CORE_S30_LOBBY_MODES_H
