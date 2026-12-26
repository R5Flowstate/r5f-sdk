//=============================================================================//
//
// Purpose: Discord Rich Presence. See discord_s30.h.
//
// Every Discord call runs on the presence thread; the transport is not
// thread-safe and nothing else touches it.
//
//=============================================================================//
#include <windows.h>
#include <cstring>
#include <ctime>
#include "discord.h"
#include "discord_compat.h"
#include "discord_rpc.h"
#include "bridge_handshake.h"
#include "concommand.h"
#include "s30_log.h"

static const char* const kAppId = "1550576003808632902";
static const char* const kLargeImageKey = "r5f_logo";
static const char* const kLargeImageText = "R5Flowstate";
static const char* const kSiteLabel = "Play R5Flowstate";
static const char* const kSiteUrl = "https://play.r5flowstate.org";

static const float* s_pflEnable = nullptr;
static volatile LONG s_bConnected = 0;
static bool s_bInitialized = false;
static char s_szState[128] = {};
static char s_szDetails[128] = {};
static char s_szMap[64] = {};
static int64_t s_nStartTime = 0;
static bool s_bNeedsUpdate = false;

static bool Discord_Enabled(void)
{
	if (s_pflEnable && *s_pflEnable == 0.0f)
		return false;
	return !strstr(GetCommandLineA(), "-nopresence");
}

static void OnReady(const DiscordRPCUser* /*pUser*/)
{
	InterlockedExchange(&s_bConnected, 1);
	s_bNeedsUpdate = true;
	S30Log("[DISCORD] Rich Presence connected\n");
}

static void OnDisconnected(int nCode, const char* /*pszMessage*/)
{
	InterlockedExchange(&s_bConnected, 0);
	S30LogFile("[DISCORD] Rich Presence disconnected (%d)\n", nCode);
}

static void OnError(int nCode, const char* /*pszMessage*/)
{
	S30LogFile("[DISCORD] Rich Presence error (%d)\n", nCode);
}

static void Discord_Derive(void)
{
	char szState[128] = {};
	char szDetails[128] = {};
	char szMap[64] = {};
	char szMode[64] = {};
	S30Bridge_AcceptedLevel(szMap, sizeof(szMap), szMode, sizeof(szMode));
	const char* const pszStage = S30Bridge_StateName();
	const bool bConnecting = strcmp(pszStage, "idle") != 0;

	if (szMap[0] && _strnicmp(szMap, "mp_lobby", 8) != 0)
	{
		Discord_StrCopy(szState, szMap, sizeof(szState));
		Discord_StrCopy(szDetails, szMode[0] ? szMode : "In game", sizeof(szDetails));
	}
	else if (bConnecting && !szMap[0])
	{
		Discord_StrCopy(szState, "Connecting", sizeof(szState));
		Discord_StrCopy(szDetails, "R5Flowstate", sizeof(szDetails));
	}
	else
	{
		Discord_StrCopy(szState, "In menu", sizeof(szState));
		Discord_StrCopy(szDetails, "R5Flowstate", sizeof(szDetails));
	}

	if (strcmp(s_szState, szState) != 0 || strcmp(s_szDetails, szDetails) != 0)
	{
		Discord_StrCopy(s_szState, szState, sizeof(s_szState));
		Discord_StrCopy(s_szDetails, szDetails, sizeof(s_szDetails));
		s_bNeedsUpdate = true;
	}
	if (strcmp(s_szMap, szMap) != 0)
	{
		Discord_StrCopy(s_szMap, szMap, sizeof(s_szMap));
		s_nStartTime = static_cast<int64_t>(time(nullptr));
		s_bNeedsUpdate = true;
	}
}

static void Discord_Push(void)
{
	if (!s_bConnected)
		return;
	DiscordRichPresence presence = {};
	presence.state = s_szState[0] ? s_szState : nullptr;
	presence.details = s_szDetails[0] ? s_szDetails : nullptr;
	presence.startTimestamp = s_nStartTime;
	presence.largeImageKey = kLargeImageKey;
	presence.largeImageText = kLargeImageText;
	presence.button0Label = kSiteLabel;
	presence.button0Url = kSiteUrl;
	Discord_UpdatePresence(&presence);
}

static DWORD WINAPI Discord_Thread(LPVOID)
{
	S30Log("[DISCORD] presence thread alive (enable %d)\n", Discord_Enabled() ? 1 : 0);
	for (;;)
	{
		Sleep(250);
		if (!Discord_Enabled())
		{
			if (s_bInitialized)
			{
				Discord_ClearPresence();
				Discord_Shutdown();
				s_bInitialized = false;
				InterlockedExchange(&s_bConnected, 0);
				s_szState[0] = s_szDetails[0] = s_szMap[0] = '\0';
			}
			continue;
		}
		if (!s_bInitialized)
		{
			DiscordEventHandlers handlers = {};
			handlers.ready = OnReady;
			handlers.disconnected = OnDisconnected;
			handlers.errored = OnError;
			Discord_Initialize(kAppId, &handlers, 0, nullptr);
			s_bInitialized = true;
			s_nStartTime = static_cast<int64_t>(time(nullptr));
		}
		Discord_RunCallbacks();
		Discord_Derive();
		if (s_bNeedsUpdate && s_bConnected)
		{
			Discord_Push();
			s_bNeedsUpdate = false;
		}
	}
}

void S30Discord_RegisterConVars(void)
{
	if (S30ConCommand_RegisterConVar("discord_enable", "1", "Enable Discord Rich Presence updates."))
		s_pflEnable = S30ConCommand_GetFloatSlot("discord_enable");
}

void S30Discord_Start(void)
{
	CloseHandle(CreateThread(NULL, 0, Discord_Thread, NULL, 0, NULL));
}
