//=============================================================================//
//
// Purpose: aisettings rows from enabled mods, appended after the stock rows.
//
//=============================================================================//
#ifndef SERVER_AI_SETTINGS_MODS_H
#define SERVER_AI_SETTINGS_MODS_H

#include "thirdparty/detours/include/idetour.h"

///////////////////////////////////////////////////////////////////////////////
class VAISettingsMods : public IDetour
{
	virtual void GetAdr(void) const;
	virtual void GetFun(void) const;
	virtual void GetVar(void) const { }
	virtual void GetCon(void) const { }
	virtual void Detour(const bool bAttach) const;
};
///////////////////////////////////////////////////////////////////////////////

#endif // SERVER_AI_SETTINGS_MODS_H
