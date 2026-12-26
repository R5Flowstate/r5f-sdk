//=============================================================================
//
// Purpose: grow WeaponInfo legendary slots 8 -> 32 and relocate the view-name array.
// Twin halves have different alloc sizes; never carry an offset across that boundary.
//
//=============================================================================
#ifndef WEAPON_LEGENDARY_EXT_H
#define WEAPON_LEGENDARY_EXT_H

#include "thirdparty/detours/include/idetour.h"

// Live server-half WeaponInfo allocation. Follows the legendary-cap grow;
// stock dedi undershoots the relocated view-name array.
uint32_t WeaponLegendaryExt_ServerWeaponInfoSize(void);

// Tail of the grown server WeaponInfo that holds mods past the engine's slots; false on the stock size.
bool WeaponLegendaryExt_ServerModTail(uint32_t* pnMapOffset, uint32_t* pnPoolOffset, uint32_t* pnPoolEntries);

class VWeaponLegendaryExt : public IDetour
{
	virtual void GetAdr(void) const;
	virtual void GetFun(void) const { }
	virtual void GetVar(void) const { }
	virtual void GetCon(void) const { }
	virtual void Detour(const bool bAttach) const;
};

#endif // WEAPON_LEGENDARY_EXT_H
