//=============================================================================//
//
// Purpose: Flowstate server chat hooks and the script-facing chat natives.
//
//=============================================================================//
#include "core/stdafx.h"
#include <cmath>
#include <cstring>
#include <string>
#include <vector>
#include "pluginsystem/chat_ui_api.h"
#include "game/server/flowstate_chat.h"
#include "game/server/player.h"
#include "game/server/baseentity.h"
#include "game/server/chatbuilder.h"
#include "game/server/script_error_guard.h"
#include "game/server/vscript_server_natives.h"
#include "engine/server/server.h"
#include "engine/server/vengineserver_impl.h"
#include "vscript/languages/squirrel_re/vsquirrel.h"
#include "tier1/convar.h"
#include "tier1/cvar.h"
#include "tier0/platform.h"
#include "pluginsystem/pluginhost.h"
#include "vscript/script_convar_guard.h"
#include "common/global.h"
#include "common/protocol.h"

struct FlowstateChatCommand_t
{
	std::string name;
	std::string help;
};

static std::vector<FlowstateChatCommand_t> s_commands;
static std::vector<std::string> s_stagedArgs;
static bool s_bMessageHook = false;
static bool s_bHookActive = false;
static bool s_bResultSet = false;
static bool s_bResultBlocked = false;
static std::string s_resultText;

static HSCRIPT s_hCmdFunc = nullptr;
static HSQUIRRELVM s_hCmdVM = nullptr;
static HSCRIPT s_hMsgFunc = nullptr;
static HSQUIRRELVM s_hMsgVM = nullptr;

static ChatUiSlotBuckets s_chatFlood(10.0, 4.0);
static ChatUiSlotBuckets s_uiFlood(20.0, 10.0);
static volatile LONG s_nNextPollId = 0;

bool FlowstateChat_VerbDenied(const char* const pszVerb)
{
	if (!pszVerb || !pszVerb[0])
		return true;

	static const char* const kDeny[] = {
		"script", "script_client", "script_ui", "remap_build",
		"bind", "unbind", "unbindall",
		"exec", "alias", "quit",
		"_setClassVarClient",
		"net_setkey", "net_generatekey", "net_getkey", "sv_netkey",
		"net_tracePayload", "net_dumpWire", "net_useRandomKey",
		"spawnbots", "sv_addbot",
		"kick", "kickid", "ban", "banid", "unban", "banlist_reload",
		"chat_announce",
		"launchplaylist",
		"language",
		"fs_guardLiveMapUnmount",
		"sdk_splitpacket_recv_clamp",
		"bridge_akimbo",
		"akimbo_weapon_can_zoom",
		"bridge_pose_param_ext",
		"bridge_pose_moveyaw",
		"sv_bridge_admin_elevation",
		"sv_bridge_admin_passthrough",
		"fs_stats_url",
		"sv_showhitboxes",
	};

	for (size_t i = 0; i < SDK_ARRAYSIZE(kDeny); i++)
	{
		if (!_stricmp(pszVerb, kDeny[i]))
			return true;
	}

	if (pszVerb[0] == '+' || pszVerb[0] == '-')
		return true;

	return false;
}

static uint64_t PtrFingerprint(const CPlayer* pPlayer)
{
	if (!pPlayer)
		return 0;
	return static_cast<uint64_t>(reinterpret_cast<uintptr_t>(pPlayer))
		^ (pPlayer->GetPlatformUserId() * 0x9E3779B97F4A7C15ull);
}

static double NowSeconds()
{
	return Plat_FloatTime();
}

static void LogChatOnce(const char* pszTag, const char* pszText)
{
	Warning(eDLL_T::SERVER, "[FLOWSTATE] %s %s\n", pszTag, pszText ? pszText : "");
}

bool FlowstateChat_RegisterCommand(const char* pszName, const char* pszHelp)
{
	if (!pszName || !pszName[0] || strlen(pszName) > 32)
		return false;
	char szLower[33];
	size_t nLen = strlen(pszName);
	for (size_t i = 0; i < nLen; ++i)
	{
		char c = pszName[i];
		if (c >= 'A' && c <= 'Z')
			c = static_cast<char>(c - 'A' + 'a');
		szLower[i] = c;
	}
	szLower[nLen] = '\0';
	if (!ChatUi_CommandNameOk(szLower, nLen))
	{
		Warning(eDLL_T::SERVER, "[FLOWSTATE] chat command %s refused: name must be [a-z0-9_]{1,32}\n", pszName);
		return false;
	}
	if (!strcmp(szLower, "help"))
	{
		Warning(eDLL_T::SERVER, "[FLOWSTATE] chat command help refused: built-in\n");
		return false;
	}
	if (g_pCVar && g_pCVar->FindCommandBase(szLower) != nullptr)
	{
		Warning(eDLL_T::SERVER, "[FLOWSTATE] chat command %s refused: engine or SDK command\n", szLower);
		return false;
	}
	if (FlowstateChat_VerbDenied(szLower) || ScriptConVarGuard_IsSecret(szLower) || ScriptConVarGuard_IsWriteLocked(szLower)
		|| PluginHost_OwnsCommandName(szLower))
	{
		Warning(eDLL_T::SERVER, "[FLOWSTATE] chat command %s refused: reserved or denylisted name\n", szLower);
		return false;
	}
	for (size_t i = 0; i < s_commands.size(); ++i)
	{
		if (s_commands[i].name == szLower)
		{
			Warning(eDLL_T::SERVER, "[FLOWSTATE] chat command %s refused: already registered\n", szLower);
			return false;
		}
	}
	if (s_commands.size() >= 64)
	{
		Warning(eDLL_T::SERVER, "[FLOWSTATE] chat command %s refused: 64 names is the limit\n", szLower);
		return false;
	}
	FlowstateChatCommand_t cmd;
	cmd.name = szLower;
	cmd.help = pszHelp ? pszHelp : "";
	if (cmd.help.size() > 256)
		cmd.help.resize(256);
	s_commands.push_back(cmd);
	return true;
}

int FlowstateChat_CommandCount()
{
	return static_cast<int>(s_commands.size());
}

bool FlowstateChat_HasMessageHook()
{
	return s_bMessageHook;
}

bool FlowstateChat_HasAny()
{
	return s_bMessageHook || !s_commands.empty();
}

void FlowstateChat_SetMessageHook(bool bEnabled)
{
	s_bMessageHook = bEnabled;
}

void FlowstateChat_SetResult(bool bBlocked, const char* pszText, size_t nLen)
{
	if (!s_bHookActive)
		return;
	s_bResultSet = true;
	s_bResultBlocked = bBlocked;
	s_resultText.assign(pszText ? pszText : "", nLen);
}

std::vector<std::string> FlowstateChat_StagedArgs()
{
	return s_stagedArgs;
}

void FlowstateChat_ResetVm()
{
	s_commands.clear();
	s_stagedArgs.clear();
	s_bMessageHook = false;
	s_bHookActive = false;
	s_bResultSet = false;
	s_bResultBlocked = false;
	s_resultText.clear();
	s_hCmdFunc = nullptr;
	s_hCmdVM = nullptr;
	s_hMsgFunc = nullptr;
	s_hMsgVM = nullptr;
	s_chatFlood.ResetAll();
	s_uiFlood.ResetAll();
}

bool FlowstateChat_FloodAllows(int nSlot, CPlayer* pPlayer)
{
	const bool bOk = s_chatFlood.Take(nSlot, PtrFingerprint(pPlayer), NowSeconds());
	if (!bOk)
	{
		static uint32_t s_nDropLogs = 0;
		if (++s_nDropLogs <= 8 || (s_nDropLogs % 500) == 0)
			Warning(eDLL_T::SERVER, "[FLOWSTATE] chat flood from slot=%d dropped (%u total)\n", nSlot, s_nDropLogs);
	}
	return bOk;
}

static HSCRIPT ChatCommandFunc()
{
	if (!g_pServerScript)
		return nullptr;
	HSQUIRRELVM const vm = g_pServerScript->GetVM();
	if (!vm)
		return nullptr;
	if (s_hCmdVM != vm)
	{
		s_hCmdVM = vm;
		s_hCmdFunc = nullptr;
	}
	if (!s_hCmdFunc)
		s_hCmdFunc = g_pServerScript->FindFunction("CodeCallback_Flowstate_OnChatCommand", nullptr, nullptr);
	return s_hCmdFunc;
}

static HSCRIPT ChatMessageFunc()
{
	if (!g_pServerScript)
		return nullptr;
	HSQUIRRELVM const vm = g_pServerScript->GetVM();
	if (!vm)
		return nullptr;
	if (s_hMsgVM != vm)
	{
		s_hMsgVM = vm;
		s_hMsgFunc = nullptr;
	}
	if (!s_hMsgFunc)
		s_hMsgFunc = g_pServerScript->FindFunction("CodeCallback_Flowstate_OnChatMessage", nullptr, nullptr);
	return s_hMsgFunc;
}

static bool SendHelpToPlayer(CPlayer* pPlayer)
{
	if (!pPlayer || !pPlayer->IsConnected() || pPlayer->IsBot() || !g_pServer)
		return false;
	const int nEdict = pPlayer->GetEdict();
	if (nEdict < 1 || nEdict > MAX_PLAYERS)
		return false;
	CClient* const pClient = g_pServer->GetClient(nEdict - 1);
	if (!pClient)
		return false;
	bool bAny = false;
	for (const FlowstateChatCommand_t& cmd : s_commands)
	{
		char szLine[512];
		if (cmd.help.empty())
			snprintf(szLine, sizeof(szLine), "!%s", cmd.name.c_str());
		else
			snprintf(szLine, sizeof(szLine), "!%s - %s", cmd.name.c_str(), cmd.help.c_str());
		ChatBuilderSeg_t segs[kChatBuilderMaxSegments];
		memset(segs, 0, sizeof(segs));
		const int nCount = ChatUi_BuildSegments(szLine, 255, 255, 255, segs, kChatBuilderMaxSegments);
		if (nCount > 0 && ChatBuilder_SendToClient(pClient, segs, nCount, false))
			bAny = true;
	}
	return bAny;
}

bool FlowstateChat_TryRunScriptCommand(CPlayer* pPlayer, CClient* pClient, const char* pszText)
{
	if (s_commands.empty() || !pszText)
		return false;
	ChatUiCommand cmd;
	if (!ChatUi_ParseBangCommand(pszText, cmd))
		return false;
	if (cmd.name == "help")
	{
		SendHelpToPlayer(pPlayer);
		return true;
	}
	const FlowstateChatCommand_t* pFound = nullptr;
	for (const FlowstateChatCommand_t& c : s_commands)
	{
		if (c.name == cmd.name)
		{
			pFound = &c;
			break;
		}
	}
	if (!pFound)
		return false;
	if (cmd.bTooManyArgs)
	{
		Warning(eDLL_T::SERVER, "[FLOWSTATE] chat command %s dropped: more than 32 args\n", cmd.name.c_str());
		return true;
	}
	if (!g_pServerScript)
		return true;
	HSCRIPT const hFunc = ChatCommandFunc();
	if (!hFunc)
		return true;
	HSCRIPT const hPlayer = pPlayer ? reinterpret_cast<CBaseEntity*>(pPlayer)->GetScriptInstance() : nullptr;
	std::string cmdName = pFound->name;
	s_stagedArgs = cmd.args;
	ScriptVariant_t args[2];
	args[0] = hPlayer;
	args[1] = cmdName.c_str();
	const bool bOk = ScriptErrorGuard_Execute(hFunc, args, 2, nullptr, "CodeCallback_Flowstate_OnChatCommand");
	s_stagedArgs.clear();
	if (!bOk)
		Warning(eDLL_T::SERVER, "[FLOWSTATE] chat command %s callback error\n", cmdName.c_str());
	return true;
}

bool FlowstateChat_OnChatMessage(CPlayer* pPlayer, const char* pszText, bool bIsTeam,
	std::string& outText, bool& bOutDrop)
{
	outText = pszText ? pszText : "";
	bOutDrop = false;
	if (!s_bMessageHook || !g_pServerScript)
		return false;
	HSCRIPT const hFunc = ChatMessageFunc();
	if (!hFunc)
	{
		LogChatOnce("OnChatMessage missing -- delivering original:", "");
		return false;
	}
	HSCRIPT const hPlayer = pPlayer ? reinterpret_cast<CBaseEntity*>(pPlayer)->GetScriptInstance() : nullptr;
	s_bHookActive = true;
	s_bResultSet = false;
	s_bResultBlocked = false;
	s_resultText = outText;
	ScriptVariant_t args[3];
	args[0] = hPlayer;
	args[1] = outText.c_str();
	args[2] = bIsTeam;
	const bool bOk = ScriptErrorGuard_Execute(hFunc, args, 3, nullptr, "CodeCallback_Flowstate_OnChatMessage");
	s_bHookActive = false;
	if (!bOk)
	{
		LogChatOnce("OnChatMessage callback error -- delivering original:", "");
		outText.assign(pszText ? pszText : "");
		bOutDrop = false;
		return true;
	}
	if (!s_bResultSet)
		return true;
	if (s_bResultBlocked)
	{
		bOutDrop = true;
		return true;
	}
	if (s_resultText != outText)
	{
		ConVar* const pAllowIcons = g_pCVar ? g_pCVar->FindVar("sv_allowIconsInChat") : nullptr;
		const bool bAllowIcons = pAllowIcons && pAllowIcons->GetBool();
		std::string checked;
		const char* pszWhy = "";
		if (!ChatUi_ValidateChatText(s_resultText.data(), s_resultText.size(), bAllowIcons, 255, checked, &pszWhy)
			|| checked.empty())
		{
			Warning(eDLL_T::SERVER, "[FLOWSTATE] edited chat dropped: %s\n", pszWhy[0] ? pszWhy : "empty");
			bOutDrop = true;
			return true;
		}
		outText = checked;
	}
	return true;
}

bool FlowstateChat_PrintToPlayer(CPlayer* pPlayer, const char* pszText, int r, int g, int b)
{
	if (!pPlayer || !pPlayer->IsConnected() || pPlayer->IsBot() || !g_pServer)
		return false;
	const int nEdict = pPlayer->GetEdict();
	if (nEdict < 1 || nEdict > MAX_PLAYERS)
		return false;
	CClient* const pClient = g_pServer->GetClient(nEdict - 1);
	if (!pClient)
		return false;
	ChatBuilderSeg_t segs[kChatBuilderMaxSegments];
	memset(segs, 0, sizeof(segs));
	const int nCount = ChatUi_BuildSegments(pszText, static_cast<uint8_t>(ChatBuilder_ClampColor(r)),
		static_cast<uint8_t>(ChatBuilder_ClampColor(g)), static_cast<uint8_t>(ChatBuilder_ClampColor(b)),
		segs, kChatBuilderMaxSegments);
	if (nCount <= 0)
		return false;
	return ChatBuilder_SendToClient(pClient, segs, nCount, false);
}

void FlowstateChat_Broadcast(const char* pszText, int r, int g, int b)
{
	ChatBuilderSeg_t segs[kChatBuilderMaxSegments];
	memset(segs, 0, sizeof(segs));
	const int nCount = ChatUi_BuildSegments(pszText, static_cast<uint8_t>(ChatBuilder_ClampColor(r)),
		static_cast<uint8_t>(ChatBuilder_ClampColor(g)), static_cast<uint8_t>(ChatBuilder_ClampColor(b)),
		segs, kChatBuilderMaxSegments);
	if (nCount > 0)
		ChatBuilder_Broadcast(segs, nCount, false);
}

bool FlowstateChat_ClientPrint(CPlayer* pPlayer, const char* pszText)
{
	if (!pPlayer || !g_pEngineServer || !FlowstateChat_PlayerCanReceiveUi(pPlayer))
		return false;
	std::string checked;
	const char* pszWhy = "";
	if (!ChatUi_ValidateChatText(pszText, pszText ? strlen(pszText) : 0, true, 512, checked, &pszWhy))
		return false;
	checked.push_back('\n');
	g_pEngineServer->ClientPrintf(pPlayer->GetEdict(), checked.c_str());
	return true;
}

static bool ResolvePlayerClient(CPlayer* pPlayer, CClient*& pClient)
{
	pClient = nullptr;
	if (!pPlayer || !pPlayer->IsConnected() || pPlayer->IsBot() || !g_pServer)
		return false;
	const int nEdict = pPlayer->GetEdict();
	if (nEdict < 1 || nEdict > MAX_PLAYERS)
		return false;
	pClient = g_pServer->GetClient(nEdict - 1);
	if (!pClient || !pClient->IsActive() || pClient->IsFakeClient())
		return false;
	return true;
}

bool FlowstateChat_PlayerCanReceiveUi(CPlayer* pPlayer)
{
	CClient* pClient = nullptr;
	return ResolvePlayerClient(pPlayer, pClient);
}

bool FlowstateChat_UiRateTake(CPlayer* pPlayer)
{
	if (!pPlayer)
		return false;
	const int nSlot = pPlayer->GetEdict() - 1;
	return s_uiFlood.Take(nSlot, PtrFingerprint(pPlayer), NowSeconds());
}

int FlowstateChat_NextPollId()
{
	LONG n = InterlockedIncrement(&s_nNextPollId);
	if (n <= 0)
	{
		InterlockedExchange(&s_nNextPollId, 1);
		n = 1;
	}
	return static_cast<int>(n);
}
