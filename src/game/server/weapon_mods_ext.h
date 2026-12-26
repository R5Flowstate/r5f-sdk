//=============================================================================//
//
// Purpose: weapon files with more Mods than the engine's 31 slots.
//
// A weapon past the cap keeps its first mods as engine slots; the rest are held
// here and the high bits of every mod mask name which of them are on. "File
// index" below is a mod's position among the Mods blocks of the weapon file,
// the order the client uses.
//
//=============================================================================//
#ifndef WEAPON_MODS_EXT_H
#define WEAPON_MODS_EXT_H

#include "thirdparty/detours/include/idetour.h"

static constexpr int WEAPON_MODS_FILE_WORDS = 3;

// Mod mask -> one bit per file index.
void WeaponModsExt_FileBits(const void* pInfo, uint32_t nMask, uint32_t out[WEAPON_MODS_FILE_WORDS]);
bool WeaponModsExt_FileModActive(const void* pInfo, uint32_t nMask, int nFileIndex);

// Position of a mod in the weapon file's Mods, -1 when the weapon has no such mod.
int WeaponModsExt_FindFileIndex(const void* pInfo, const char* pszMod);

// Mods blocks the engine and this layer hold for the weapon, in file order.
int WeaponModsExt_FileModCount(const void* pInfo);

// File indices below this are engine mod slots with the same number.
int WeaponModsExt_EngineSlots(const void* pInfo);

// Name of a mod past the engine slots, null for an engine slot or an index the weapon lacks.
const char* WeaponModsExt_ExtModName(const void* pInfo, int nFileIndex);

// Turns a mod past the engine slots on or off on a weapon entity.
bool WeaponModsExt_SetFileMod(void* pWeapon, int nFileIndex, bool bOn);

// Same by name; false when the name is an engine slot or no mod of the weapon, which the engine's
// own AddMod / RemoveMod handles.
bool WeaponModsExt_TrySetNamedMod(void* pWeapon, const char* pszMod, bool bOn);

// A mod mask from file-index bits, and a mask with another mask's mods taken out.
uint32_t WeaponModsExt_MaskFromFileBits(const void* pInfo, const uint32_t bits[WEAPON_MODS_FILE_WORDS]);
uint32_t WeaponModsExt_MaskMinus(const void* pInfo, uint32_t nMask, uint32_t nRemove);

///////////////////////////////////////////////////////////////////////////////
class VWeaponModsExt : public IDetour
{
	virtual void GetAdr(void) const;
	virtual void GetFun(void) const;
	virtual void GetVar(void) const;
	virtual void GetCon(void) const { }
	virtual void Detour(const bool bAttach) const;
};
///////////////////////////////////////////////////////////////////////////////

#endif // WEAPON_MODS_EXT_H
