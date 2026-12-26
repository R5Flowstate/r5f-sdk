//=============================================================================//
//
// Purpose: core Flowstate natives on the S30 CLIENT and UI VMs: platform
// identity, connection ping, chat mutes and the installed mod list.
//
// S30.1 facts:
//   0x2EF330  ping in ms for the performance HUD: the client netchan's latency
//             (+0x21FC) less one frame, 0 unless signon is FULL (8).
//
//=============================================================================//
#include <windows.h>
#include <climits>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>
#include "concommand.h"
#include "identity.h"
#include "listen_host.h"
#include "pak_mods.h"
#include "pak_preload.h"
#include "mods.h"
#include "mod_sync.h"
#include "natives.h"
#include "s30_log.h"
#include "s30_pattern.h"
#include "script_natives.h"

static const char* const s_pszPatternSPing =
	"48 8B 05 ?? ?? ?? ?? 48 85 C0 74 ?? 83 3D ?? ?? ?? ?? 08 75 ?? F3 0F 10 80 ?? ?? 00 00 F3 0F 10 0D ?? ?? ?? ?? F3 0F 5E 0D";
static int (*v_NetGetSPing)(void) = nullptr;

static const int kChatMaxSenderSlots = 256;
static volatile bool s_bChatMuted[kChatMaxSenderSlots] = {};

void S30NativeFamilies_Register(void)
{
	S30NativesCore_Register();
	S30ServerList_Register();
	S30Eula_Register();
	S30LocalStore_Register();
	S30UpdateCheck_Register();
	S30AimTOnline_Register();
	S30LobbyModes_Register();
	S30ModManager_Register();
	S30LocalLobby_Register();
	S30AgentLink_Register();
	S30MapEditPaks_Register();
}

//-----------------------------------------------------------------------------
// Identity and ping (UI)
//-----------------------------------------------------------------------------
// ePlatformIdentity in script: NOT_REQUIRED 0, PENDING 1, READY 2, SLOW 3.
static int64_t UIScript_GetPlatformIdentityState(HSQUIRRELVM_S30 v)
{
	return S30Sq_ReturnInt(v, S30Identity_State());
}

static int64_t UIScript_SdkPaksWaitLoaded(HSQUIRRELVM_S30 v)
{
	const bool bLoaded = S30PakPreload_WaitSdkPaks();
	S30LocalLobby_OnUiReady();
	S30ModSync_OnUiReady();
	return S30Sq_ReturnBool(v, bLoaded);
}

static int64_t UIScript_ModSyncIsRejoining(HSQUIRRELVM_S30 v)
{
	return S30Sq_ReturnBool(v, S30ModSync_IsRejoining());
}

static int64_t UIScript_GetConnectionPingMs(HSQUIRRELVM_S30 v)
{
	int nPing = v_NetGetSPing ? v_NetGetSPing() : 0;
	if (nPing < 0)
		nPing = 0;
	else if (nPing > 9999)
		nPing = 9999;
	return S30Sq_ReturnInt(v, nPing);
}

//-----------------------------------------------------------------------------
// Chat mutes (CLIENT)
//-----------------------------------------------------------------------------
bool S30ChatMute_IsSlotMuted(const int nSlot)
{
	return nSlot >= 0 && nSlot < kChatMaxSenderSlots && s_bChatMuted[nSlot];
}

static int64_t ClientScript_SetChatMutedSlot(HSQUIRRELVM_S30 v)
{
	const int nSlot = S30Sq_GetInt(v, 1);
	if (nSlot >= 0 && nSlot < kChatMaxSenderSlots)
		s_bChatMuted[nSlot] = S30Sq_GetBool(v, 2);
	return S30Sq_ReturnVoid(v);
}

static int64_t ClientScript_IsChatMutedSlot(HSQUIRRELVM_S30 v)
{
	return S30Sq_ReturnBool(v, S30ChatMute_IsSlotMuted(S30Sq_GetInt(v, 1)));
}

static int64_t ClientScript_ClearChatMutes(HSQUIRRELVM_S30 v)
{
	for (int i = 0; i < kChatMaxSenderSlots; ++i)
		s_bChatMuted[i] = false;
	return S30Sq_ReturnVoid(v);
}

//-----------------------------------------------------------------------------
// Installed mods (CLIENT and UI)
//-----------------------------------------------------------------------------
static void Core_AppendField(std::string& rec, const char* pszValue)
{
	if (!rec.empty())
		rec += '|';
	for (const char* p = pszValue ? pszValue : ""; *p; ++p)
		rec += (*p == '|' || *p == '\n' || *p == '\r') ? ' ' : *p;
}

// id|name|version|author|realm|state|enabled|hasScripts|order
static int64_t SharedScript_GetInstalledMods(HSQUIRRELVM_S30 v)
{
	std::vector<std::string> records;
	for (const S30Mod_t* const pMod : S30Mods_Resolved())
	{
		if (!pMod)
			continue;
		char szOrder[16];
		snprintf(szOrder, sizeof(szOrder), "%d", pMod->loadOrder == INT_MAX ? -1 : pMod->loadOrder);
		std::string rec;
		Core_AppendField(rec, pMod->id.c_str());
		Core_AppendField(rec, pMod->name.c_str());
		Core_AppendField(rec, pMod->version.c_str());
		Core_AppendField(rec, pMod->author.c_str());
		Core_AppendField(rec, "both"); // the S30 mod record keeps no realm
		Core_AppendField(rec, pMod->enabled ? "loaded" : "disabled");
		Core_AppendField(rec, pMod->enabled ? "1" : "0");
		Core_AppendField(rec, pMod->hasScripts ? "1" : "0");
		Core_AppendField(rec, szOrder);
		records.push_back(std::move(rec));
	}
	return S30Sq_ReturnStringArray(v, records);
}

static int64_t SharedScript_GetModItemFlavors(HSQUIRRELVM_S30 v)
{
	std::string root;
	if (!S30Sq_GetStringBounded(v, 1, root, 32))
		return S30Sq_ReturnStringArray(v, {});
	return S30Sq_ReturnStringArray(v, S30Mods_ItemFlavorRecords(root.c_str()));
}

static int64_t SharedScript_PakFileIsInstalled(HSQUIRRELVM_S30 v)
{
	std::string name;
	if (!S30Sq_GetStringBounded(v, 1, name, 96))
		return S30Sq_ReturnBool(v, false);
	return S30Sq_ReturnBool(v, S30PakMods_PakInstalled(name.c_str()));
}

// Script print() output does not reach the log on the S30 CLIENT and UI VMs; this does.
static int64_t SharedScript_SdkLog(HSQUIRRELVM_S30 v)
{
	static constexpr LONG kMaxLines = 2000;
	static volatile LONG s_nLines = 0;

	std::string text;
	if (!S30Sq_GetStringBounded(v, 1, text, 480))
		return S30Sq_ReturnVoid(v);

	const LONG nLine = InterlockedIncrement(&s_nLines);
	if (nLine <= kMaxLines)
		S30Log("%s\n", text.c_str());
	else if (nLine == kMaxLines + 1)
		S30Log("[SCRIPT-LOG] line cap reached; further SdkLog calls are dropped\n");
	return S30Sq_ReturnVoid(v);
}

void S30NativesCore_Register(void)
{
	int nMatches = 0;
	v_NetGetSPing = reinterpret_cast<decltype(v_NetGetSPing)>(S30Pattern_FindUnique(s_pszPatternSPing, &nMatches));
	if (!v_NetGetSPing)
		S30Log("[NATIVES] connection ping unresolved (%d matches); GetConnectionPingMs reads 0\n", nMatches);

	S30Natives_Add(S30_VM_UI, "GetPlatformIdentityState", "int", "", UIScript_GetPlatformIdentityState);
	S30Natives_Add(S30_VM_UI, "GetConnectionPingMs", "int", "", UIScript_GetConnectionPingMs);
	S30Natives_Add(S30_VM_UI, "SdkPaks_WaitLoaded", "bool", "", UIScript_SdkPaksWaitLoaded);
	S30Natives_Add(S30_VM_UI, "ModSync_IsRejoining", "bool", "", UIScript_ModSyncIsRejoining);
	S30Natives_Add(S30_VM_CLIENT, "SetChatMutedSlot", "void", "int slot, bool muted", ClientScript_SetChatMutedSlot);
	S30Natives_Add(S30_VM_CLIENT, "IsChatMutedSlot", "bool", "int slot", ClientScript_IsChatMutedSlot);
	S30Natives_Add(S30_VM_CLIENT, "ClearChatMutes", "void", "", ClientScript_ClearChatMutes);
	S30Natives_Add(S30_VM_CLIENT | S30_VM_UI, "GetInstalledMods", "array< string >", "", SharedScript_GetInstalledMods);
	S30Natives_Add(S30_VM_CLIENT | S30_VM_UI, "SdkLog", "void", "string text", SharedScript_SdkLog);
	S30Natives_Add(S30_VM_CLIENT | S30_VM_UI, "GetModItemFlavors", "array< string >", "string root", SharedScript_GetModItemFlavors);
	S30Natives_Add(S30_VM_CLIENT | S30_VM_UI, "PakFile_IsInstalled", "bool", "string name", SharedScript_PakFileIsInstalled);
}

// Script-read convars the S21 client defined. Called once ICvar is ready. The lobby
// picks are archived, so they persist across launches as on S21.
void S30NativeFamilies_RegisterConVars(void)
{
	const int nRelease = S30_FCVAR_RELEASE | S30_FCVAR_CLIENTDLL;
	const int nArchived = nRelease | S30_FCVAR_ARCHIVE;
	int n = 0;
	n += S30ConCommand_RegisterConVarEx("bridge_connect_password", "", "Join password for the next server browser connect.",
		nRelease, false, 0.0f, false, 0.0f);
	n += S30ConCommand_RegisterConVarEx("cl_lobby_mode", "", "Mode family last picked in the lobby.", nArchived, false, 0.0f, false, 0.0f);
	n += S30ConCommand_RegisterConVarEx("cl_lobby_mode_maps", "", "Map last picked per mode family in the lobby (family=map;...).",
		nArchived, false, 0.0f, false, 0.0f);
	n += S30ConCommand_RegisterConVarEx("cl_lobby_host_settings", "",
		"Match settings last picked per playlist in the lobby (playlist/var=value;...).", nArchived, false, 0.0f, false, 0.0f);
	n += S30NativeFamilies_RegisterLobbyConVars();

	static const struct { const char* name; const char* value; const char* help; bool archived; } kScriptVars[] =
	{
		{ "hud_setting_healthbar_style", "0", "Enemy health bar style: 0=Recon, 1=Flowstate, 2=Disabled.", true },
		{ "hud_setting_input_overlay", "0", "Input overlay: 0=Off, 1=Auto, 2=Keyboard and mouse, 3=Xbox controller, 4=PlayStation controller.", true },
		{ "cl_recoil_practice", "0", "Recoil practice HUD.", false },
		{ "cl_recoil_practice_hitbox_radius", "7", "Radius in inches of the target zone a shot must land in to count as on target.", true },
		{ "cl_recoil_practice_scale", "6", "Magnification of the impacts and hit zone around the crosshair; 1 is true scale.", true },
		{ "cl_recoil_practice_deep", "0", "Recoil practice spray report between sprays.", false },
		{ "fs_1v1_startinrest", "0", "1v1: start in the rest room.", true },
		{ "fs_1v1_ibmm", "0", "1v1: input based matchmaking.", true },
		{ "fs_1v1_acceptchallenges", "1", "1v1: accept challenges.", true },
		{ "fs_1v1_showinputbanner", "1", "1v1: show the opponent input banner.", true },
		{ "fs_1v1_showvsui", "1", "1v1: show the versus UI.", true },
		{ "fs_1v1_camo", "0", "1v1: camo choice.", true },
		{ "fs_1v1_camo_seeded", "0", "1v1: camo choice was seeded.", true },
		{ "fs_1v1_maxenemylatency", "999", "1v1: highest opponent latency.", true },
		{ "fs_1v1_maxibmmtime", "3", "1v1: input matchmaking wait.", true },
		{ "autoplayer_gameplay_mode", "0", "Autoplayer gameplay mode.", false },
	};
	for (const auto& var : kScriptVars)
		n += S30ConCommand_RegisterConVarEx(var.name, var.value, var.help, var.archived ? nArchived : nRelease, false, 0.0f, false, 0.0f);

	S30Log("[NATIVES] %d native convars registered\n", n);
}
