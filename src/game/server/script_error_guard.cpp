//=============================================================================//
//
// Purpose: Contain server script errors raised inside native->script calls.
//
//=============================================================================//
#include "core/stdafx.h"
#include "tier0/dbg.h"
#include "engine/host_state.h"
#include "vscript/languages/squirrel_re/vsquirrel.h"
#include "script_error_guard.h"

void ScriptErrorGuard_Begin(ScriptErrorGuard_s& guard)
{
	guard.m_bArmed = g_pflScriptFatalErrorTime != nullptr;
	guard.m_flBefore = guard.m_bArmed ? *g_pflScriptFatalErrorTime : 0.0;
}

bool ScriptErrorGuard_End(const ScriptErrorGuard_s& guard)
{
	if (!guard.m_bArmed || !g_pflScriptFatalErrorTime)
		return false;
	if (guard.m_flBefore != 0.0 || *g_pflScriptFatalErrorTime == 0.0)
		return false;
	*g_pflScriptFatalErrorTime = 0.0;
	return true;
}

bool ScriptErrorGuard_Execute(void* hFunc, const void* pArgs, unsigned int nArgs, void* pReturn, const char* pszTag)
{
	if (!g_pServerScript || !hFunc)
		return false;

	const HostStates_t iStateBefore = g_pHostState ? g_pHostState->m_iCurrentState : HostStates_t::HS_RUN;
	const HostStates_t iNextBefore = g_pHostState ? g_pHostState->m_iNextState : HostStates_t::HS_RUN;

	ScriptErrorGuard_s guard;
	ScriptErrorGuard_Begin(guard);
	const ScriptStatus_t status = g_pServerScript->ExecuteFunction(static_cast<HSCRIPT>(hFunc),
		static_cast<const ScriptVariant_t*>(pArgs), nArgs, static_cast<ScriptVariant_t*>(pReturn), nullptr);
	const bool bPendingCleared = ScriptErrorGuard_End(guard);
	if (status == SCRIPT_DONE && !bPendingCleared)
		return true;

	if (g_pHostState
		&& iStateBefore != HostStates_t::HS_GAME_SHUTDOWN && iNextBefore != HostStates_t::HS_GAME_SHUTDOWN
		&& (g_pHostState->m_iCurrentState == HostStates_t::HS_GAME_SHUTDOWN
			|| g_pHostState->m_iNextState == HostStates_t::HS_GAME_SHUTDOWN))
	{
		g_pHostState->m_iCurrentState = iStateBefore;
		g_pHostState->m_iNextState = iNextBefore;
		Warning(eDLL_T::SERVER, "[SCRIPT-GUARD] cancelled host shutdown scheduled by %s\n", pszTag);
	}

	static uint32_t s_nErrors = 0;
	if (++s_nErrors <= 16 || (s_nErrors % 500) == 0)
		Warning(eDLL_T::SERVER, "[SCRIPT-GUARD] %s raised a script error (#%u) -- contained\n", pszTag, s_nErrors);
	return false;
}
