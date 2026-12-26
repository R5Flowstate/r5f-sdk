//=============================================================================//
//
// Purpose: server browser natives on the S30 UI VM, over the master server
// client (spire_s30) and the bridge connect (bridge_handshake_s30).
//
// The list is fetched on a worker; the VM thread takes the result the next
// time a list native runs, so every index a script reads refers to one
// published list. Listing fields are server-authored text: they are returned
// as strings only and never reach a command line.
//
//=============================================================================//
#include <windows.h>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>
#include "bridge_handshake.h"
#include "bridge_scriptremote.h"
#include "concommand.h"
#include "console.h"
#include "mods.h"
#include "natives.h"
#include "s30_log.h"
#include "script_natives.h"
#include "sdk_commands.h"
#include "spire.h"
#include "launcher_handoff.h"

static const size_t kHandoffTargetMax = 255;
static const size_t kMaxPasswordLen = 127;

static SRWLOCK s_lock = SRWLOCK_INIT;
static volatile LONG s_bInFlight = 0;
static bool s_bPending = false;              // under s_lock
static std::vector<S30Server_t> s_pending;    // under s_lock
static std::string s_pendingMessage;         // under s_lock
static bool s_bPendingSuccess = false;       // under s_lock

// VM thread only.
static std::vector<S30Server_t> s_servers;
static std::string s_message;
static std::string s_clearedPassword;
static bool s_bPasswordCleared = false;

//-----------------------------------------------------------------------------
// List refresh
//-----------------------------------------------------------------------------
static DWORD WINAPI ServerList_Worker(LPVOID)
{
	std::vector<S30Server_t> servers;
	std::string message;
	const bool bSuccess = S30Spire_GetServerList(servers, message);
	if (!bSuccess)
	{
		servers.clear();
		if (message.empty())
			message = "Failed to reach the master server.";
		S30Log("[SERVERBROWSER] list refresh failed: %s\n", message.c_str());
	}
	AcquireSRWLockExclusive(&s_lock);
	s_pending.swap(servers);
	s_pendingMessage.swap(message);
	s_bPendingSuccess = bSuccess;
	s_bPending = true;
	ReleaseSRWLockExclusive(&s_lock);
	return 0;
}

// VM thread: publishes a finished refresh. In flight stays set until the copy
// is taken, so a new request cannot overwrite a result being read.
// The menu learns of it through UICodeCallback_OnServerListRequestCompleted, run
// here on the VM thread after the lock is released (the callback may call back in).
static void ServerList_Drain(void)
{
	bool bPublished = false, bSuccess = false;
	AcquireSRWLockExclusive(&s_lock);
	if (s_bPending)
	{
		s_servers.swap(s_pending);
		s_pending.clear();
		s_message.swap(s_pendingMessage);
		s_pendingMessage.clear();
		bSuccess = s_bPendingSuccess;
		s_bPending = false;
		bPublished = true;
		InterlockedExchange(&s_bInFlight, 0);
	}
	ReleaseSRWLockExclusive(&s_lock);
	if (!bPublished)
		return;

	const std::string message = s_message;
	S30ScriptArg_t args[3] = {};
	args[0].eType = S30ScriptArg_t::BOOL;
	args[0].bBool = bSuccess;
	args[1].eType = S30ScriptArg_t::STRING;
	args[1].pszString = message.c_str();
	args[2].eType = S30ScriptArg_t::INT;
	args[2].nInt = static_cast<int>(s_servers.size());
	const int nResult = S30ScriptRemote_Call(S30ScriptRemote_UIVM(), "UICodeCallback_OnServerListRequestCompleted", args, 3);
	if (nResult == -10)
		S30Log("[SERVERBROWSER] UICodeCallback_OnServerListRequestCompleted missing\n");
	else if (nResult < 0)
		S30Log("[SERVERBROWSER] UICodeCallback_OnServerListRequestCompleted failed (%d)\n", nResult);
}

static const S30Server_t* ServerList_At(const int nIndex)
{
	if (nIndex < 0 || static_cast<size_t>(nIndex) >= s_servers.size())
		return nullptr;
	return &s_servers[static_cast<size_t>(nIndex)];
}

// Raises a script error for an index outside the published list, as S21 did.
static const S30Server_t* ServerList_Checked(HSQUIRRELVM_S30 v, const int nIndex)
{
	const S30Server_t* const pServer = ServerList_At(nIndex);
	if (!pServer)
		S30Sq_Error(v, "Index out of range. (index %d, count %d)", nIndex, static_cast<int>(s_servers.size()));
	return pServer;
}

static bool ServerList_Target(const S30Server_t& server, char* pszOut, size_t nOut)
{
	pszOut[0] = '\0';
	if (server.port <= 0 || server.port > 65535 || server.address.empty())
		return false;
	const char* const pszHost = server.address.c_str();
	const bool bBareV6 = pszHost[0] != '[' && strchr(pszHost, ':');
	const int n = snprintf(pszOut, nOut, bBareV6 ? "[%s]:%d" : "%s:%d", pszHost, server.port);
	return n > 0 && static_cast<size_t>(n) < nOut;
}

static bool ServerList_ModInstalled(const std::string& id)
{
	for (const S30Mod_t* const pMod : S30Mods_Resolved())
	{
		if (pMod && pMod->enabled && !_stricmp(pMod->id.c_str(), id.c_str()))
			return true;
	}
	return false;
}

//-----------------------------------------------------------------------------
// Natives
//-----------------------------------------------------------------------------
static int64_t UIScript_RequestServerList(HSQUIRRELVM_S30 v)
{
	ServerList_Drain();
	if (InterlockedCompareExchange(&s_bInFlight, 1, 0) != 0)
		return S30Sq_ReturnVoid(v);
	const HANDLE hThread = CreateThread(nullptr, 0, ServerList_Worker, nullptr, 0, nullptr);
	if (hThread)
		CloseHandle(hThread);
	else
	{
		s_message = "Could not start the server list request.";
		InterlockedExchange(&s_bInFlight, 0);
	}
	return S30Sq_ReturnVoid(v);
}

static int64_t UIScript_GetServerCount(HSQUIRRELVM_S30 v)
{
	ServerList_Drain();
	return S30Sq_ReturnInt(v, static_cast<int>(s_servers.size()));
}

static int64_t UIScript_IsServerListRequestInFlight(HSQUIRRELVM_S30 v)
{
	ServerList_Drain();
	return S30Sq_ReturnBool(v, s_bInFlight != 0);
}

static int64_t UIScript_GetServerListMessage(HSQUIRRELVM_S30 v)
{
	ServerList_Drain();
	return S30Sq_ReturnString(v, s_message.c_str());
}

#define SERVERLIST_STRING_FIELD(fn, field) \
	static int64_t fn(HSQUIRRELVM_S30 v) \
	{ \
		const S30Server_t* const pServer = ServerList_Checked(v, S30Sq_GetInt(v, 1)); \
		return pServer ? S30Sq_ReturnString(v, pServer->field.c_str()) : -1; \
	}
SERVERLIST_STRING_FIELD(UIScript_GetServerName, name)
SERVERLIST_STRING_FIELD(UIScript_GetServerDescription, description)
SERVERLIST_STRING_FIELD(UIScript_GetServerMap, map)
SERVERLIST_STRING_FIELD(UIScript_GetServerPlaylist, playlist)
#undef SERVERLIST_STRING_FIELD

static int64_t UIScript_GetServerCurrentPlayers(HSQUIRRELVM_S30 v)
{
	const S30Server_t* const pServer = ServerList_Checked(v, S30Sq_GetInt(v, 1));
	return pServer ? S30Sq_ReturnInt(v, pServer->numPlayers) : -1;
}

static int64_t UIScript_GetServerMaxPlayers(HSQUIRRELVM_S30 v)
{
	const S30Server_t* const pServer = ServerList_Checked(v, S30Sq_GetInt(v, 1));
	return pServer ? S30Sq_ReturnInt(v, pServer->maxPlayers) : -1;
}

static int64_t UIScript_GetServerHasPassword(HSQUIRRELVM_S30 v)
{
	const S30Server_t* const pServer = ServerList_Checked(v, S30Sq_GetInt(v, 1));
	return pServer ? S30Sq_ReturnBool(v, pServer->hasPassword) : -1;
}

// The silent getters below return an empty value for a stale index.
static int64_t UIScript_GetServerModsProfile(HSQUIRRELVM_S30 v)
{
	const S30Server_t* const pServer = ServerList_At(S30Sq_GetInt(v, 1));
	return S30Sq_ReturnString(v, pServer ? pServer->modsProfile.c_str() : "");
}

static int64_t UIScript_GetServerRegion(HSQUIRRELVM_S30 v)
{
	const S30Server_t* const pServer = ServerList_At(S30Sq_GetInt(v, 1));
	return S30Sq_ReturnString(v, pServer ? pServer->region.c_str() : "");
}

static int64_t UIScript_GetServerListTickRate(HSQUIRRELVM_S30 v)
{
	const S30Server_t* const pServer = ServerList_At(S30Sq_GetInt(v, 1));
	const int nRate = pServer ? pServer->tickRate : 0;
	return S30Sq_ReturnInt(v, (nRate > 0 && nRate <= 1000) ? nRate : 0);
}

// "ip:port" of the listed server; the stable id the pending-join record keeps.
static int64_t UIScript_GetServerAddress(HSQUIRRELVM_S30 v)
{
	const S30Server_t* const pServer = ServerList_At(S30Sq_GetInt(v, 1));
	char szTarget[kHandoffTargetMax + 1];
	szTarget[0] = '\0';
	if (pServer)
		ServerList_Target(*pServer, szTarget, sizeof(szTarget));
	return S30Sq_ReturnString(v, szTarget);
}

static int64_t UIScript_GetServerRequiredMods(HSQUIRRELVM_S30 v)
{
	const S30Server_t* const pServer = ServerList_At(S30Sq_GetInt(v, 1));
	return S30Sq_ReturnStringArray(v, pServer ? pServer->requiredMods : std::vector<std::string>());
}

static int64_t UIScript_GetServerAllowedMods(HSQUIRRELVM_S30 v)
{
	const S30Server_t* const pServer = ServerList_At(S30Sq_GetInt(v, 1));
	return S30Sq_ReturnStringArray(v, pServer ? pServer->allowedMods : std::vector<std::string>());
}

static int64_t UIScript_GetServerMissingMods(HSQUIRRELVM_S30 v)
{
	const S30Server_t* const pServer = ServerList_At(S30Sq_GetInt(v, 1));
	std::string joined;
	if (pServer)
	{
		for (const std::string& id : pServer->requiredMods)
		{
			if (ServerList_ModInstalled(id))
				continue;
			if (!joined.empty())
				joined += ", ";
			joined += id;
		}
	}
	return S30Sq_ReturnString(v, joined.c_str());
}

static int64_t UIScript_ServerListHasRequiredMods(HSQUIRRELVM_S30 v)
{
	const S30Server_t* const pServer = ServerList_At(S30Sq_GetInt(v, 1));
	bool bHas = pServer != nullptr;
	for (size_t i = 0; bHas && i < pServer->requiredMods.size(); ++i)
		bHas = ServerList_ModInstalled(pServer->requiredMods[i]);
	return S30Sq_ReturnBool(v, bHas);
}

static int64_t UIScript_LauncherHandoffAvailable(HSQUIRRELVM_S30 v)
{
	return S30Sq_ReturnBool(v, S30LauncherHandoff_IsAvailable());
}

static int64_t UIScript_LauncherHandoffJoinListedServer(HSQUIRRELVM_S30 v)
{
	const S30Server_t* const pServer = ServerList_At(S30Sq_GetInt(v, 1));
	char szTarget[kHandoffTargetMax + 1];
	return S30Sq_ReturnBool(v, pServer && ServerList_Target(*pServer, szTarget, sizeof(szTarget)) && S30LauncherHandoff_RequestModJoin(szTarget));
}

static int64_t UIScript_LauncherHandoffRejoinLastServer(HSQUIRRELVM_S30 v)
{
	char szLast[64];
	return S30Sq_ReturnBool(v, S30Bridge_LastConnectHost(szLast, sizeof(szLast)) && S30LauncherHandoff_RequestModJoin(szLast));
}

// The menu sets bridge_connect_password with SetConVarString before a join and
// clears it here; the clear also reaches the convar through the command buffer.
static int64_t UIScript_ClearConnectPassword(HSQUIRRELVM_S30 v)
{
	const char* const pszCurrent = S30ConCommand_GetString("bridge_connect_password");
	s_clearedPassword = pszCurrent ? pszCurrent : "";
	s_bPasswordCleared = true;
	S30Console_SendToEngine("bridge_connect_password \"\"\n");
	return S30Sq_ReturnVoid(v);
}

static int64_t UIScript_ConnectToListedServer(HSQUIRRELVM_S30 v)
{
	const S30Server_t* const pServer = ServerList_Checked(v, S30Sq_GetInt(v, 1));
	if (!pServer)
		return -1;
	char szTarget[kHandoffTargetMax + 1];
	if (!ServerList_Target(*pServer, szTarget, sizeof(szTarget)))
	{
		S30Log("[SERVERBROWSER] listing '%s' has no usable address\n", pServer->name.c_str());
		return S30Sq_ReturnVoid(v);
	}
	const char* pszPassword = S30ConCommand_GetString("bridge_connect_password");
	std::string password = pszPassword ? pszPassword : "";
	if (s_bPasswordCleared && password == s_clearedPassword)
		password.clear();
	s_bPasswordCleared = false;
	s_clearedPassword.clear();
	if (password.size() > kMaxPasswordLen)
		password.clear();

	S30Log("[SERVERBROWSER] joining '%s' at %s%s\n", pServer->name.c_str(), szTarget, password.empty() ? "" : " (password)");
	S30Bridge_ConnectWithPassword(szTarget, password.empty() ? nullptr : password.c_str());
	return S30Sq_ReturnVoid(v);
}

// The main menu's connect dialog. Its `bridge_connect` command did not get here: the engine
// drops a UI script's ClientCommand without CLIENTCMD_CAN_EXECUTE while no server is joined.
static int64_t UIScript_ConnectToServerAddress(HSQUIRRELVM_S30 v)
{
	std::string address;
	if (!S30Sq_GetStringBounded(v, 1, address, kHandoffTargetMax) || address.empty())
	{
		S30Log("[SERVERBROWSER] connect dialog: no usable address\n");
		return S30Sq_ReturnVoid(v);
	}
	S30Commands_BridgeConnect(address.c_str(), nullptr);
	return S30Sq_ReturnVoid(v);
}

void S30ServerList_Register(void)
{
	S30Natives_Add(S30_VM_UI, "RequestServerList", "void", "", UIScript_RequestServerList);
	S30Natives_Add(S30_VM_UI, "GetServerCount", "int", "", UIScript_GetServerCount);
	S30Natives_Add(S30_VM_UI, "GetServerName", "string", "int index", UIScript_GetServerName);
	S30Natives_Add(S30_VM_UI, "GetServerDescription", "string", "int index", UIScript_GetServerDescription);
	S30Natives_Add(S30_VM_UI, "GetServerMap", "string", "int index", UIScript_GetServerMap);
	S30Natives_Add(S30_VM_UI, "GetServerPlaylist", "string", "int index", UIScript_GetServerPlaylist);
	S30Natives_Add(S30_VM_UI, "GetServerCurrentPlayers", "int", "int index", UIScript_GetServerCurrentPlayers);
	S30Natives_Add(S30_VM_UI, "GetServerMaxPlayers", "int", "int index", UIScript_GetServerMaxPlayers);
	S30Natives_Add(S30_VM_UI, "GetServerHasPassword", "bool", "int index", UIScript_GetServerHasPassword);
	S30Natives_Add(S30_VM_UI, "ConnectToListedServer", "void", "int index", UIScript_ConnectToListedServer);
	S30Natives_Add(S30_VM_UI, "ConnectToServerAddress", "void", "string address", UIScript_ConnectToServerAddress);
	S30Natives_Add(S30_VM_UI, "GetServerAddress", "string", "int index", UIScript_GetServerAddress);
	S30Natives_Add(S30_VM_UI, "GetServerModsProfile", "string", "int index", UIScript_GetServerModsProfile);
	S30Natives_Add(S30_VM_UI, "GetServerRegion", "string", "int index", UIScript_GetServerRegion);
	S30Natives_Add(S30_VM_UI, "GetServerListTickRate", "int", "int index", UIScript_GetServerListTickRate);
	S30Natives_Add(S30_VM_UI, "GetServerMissingMods", "string", "int index", UIScript_GetServerMissingMods);
	S30Natives_Add(S30_VM_UI, "ServerListHasRequiredMods", "bool", "int index", UIScript_ServerListHasRequiredMods);
	S30Natives_Add(S30_VM_UI, "LauncherHandoff_IsAvailable", "bool", "", UIScript_LauncherHandoffAvailable);
	S30Natives_Add(S30_VM_UI, "LauncherHandoff_JoinListedServer", "bool", "int index", UIScript_LauncherHandoffJoinListedServer);
	S30Natives_Add(S30_VM_UI, "LauncherHandoff_RejoinLastServer", "bool", "", UIScript_LauncherHandoffRejoinLastServer);
	S30Natives_Add(S30_VM_UI, "GetServerListMessage", "string", "", UIScript_GetServerListMessage);
	S30Natives_Add(S30_VM_UI, "IsServerListRequestInFlight", "bool", "", UIScript_IsServerListRequestInFlight);
	S30Natives_Add(S30_VM_UI, "GetServerRequiredMods", "array< string >", "int index", UIScript_GetServerRequiredMods);
	S30Natives_Add(S30_VM_UI, "GetServerAllowedMods", "array< string >", "int index", UIScript_GetServerAllowedMods);
	S30Natives_Add(S30_VM_UI, "ClearConnectPassword", "void", "", UIScript_ClearConnectPassword);
}
