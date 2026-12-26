//===============================================================================//
//
// Purpose: VSquirrel VM
//
//===============================================================================//
#include "tier0/fasttimer.h"
#include "tier0/threadtools.h"
#include <cstdio>
#include "vscript/vscript.h"
#include "pluginsystem/modsystem.h"
#include "sqclosure.h"
#include "sqfuncproto.h"
#include "sqstring.h"
#include "vsquirrel.h"
#include "script_dev_error.h"
#include "core/logdef.h"
#ifndef CLIENT_DLL
#include "engine/host_state.h"
#include "engine/agent_link.h"
#include "game/shared/scriptremotefunctions_server.h"
#include "engine/server/server_bench.h"
#include "engine/server/sv_rcon.h"
#include "game/server/parallel_movement.h"
#include "rtech/playlists/playlists.h"
#endif // !CLIENT_DLL

//---------------------------------------------------------------------------------
// Console variables
//---------------------------------------------------------------------------------
static ConVar script_profile_codecalls("script_profile_codecalls", "0", FCVAR_DEVELOPMENTONLY, "Prints duration of native calls to script functions.", "0 = none, 1 = slow calls, 2 = all ( !slower! )");
static ConVar script_show_output("script_show_output", "0", FCVAR_RELEASE, "Prints the VM output to the console ( !slower! ).", true, 0.f, true, 2.f, "0 = log to file. 1 = 0 + log to console. 2 = 1 + log to notify");
static ConVar script_show_warning("script_show_warning", "0", FCVAR_RELEASE, "Prints the VM warning output to the console ( !slower! ).", true, 0.f, true, 2.f, "0 = log to file. 1 = 0 + log to console. 2 = 1 + log to notify");

#if !defined(CLIENT_DLL)
static ConVar script_playlist_quiet("script_playlist_quiet", "1", FCVAR_RELEASE, "Honor the playlist var script_quiet: drop server VM info prints during a match.");

// Latched when a level starts running; the print path only reads it.
static bool s_bServerPrintsQuiet = false;

void Script_RefreshQuietMode(void)
{
	const char* const pszQuiet = Playlists_GetCurrentVar("script_quiet");
	const bool bQuiet = pszQuiet && atoi(pszQuiet) != 0;
	if (bQuiet != s_bServerPrintsQuiet)
		Msg(eDLL_T::SERVER, "[SCRIPT-QUIET] server VM info prints %s by the playlist\n", bQuiet ? "muted" : "restored");
	s_bServerPrintsQuiet = bQuiet;
}
#endif // !CLIENT_DLL

// Callbacks for registering abstracted script functions.
void(*ServerScriptRegister_Callback)(CSquirrelVM* const s) = nullptr;
void(*ClientScriptRegister_Callback)(CSquirrelVM* const s) = nullptr;
void(*UiScriptRegister_Callback)(CSquirrelVM* const s) = nullptr;

// Callbacks for registering script enums.
void(*ServerScriptRegisterEnum_Callback)(CSquirrelVM* const s) = nullptr;
void(*ClientScriptRegisterEnum_Callback)(CSquirrelVM* const s) = nullptr;
void(*UIScriptRegisterEnum_Callback)(CSquirrelVM* const s) = nullptr;

// Admin panel functions, NULL on dedicated and client only builds.
void(*UiServerScriptRegister_Callback)(CSquirrelVM* const s) = nullptr;
void(*UiAdminPanelScriptRegister_Callback)(CSquirrelVM* const s) = nullptr;

// Registering constants in scripts.
void(*ScriptConstantRegister_Callback)(CSquirrelVM* const s) = nullptr;

// Optional notify after a SERVER ExecuteFunction SCRIPT_ERROR. Shutdown
// cancel is the snapshot restore inside ExecuteFunction. Null on the client.
void(*ServerScriptExecuteError_Callback)(const char* pszName) = nullptr;

//---------------------------------------------------------------------------------
// Purpose: Initialises a Squirrel VM instance
// Output: True on success, false on failure
//---------------------------------------------------------------------------------
bool CSquirrelVM::Init(CSquirrelVM* s, SQCONTEXT context, SQFloat curTime)
{
	// original func always returns true, added check just in case.
	if (!CSquirrelVM__Init(s, context, curTime))
	{
		return false;
	}

	Msg((eDLL_T)context, "Created %s VM: '0x%p'\n", s->GetVM()->_sharedstate->_contextname, s);

	switch (context)
	{
	case SQCONTEXT::SERVER:
#if !defined(CLIENT_DLL)
		g_pServerScript = s;

		if (ServerScriptRegister_Callback)
			ServerScriptRegister_Callback(s);
		ScriptRemoteC2S_DropFnCache();
#endif
		break;
	case SQCONTEXT::CLIENT:
		g_pClientScript = s;

		if (ClientScriptRegister_Callback)
			ClientScriptRegister_Callback(s);

		break;
	case SQCONTEXT::UI:
		g_pUIScript = s;

		if (UiScriptRegister_Callback)
			UiScriptRegister_Callback(s);

		if (UiServerScriptRegister_Callback)
			UiServerScriptRegister_Callback(s);

		if (UiAdminPanelScriptRegister_Callback)
			UiAdminPanelScriptRegister_Callback(s);

		break;
	}

	return true;
}

//---------------------------------------------------------------------------------
// Purpose: destroys the signal entry list head
// Input: *s - 
// Output: true on success, false otherwise
//---------------------------------------------------------------------------------
bool CSquirrelVM::DestroySignalEntryListHead(CSquirrelVM* s, HSQUIRRELVM v, SQFloat f)
{
	SQBool result = CSquirrelVM__DestroySignalEntryListHead(s, v, f);
	// Canonical preprocessor token is DEVELOPER (developer cvar). Product
	// scripts are migrated off bare #if DEV; do not also register DEV here.
	s->RegisterConstant("DEVELOPER", developer->GetInt());

	// Must have one.
	Assert(ScriptConstantRegister_Callback);
	ScriptConstantRegister_Callback(s);

	return result;
}

//---------------------------------------------------------------------------------
// Purpose: registers a global constant
// Input: *name - 
// value - 
//---------------------------------------------------------------------------------
SQRESULT CSquirrelVM::RegisterConstant(const SQChar* name, SQInteger value)
{
	return CSquirrelVM__RegisterConstant(this, name, value);
}

//---------------------------------------------------------------------------------
// Purpose: runs text as script on the VM
// Input: *script - 
// Output: true on success, false otherwise
//---------------------------------------------------------------------------------
bool CSquirrelVM::Run(const SQChar* const script)
{
	Assert(m_hVM);

	bool success = false;
	SQBufState bufState(script);

	if (SQ_SUCCEEDED(sq_compilebuffer(m_hVM, &bufState, "unnamed", -1, SQTrue)))
	{
		SQObject hScript;
		sq_getstackobj(m_hVM, -1, &hScript);

		sq_addref(m_hVM, &hScript);
		sq_pop(m_hVM, 1);

		if (ExecuteFunction((HSCRIPT)&hScript, NULL, 0, NULL, NULL) == SCRIPT_DONE)
			success = true;

		sq_release(m_hVM, &hScript);
	}

	return success;
}

//---------------------------------------------------------------------------------
// Purpose: executes a function by handle
// Input: hFunction - 
// *pArgs - 
// nArgs - 
// *pReturn - 
// hScope - 
// Output: SCRIPT_DONE on success, SCRIPT_ERROR otherwise
//---------------------------------------------------------------------------------
ScriptStatus_t CSquirrelVM::ExecuteFunction(HSCRIPT hFunction, const ScriptVariant_t* const pArgs, unsigned int nArgs, ScriptVariant_t* const pReturn, HSCRIPT hScope)
{
#ifndef CLIENT_DLL
	const CBenchScope bench(BENCH_SCRIPT);
	const CParallelMoveWorldLock moveLock;

	// The VM has no cross-thread story: a second thread inside SQVM::Execute
	// races the frame's own script dispatch and corrupts refcounts. Refuse
	// rather than let the caller take the VM apart.
	if (g_ThreadMainThreadID && g_ThreadServerFrameThreadID && !ThreadInMainOrServerFrameThread())
	{
		static uint32_t s_nOffThreadCalls = 0;

		if (s_nOffThreadCalls++ % 64 == 0)
			Warning(eDLL_T::SERVER, "[VM-THREAD] refused off-thread ExecuteFunction from thread %lu (count %u)\n",
				ThreadGetCurrentId(), s_nOffThreadCalls);

		static std::atomic<int> s_nStacksLogged{ 0 };
		if (s_nStacksLogged.fetch_add(1, std::memory_order_relaxed) < 6)
		{
			void* frames[24] = {};
			const USHORT nFrames = RtlCaptureStackBackTrace(1, ARRAYSIZE(frames), frames, nullptr);
			const uintptr_t gameBase = g_GameDll.GetModuleBase();
			const uintptr_t gameSize = g_GameDll.GetModuleSize();
			const uintptr_t sdkBase = g_SDKDll.GetModuleBase();
			const uintptr_t sdkSize = g_SDKDll.GetModuleSize();

			char szStack[768] = {};
			size_t len = 0;
			for (USHORT i = 0; i < nFrames && len < sizeof(szStack) - 32; i++)
			{
				const uintptr_t a = reinterpret_cast<uintptr_t>(frames[i]);
				int n = 0;
				if (a >= gameBase && a < gameBase + gameSize)
					n = V_snprintf(szStack + len, sizeof(szStack) - len, " 0x%llX", static_cast<unsigned long long>(a - gameBase + 0x140000000ull));
				else if (a >= sdkBase && a < sdkBase + sdkSize)
					n = V_snprintf(szStack + len, sizeof(szStack) - len, " sdk+0x%llX", static_cast<unsigned long long>(a - sdkBase));
				if (n <= 0)
					continue;
				len += static_cast<size_t>(n);
			}
			Warning(eDLL_T::SERVER, "[VM-THREAD] off-thread caller (thread %lu, movement step %d, frame thread %lu, job %llu frame job %llu):%s\n",
				static_cast<unsigned long>(ThreadGetCurrentId()), ParallelMove_InWorkerStep() ? 1 : 0,
				static_cast<unsigned long>(*g_ThreadServerFrameThreadID), static_cast<unsigned long long>(JT_GetCurrentJob()),
				static_cast<unsigned long long>(*g_CurrentServerFrameJobID), szStack);
		}

		return ScriptStatus_t::SCRIPT_ERROR;
	}
#endif // !CLIENT_DLL

	const SQObjectPtr* const f = reinterpret_cast<SQObjectPtr*>(hFunction);

	// Only script closures (OT_CLOSURE) have a SQFunctionProto with profiling
	// metadata. Native closures (OT_NATIVECLOSURE) have a different layout and
	// accessing _function on them reads garbage, causing a crash.
	const SQFunctionProto* fp = nullptr;
	const char* functionName = "(native)";

#ifndef CLIENT_DLL
	if (sq_isclosure(*f))
	{
		const SQClosure* const closure = _closure(*f);
		fp = _funcproto(closure->_function);

		if (fp && sq_isstring(fp->_funcname))
			functionName = _stringval(fp->_funcname);
	}
#else
	(void)f;
#endif

	const bool hasFuncProto = fp != nullptr;
	CFastTimer callTimer;

	// Start a timer for any named function call
	if (hasFuncProto)
		callTimer.Start();

	// NOTE: pArgs and pReturn are most likely of type 'ScriptVariant_t', needs to be reversed.
#ifndef CLIENT_DLL
	HostStates_t iStateBefore = HostStates_t::HS_RUN;
	HostStates_t iNextBefore = HostStates_t::HS_RUN;
	if (g_pHostState && this->GetContext() == SQCONTEXT::SERVER)
	{
		iStateBefore = g_pHostState->m_iCurrentState;
		iNextBefore = g_pHostState->m_iNextState;
	}
#endif // !CLIENT_DLL

	const ScriptStatus_t result = CSquirrelVM__ExecuteFunction(this, hFunction, pArgs, nArgs, pReturn, hScope);

	if (result != SCRIPT_DONE && this->GetContext() == SQCONTEXT::SERVER)
	{
#ifndef CLIENT_DLL
		if (g_pHostState
			&& iStateBefore != HostStates_t::HS_GAME_SHUTDOWN
			&& iNextBefore != HostStates_t::HS_GAME_SHUTDOWN
			&& (g_pHostState->m_iCurrentState == HostStates_t::HS_GAME_SHUTDOWN
				|| g_pHostState->m_iNextState == HostStates_t::HS_GAME_SHUTDOWN))
		{
			g_pHostState->m_iCurrentState = iStateBefore;
			g_pHostState->m_iNextState = iNextBefore;
			Warning(eDLL_T::SERVER,
				"[VM-ERROR] cancelled host shutdown scheduled by '%s'\n",
				functionName);
		}
#endif // !CLIENT_DLL
		if (ServerScriptExecuteError_Callback)
			ServerScriptExecuteError_Callback(functionName);
	}

	if (hasFuncProto)
	{
		// End the timer as soon as possible after the call has completed to make sure the time is accurate.
		callTimer.End();

		const int printMode = script_profile_codecalls.GetInt();

		// If print mode is not "none"
		if (printMode > 0)
		{
			const double durationMS = callTimer.GetDuration().GetMillisecondsF();

			// If printMode is set to "all", or the duration is greater than or equal to one millisecond.
			if (printMode == 2 || (printMode == 1 && durationMS >= 1.f))
				Msg(this->GetNativeContext(), "Script function '%s' took %.3fms\n", functionName, durationMS);
		}
	}

	return result;
}

ScriptStatus_t Script_ExecuteFunction(CSquirrelVM* s, HSCRIPT hFunction, const ScriptVariant_t* const pArgs, unsigned int nArgs, ScriptVariant_t* const pReturn, HSCRIPT hScope)
{
	return s->ExecuteFunction(hFunction, pArgs, nArgs, pReturn, hScope);
}

//---------------------------------------------------------------------------------
// Purpose: executes a code callback
// Input: *name - 
// Output: true on success, false otherwise
//---------------------------------------------------------------------------------
bool CSquirrelVM::ExecuteCodeCallback(const SQChar* const name)
{
	return CSquirrelVM__ExecuteCodeCallback(this, name);
}

//---------------------------------------------------------------------------------
// Purpose: registers a code function
// Input: *binding - 
// useTypeCompiler - 
//---------------------------------------------------------------------------------
SQRESULT CSquirrelVM::RegisterFunction(ScriptFunctionBinding_t* const binding, const bool useTypeCompiler)
{
	SQRESULT results = CSquirrelVM__RegisterFunction(this, binding, useTypeCompiler);
	return results;
}

//---------------------------------------------------------------------------------
// Purpose: Finds a function in the squirrel VM
// Input: *pszFunctionName - 
// *pszFunctionSig - 
// hScope - 
// Output: Function handle on success NULL on failure
//---------------------------------------------------------------------------------
const HSCRIPT CSquirrelVM::FindFunction(const char* const pszFunctionName, const char* const pszFunctionSig, HSCRIPT hScope)
{
	return CSquirrelVM__FindFunction(this, pszFunctionName, pszFunctionSig, hScope);
}

//---------------------------------------------------------------------------------
// Purpose: sets current VM as the global precompiler
// Input: *name - 
// value - 
//---------------------------------------------------------------------------------
void CSquirrelVM::SetAsCompiler(RSON::Node_t* rson)
{
	const SQCONTEXT context = GetContext();
	switch (context)
	{
	case SQCONTEXT::SERVER:
	{
		v_Script_SetServerPrecompiler(context, rson);
		break;
	}
	case SQCONTEXT::CLIENT:
	case SQCONTEXT::UI:
	{
		v_Script_SetClientPrecompiler(context, rson);
		break;
	}
	}
}

//---------------------------------------------------------------------------------
// Purpose: prints the output of each VM to the console
// Input: *sqvm - 
// *fmt - 
//			... - 
//---------------------------------------------------------------------------------
SQRESULT Script_PrintFunc(HSQUIRRELVM v, SQChar* fmt, ...)
{
	eDLL_T remoteContext;
	// We use the sqvm pointer as index for SDK usage as the function prototype has to match assembly.
	// The compiler 'pointer truncation' warning couldn't be avoided, but it's safe to ignore it here.
#pragma warning(push)
#pragma warning(disable : 4302 4311)
	switch (static_cast<SQCONTEXT>(reinterpret_cast<int>(v)))
#pragma warning(pop)
	{
	case SQCONTEXT::SERVER:
		remoteContext = eDLL_T::SCRIPT_SERVER;
		break;
	case SQCONTEXT::CLIENT:
		remoteContext = eDLL_T::SCRIPT_CLIENT;
		break;
	case SQCONTEXT::UI:
		remoteContext = eDLL_T::SCRIPT_UI;
		break;
	case SQCONTEXT::NONE:
		remoteContext = eDLL_T::NONE;
		break;
	default:

		SQCONTEXT scriptContext = v->GetContext();
		switch (scriptContext)
		{
		case SQCONTEXT::SERVER:
			remoteContext = eDLL_T::SCRIPT_SERVER;
			break;
		case SQCONTEXT::CLIENT:
			remoteContext = eDLL_T::SCRIPT_CLIENT;
			break;
		case SQCONTEXT::UI:
			remoteContext = eDLL_T::SCRIPT_UI;
			break;
		default:
			remoteContext = eDLL_T::NONE;
			break;
		}
		break;
	}

	// Determine whether this is an info or warning log.
	const bool bLogLevelOverride = (g_bSQAuxError || (g_bSQAuxBadLogic && v == g_pErrorVM));
	LogLevel_t level = LogLevel_t(script_show_output.GetInt());
	LogType_t type = bLogLevelOverride ? LogType_t::SQ_WARNING : LogType_t::SQ_INFO;

#if !defined(CLIENT_DLL)
	if (type == LogType_t::SQ_INFO && s_bServerPrintsQuiet && remoteContext == eDLL_T::SCRIPT_SERVER &&
		script_playlist_quiet.GetBool() && !AgentLink_IsCapturing() &&
		g_pHostState && g_pHostState->IsRunning())
	{
		return SQ_OK;
	}
#endif // !CLIENT_DLL

#ifdef DEDICATED
	// WriteConsole hitches sim. Mute info only while HS_RUN; load/status still
	// console even when the cvar is 0. SCRIPT ERROR still promotes.
	if (type == LogType_t::SQ_INFO && script_show_output.GetInt() <= 0 && !AgentLink_IsCapturing())
	{
		const bool bInGame = g_pHostState && g_pHostState->IsRunning();
		if (bInGame)
		{
			if (!SpdLog_FileLogsEnabled() && !RCONServer()->WantsConsoleLog())
				return SQ_OK;
		}
		else if (level == LogLevel_t::LEVEL_DISK_ONLY)
			level = LogLevel_t::LEVEL_CONSOLE;
	}
	if (type == LogType_t::SQ_WARNING &&
		level == LogLevel_t::LEVEL_DISK_ONLY &&
		bLogLevelOverride)
	{
		level = LogLevel_t::LEVEL_CONSOLE;
	}
#else
	if (type == LogType_t::SQ_WARNING &&
		level == LogLevel_t::LEVEL_DISK_ONLY)
	{
		level = LogLevel_t::LEVEL_CONSOLE;
	}
#endif

	va_list args;
	va_start(args, fmt);
	if (ModSystem_DevMode() && remoteContext == eDLL_T::SCRIPT_SERVER)
	{
		va_list copy;
		va_copy(copy, args);
		char body[2048];
		body[0] = '\0';
		vsnprintf(body, sizeof(body), fmt ? fmt : "", copy);
		va_end(copy);
		body[sizeof(body) - 1] = '\0';
		if (bLogLevelOverride || strstr(body, "SCRIPT ERROR") != nullptr)
		{
			char szPath[MAX_PATH];
			unsigned long long nLine = 0;
			if (ScriptDev_ExtractErrorSite(body, szPath, sizeof(szPath), nLine) && szPath[0])
			{
				char szMod[64];
				if (!ModSystem_ModIdForPath(szPath, szMod, sizeof(szMod)))
					szMod[0] = '\0';
				char szLine[32];
				if (nLine)
					snprintf(szLine, sizeof(szLine), "%llu", nLine);
				else
					snprintf(szLine, sizeof(szLine), "unknown");
				Msg(eDLL_T::MODSYSTEM, "[MODDEV] runtime error path=%s line=%s mod=%s\n",
					szPath, szLine, szMod[0] ? szMod : "(none)");
			}
		}
	}
	CoreMsgV(type, level, remoteContext, "squirrel_re", fmt, args);
	va_end(args);

	return SQ_OK;
}

//---------------------------------------------------------------------------------
// Purpose: prints the warnings of each VM to the console
// Input: *v -
// nformatstringidx - 
//---------------------------------------------------------------------------------
SQBool Script_WarningFunc(HSQUIRRELVM v, SQInteger nformatstringidx)
{
	SQInteger strLen = 0;
	SQChar* str = nullptr;

	const SQRESULT result = v_sqstd_format(v, nformatstringidx, SQTrue, &strLen, &str);

	const SQCONTEXT scriptContext = v->GetContext();
	eDLL_T remoteContext;

	switch (scriptContext)
	{
	case SQCONTEXT::SERVER:
		remoteContext = eDLL_T::SCRIPT_SERVER;
		break;
	case SQCONTEXT::CLIENT:
		remoteContext = eDLL_T::SCRIPT_CLIENT;
		break;
	case SQCONTEXT::UI:
		remoteContext = eDLL_T::SCRIPT_UI;
		break;
	default:
		remoteContext = eDLL_T::NONE;
		break;
	}

	LogLevel_t level = static_cast<LogLevel_t>(script_show_warning.GetInt());

#ifdef DEDICATED
	// Load-time warnings are the only record of a refused registration when
	// file logs are off. Keep them on the console until the match is running.
	if (level == LogLevel_t::LEVEL_DISK_ONLY)
	{
		const bool bInGame = g_pHostState && g_pHostState->IsRunning();
		if (!bInGame)
			level = LogLevel_t::LEVEL_CONSOLE;
	}
#endif

	CoreMsg(LogType_t::SQ_WARNING, level,
		remoteContext, NO_ERROR, "squirrel_re(warning)", "%s", str);

	return SQ_SUCCEEDED(result);
}

//---------------------------------------------------------------------------------
void VSquirrel::Detour(const bool bAttach) const
{
	DetourSetup(&CSquirrelVM__Init, &CSquirrelVM::Init, bAttach);
	DetourSetup(&CSquirrelVM__DestroySignalEntryListHead, &CSquirrelVM::DestroySignalEntryListHead, bAttach);
	DetourSetup(&CSquirrelVM__ExecuteFunction, &Script_ExecuteFunction, bAttach);

	DetourSetup(&v_Script_PrintFunc, &Script_PrintFunc, bAttach);
	DetourSetup(&v_Script_WarningFunc, &Script_WarningFunc, bAttach);
}
