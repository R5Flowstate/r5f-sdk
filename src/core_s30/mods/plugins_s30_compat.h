#ifndef CORE_S30_PLUGINS_COMPAT_H
#define CORE_S30_PLUGINS_COMPAT_H
//=============================================================================//
//
// Purpose: the SDK interfaces the shared plugin host (pluginsystem/) uses, provided for the S30 client.
//
//=============================================================================//
#include <windows.h>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <string>
#include <vector>
#include <algorithm>

void S30Log(const char* pszFormat, ...);

enum class eDLL_T
{
	ENGINE,
	COMMON,
	MODSYSTEM,
};

#define Msg(ctx, ...) S30Log(__VA_ARGS__)
#define DevMsg(ctx, ...) S30Log(__VA_ARGS__)
#define Warning(ctx, ...) S30Log(__VA_ARGS__)
#define DevWarning(ctx, ...) S30Log(__VA_ARGS__)

#define FCVAR_NONE 0
#define FCVAR_DEVELOPMENTONLY (1 << 1)
#define FCVAR_CLIENTDLL (1 << 3)
#define FCVAR_HIDDEN (1 << 4)
#define FCVAR_ARCHIVE (1 << 7)
#define FCVAR_RELEASE (1 << 19)

class S30PluginCommandLine
{
public:
	const char* CheckParm(const char* pszParm, const char** ppszValue = nullptr) const;
	const char* ParmValue(const char* pszParm, const char* pszDefault) const;
};
S30PluginCommandLine* CommandLine(void);

typedef void (*CrashModuleNotify_t)(HMODULE hModule);
void CrashHandler_SetModuleNotify(CrashModuleNotify_t pfnNotify);

class CCommand
{
public:
	int ArgC(void) const { return m_nArgs; }
	const char* Arg(int i) const { return i >= 0 && i < m_nArgs ? m_ppszArgs[i] : ""; }
	int m_nArgs = 0;
	const char* const* m_ppszArgs = nullptr;
};

class ICommandCallback
{
public:
	virtual void CommandCallback(const CCommand& command) = 0;
};

typedef void (*FnCommandCallback_t)(const CCommand& command);

// An S30 engine ConVar, registered once the engine's convar system is up.
class ConVar
{
public:
	ConVar(const char* pszName, const char* pszDefault, int nFlags, const char* pszHelp);
	int GetInt(void) const;
	float GetFloat(void) const;
	const char* GetString(void) const;
	void SetValue(const char* pszValue);

	const char* m_pszName;
	const char* m_pszDefault;
	const char* m_pszHelp;
	int m_nFlags;
	bool m_bRegistered;
	bool m_bRefused;
	ConVar* m_pNextPending;
};

// An SDK console command; it runs on the game's main thread.
class ConCommand
{
public:
	ConCommand(const char* pszName, ICommandCallback* pCallback, const char* pszHelp, int nFlags);
	ConCommand(const char* pszName, FnCommandCallback_t pfnCallback, const char* pszHelp, int nFlags);

	const char* m_pszName;
	const char* m_pszHelp;
	ICommandCallback* m_pCallback;
	FnCommandCallback_t m_pfnCallback;
	bool m_bRegistered;
	bool m_bDispatch;
	ConCommand* m_pNextPending;
};

class S30PluginCvar
{
public:
	void* FindCommandBase(const char* pszName) const;
};
extern S30PluginCvar* g_pCVar;

// Dev plugin reload: drops a plugin's ConVar or ConCommand from the S30 tables.
bool S30Plugin_DropConVar(ConVar* pVar);
bool S30Plugin_DropConCommand(ConCommand* pCmd);

#endif // CORE_S30_PLUGINS_COMPAT_H
