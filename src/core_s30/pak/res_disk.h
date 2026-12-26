#ifndef CORE_S30_RES_DISK_H
#define CORE_S30_RES_DISK_H
//=============================================================================//
//
// Purpose: loose UI layout files (.res/.menu/.lst) from platform/ and from mods
// over the packed ones.
//
//=============================================================================//
#include <string>

// Early init (after S30Mods_Init). Off with -s30_nores.
void S30ResDisk_Install(void);
// The file to read instead of a game path, as an absolute path with forward
// slashes, or "" to keep the packed one. Called from the filesystem ReadFile hook.
std::string S30ResDisk_Map(const char* pszPath);

#endif // CORE_S30_RES_DISK_H
