//=============================================================================//
//
// Purpose: raises the CLIENT script color correction slot table from 32 to 128
// (ColorCorrection_Register / LoadAsync / SetWeight / SetExclusive / Release).
//
//=============================================================================//
#ifndef COLORCORRECTION_SCRIPT_GROW_H
#define COLORCORRECTION_SCRIPT_GROW_H

#include "thirdparty/detours/include/idetour.h"

///////////////////////////////////////////////////////////////////////////////
class VColorCorrectionScriptGrow : public IDetour
{
	virtual void GetAdr(void) const;
	virtual void GetFun(void) const;
	virtual void GetVar(void) const { }
	virtual void GetCon(void) const { }
	virtual void Detour(const bool bAttach) const;
};
///////////////////////////////////////////////////////////////////////////////

#endif // COLORCORRECTION_SCRIPT_GROW_H
