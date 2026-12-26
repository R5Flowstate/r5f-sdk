//=============================================================================//
//
// Purpose: DT_WeaponX mod bitfields in the S30 wire shape (3 x Int32 tables, one bit
// per Mods block of the weapon file), and realtime mod commands from S30 clients.
//
//=============================================================================//
#ifndef WEAPON_MODS_WIRE_H
#define WEAPON_MODS_WIRE_H

#include "thirdparty/detours/include/idetour.h"

// Retypes the four DT_WeaponX m_modBitfield* props; call from DTExtend_Apply.
void WeaponModsWire_Install(void** tables, int count);

// Drops the class-row cache; the weapon infos it points at die with the level.
void WeaponModsWire_LevelShutdown(void);

///////////////////////////////////////////////////////////////////////////////
class VWeaponModsWire : public IDetour
{
	virtual void GetAdr(void) const;
	virtual void GetFun(void) const;
	virtual void GetVar(void) const { }
	virtual void GetCon(void) const { }
	virtual void Detour(const bool bAttach) const;
};
///////////////////////////////////////////////////////////////////////////////

#endif // WEAPON_MODS_WIRE_H
