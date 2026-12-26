//=============================================================================//
//
// Purpose: see convar_policy_s30.h. Every SDK guard lever, trust setting and local
// host control lives under a protected prefix, so a new one is covered by its name.
//
//=============================================================================//
#include <windows.h>
#include <cstring>
#include "convar_policy.h"
#include "concommand.h"
#include "s30_log.h"

static const char* const s_pszProtectedPrefixes[] =
{
	"sdk_",
	"bridge_",
	"spire_",
	"demo_",
	"cl_local_",
	"rcon_",
	"cl_rcon_",
	"cl_onlineAuth",
	"curl_",
};

static const char* const s_pszSecrets[] =
{
	"password",
	"rcon_password",
	"rcon_key",
	"sv_rcon_password",
	"sv_password",
	"sv_netkey",
	"bridge_connect_password",
	"cl_onlineAuthToken",
	"cl_onlineAuthTokenSignature1",
	"cl_onlineAuthTokenSignature2",
	"customMatch_playerToken",
	"match_roleToken",
	"backtrace_token",
};

static const char* const s_pszScriptLocked[] =
{
	"sv_cheats",
	"net_encryptionEnable",
	"net_useRandomKey",
	"ssl_verify_peer",
	"cl_nameFilterPath",
};

// Commands a server must never make this client run, whatever their flags.
static const char* const s_pszServerDenied[] =
{
	"script", "script_client", "script_ui", "uiscript_reset",
	"moddev_reload", "plugin_reload",
	"bind", "unbind", "unbindall",
	"exec", "execifexists", "alias", "quit", "exit",
	"rcon",
	"platform_user_id",
	"connect", "silentconnect", "connectAsSpectator", "connectWithKey",
	"map", "map_background", "ss_map", "migrateme",
	"pak_requestload", "pak_requestswap", "pak_requestunload",
	"language", "reload_localization",
	"playlist_reload", "datatable_reload",
	// These write files at a name the sender picks.
	"con_logfile", "con_removeline", "record", "host_writeconfig", "writeid", "writeip",
};

static const char* const s_pszServerSetBlockedPrefixes[] =
{
	"net_", "cl_", "r_", "mat_", "fps_", "host_", "con_", "exec", "bind", "alias",
};

static const char* const s_pszServerDriven[] =
{
	"mp_gamemode", "sv_lobbyType", "sv_players", "sv_forceChatToTeamOnly", "tether_maxvel",
};

static const int FCVAR_REPLICATED = 1 << 13;
static const int FCVAR_CHEAT = 1 << 14;
static const int FCVAR_SERVER_CAN_EXECUTE = 1 << 28;

template <size_t N>
static bool Policy_InList(const char* pszName, const char* const (&ppszList)[N])
{
	for (const char* psz : ppszList)
		if (!_stricmp(pszName, psz))
			return true;
	return false;
}

template <size_t N>
static bool Policy_HasPrefix(const char* pszName, const char* const (&ppszList)[N])
{
	for (const char* psz : ppszList)
		if (!_strnicmp(pszName, psz, strlen(psz)))
			return true;
	return false;
}

static bool Policy_IsProtected(const char* pszName)
{
	return Policy_HasPrefix(pszName, s_pszProtectedPrefixes);
}

bool S30ConVarPolicy_IsSecret(const char* pszName)
{
	return pszName && Policy_InList(pszName, s_pszSecrets);
}

bool S30ConVarPolicy_ScriptMayWrite(const char* pszName)
{
	if (!pszName || !*pszName)
		return true;
	// The server browser hands over the join password here; scripts still cannot read it back.
	if (!_stricmp(pszName, "bridge_connect_password"))
		return true;
	return !Policy_IsProtected(pszName) && !S30ConVarPolicy_IsSecret(pszName) && !Policy_InList(pszName, s_pszScriptLocked);
}

bool S30ConVarPolicy_ServerMayRun(const char* pszName)
{
	if (!pszName || !*pszName)
		return true;
	return !Policy_IsProtected(pszName) && !Policy_InList(pszName, s_pszServerDenied);
}

bool S30ConVarPolicy_ServerMaySet(const char* pszName, int nFlags)
{
	if (!pszName || nFlags < 0 || Policy_IsProtected(pszName) || Policy_HasPrefix(pszName, s_pszServerSetBlockedPrefixes))
		return false;
	if (nFlags & FCVAR_CHEAT)
		return false;
	return (nFlags & FCVAR_REPLICATED) || Policy_InList(pszName, s_pszServerDriven);
}

bool S30ConVarPolicy_MayDefine(const char* pszName)
{
	return pszName && *pszName && !Policy_IsProtected(pszName) && !S30ConVarPolicy_IsSecret(pszName);
}

struct ApplyCounts_t
{
	int nStripped;
	int nKept;
};

static bool Policy_ApplyVisit(const S30ConCommandInfo_t& info, void* pUser)
{
	if (!(info.nFlags & FCVAR_SERVER_CAN_EXECUTE))
		return true;
	ApplyCounts_t& counts = *static_cast<ApplyCounts_t*>(pUser);
	if (S30ConVarPolicy_ServerMayRun(info.pszName))
	{
		++counts.nKept;
		S30LogFile("[CVAR-POLICY] server may run %s\n", info.pszName);
		return true;
	}
	S30ConCommand_ClearFlags(info.pszName, FCVAR_SERVER_CAN_EXECUTE);
	++counts.nStripped;
	S30Log("[CVAR-POLICY] server may no longer run %s\n", info.pszName);
	return true;
}

void S30ConVarPolicy_ApplyToEngine(void)
{
	ApplyCounts_t counts = {};
	S30ConCommand_VisitAll(Policy_ApplyVisit, &counts);
	S30Log("[CVAR-POLICY] server-executable commands: %d stripped, %d kept\n", counts.nStripped, counts.nKept);
}
