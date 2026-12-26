//=============================================================================//
//
// Purpose: script_client / script_ui console commands on the S30 client, and the
// text runner the agent link shares.
//
// The engine's file loader compiles whole files: only functions, consts and globals
// are allowed there. Command text goes through the compiler's other mode, the one the
// engine's own script debugger evaluates watch expressions with: it takes statements,
// sets up the compiler's memory itself and leaves a closure on the VM stack, which is
// then called with the root table as "this".
//
//=============================================================================//
#include <windows.h>
#include <cstdint>
#include <cstring>
#include <string>
#include "script_console.h"
#include "bridge_scriptremote.h"
#include "bridge_signon.h"
#include "devmode.h"
#include "hostctl.h"
#include "s30_log.h"
#include "s30_pattern.h"
#include "sdk_commands.h"
#include "script_natives.h"

namespace
{
	const char* const s_pszPatternCompile =
		"48 89 5C 24 10 48 89 6C 24 18 48 89 74 24 20 57 41 56 41 57 48 83 EC 40 4C 8B F1";
	const char* const s_pszPatternCall =
		"48 89 5C 24 10 48 89 6C 24 18 48 89 74 24 20 57 41 56 41 57 48 83 EC 40 48 8B 41 60";
	const char* const s_pszPatternPushObject =
		"48 89 5C 24 10 57 48 83 EC 20 48 8B 02 48 8B DA 48 C1 E8 3B 48 8B F9 83 E8 07 83 F8 01 77 08 48 8B CA E8 "
		"?? ?? ?? ?? 48 8B 03 48 BB 00 00 00 00 00 00 00 48";
	const char* const s_pszPatternPop =
		"85 D2 7E 71 57 48 83 EC 20 48 89 5C 24 30 48 8B F9 48 89 6C 24 38 48 BD 00 00 00 00 00 00 00 48";

	struct ScriptText_t
	{
		const char* pszStart;
		const char* pszEnd;
		const char* pszCursor;
		bool bWide;
	};

	// Below 0: the text did not compile. Otherwise the closure is on the stack.
	typedef int (*Compile_t)(void* hSquirrel, ScriptText_t* pText, const char* pszName, int nParamsFrom, bool bRaiseError);
	// Below 0: the call raised. Takes the arguments off the stack, not the closure.
	typedef int (*Call_t)(void* hSquirrel, unsigned int nArgs, int bReturn, int bRaiseError);
	typedef void (*PushObject_t)(void* hSquirrel, void* pObject);
	typedef void (*Pop_t)(void* hSquirrel, int nCount);
	Compile_t v_Compile = nullptr;
	Call_t v_Call = nullptr;
	PushObject_t v_PushObject = nullptr;
	Pop_t v_Pop = nullptr;

	constexpr ptrdiff_t VM_STACK_TOP = 88;
	constexpr ptrdiff_t VM_LAST_ERROR = 168;
	constexpr ptrdiff_t VM_ROOT_TABLE = 176;
	// An object is a 5 bit type over a 45 bit pointer / 8.
	constexpr int OBJECT_TYPE_SHIFT = 59;
	constexpr uint64_t OBJECT_TYPE_STRING = 10;
	constexpr uint64_t OBJECT_POINTER_MASK = 0x1FFFFFFFFFFFull;
	constexpr ptrdiff_t STRING_TEXT = 36;

	constexpr int SIGNON_NONE = 0;
	constexpr int SIGNON_FULL = 8;
	// Per-VM shared state, indexed by the VM's context byte; v_Compile reads the same table.
	constexpr int COMPILE_TABLE_LEA = 0x46;
	constexpr ptrdiff_t SHARED_COMPILES_OPEN = 16792;
	constexpr ptrdiff_t SHARED_COMPILER = 16800;
	constexpr ptrdiff_t SHARED_COMPILE_FAILED = 17000; // makes the VM skip releasing its objects at shutdown
	constexpr ptrdiff_t SHARED_ERROR_HANDLER = 17008;
	constexpr ptrdiff_t COMPILER_LINE = 36;
	constexpr ptrdiff_t COMPILER_COLUMN = 40;
	void** s_ppShared = nullptr;

	// During a connect the loader thread builds and runs both VMs, and the compiler is
	// one object per VM: a second compile from the main thread corrupts it.
	bool ScriptsLoading(int nCtx)
	{
		const int nSignon = S30Signon_EngineSignonState();
		if (nSignon > SIGNON_NONE && nSignon < SIGNON_FULL)
			return true;
		const uint8_t* const pShared = static_cast<const uint8_t*>(s_ppShared[nCtx]);
		return !pShared || *reinterpret_cast<const volatile int*>(pShared + SHARED_COMPILES_OPEN) != 0;
	}

	std::string LastError(const uint8_t* pVM)
	{
		const uint64_t nObject = *reinterpret_cast<const uint64_t*>(pVM + VM_LAST_ERROR);
		if ((nObject >> OBJECT_TYPE_SHIFT) != OBJECT_TYPE_STRING)
			return "unknown error";
		const char* const pszText = reinterpret_cast<const char*>((nObject & OBJECT_POINTER_MASK) * 8 + STRING_TEXT);
		return std::string(pszText, strnlen(pszText, 512));
	}

	constexpr size_t kTextMax = 64 * 1024;

	bool HasToken(const char* pszLine, const char* pszToken)
	{
		const size_t nLen = strlen(pszToken);
		for (const char* p = pszLine; (p = strstr(p, pszToken)) != nullptr; p += nLen)
		{
			const bool bStart = p == pszLine || p[-1] == ' ' || p[-1] == '\t';
			const char c = p[nLen];
			if (bStart && (c == '\0' || c == ' ' || c == '\t'))
				return true;
		}
		return false;
	}

	void RunCommand(int nCtx, const char* pszArgs, const char* pszCommand)
	{
		if (!S30DevMode_IsEnabled())
		{
			S30Log("%s: developer only (launch with -dev)\n", pszCommand);
			return;
		}
		if (!pszArgs || !*pszArgs)
		{
			S30Log("usage: %s <code>\n", pszCommand);
			return;
		}
		const char* pszWhy = nullptr;
		if (!S30Script_RunText(nCtx, pszArgs, strlen(pszArgs), pszCommand, &pszWhy))
			S30Log("%s: %s\n", pszCommand, pszWhy ? pszWhy : "failed");
	}

	void Cmd_ScriptClient(const char* pszArgs)
	{
		RunCommand(S30SCRIPT_CLIENT, pszArgs, "script_client");
	}

	void Cmd_ScriptUI(const char* pszArgs)
	{
		RunCommand(S30SCRIPT_UI, pszArgs, "script_ui");
	}

	// The retail build dropped the RUI draw gate; the client script's permanent HUD
	// switch is what the dev menu's HUD toggle uses. Fixed text, never the args.
	void Cmd_RuiDrawEnable(const char* pszArgs)
	{
		while (pszArgs && (*pszArgs == ' ' || *pszArgs == '\t'))
			++pszArgs;
		if (!pszArgs || (*pszArgs != '0' && *pszArgs != '1'))
		{
			S30Log("usage: rui_drawEnable <0|1>\n");
			return;
		}
		if (!S30Script_VMRunning(S30SCRIPT_CLIENT))
		{
			S30Log("rui_drawEnable: no client VM (load a map first)\n");
			return;
		}
		const char* const pszText = *pszArgs == '0' ? "DEV_HidePermanentHud()" : "DEV_ShowPermanentHud()";
		const char* pszWhy = nullptr;
		if (!S30Script_RunText(S30SCRIPT_CLIENT, pszText, strlen(pszText), "rui_drawEnable", &pszWhy))
			S30Log("rui_drawEnable: %s\n", pszWhy ? pszWhy : "failed");
	}

	// Reached from binds and cfg; console lines are forwarded before SDK dispatch.
	void Cmd_ScriptServer(const char* pszArgs)
	{
		const std::string line = std::string("script ") + (pszArgs ? pszArgs : "");
		if (S30HostCtl_ForwardLine(line.c_str()))
			return;
		S30Log("script: no local server attached; the server VM runs on the host (script_client and script_ui run here)\n");
	}
}

bool S30ScriptConsole_Install(void)
{
	int nCompile = 0, nCall = 0, nPush = 0, nPop = 0;
	v_Compile = reinterpret_cast<Compile_t>(S30Pattern_FindUnique(s_pszPatternCompile, &nCompile));
	v_Call = reinterpret_cast<Call_t>(S30Pattern_FindUnique(s_pszPatternCall, &nCall));
	v_PushObject = reinterpret_cast<PushObject_t>(S30Pattern_FindUnique(s_pszPatternPushObject, &nPush));
	v_Pop = reinterpret_cast<Pop_t>(S30Pattern_FindUnique(s_pszPatternPop, &nPop));
	if (!v_Compile || !v_Call || !v_PushObject || !v_Pop)
	{
		v_Compile = nullptr;
		S30Log("[SCRIPT-CMD] unresolved (matches: compile %d call %d push %d pop %d) -- script_client and script_ui are off\n",
			nCompile, nCall, nPush, nPop);
		return false;
	}

	const uint8_t* const pLea = reinterpret_cast<const uint8_t*>(v_Compile) + COMPILE_TABLE_LEA; // lea r15, [rip+table]
	if (pLea[0] != 0x4C || pLea[1] != 0x8D || pLea[2] != 0x3D)
	{
		v_Compile = nullptr;
		S30Log("[SCRIPT-CMD] script state table not found -- script_client and script_ui are off\n");
		return false;
	}
	int32_t nRel = 0;
	memcpy(&nRel, pLea + 3, sizeof(nRel));
	s_ppShared = reinterpret_cast<void**>(const_cast<uint8_t*>(pLea) + 7 + nRel);

	S30Commands_RegisterRaw("script_client", "script_client <code> -- run code on the CLIENT VM", Cmd_ScriptClient);
	S30Commands_RegisterRaw("script_ui", "script_ui <code> -- run code on the UI VM", Cmd_ScriptUI);
	S30Commands_RegisterRaw("rui_drawEnable", "rui_drawEnable <0|1> -- hide or show the HUD", Cmd_RuiDrawEnable);
	S30Commands_RegisterRaw("script", "script <code> -- run code on the local server's VM", Cmd_ScriptServer);
	return true;
}

bool S30Script_VMRunning(int nCtx)
{
	if (nCtx != S30SCRIPT_CLIENT && nCtx != S30SCRIPT_UI)
		return false;
	void* const hSquirrel = S30Natives_VMHandle(nCtx);
	bool bUI = false;
	return hSquirrel && S30ScriptRemote_VMForHandle(hSquirrel, &bUI) && bUI == (nCtx == S30SCRIPT_UI);
}

bool S30Script_RunText(int nCtx, const char* pszText, size_t nLen, const char* pszName, const char** ppszWhy)
{
	if (nCtx != S30SCRIPT_CLIENT && nCtx != S30SCRIPT_UI)
	{
		*ppszWhy = "only the CLIENT and UI VMs run here";
		return false;
	}
	if (!v_Compile || !pszText || nLen == 0 || nLen > kTextMax || !pszName)
	{
		*ppszWhy = "empty or oversized script";
		return false;
	}
	if (!S30Script_VMRunning(nCtx))
	{
		*ppszWhy = "that VM is not running";
		return false;
	}
	if (ScriptsLoading(nCtx))
	{
		*ppszWhy = "scripts are still loading, try again when the map is up";
		return false;
	}

	const std::string text(pszText, nLen);
	uint8_t* const pVM = static_cast<uint8_t*>(S30Natives_VMHandle(nCtx));
	const int nTop = *reinterpret_cast<const int*>(pVM + VM_STACK_TOP);
	// The engine's handlers end the session on a script error, and a typo in the console
	// must not. The compiler object is shared and keeps the raise flag it was created
	// with, so its handler is taken out for this one compile instead.
	ScriptText_t reader = { text.c_str(), text.c_str() + text.size(), text.c_str(), false };
	uint8_t* const pShared = static_cast<uint8_t*>(s_ppShared[nCtx]);
	void** const ppHandler = reinterpret_cast<void**>(pShared + SHARED_ERROR_HANDLER);
	void* const pHandler = *ppHandler;
	const uint8_t nFailed = pShared[SHARED_COMPILE_FAILED];
	*ppHandler = nullptr;
	const bool bCompiled = v_Compile(pVM, &reader, pszName, -1, true) >= 0;
	*ppHandler = pHandler;
	pShared[SHARED_COMPILE_FAILED] = nFailed;
	bool bRan = false;
	if (bCompiled)
	{
		v_PushObject(pVM, pVM + VM_ROOT_TABLE);
		bRan = v_Call(pVM, 1, 0, 0) >= 0;
	}
	if (!bCompiled)
	{
		const uint8_t* const pCompiler = *reinterpret_cast<const uint8_t* const*>(pShared + SHARED_COMPILER);
		S30Log("[SCRIPT-CMD] %s: compile error: %s (line %d column %d)\n", pszName, LastError(pVM).c_str(),
			pCompiler ? *reinterpret_cast<const int*>(pCompiler + COMPILER_LINE) : 0,
			pCompiler ? *reinterpret_cast<const int*>(pCompiler + COMPILER_COLUMN) : 0);
	}
	else if (!bRan)
		S30Log("[SCRIPT-CMD] %s: runtime error: %s\n", pszName, LastError(pVM).c_str());
	const int nLeft = *reinterpret_cast<const int*>(pVM + VM_STACK_TOP) - nTop;
	if (nLeft > 0)
		v_Pop(pVM, nLeft);
	if (!bRan)
	{
		*ppszWhy = bCompiled ? "runtime error (see log)" : "compile error (see log)";
		return false;
	}
	return true;
}
