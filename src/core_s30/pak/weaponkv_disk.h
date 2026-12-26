#ifndef CORE_S30_WEAPONKV_DISK_H
#define CORE_S30_WEAPONKV_DISK_H
//=============================================================================//
//
// Purpose: weapon settings from loose scripts/weapons/<name>.txt (platform and
// mods) instead of the packed weapon asset on the S30 client.
//
//=============================================================================//

struct S30Mod_t;
// Parses weapon_patches/<namespace>__*.vdf into mod.weaponPatches (same limits
// and validation as the CModSystem loader). False refuses the mod.
bool S30WeaponKv_ParseModPatches(S30Mod_t& mod);
// Early init (after S30Mods_Init). Off with -s30_noweaponkv.
bool S30WeaponKvDisk_Install(void);
// -moddev: drop the parsed weapon groups and re-read the mod weapon patches.
void S30WeaponKv_DevReload(void);

#endif // CORE_S30_WEAPONKV_DISK_H
