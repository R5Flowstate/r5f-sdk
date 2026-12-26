//=============================================================================//
//
// Purpose: per-map wide bloom and bloom cutoff settings for the CLIENT VM
// (SetMapSetting_WideBloomAmount, SetMapSetting_BloomCutoffOverride).
//
//=============================================================================//
#ifndef MAP_BLOOM_SETTINGS_H
#define MAP_BLOOM_SETTINGS_H

#include "thirdparty/detours/include/idetour.h"

class CSquirrelVM;

void MapBloomSettings_RegisterClientFunctions(CSquirrelVM* s);

///////////////////////////////////////////////////////////////////////////////
class VMapBloomSettings : public IDetour
{
	virtual void GetAdr(void) const;
	virtual void GetFun(void) const;
	virtual void GetVar(void) const { }
	virtual void GetCon(void) const { }
	virtual void Detour(const bool bAttach) const;
};
///////////////////////////////////////////////////////////////////////////////

#endif // MAP_BLOOM_SETTINGS_H
