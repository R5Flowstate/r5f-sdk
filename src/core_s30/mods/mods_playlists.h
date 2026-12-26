#ifndef CORE_S30_MODS_PLAYLISTS_H
#define CORE_S30_MODS_PLAYLISTS_H
//=============================================================================//
//
// Purpose: enabled mods' playlists_r5_patch.txt merged into the local playlist
// patch the S30 client reads.
//
//=============================================================================//
#include <string>

// The merged patch file (platform patch + accepted mod entries), absolute path
// with forward slashes, or "" when no enabled mod contributes. Built once.
const std::string& S30ModPlaylists_MergedPath(void);
// For the filesystem ReadFile hook: the file to read instead of the playlist
// patch, or "".
std::string S30ModPlaylists_Map(const char* pszPath);

#endif // CORE_S30_MODS_PLAYLISTS_H
