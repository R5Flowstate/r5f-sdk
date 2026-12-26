//=============================================================================//
//
// Purpose: the dedi SDK's chat lanes and the server playlist on the S30 client.
//
// S30.1:
//   CBaseHudChat PrintSystem(message, prefix, channel) 0x9A2000 (S21 0x8F2AE0).
//   Playlists_SetCurrentByName(name) 0x3DD340: the E8 at 0x2FF44C in
//   CClientState::SetSignonState (S21 0x2D682B -> 0x3AD7A0).
// svc_ChatBuilder (S3 70) segments go into the chat RichText with their colours, times
// and line breaks, as the S21 client draws them (hud_basechat.cpp).
//
//=============================================================================//
#include <windows.h>
#include <cstdint>
#include <cctype>
#include <cmath>
#include <cstring>
#include <cstdio>
#include <cstdlib>
#include "bridge_hud.h"
#include "bridge_chat.h"
#include "pluginsystem/chat_ui_api.h"
#include "bridge_bits.h"
#include "bridge_handshake.h"
#include "bridge_scriptremote.h"
#include "classvar.h"
#include "concommand.h"
#include "kv.h"
#include "mods.h"
#include "mods_playlists.h"
#include "natives.h"
#include "s30_log.h"
#include "s30_pattern.h"

static const char* const s_pszPatternPrintSystem =
	"48 89 5C 24 ?? 48 89 6C 24 ?? 56 57 41 56 48 81 EC ?? ?? ?? ?? 48 8B 1D";
static const char* const s_pszPatternSetPlaylistCall =
	"E8 ?? ?? ?? ?? 84 C0 75 ?? 4D 8D 86 ?? ?? ?? ?? B9";

typedef void (*PrintSystem_t)(const char* pszMessage, const char* pszPrefix, int nChannel);
typedef char (*SetPlaylist_t)(const char* pszName);

static PrintSystem_t v_PrintSystem = nullptr;
static uint8_t** s_ppChatListHead = nullptr;
static const ptrdiff_t PRINTSYSTEM_LIST_DISP = 24; // rip displacement of the chat list load that ends the pattern

// PrintSystem's loads of the ConVars that time a new line: whether lines fade, how
// long the fade lasts, how long the line stays first.
static const ptrdiff_t PRINTSYSTEM_FADE_ON = 0x108;
static const ptrdiff_t PRINTSYSTEM_FADE_LENGTH = 0x11D;
static const ptrdiff_t PRINTSYSTEM_FADE_SUSTAIN = 0x129;
static const ptrdiff_t CONVAR_FLOAT = 88;
static const ptrdiff_t CONVAR_INT = 92;
static const uint8_t* const* s_ppFadeOn = nullptr;
static const uint8_t* const* s_ppFadeLength = nullptr;
static const uint8_t* const* s_ppFadeSustain = nullptr;

// CBaseHudChat, as PrintSystem walks it.
static const ptrdiff_t CHAT_ACTIVE = 675;
static const ptrdiff_t CHAT_CHANNEL = 748;
static const ptrdiff_t CHAT_RICHTEXT = 760;
static const ptrdiff_t CHAT_NEXT = 768;
// Its RichText vtable, in bytes.
static const ptrdiff_t RICHTEXT_INSERT_CHAR = 2104;
static const ptrdiff_t RICHTEXT_INSERT_STRING = 2112;
static const ptrdiff_t RICHTEXT_INSERT_COLOR = 2288;
static const ptrdiff_t RICHTEXT_INSERT_FADE = 2304;
static const ptrdiff_t ENT_TEAM = 820; // the stock chat line compares this with the local player's

static const ChatUiRun CHAT_NAME_SELF = { 255, 200, 60, "" };
static const ChatUiRun CHAT_NAME_TEAMMATE = { 95, 195, 255, "" };
static const ChatUiRun CHAT_NAME_ENEMY = { 255, 115, 95, "" };
static const ChatUiRun CHAT_TEXT = { 235, 235, 235, "" };
static const ChatUiRun CHAT_ADMIN = { 255, 120, 220, "" };
static SetPlaylist_t v_SetPlaylist = nullptr;

static void Hud_Print(const char* pszRaw, const char* pszPrefix)
{
	// Server text; control bytes forge log lines and reach the chat renderer. UTF-8 stays.
	char szMessage[2048];
	size_t n = 0;
	for (; pszRaw[n] && n + 1 < sizeof(szMessage); ++n)
	{
		const unsigned char c = static_cast<unsigned char>(pszRaw[n]);
		szMessage[n] = c < 0x20 || c == 0x7F ? ' ' : pszRaw[n];
	}
	szMessage[n] = '\0';
	S30Log("[CHAT] %s%s%s\n", pszPrefix, pszPrefix[0] ? " " : "", szMessage);
	if (!v_PrintSystem)
		return;
	__try
	{
		// Any prefix, an empty one too, is followed by ": ".
		v_PrintSystem(szMessage, pszPrefix[0] ? pszPrefix : nullptr, 0);
	}
	__except (EXCEPTION_EXECUTE_HANDLER)
	{
		S30Log("[CHAT] PrintSystem faulted\n");
	}
}

void S30Hud_PrintLine(const char* pszRaw, const char* pszPrefix)
{
	Hud_Print(pszRaw ? pszRaw : "", pszPrefix ? pszPrefix : "");
}

template <typename Fn_t>
static Fn_t Hud_RichTextFn(void* pRichText, const ptrdiff_t nOffset)
{
	return *reinterpret_cast<Fn_t*>(*reinterpret_cast<uint8_t**>(pRichText) + nOffset);
}

static const uint8_t* const* Hud_PrintSystemConVar(const ptrdiff_t nLoad)
{
	const uint8_t* const p = reinterpret_cast<const uint8_t*>(v_PrintSystem) + nLoad;
	if (memcmp(p, "\x48\x8B\x05", 3) != 0) // mov rax, [rip + disp]
		return nullptr;
	int32_t nRel = 0;
	memcpy(&nRel, p + 3, sizeof(nRel));
	return reinterpret_cast<const uint8_t* const*>(p + 7 + nRel);
}

struct HudChatRun_t
{
	uint32_t nColor;
	float flSustain; // 0 = the player's own setting
	float flFade;
	bool bNewLine;
	bool bRainbow;
	wchar_t text[256];
};

static bool Hud_InsertRuns(const HudChatRun_t* pRuns, const int nRuns)
{
	static const uint32_t rainbow[] = { 0xFF0000FF, 0xFF007FFF, 0xFF00FFFF, 0xFF00FF00, 0xFFFF0000, 0xFF82004B, 0xFFD30094 };
	__try
	{
		float flSustain = 0.0f;
		float flLength = 0.0f;
		const bool bFades = *reinterpret_cast<const int*>(*s_ppFadeOn + CONVAR_INT) != 0;
		if (bFades)
		{
			flSustain = *reinterpret_cast<const float*>(*s_ppFadeSustain + CONVAR_FLOAT);
			flLength = *reinterpret_cast<const float*>(*s_ppFadeLength + CONVAR_FLOAT);
		}
		int nGuard = 0;
		for (uint8_t* pChat = *s_ppChatListHead; pChat && nGuard < 16; pChat = *reinterpret_cast<uint8_t**>(pChat + CHAT_NEXT), ++nGuard)
		{
			if (!pChat[CHAT_ACTIVE] || *reinterpret_cast<const int*>(pChat + CHAT_CHANNEL) != 0)
				continue;
			void* const pRichText = *reinterpret_cast<void**>(pChat + CHAT_RICHTEXT);
			if (!pRichText)
				continue;
			Hud_RichTextFn<void (*)(void*, int)>(pRichText, RICHTEXT_INSERT_CHAR)(pRichText, '\n');
			for (int i = 0; i < nRuns; ++i)
			{
				const HudChatRun_t& run = pRuns[i];
				const float flRunSustain = bFades && run.flSustain > 0.0f ? run.flSustain : flSustain;
				const float flRunLength = bFades && run.flFade > 0.0f ? run.flFade : flLength;
				if (i > 0 && run.bNewLine)
					Hud_RichTextFn<void (*)(void*, int)>(pRichText, RICHTEXT_INSERT_CHAR)(pRichText, '\n');
				const int nPieces = run.bRainbow ? static_cast<int>(wcslen(run.text)) : 1;
				for (int c = 0; c < nPieces; ++c)
				{
					const wchar_t letter[2] = { run.text[c], L'\0' };
					Hud_RichTextFn<void (*)(void*, uint32_t)>(pRichText, RICHTEXT_INSERT_COLOR)(pRichText,
						run.bRainbow ? rainbow[c % ARRAYSIZE(rainbow)] : run.nColor);
					Hud_RichTextFn<void (*)(void*, const wchar_t*)>(pRichText, RICHTEXT_INSERT_STRING)(pRichText,
						run.bRainbow ? letter : run.text);
					Hud_RichTextFn<void (*)(void*, float, float)>(pRichText, RICHTEXT_INSERT_FADE)(pRichText, flRunSustain, flRunLength);
				}
			}
		}
		return true;
	}
	__except (EXCEPTION_EXECUTE_HANDLER)
	{
		return false;
	}
}

void S30Hud_PrintRuns(const std::vector<ChatUiRun>& runs)
{
	static const int kRunsMax = 12;
	HudChatRun_t out[kRunsMax];
	std::string plain;
	int nRuns = 0;
	for (const ChatUiRun& run : runs)
	{
		if (run.text.empty() || nRuns >= kRunsMax)
			continue;
		std::string text = run.text;
		for (char& c : text)
		{
			// Control bytes forge log lines and reach the chat renderer. UTF-8 stays.
			const unsigned char u = static_cast<unsigned char>(c);
			if (u < 0x20 || u == 0x7F)
				c = ' ';
		}
		if (!MultiByteToWideChar(CP_UTF8, 0, text.c_str(), -1, out[nRuns].text, 256))
			continue;
		HudChatRun_t& o = out[nRuns++];
		o.nColor = run.r | (run.g << 8) | (run.b << 16) | 0xFF000000u;
		o.flSustain = run.sustainMs / 1000.0f;
		o.flFade = run.fadeMs / 1000.0f;
		o.bNewLine = run.bNewLine;
		o.bRainbow = run.bRainbow;
		if (run.bNewLine && !plain.empty())
			plain += ' ';
		plain += text;
	}
	if (nRuns == 0)
		return;
	if (!s_ppChatListHead)
	{
		Hud_Print(plain.c_str(), "");
		return;
	}
	S30Log("[CHAT] %s\n", plain.c_str());
	if (!Hud_InsertRuns(out, nRuns))
		S30Log("[CHAT] chat line faulted\n");
}

static ChatUiRun Hud_Run(const ChatUiRun& color, const std::string& text)
{
	return { color.r, color.g, color.b, text };
}

void S30Hud_PrintPlayerChat(const int nSenderSlot, const bool bTeamChat, const std::string& name, const std::string& text)
{
	const uint8_t* const pLocal = reinterpret_cast<const uint8_t*>(S30ClassVar_LocalPlayer());
	const uint8_t* const pSender = S30ScriptRemote_EntityByIndex(nSenderSlot); // the wire carries the entity index
	const ChatUiRun* pColor = &CHAT_NAME_ENEMY;
	if (pLocal && pSender == pLocal)
		pColor = &CHAT_NAME_SELF;
	else if (bTeamChat || (pLocal && pSender
		&& *reinterpret_cast<const int*>(pSender + ENT_TEAM) == *reinterpret_cast<const int*>(pLocal + ENT_TEAM)))
		pColor = &CHAT_NAME_TEAMMATE;

	std::vector<ChatUiRun> runs;
	if (!name.empty())
		runs.push_back(Hud_Run(*pColor, (bTeamChat ? "[TEAM] " : "") + name + ": "));
	runs.push_back(Hud_Run(CHAT_TEXT, text));
	S30Hud_PrintRuns(runs);
}

static int Hud_ConVarInt(const char* pszName)
{
	const char* const pszValue = S30ConCommand_GetString(pszName);
	return pszValue ? atoi(pszValue) : 0;
}

// hud_setting_chat: 0 everything, 1 player chat and admin messages only, 2 no chat at all.
bool S30Hud_AllowsPlayerChat(void)
{
	return Hud_ConVarInt("hud_setting_chat") < 2;
}

bool S30Hud_ServerMessageAllowed(bool bAdmin)
{
	const int nMode = Hud_ConVarInt("hud_setting_chat");
	if (nMode >= 2)
		return false;
	if (bAdmin)
		return true;
	return nMode < 1 && !Hud_ConVarInt("hudchat_ignore_server_messages");
}

bool S30Hud_AllowsChatMessage(bool bAdmin, bool bPlayerChat, int nSlot)
{
	if (bPlayerChat)
		return S30Hud_AllowsPlayerChat() && !S30ChatMute_IsSlotMuted(nSlot);
	return S30Hud_ServerMessageAllowed(bAdmin);
}

void S30Hud_RegisterConVars(void)
{
	S30ConCommand_RegisterConVarEx("hudchat_ignore_server_messages", "0", "Disables server messages appearing in the chat box.",
		S30_FCVAR_RELEASE | S30_FCVAR_CLIENTDLL | S30_FCVAR_ARCHIVE, false, 0.0f, false, 0.0f);
	if (!S30ConCommand_RegisterConVar("bridge_playlist_overrides", "1",
		"Apply the server's runtime playlist var overrides (svc_PlaylistOverrides). 0 = ignore them and read the local playlist value."))
		S30Log("[BRIDGE-PLO] bridge_playlist_overrides not registered\n");
	if (!S30ConCommand_RegisterConVar("bridge_playlist_override_allow", "name,map_name",
		"Comma-separated playlist var names the server may override even when the active playlist does not declare them as host settings."))
		S30Log("[BRIDGE-PLO] bridge_playlist_override_allow not registered\n");
}

void S30Hud_SystemSayText(const char* pszPrefix, const char* pszMessage, bool bAdmin)
{
	if (!S30Hud_ServerMessageAllowed(bAdmin))
		return;
	if (S30Chat_HasHook() && S30Chat_QueueSystemSayText(pszPrefix ? pszPrefix : "", pszMessage ? pszMessage : "", bAdmin))
		return;

	char szPrefix[600];
	snprintf(szPrefix, sizeof(szPrefix), "%s%s", bAdmin ? "[ADMIN] " : "", pszPrefix ? pszPrefix : "");
	Hud_Print(pszMessage ? pszMessage : "", szPrefix);
}

void S30Hud_PrintChatBuilder(const ChatUiChatBuilderMsg& msg)
{
	if (msg.bIsPlayerChat)
	{
		S30Hud_PrintPlayerChat(msg.nSenderSlot, msg.bIsTeam, msg.senderName, msg.text);
		return;
	}
	std::vector<ChatUiRun> runs = msg.runs;
	if (msg.bIsAdmin)
	{
		// The tag shares the line and the times of what follows it.
		ChatUiRun tag = Hud_Run(CHAT_ADMIN, "[ADMIN] ");
		if (!runs.empty())
		{
			tag.sustainMs = runs[0].sustainMs;
			tag.fadeMs = runs[0].fadeMs;
			runs[0].bNewLine = false;
		}
		runs.insert(runs.begin(), tag);
	}
	S30Hud_PrintRuns(runs);
}

void S30Hud_ChatBuilder(const uint8_t* p, int nBytes)
{
	// [8 flags (1 admin, 2 player chat)][8 segments <= 8][8 sender slot], then per segment
	// [8 op][8 flags (1 newline)][8 r][8 g][8 b][16 sustain ms][16 fade ms][8 length <= 64][text]
	if (!p || nBytes < 3)
		return;
	const uint8_t nFlags = p[0];
	if (nFlags & 2)
	{
		if (!S30Hud_AllowsPlayerChat() || S30ChatMute_IsSlotMuted(p[2]))
			return;
	}
	else if (!S30Hud_ServerMessageAllowed((nFlags & 1) != 0))
		return;

	ChatUiChatBuilderMsg msg;
	if (!ChatUi_ParseChatBuilder(p, nBytes, msg))
		return;
	if (S30Chat_HasHook() && S30Chat_QueueChatBuilder(msg))
		return;
	S30Hud_PrintChatBuilder(msg);
}

void S30Hud_PlaylistChange(const char* pszName)
{
	// S21Bridge_ApplyServerPlaylist: [A-Za-z0-9_]{1,63}, each new name once, at most 8 per session.
	static char s_szApplied[65];
	static int s_nApplies = 0;
	const size_t nLen = pszName ? strlen(pszName) : 0;
	if (!nLen || nLen > 63)
		return;
	for (size_t i = 0; i < nLen; ++i)
	{
		const char c = pszName[i];
		if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_'))
		{
			S30Log("[PLAYLIST] server playlist name '%s' rejected\n", pszName);
			return;
		}
	}
	if (!strcmp(s_szApplied, pszName) || s_nApplies >= 8 || !v_SetPlaylist)
		return;
	char bOk = 0;
	__try
	{
		bOk = v_SetPlaylist(pszName);
	}
	__except (EXCEPTION_EXECUTE_HANDLER)
	{
		bOk = 0;
	}
	++s_nApplies;
	if (bOk)
		strcpy_s(s_szApplied, pszName);
	S30Log("[PLAYLIST] server playlist '%s' %s\n", pszName, bOk ? "applied" : "not in the client's table (yet)");
}

//-----------------------------------------------------------------------------
// Server playlist var overrides (S3 svc_PlaylistOverrides, 34)
//-----------------------------------------------------------------------------
static const int PLO_MAX_ENTRIES = 64;
static const int PLO_NAME_SIZE = 128;  // wire nameLen must be < this
static const int PLO_VALUE_SIZE = 64;  // wire valueLen must be < this
static const char* const PLO_SETTING_PREFIX = "r5f_setting_";

struct S30PlaylistOverride_t
{
	char szName[PLO_NAME_SIZE];
	char szValue[PLO_VALUE_SIZE];
	bool bAllowlisted;
};
static S30PlaylistOverride_t s_ploTable[PLO_MAX_ENTRIES];
static volatile LONG s_nPloCount = 0;
static volatile LONG s_nPloGen = 0;

void S30PlaylistOverrides_Reset(void)
{
	if (InterlockedExchange(&s_nPloCount, 0) == 0)
		return;
	InterlockedIncrement(&s_nPloGen);
	S30Log("[BRIDGE-PLO] override table cleared\n");
}

static bool Plo_IsSettingDeclName(const char* pszVar)
{
	return pszVar && _strnicmp(pszVar, PLO_SETTING_PREFIX, strlen(PLO_SETTING_PREFIX)) == 0;
}

static bool Plo_NameInCommaList(const char* list, const char* name, size_t nameLen)
{
	if (!list || !list[0] || !name || !nameLen)
		return false;
	const char* p = list;
	while (*p)
	{
		while (*p == ' ' || *p == '\t' || *p == ',')
			++p;
		if (!*p)
			break;
		const char* const start = p;
		while (*p && *p != ',')
			++p;
		size_t tokLen = static_cast<size_t>(p - start);
		while (tokLen > 0 && (start[tokLen - 1] == ' ' || start[tokLen - 1] == '\t'))
			--tokLen;
		if (tokLen == nameLen && !_strnicmp(start, name, tokLen))
			return true;
	}
	return false;
}

static bool s_bPloKvOk = false;
static KvNode_t s_ploKvRoot;
static INIT_ONCE s_ploKvOnce = INIT_ONCE_STATIC_INIT;

static BOOL CALLBACK Plo_LoadKvOnce(PINIT_ONCE, PVOID, PVOID*)
{
	std::string path = S30ModPlaylists_Map("platform/playlists_r5_patch.txt");
	if (path.empty())
		path = S30Mods_InstallRoot() + "platform\\playlists_r5_patch.txt";
	s_bPloKvOk = Kv_ParseFile(path.c_str(), s_ploKvRoot, 8 * 1024 * 1024) && !s_ploKvRoot.children.empty();
	S30Log("[BRIDGE-PLO] playlist patch %s (%s)\n", s_bPloKvOk ? "loaded" : "unreadable", path.c_str());
	return TRUE;
}

static bool Plo_LoadKv(void)
{
	InitOnceExecuteOnce(&s_ploKvOnce, Plo_LoadKvOnce, nullptr, nullptr);
	return s_bPloKvOk;
}

static const KvNode_t* Plo_FindInSection(const KvNode_t& root, const char* pszSection, const char* pszName)
{
	if (root.children.empty() || !pszName || !pszName[0])
		return nullptr;
	const KvNode_t* const pSection = Kv_Find(root.children[0], pszSection);
	if (!pSection)
		return nullptr;
	for (const KvNode_t& child : pSection->children)
	{
		if (!child.children.empty() && !_stricmp(child.key.c_str(), pszName))
			return &child;
	}
	return nullptr;
}

static const KvNode_t* Plo_FindPlaylist(const KvNode_t& root, const char* pszName)
{
	const KvNode_t* p = Plo_FindInSection(root, "Gamemodes", pszName);
	if (!p)
		p = Plo_FindInSection(root, "Playlists", pszName);
	return p;
}

// Walks the playlist and its inherited playlists for a setting declaration.
static const char* Plo_FindDecl(const KvNode_t& root, const char* pszPlaylist, const char* pszDeclName)
{
	const KvNode_t* p = Plo_FindPlaylist(root, pszPlaylist);
	int nDepth = 0;
	while (p && nDepth++ < 16)
	{
		if (const KvNode_t* const pVars = Kv_Find(*p, "vars"))
		{
			const KvNode_t* const pDecl = Kv_Find(*pVars, pszDeclName);
			if (pDecl && !pDecl->value.empty())
				return pDecl->value.c_str();
		}
		const KvNode_t* const pInherit = Kv_Find(*p, "inherit");
		if (!pInherit || pInherit->value.empty())
			break;
		p = Plo_FindPlaylist(root, pInherit->value.c_str());
	}
	return nullptr;
}

static bool Plo_ParseNumber(const char* psz, const bool bInteger, double& out)
{
	if (!psz || !psz[0])
		return false;
	char* pEnd = nullptr;
	if (bInteger)
		out = static_cast<double>(strtoll(psz, &pEnd, 10));
	else
		out = strtod(psz, &pEnd);
	return pEnd && *pEnd == '\0' && std::isfinite(out);
}

// Same value grammar as the playlist host-setting validator: "<type> [args]|<label>".
static bool Plo_ValidateSetting(const char* pszDecl, const char* pszValue, char* pszReason, size_t nReasonSize)
{
	pszReason[0] = '\0';
	if (!pszDecl || !pszValue || !pszValue[0])
	{
		snprintf(pszReason, nReasonSize, "empty value");
		return false;
	}
	for (const char* p = pszValue; *p; ++p)
	{
		const char c = *p;
		if (!isalnum(static_cast<unsigned char>(c)) && c != '_' && c != '.' && c != '-' && c != '+')
		{
			snprintf(pszReason, nReasonSize, "value has a character outside [A-Za-z0-9_.+-]");
			return false;
		}
	}

	char szSpec[256];
	strncpy_s(szSpec, pszDecl, _TRUNCATE);
	if (char* const pBar = strchr(szSpec, '|'))
		*pBar = '\0';

	const char* apszTok[32];
	int nTok = 0;
	char* pCtx = nullptr;
	for (char* pTok = strtok_s(szSpec, " \t", &pCtx); pTok && nTok < 32; pTok = strtok_s(nullptr, " \t", &pCtx))
		apszTok[nTok++] = pTok;
	if (nTok == 0)
	{
		snprintf(pszReason, nReasonSize, "declaration has no type");
		return false;
	}

	const char* const pszType = apszTok[0];
	if (!_stricmp(pszType, "bool"))
	{
		if (!strcmp(pszValue, "0") || !strcmp(pszValue, "1"))
			return true;
		snprintf(pszReason, nReasonSize, "expected 0 or 1");
		return false;
	}
	if (!_stricmp(pszType, "weapon"))
	{
		if (!strcmp(pszValue, "none") || !strncmp(pszValue, "mp_weapon_", sizeof("mp_weapon_") - 1))
			return true;
		snprintf(pszReason, nReasonSize, "expected none or an mp_weapon_ class");
		return false;
	}
	if (!_stricmp(pszType, "choice"))
	{
		for (int i = 1; i < nTok; ++i)
		{
			if (!strcmp(apszTok[i], pszValue))
				return true;
		}
		snprintf(pszReason, nReasonSize, "not one of the declared choices");
		return false;
	}

	const bool bInteger = !_stricmp(pszType, "int");
	if (!bInteger && _stricmp(pszType, "float"))
	{
		snprintf(pszReason, nReasonSize, "unknown setting type '%s'", pszType);
		return false;
	}
	double flMin = 0.0, flMax = 0.0, flValue = 0.0;
	if (nTok < 3 || !Plo_ParseNumber(apszTok[1], bInteger, flMin) || !Plo_ParseNumber(apszTok[2], bInteger, flMax))
	{
		snprintf(pszReason, nReasonSize, "declaration needs '%s <min> <max>'", pszType);
		return false;
	}
	if (!Plo_ParseNumber(pszValue, bInteger, flValue))
	{
		snprintf(pszReason, nReasonSize, "expected %s", bInteger ? "an integer" : "a number");
		return false;
	}
	if (flValue < flMin || flValue > flMax)
	{
		snprintf(pszReason, nReasonSize, "outside %s..%s", apszTok[1], apszTok[2]);
		return false;
	}
	return true;
}

static SRWLOCK s_ploVerdictLock = SRWLOCK_INIT;
static LONG s_ploVerdictGen = -1;
static char s_szPloVerdictPlaylist[64];
static signed char s_ploVerdict[PLO_MAX_ENTRIES];

static bool Plo_Allowed(const LONG index, const char* pszPlaylist)
{
	if (s_ploTable[index].bAllowlisted)
		return true;

	AcquireSRWLockExclusive(&s_ploVerdictLock);
	const LONG gen = s_nPloGen;
	if (gen != s_ploVerdictGen || strcmp(pszPlaylist, s_szPloVerdictPlaylist) != 0)
	{
		s_ploVerdictGen = gen;
		strncpy_s(s_szPloVerdictPlaylist, pszPlaylist, _TRUNCATE);
		memset(s_ploVerdict, -1, sizeof(s_ploVerdict));
	}

	if (s_ploVerdict[index] < 0)
	{
		char szDeclName[160];
		snprintf(szDeclName, sizeof(szDeclName), "%s%s", PLO_SETTING_PREFIX, s_ploTable[index].szName);
		const char* pszDecl = Plo_LoadKv() ? Plo_FindDecl(s_ploKvRoot, pszPlaylist, szDeclName) : nullptr;
		if (!pszDecl)
		{
			if (!_stricmp(s_ploTable[index].szName, "max_players"))
				pszDecl = "int 1 128|Player count";
			else if (!_stricmp(s_ploTable[index].szName, "max_teams"))
				pszDecl = "int 1 126|Team count";
			else if (!_stricmp(s_ploTable[index].szName, "max_team_size"))
				pszDecl = "int 1 128|Squad size";
		}
		char szReason[128] = "";
		const bool bOk = pszDecl && Plo_ValidateSetting(pszDecl, s_ploTable[index].szValue, szReason, sizeof(szReason));
		s_ploVerdict[index] = bOk ? 1 : 0;
		if (bOk)
			S30Log("[BRIDGE-PLO] host setting '%s' = '%s' applied (playlist '%s')\n",
				s_ploTable[index].szName, s_ploTable[index].szValue, pszPlaylist);
		else if (pszDecl)
			S30Log("[BRIDGE-PLO] host setting '%s' = '%s' ignored: %s\n",
				s_ploTable[index].szName, s_ploTable[index].szValue, szReason);
		else
			S30Log("[BRIDGE-PLO] override '%s' ignored: not a setting of playlist '%s' and not in bridge_playlist_override_allow\n",
				s_ploTable[index].szName, pszPlaylist);
	}
	const bool bAllowed = s_ploVerdict[index] == 1;
	ReleaseSRWLockExclusive(&s_ploVerdictLock);
	return bAllowed;
}

const char* S30PlaylistOverrides_Find(const char* pszVar)
{
	if (!pszVar || !pszVar[0])
		return nullptr;
	const LONG count = s_nPloCount;
	if (count <= 0 || count > PLO_MAX_ENTRIES)
		return nullptr;
	const char* const pszApply = S30ConCommand_GetString("bridge_playlist_overrides");
	if (pszApply && pszApply[0] == '0' && pszApply[1] == '\0')
		return nullptr;
	if (Plo_IsSettingDeclName(pszVar))
		return nullptr;

	for (LONG i = 0; i < count; ++i)
	{
		if (_stricmp(s_ploTable[i].szName, pszVar) != 0)
			continue;
		char szPlaylist[64] = "";
		S30Bridge_AcceptedPlaylist(szPlaylist, sizeof(szPlaylist));
		if (!Plo_Allowed(i, szPlaylist))
			return nullptr;
		return s_ploTable[i].szValue;
	}
	return nullptr;
}

bool S30PlaylistOverrides_OnS3Message(S30BitReader_t& r)
{
	const int32_t lenBits = static_cast<int32_t>(r.Read(32));
	if (r.m_bOverflow || lenBits <= 0 || lenBits >= 0x100000 || lenBits > r.BitsLeft())
	{
		S30Log("[BRIDGE-PLO] bad payload length %d (%d bits left) -- stopping this packet\n", lenBits, r.BitsLeft());
		return false;
	}

	const int payloadStart = r.m_nPos;
	const int payloadEnd = payloadStart + lenBits;
	S30BitReader_t p(r.m_pData, (r.m_nTotalBits + 7) / 8, payloadStart);
	p.m_nTotalBits = payloadEnd;

	const uint32_t count = p.Read(8);
	bool truncated = p.m_bOverflow || count > static_cast<uint32_t>(PLO_MAX_ENTRIES);
	if (count > static_cast<uint32_t>(PLO_MAX_ENTRIES))
		S30Log("[BRIDGE-PLO] server sent %u overrides (max %d) -- ignoring\n", count, PLO_MAX_ENTRIES);

	// Publish an empty table first: a reader racing this decode never sees a
	// half-rewritten entry paired with the old count.
	InterlockedExchange(&s_nPloCount, 0);

	const char* pszAllow = S30ConCommand_GetString("bridge_playlist_override_allow");
	if (!pszAllow)
		pszAllow = "name,map_name";

	LONG accepted = 0;
	for (uint32_t i = 0; i < count && !truncated; ++i)
	{
		const uint32_t nameLen = p.Read(8);
		if (p.m_bOverflow || nameLen >= static_cast<uint32_t>(PLO_NAME_SIZE))
		{
			S30Log("[BRIDGE-PLO] entry %u name length %u out of range -- discarding the rest\n", i, nameLen);
			truncated = true;
			break;
		}
		char szName[PLO_NAME_SIZE];
		for (uint32_t c = 0; c < nameLen; ++c)
			szName[c] = static_cast<char>(p.Read(8));
		szName[nameLen] = '\0';

		const uint32_t valueLen = p.Read(8);
		if (p.m_bOverflow || valueLen >= static_cast<uint32_t>(PLO_VALUE_SIZE))
		{
			S30Log("[BRIDGE-PLO] entry %u value length %u out of range -- discarding the rest\n", i, valueLen);
			truncated = true;
			break;
		}
		char szValue[PLO_VALUE_SIZE];
		for (uint32_t c = 0; c < valueLen; ++c)
			szValue[c] = static_cast<char>(p.Read(8));
		szValue[valueLen] = '\0';
		if (p.m_bOverflow)
		{
			S30Log("[BRIDGE-PLO] bitstream overflowed at entry %u -- discarding the rest\n", i);
			truncated = true;
			break;
		}
		if (!szName[0])
			continue;

		bool printable = true;
		for (uint32_t c = 0; c < nameLen && printable; ++c)
		{
			const unsigned char ch = static_cast<unsigned char>(szName[c]);
			if (ch < 32 || ch > 126)
				printable = false;
		}
		for (uint32_t c = 0; c < valueLen && printable; ++c)
		{
			const unsigned char ch = static_cast<unsigned char>(szValue[c]);
			if (ch < 32 || ch > 126)
				printable = false;
		}
		if (!printable)
		{
			S30Log("[BRIDGE-PLO] entry %u dropped -- non-printable name/value\n", i);
			continue;
		}
		if (Plo_IsSettingDeclName(szName))
		{
			S30Log("[BRIDGE-PLO] override '%s' targets a setting declaration -- drop\n", szName);
			continue;
		}

		S30PlaylistOverride_t& entry = s_ploTable[accepted];
		entry.bAllowlisted = Plo_NameInCommaList(pszAllow, szName, nameLen);
		memcpy(entry.szName, szName, nameLen + 1);
		memcpy(entry.szValue, szValue, valueLen + 1);
		++accepted;
	}

	InterlockedIncrement(&s_nPloGen);
	InterlockedExchange(&s_nPloCount, accepted);
	if (accepted > 0)
		Plo_LoadKv();

	// The length prefix is authoritative even on a clean parse.
	r.m_nPos = payloadEnd;

	static LONG s_nPloLastCount = -1;
	if (accepted != s_nPloLastCount || truncated)
	{
		s_nPloLastCount = accepted;
		S30Log("[BRIDGE-PLO] applied %ld override(s) from %d payload bits%s\n",
			accepted, lenBits, truncated ? " (TRUNCATED)" : "");
		for (LONG li = 0; li < accepted; ++li)
			S30Log("[BRIDGE-PLO]   %s = %s\n", s_ploTable[li].szName, s_ploTable[li].szValue);
	}
	return true;
}

void S30Hud_Install(void)
{
	int nPrint = 0, nSet = 0;
	v_PrintSystem = reinterpret_cast<PrintSystem_t>(S30Pattern_FindUnique(s_pszPatternPrintSystem, &nPrint));
	if (v_PrintSystem)
	{
		uint8_t* const pDisp = reinterpret_cast<uint8_t*>(v_PrintSystem) + PRINTSYSTEM_LIST_DISP;
		int32_t nRel = 0;
		memcpy(&nRel, pDisp, sizeof(nRel));
		s_ppFadeOn = Hud_PrintSystemConVar(PRINTSYSTEM_FADE_ON);
		s_ppFadeLength = Hud_PrintSystemConVar(PRINTSYSTEM_FADE_LENGTH);
		s_ppFadeSustain = Hud_PrintSystemConVar(PRINTSYSTEM_FADE_SUSTAIN);
		if (s_ppFadeOn && s_ppFadeLength && s_ppFadeSustain)
			s_ppChatListHead = reinterpret_cast<uint8_t**>(pDisp + 4 + nRel);
		else
			S30Log("[CHAT] line timing unresolved -- chat lines are drawn without colours\n");
	}
	uint8_t* const pCall = S30Pattern_FindUnique(s_pszPatternSetPlaylistCall, &nSet);
	if (pCall)
	{
		int32_t nRel = 0;
		memcpy(&nRel, pCall + 1, sizeof(nRel));
		v_SetPlaylist = reinterpret_cast<SetPlaylist_t>(pCall + 5 + nRel);
	}
	S30Log("[CHAT] PrintSystem 0x%llX (%d matches), Playlists_SetCurrentByName 0x%llX (%d matches)%s\n",
		static_cast<unsigned long long>(v_PrintSystem ? S30Pattern_Rva(reinterpret_cast<void*>(v_PrintSystem)) : 0), nPrint,
		static_cast<unsigned long long>(v_SetPlaylist ? S30Pattern_Rva(reinterpret_cast<void*>(v_SetPlaylist)) : 0), nSet,
		v_PrintSystem ? "" : " -- server chat only in the log");
}
