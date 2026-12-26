#ifndef CORE_S30_PAK_MODS_H
#define CORE_S30_PAK_MODS_H
//=============================================================================//
//
// Purpose: paks and starpaks the base install lacks are opened from the enabled mod that owns them.
//
//=============================================================================//

bool S30PakMods_Install(void);

bool S30PakMods_PakInstalled(const char* pszName);

#endif // CORE_S30_PAK_MODS_H
