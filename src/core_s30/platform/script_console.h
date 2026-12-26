#ifndef CORE_S30_SCRIPT_CONSOLE_H
#define CORE_S30_SCRIPT_CONSOLE_H
//=============================================================================//
//
// Purpose: script_client / script_ui console commands on the S30 client, and the
// text runner the agent link shares. Text compiles and runs on the VM it names.
//
//=============================================================================//
#include <cstddef>

enum S30ScriptCtx_t : int
{
	S30SCRIPT_CLIENT = 1,
	S30SCRIPT_UI = 2,
};

// Registers the commands. Before S30ConCommand_RegisterSdkCommands.
bool S30ScriptConsole_Install(void);
// True while the named VM is running (its handle is captured and still live).
bool S30Script_VMRunning(int nCtx);
// Compiles and runs top-level text on the CLIENT or UI VM. Main thread only.
// Returns false with a reason in *ppszWhy.
bool S30Script_RunText(int nCtx, const char* pszText, size_t nLen, const char* pszName, const char** ppszWhy);

#endif // CORE_S30_SCRIPT_CONSOLE_H
