#ifndef VSCRIPT_SCRIPT_COMPILER_LIMITS_H
#define VSCRIPT_SCRIPT_COMPILER_LIMITS_H

#if !defined(CLIENT_DLL)
#include "thirdparty/detours/include/idetour.h"

///////////////////////////////////////////////////////////////////////////////
class VScriptCompilerLimits : public IDetour
{
	virtual void GetAdr(void) const;
	virtual void GetFun(void) const;
	virtual void GetVar(void) const { }
	virtual void GetCon(void) const { }
	virtual void Detour(const bool bAttach) const;
};
///////////////////////////////////////////////////////////////////////////////
#endif // !CLIENT_DLL

#endif // VSCRIPT_SCRIPT_COMPILER_LIMITS_H
