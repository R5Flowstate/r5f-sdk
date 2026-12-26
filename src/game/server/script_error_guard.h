//=============================================================================//
//
// Purpose: Contain server script errors raised inside native->script calls.
//
// A runtime script error does not shut the host down by itself: it stamps a
// "fatal script error" time, and a later frame turns that into a disconnect.
// Clearing a stamp the call just made keeps the match alive.
//
//=============================================================================//
#ifndef SCRIPT_ERROR_GUARD_H
#define SCRIPT_ERROR_GUARD_H

struct ScriptErrorGuard_s
{
	double m_flBefore;
	bool   m_bArmed;
};

void ScriptErrorGuard_Begin(ScriptErrorGuard_s& guard);
// True when the call raised a script error; the pending shutdown is cleared.
bool ScriptErrorGuard_End(const ScriptErrorGuard_s& guard);

// Runs a server-VM function with both containment layers: the fatal-error
// stamp and a host shutdown the call scheduled. False on a script error.
bool ScriptErrorGuard_Execute(void* hFunc, const void* pArgs, unsigned int nArgs, void* pReturn, const char* pszTag);

///////////////////////////////////////////////////////////////////////////////
inline double* g_pflScriptFatalErrorTime = nullptr;

class VScriptErrorGuard : public IDetour
{
	virtual void GetAdr(void) const
	{
		LogVarAdr("g_flScriptFatalErrorTime", g_pflScriptFatalErrorTime);
	}
	virtual void GetFun(void) const { }
	virtual void GetVar(void) const
	{
		// The "is a fatal script error pending" accessor: movsd xmm0, [time]; compare to 0.
		g_pflScriptFatalErrorTime = Module_FindPattern(g_GameDll,
			"F2 0F 10 05 ?? ?? ?? ?? 0F 57 C9 66 0F 2E C1 7A 05 75 03 32 C0 C3 B0 01 C3")
			.ResolveRelativeAddressSelf(0x4, 0x8).RCast<double*>();
		if (!g_pflScriptFatalErrorTime)
			Warning(eDLL_T::SERVER, "[SCRIPT-GUARD] fatal script error time unresolved -- native script calls are not contained\n");
	}
	virtual void GetCon(void) const { }
	virtual void Detour(const bool bAttach) const { NOTE_UNUSED(bAttach); }
};
///////////////////////////////////////////////////////////////////////////////

#endif // SCRIPT_ERROR_GUARD_H
