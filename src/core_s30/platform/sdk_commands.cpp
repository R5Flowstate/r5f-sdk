//=============================================================================//
//
// Purpose: client_s30's own console commands.
//
//=============================================================================//
#include <windows.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include "s30_log.h"
#include "s30_image.h"
#include "console.h"
#include "net_guard.h"
#include "overlay.h"
#include "concommand.h"
#include "identity.h"
#include "bridge_handshake.h"
#include "bridge_signon.h"
#include "bridge_netchan.h"
#include "bridge_scriptremote.h"
#include "sdk_commands.h"

struct S30Command_t
{
	const char* pszName;
	const char* pszHelp;
	S30CommandFn_t pfnCommand;
	S30RawCommandFn_t pfnRaw;
	bool bPlugin;
	bool bEngineOwned;
	bool bRemoved;
};

static const int s_nMaxCommands = S30_MAX_COMMANDS;
// Slots plugins may not take, so SDK commands registered after them still fit.
static const int s_nPluginReserve = 16;
static S30Command_t s_commands[s_nMaxCommands];
static int s_nCommands = 0;
static SRWLOCK s_commandsLock = SRWLOCK_INIT;
static bool s_bModDirty = false;

static int Commands_FindLocked(const char* pszName)
{
	for (int i = 0; i < s_nCommands; ++i)
		if (!s_commands[i].bRemoved && !_stricmp(s_commands[i].pszName, pszName))
			return i;
	return -1;
}

static int Commands_Find(const char* pszName)
{
	if (!pszName)
		return -1;
	AcquireSRWLockShared(&s_commandsLock);
	const int n = Commands_FindLocked(pszName);
	ReleaseSRWLockShared(&s_commandsLock);
	return n;
}

bool S30Commands_Exists(const char* pszName)
{
	return pszName && Commands_Find(pszName) >= 0;
}

bool S30Commands_RegisterPlugin(const char* pszName, const char* pszHelp, S30CommandFn_t pfnCommand)
{
	if (!pszName)
	{
		S30Log("[CMD] plugin command already exists -- not registered\n");
		return false;
	}
	AcquireSRWLockExclusive(&s_commandsLock);
	if (Commands_FindLocked(pszName) >= 0)
	{
		ReleaseSRWLockExclusive(&s_commandsLock);
		S30Log("[CMD] plugin command %s already exists -- not registered\n", pszName);
		return false;
	}
	// The console reads names after the lock is released, so they are copies that are never freed;
	// a reloaded plugin gets its old row back.
	int nRow = 0;
	while (nRow < s_nCommands && !(s_commands[nRow].bRemoved && !_stricmp(s_commands[nRow].pszName, pszName)))
		++nRow;
	const bool bOldRow = nRow < s_nCommands;
	const char* const pszNameCopy = bOldRow ? s_commands[nRow].pszName : _strdup(pszName);
	const char* const pszHelpCopy = bOldRow && !strcmp(s_commands[nRow].pszHelp, pszHelp ? pszHelp : "")
		? s_commands[nRow].pszHelp : _strdup(pszHelp ? pszHelp : "");
	if ((!bOldRow && s_nCommands >= s_nMaxCommands - s_nPluginReserve) || !pszNameCopy || !pszHelpCopy)
	{
		ReleaseSRWLockExclusive(&s_commandsLock);
		S30Log("[CMD] no room for plugin command %s\n", pszName);
		return false;
	}
	s_commands[nRow] = { pszNameCopy, pszHelpCopy, pfnCommand, nullptr, true, false, false };
	if (!bOldRow)
		++s_nCommands;
	s_bModDirty = true;
	ReleaseSRWLockExclusive(&s_commandsLock);
	return true;
}

bool S30Commands_RegisterMod(const char* pszName, const char* pszHelp, S30CommandFn_t pfnCommand)
{
	if (!pszName || !pszName[0])
		return false;
	char* const nameCopy = static_cast<char*>(malloc(strlen(pszName) + 1));
	char* const helpCopy = static_cast<char*>(malloc(strlen(pszHelp ? pszHelp : "") + 1));
	if (!nameCopy || !helpCopy)
	{
		free(nameCopy);
		free(helpCopy);
		return false;
	}
	memcpy(nameCopy, pszName, strlen(pszName) + 1);
	memcpy(helpCopy, pszHelp ? pszHelp : "", strlen(pszHelp ? pszHelp : "") + 1);
	AcquireSRWLockExclusive(&s_commandsLock);
	if (Commands_FindLocked(nameCopy) >= 0 || s_nCommands >= s_nMaxCommands - s_nPluginReserve)
	{
		ReleaseSRWLockExclusive(&s_commandsLock);
		free(nameCopy);
		free(helpCopy);
		return false;
	}
	s_commands[s_nCommands++] = { nameCopy, helpCopy, pfnCommand, nullptr, true, false, false };
	s_bModDirty = true;
	ReleaseSRWLockExclusive(&s_commandsLock);
	return true;
}

bool S30Commands_RemovePlugin(const char* pszName)
{
	if (!pszName)
		return false;
	AcquireSRWLockExclusive(&s_commandsLock);
	for (int i = 0; i < s_nCommands; ++i)
	{
		if (s_commands[i].bRemoved || !s_commands[i].bPlugin || _stricmp(s_commands[i].pszName, pszName) != 0)
			continue;
		s_commands[i].bRemoved = true;
		s_commands[i].bEngineOwned = false;
		ReleaseSRWLockExclusive(&s_commandsLock);
		return true;
	}
	ReleaseSRWLockExclusive(&s_commandsLock);
	return false;
}

bool S30Commands_TakeModDirty(void)
{
	AcquireSRWLockExclusive(&s_commandsLock);
	const bool b = s_bModDirty;
	s_bModDirty = false;
	ReleaseSRWLockExclusive(&s_commandsLock);
	return b;
}

bool S30Commands_IsModDirty(void)
{
	AcquireSRWLockShared(&s_commandsLock);
	const bool b = s_bModDirty;
	ReleaseSRWLockShared(&s_commandsLock);
	return b;
}

void S30Commands_SetEngineOwned(const char* pszName)
{
	AcquireSRWLockExclusive(&s_commandsLock);
	for (int i = 0; i < s_nCommands; ++i)
		if (s_commands[i].bPlugin && !_stricmp(s_commands[i].pszName, pszName))
		{
			s_commands[i].bEngineOwned = true;
			S30Log("[CMD] plugin command %s names an engine command -- the engine keeps it\n", pszName);
		}
	ReleaseSRWLockExclusive(&s_commandsLock);
}

void S30Commands_Register(const char* pszName, const char* pszHelp, S30CommandFn_t pfnCommand)
{
	AcquireSRWLockExclusive(&s_commandsLock);
	if (s_nCommands >= s_nMaxCommands)
	{
		ReleaseSRWLockExclusive(&s_commandsLock);
		S30Log("[CMD] command table full, %s not registered\n", pszName);
		return;
	}
	s_commands[s_nCommands++] = { pszName, pszHelp, pfnCommand, nullptr, false, false, false };
	ReleaseSRWLockExclusive(&s_commandsLock);
}

void S30Commands_RegisterRaw(const char* pszName, const char* pszHelp, S30RawCommandFn_t pfnRaw)
{
	AcquireSRWLockExclusive(&s_commandsLock);
	if (s_nCommands >= s_nMaxCommands)
	{
		ReleaseSRWLockExclusive(&s_commandsLock);
		S30Log("[CMD] command table full, %s not registered\n", pszName);
		return;
	}
	s_commands[s_nCommands++] = { pszName, pszHelp, nullptr, pfnRaw, false, false, false };
	ReleaseSRWLockExclusive(&s_commandsLock);
}

bool S30Commands_Dispatch(const char* pszLine)
{
	// Tokenize into a local copy: whitespace-separated, "quoted" args kept whole.
	char szCopy[1025];
	strncpy_s(szCopy, pszLine, _TRUNCATE);
	const char* ppszArgs[33];
	int nArgs = 0;
	for (char* p = szCopy; *p && nArgs < 33;)
	{
		while (*p == ' ' || *p == '\t')
			++p;
		if (!*p)
			break;
		if (*p == '"')
		{
			ppszArgs[nArgs++] = ++p;
			while (*p && *p != '"')
				++p;
		}
		else
		{
			ppszArgs[nArgs++] = p;
			while (*p && *p != ' ' && *p != '\t')
				++p;
		}
		if (*p)
			*p++ = '\0';
	}
	if (!nArgs)
		return false;

	// SDK commands first; a plugin command never shadows one, nor an engine command.
	int nFound = -1;
	AcquireSRWLockShared(&s_commandsLock);
	for (int nPass = 0; nPass < 2 && nFound < 0; ++nPass)
		for (int i = 0; i < s_nCommands && nFound < 0; ++i)
			if (!s_commands[i].bRemoved && s_commands[i].bPlugin == (nPass == 1) && !s_commands[i].bEngineOwned
				&& !_stricmp(s_commands[i].pszName, ppszArgs[0]))
				nFound = i;
	S30Command_t command = {};
	if (nFound >= 0)
		command = s_commands[nFound];
	ReleaseSRWLockShared(&s_commandsLock);
	if (nFound < 0)
		return false;
	if (command.pfnRaw)
	{
		const char* pszRest = pszLine;
		while (*pszRest && *pszRest != ' ' && *pszRest != '\t')
			++pszRest;
		while (*pszRest == ' ' || *pszRest == '\t')
			++pszRest;
		command.pfnRaw(pszRest);
	}
	else
		command.pfnCommand(nArgs, ppszArgs);
	return true;
}

int S30Commands_List(const char** ppszNames, const char** ppszHelp, int nMax)
{
	int nOut = 0;
	AcquireSRWLockShared(&s_commandsLock);
	for (int i = 0; i < s_nCommands && nOut < nMax; ++i)
	{
		if (s_commands[i].bRemoved)
			continue;
		ppszNames[nOut] = s_commands[i].pszName;
		ppszHelp[nOut] = s_commands[i].pszHelp;
		++nOut;
	}
	ReleaseSRWLockShared(&s_commandsLock);
	return nOut;
}

int S30Commands_Complete(const char* pszPrefix, const char** ppszOut, int nMax)
{
	const size_t nLen = strlen(pszPrefix);
	int nOut = 0;
	AcquireSRWLockShared(&s_commandsLock);
	for (int i = 0; i < s_nCommands && nOut < nMax; ++i)
	{
		if (!s_commands[i].bRemoved && !_strnicmp(s_commands[i].pszName, pszPrefix, nLen))
			ppszOut[nOut++] = s_commands[i].pszName;
	}
	ReleaseSRWLockShared(&s_commandsLock);
	return nOut;
}

//-----------------------------------------------------------------------------
// Built-ins
//-----------------------------------------------------------------------------
static void Cmd_Help(int, const char* const*)
{
	S30Log("SDK commands (everything else goes to the engine):\n");
	for (int i = 0; i < s_nCommands; ++i)
		if (!s_commands[i].bRemoved)
			S30Log("  %-18s %s\n", s_commands[i].pszName, s_commands[i].pszHelp);
}

static void Cmd_Status(int, const char* const*)
{
	const S30Image_t* const pImage = S30Image_Get();
	S30Log("client_s30 on %s\n", pImage ? pImage->pszBuild : "(unknown image)");
	S30Log("  network guard: %ld outbound attempts refused\n", S30NetGuard_BlockedCount());
	S30Log("  overlay: %s, %lld frames presented\n", S30Overlay_IsVisible() ? "open" : "closed", S30Overlay_PresentCount());
	S30Log("  S3 bridge: %s\n", S30Bridge_StateName());
}

static void Cmd_Overlay(int nArgs, const char* const* ppszArgs)
{
	S30Overlay_SetVisible(nArgs > 1 ? atoi(ppszArgs[1]) != 0 : !S30Overlay_IsVisible());
}

static void Cmd_Clear(int, const char* const*)
{
	S30Console_ClearLines();
}

static void Cmd_Screenshot(int nArgs, const char* const* ppszArgs)
{
	char szPath[MAX_PATH];
	if (nArgs > 1)
		strncpy_s(szPath, ppszArgs[1], _TRUNCATE);
	else
	{
		SYSTEMTIME st;
		GetLocalTime(&st);
		CreateDirectoryA("platform\\screenshots", NULL);
		snprintf(szPath, sizeof(szPath), "platform\\screenshots\\s30_%04u%02u%02u_%02u%02u%02u.bmp",
			st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
	}
	S30Overlay_RequestScreenshot(szPath);
}

static void Cmd_Cvar(int nArgs, const char* const* ppszArgs)
{
	if (nArgs < 2)
	{
		S30Log("usage: sdk_cvar <name>\n");
		return;
	}
	if (!S30ConCommand_IsReady())
	{
		S30Log("ICvar not ready yet\n");
		return;
	}
	const int nFlags = S30ConCommand_GetFlags(ppszArgs[1]);
	if (nFlags < 0)
		S30Log("%s: not registered\n", ppszArgs[1]);
	else
		S30Log("%s: registered, flags 0x%08X%s%s\n", ppszArgs[1], nFlags, (nFlags & 2) ? " DEVELOPMENTONLY" : "",
			(nFlags & (1 << 19)) ? " RELEASE" : "");
}

static void Cmd_UnlockDevCvars(int, const char* const*)
{
	if (!S30ConCommand_IsReady())
	{
		S30Log("ICvar not ready yet\n");
		return;
	}
	S30ConCommand_UnlockDevelopmentOnly();
}

static void Cmd_Cbuf(int nArgs, const char* const* ppszArgs)
{
	char szText[1024] = {};
	for (int i = 1; i < nArgs; ++i)
	{
		if (i > 1)
			strncat_s(szText, " ", _TRUNCATE);
		strncat_s(szText, ppszArgs[i], _TRUNCATE);
	}
	if (!S30Console_SendToEngine(szText))
		S30Log("Cbuf_AddText unresolved\n");
}

static void Cmd_Identity(int, const char* const*)
{
	S30Identity_Print();
}

void S30Commands_BridgeConnect(const char* pszAddress, const char* pszPassword)
{
	char szPassword[160] = {};
	bool bFromConvar = false;
	if (pszPassword)
		strncpy_s(szPassword, pszPassword, _TRUNCATE);
	else
	{
		// The launcher's fresh-launch pair sets +bridge_connect_password before +connect.
		const char* const pszConvar = S30ConCommand_GetString("bridge_connect_password");
		if (pszConvar && *pszConvar)
		{
			strncpy_s(szPassword, pszConvar, _TRUNCATE);
			bFromConvar = true;
		}
	}
	S30Bridge_ConnectWithPassword(pszAddress, szPassword[0] ? szPassword : nullptr);
	if (bFromConvar)
		S30Console_SendToEngine("bridge_connect_password \"\"\n");
	SecureZeroMemory(szPassword, sizeof(szPassword));
}

static void Cmd_BridgeConnect(int nArgs, const char* const* ppszArgs)
{
	S30Commands_BridgeConnect(nArgs > 1 ? ppszArgs[1] : "127.0.0.1:37015", nArgs > 2 ? ppszArgs[2] : nullptr);
}

static void Cmd_BridgeDisconnect(int, const char* const*)
{
	S30Bridge_Disconnect();
}

static void Cmd_BridgeLeft(int, const char* const*)
{
	S30Bridge_OnLeft();
}

static void Cmd_ClientState(int, const char* const*)
{
	S30Signon_PrintClientState();
}

static void Cmd_Netchan(int, const char* const*)
{
	S30Netchan_PrintStatus();
}

static void Cmd_DtDump(int nArgs, const char* const* ppszArgs)
{
	S30Netchan_DumpSchema(nArgs > 1 ? ppszArgs[1] : "platform/s30_dt_schema.txt");
}

static void Cmd_ScriptCall(int nArgs, const char* const* ppArgs)
{
	if (nArgs < 2)
	{
		S30Log("usage: sdk_script_call <client script function>\n");
		return;
	}
	S30ScriptRemote_QueueClientCall(ppArgs[1]);
}

void S30Commands_RegisterBuiltins(void)
{
	S30Commands_Register("bridge_connect", "bridge_connect [ip:port] [password] -- S3 dedi handshake (default 127.0.0.1:37015)", Cmd_BridgeConnect);
	S30Commands_Register("bridge_disconnect", "reset the S3 bridge handshake", Cmd_BridgeDisconnect);
	S30Commands_Register("bridge_left", "queued by bridge_disconnect: the engine has left the server", Cmd_BridgeLeft);
	S30Commands_Register("sdk_clstate", "client state 0: signon, server address, netchannel, bridge routes", Cmd_ClientState);
	S30Commands_Register("sdk_dt_dump", "sdk_dt_dump [path] -- write every RecvTable/RecvProp and ClientClass (default platform/s30_dt_schema.txt)", Cmd_DtDump);
	S30Commands_Register("sdk_netchan", "S3 netchannel bridge: packets, nonce, signon rungs, dispatch counts", Cmd_Netchan);
	S30Commands_Register("sdk_script_call", "sdk_script_call <name> -- run a no-argument CLIENT script function (engine thread, next snapshot)", Cmd_ScriptCall);
	S30Commands_Register("sdk_identity", "show the offline platform identity (Nucleus id, tokens)", Cmd_Identity);
	S30Commands_Register("sdk_cbuf", "sdk_cbuf <text> -- send text to the engine command buffer, skipping SDK commands", Cmd_Cbuf);
	S30Commands_Register("sdk_cvar", "sdk_cvar <name> -- whether an engine command/convar exists, and its flags", Cmd_Cvar);
	S30Commands_Register("sdk_unlock_devcvars", "clear DEVELOPMENTONLY/HIDDEN on all engine commands and convars", Cmd_UnlockDevCvars);
	S30Commands_Register("sdk_help", "list SDK commands", Cmd_Help);
	S30Commands_Register("sdk_status", "SDK build, network guard and overlay state", Cmd_Status);
	S30Commands_Register("sdk_overlay", "sdk_overlay [0|1] -- show or hide the overlay (also ` or F10)", Cmd_Overlay);
	S30Commands_Register("clear", "clear the overlay console", Cmd_Clear);
	S30Commands_Register("sdk_screenshot", "sdk_screenshot [path.bmp] -- save the next frame, overlay included", Cmd_Screenshot);
}
