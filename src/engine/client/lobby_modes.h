//=============================================================================//
//
// Purpose: Player-facing mode catalog for the lobby (families, maps, settings).
//
//=============================================================================//
#ifndef ENGINE_CLIENT_LOBBY_MODES_H
#define ENGINE_CLIENT_LOBBY_MODES_H

class CSquirrelVM;

// True when the catalog offers this playlist on this map as a mode a player can host.
bool LobbyModes_IsHostable(const char* pszPlaylist, const char* pszMap, char* pszReason, size_t nReasonSize);

// The playlist's max_players var, clamped to [1, 128]; nFallback when it sets none.
int LobbyModes_MaxPlayers(const char* pszPlaylist, int nFallback);

void LobbyModes_RegisterUIFunctions(CSquirrelVM* s);

#endif // ENGINE_CLIENT_LOBBY_MODES_H
