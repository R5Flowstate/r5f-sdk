#ifndef CORE_S30_SDK_COMMANDS_H
#define CORE_S30_SDK_COMMANDS_H
//=============================================================================//
//
// Purpose: client_s30's own console commands.
//
// Handled before a line reaches the engine (S30Console_Submit). Until the S30
// ConVar/ConCommand ABI is verified these live only in the SDK consoles; they
// are not engine ConCommands, so binds and cfg files do not see them.
//
//=============================================================================//

#define S30_MAX_COMMANDS 1024

typedef void (*S30CommandFn_t)(int nArgs, const char* const* ppszArgs);
// Receives the rest of the line after the command name, untokenized.
typedef void (*S30RawCommandFn_t)(const char* pszArgs);

void S30Commands_Register(const char* pszName, const char* pszHelp, S30CommandFn_t pfnCommand);
void S30Commands_RegisterRaw(const char* pszName, const char* pszHelp, S30RawCommandFn_t pfnRaw);
// A plugin's command: refused when the name is taken. Dispatch prefers SDK commands.
bool S30Commands_RegisterPlugin(const char* pszName, const char* pszHelp, S30CommandFn_t pfnCommand);
// A script mod command: name and help are copied and live for the process.
bool S30Commands_RegisterMod(const char* pszName, const char* pszHelp, S30CommandFn_t pfnCommand);
// Drops one plugin command by name (a dev plugin reload); the name becomes free.
bool S30Commands_RemovePlugin(const char* pszName);
// True once after a mod command was added (main thread registers it with the engine).
bool S30Commands_TakeModDirty(void);
bool S30Commands_IsModDirty(void);
bool S30Commands_Exists(const char* pszName);
// The engine already has this name, so a plugin command by that name never runs.
void S30Commands_SetEngineOwned(const char* pszName);
// Runs an SDK command if the line's first token names one; false otherwise.
bool S30Commands_Dispatch(const char* pszLine);
// All registered commands (for engine registration). Returns the count written.
int S30Commands_List(const char** ppszNames, const char** ppszHelp, int nMax);
// Names starting with pszPrefix, for console completion. Returns the count written.
int S30Commands_Complete(const char* pszPrefix, const char** ppszOut, int nMax);
void S30Commands_RegisterBuiltins(void);
// `bridge_connect`. No password: the one in bridge_connect_password, which is then cleared.
void S30Commands_BridgeConnect(const char* pszAddress, const char* pszPassword);

#endif // CORE_S30_SDK_COMMANDS_H
