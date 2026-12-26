//=============================================================================//
//
// Purpose: local lobby and local host for the S30 client: a hidden loopback
// dedi (r5apex_ds.exe beside the client) runs mp_lobby, and a second one runs
// the match the player picks there. Same contract as the S21 client.
//
// Each server is spawned suspended into a kill-on-close job (it never outlives
// the client), with a random RCON password and ready event handed over through
// its environment (R5F_LOCAL_RCON / R5F_LOCAL_RCON_PORT / R5F_HOST_READY, read
// by the dedi's launcher session). A watcher thread waits for the ready event,
// then joins it through the bridge; script polls the state.
//
//=============================================================================//
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <bcrypt.h>
#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <vector>
#include "bridge_handshake.h"
#include "bridge_netchan.h"
#include "bridge_signon.h"
#include "concommand.h"
#include "demo_play.h"
#include "devmode.h"
#include "console.h"
#include "launcher_handoff.h"
#include "hostctl.h"
#include "listen_host.h"
#include "lobby_modes.h"
#include "natives.h"
#include "s30_log.h"
#include "script_natives.h"
#include "sdk_commands.h"

#pragma comment(lib, "bcrypt.lib")

static const int kGamePortFirst = 37100;
static const int kGamePortLast = 37199;
static const int kRconPortFirst = 37200;
static const int kRconPortLast = 37299;
static const int kFailCap = 3;
static const int kLobbyMaxPlayers = 8;
static const int kInProcessMaxPlayers = 60;
static const int kMatchFallbackPlayers = 8;
static const size_t kMaxMatchSettings = 32;
static const DWORD kLobbyTimeoutMs = 60000;
static const DWORD kMatchTimeoutMs = 600000;
static const int kBootWindowTries = 6000;
static const size_t kCmdChars = 8192;
static const size_t kEnvChars = 32768;

enum LobbyState_e
{
	LOBBY_IDLE,
	LOBBY_STARTING,
	LOBBY_READY,
	LOBBY_CONNECTING,
	LOBBY_FAILED,
};

enum MatchState_e
{
	MATCH_IDLE,
	MATCH_STARTING,
	MATCH_CONNECTING,
	MATCH_FAILED,
};

struct Server_t
{
	HANDLE hProcess = nullptr;
	HANDLE hReady = nullptr;
	DWORD nPid = 0;
	int nGamePort = 0;
	int nRconPort = 0;
	bool bMatch = false;
	bool bHosted = false;
	std::vector<std::string> commands; // for the in-process server, sent once the client has left
	std::string map;
	DWORD nTimeoutMs = 0;
	volatile LONG bStopped = 0;
	~Server_t()
	{
		if (hReady)
			CloseHandle(hReady);
		if (hProcess)
			CloseHandle(hProcess);
	}
};
typedef std::shared_ptr<Server_t> ServerPtr;

static CRITICAL_SECTION s_cs;
static bool s_bInit = false;
static HANDLE s_hJob = nullptr;
// Under s_cs.
static int s_eLobby = LOBBY_IDLE;
static std::string s_lobbyReason;
static ServerPtr s_lobby;
static bool s_bConnectWhenReady = false;
static int s_nFails = 0;
static int s_eMatch = MATCH_IDLE;
static std::string s_matchReason;
static ServerPtr s_match;
// One in-process server per client process; it stays up across lobby and matches.
static ServerPtr s_hosted;
static std::string s_hostedMap;

static const char* const kHostedDefaultPlaylist = "dev_default";

// Asked for before the server is up: the in-process server boots straight on it.
static std::string s_pendingPlaylist;
static std::string s_pendingMap;
static volatile bool s_bUiReady = false;
static bool s_bBootedEarly = false;
// Under s_cs. -local_boot until its thread has started the server.
static bool s_bBootPending = false;
// Under s_cs. When a local join last entered a connecting state.
static ULONGLONG s_ullJoinAt = 0;
// The bridge is still idle for a moment after a join is handed to it.
static const ULONGLONG kJoinGraceMs = 5000;

static void LocalLobby_Start(bool bConnect);
static bool Lobby_IdentOk(const std::string& s, size_t nMax);
static std::wstring Lobby_Widen(const std::string& s);
static std::string Lobby_Narrow(const std::wstring& s);
static ServerPtr Hosted_NewTicket(const std::string& map, const std::vector<std::string>& commands, bool bMatch);
static bool Hosted_StartSwitch(const ServerPtr& p);
static std::string LocalHost_StartMatch(std::string playlist, std::string map, const std::vector<std::string>& names,
	const std::vector<std::string>& values);

static bool Lobby_CmdValue(const char* pszName, std::string& out)
{
	const char* const pszLine = GetCommandLineA();
	const size_t nName = strlen(pszName);
	for (const char* p = strstr(pszLine, pszName); p; p = strstr(p + 1, pszName))
	{
		if ((p != pszLine && p[-1] != ' ') || p[nName] != ' ')
			continue;
		const char* const pszValue = p + nName + 1;
		out.assign(pszValue, strcspn(pszValue, " "));
		return !out.empty();
	}
	return false;
}

static int Lobby_TickRate(void);

static int Lobby_VarInt(const char* pszName, int nFallback)
{
	const char* const psz = S30ConCommand_GetString(pszName);
	return psz && psz[0] ? atoi(psz) : nFallback;
}

// Host options the player picked in the lobby this session. They outrank the launch
// line, which only carries what the launcher had selected when it started the game.
static int s_nTickPick = 0;     // 0 = no pick
static int s_nCheatsPick = -1;  // -1 = no pick
static int s_nLiveTickRate = 0; // rate the in-process server booted with; fixed until the game restarts

static bool Lobby_CheatsRequested(void)
{
	if (s_nCheatsPick >= 0)
		return s_nCheatsPick == 1;
	std::string value;
	if (Lobby_CmdValue("-local_tickrate", value))
		return Lobby_CmdValue("-local_cheats", value) && value == "1";
	return Lobby_VarInt("cl_local_match_cheats", 0) != 0;
}

//-----------------------------------------------------------------------------
// Spawning
//-----------------------------------------------------------------------------
static bool Lobby_EnsureJob(void)
{
	if (s_hJob)
		return true;
	HANDLE hJob = CreateJobObjectW(nullptr, nullptr);
	if (!hJob)
		return false;
	JOBOBJECT_EXTENDED_LIMIT_INFORMATION info = {};
	info.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
	if (!SetInformationJobObject(hJob, JobObjectExtendedLimitInformation, &info, sizeof(info)))
	{
		CloseHandle(hJob);
		return false;
	}
	s_hJob = hJob;
	return true;
}

static bool Lobby_PortFree(int nPort, bool bTcp)
{
	const SOCKET s = socket(AF_INET, bTcp ? SOCK_STREAM : SOCK_DGRAM, bTcp ? IPPROTO_TCP : IPPROTO_UDP);
	if (s == INVALID_SOCKET)
		return false;
	BOOL bExclusive = TRUE;
	setsockopt(s, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, reinterpret_cast<const char*>(&bExclusive), sizeof(bExclusive));
	sockaddr_in addr = {};
	addr.sin_family = AF_INET;
	addr.sin_port = htons(static_cast<u_short>(nPort));
	addr.sin_addr.s_addr = htonl(bTcp ? INADDR_LOOPBACK : INADDR_ANY);
	const bool bFree = bind(s, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) == 0;
	closesocket(s);
	return bFree;
}

static int Lobby_FirstFreePort(int nFirst, int nLast, bool bTcp)
{
	for (int nPort = nFirst; nPort <= nLast; ++nPort)
	{
		bool bTaken = false;
		for (const ServerPtr& p : { s_lobby, s_match })
			bTaken |= p && (p->nGamePort == nPort || p->nRconPort == nPort);
		if (!bTaken && Lobby_PortFree(nPort, bTcp))
			return nPort;
	}
	return 0;
}

static bool Lobby_RandomHex(int nBytes, char* pszOut, size_t nOut)
{
	unsigned char buf[32];
	if (nBytes > 32 || static_cast<size_t>(nBytes) * 2 + 1 > nOut
		|| !BCRYPT_SUCCESS(BCryptGenRandom(nullptr, buf, static_cast<ULONG>(nBytes), BCRYPT_USE_SYSTEM_PREFERRED_RNG)))
		return false;
	for (int i = 0; i < nBytes; ++i)
		snprintf(pszOut + i * 2, 3, "%02x", buf[i]);
	SecureZeroMemory(buf, sizeof(buf));
	return true;
}

static bool Lobby_EnvNameIs(const wchar_t* pszEntry, const wchar_t* pszName)
{
	const size_t n = wcslen(pszName);
	return !_wcsnicmp(pszEntry, pszName, n) && pszEntry[n] == L'=';
}

// The client's environment without the launcher handover variables, plus this server's.
static bool Lobby_BuildEnv(std::vector<wchar_t>& env, const char* pszEvent, const char* pszPass, int nRcon)
{
	static const wchar_t* const s_pszStrip[] = { L"VPROJECT", L"FROM_R5F_LAUNCHER", L"R5F_HOST_READY", L"R5F_LOCAL_RCON",
		L"R5F_LOCAL_RCON_PORT", L"R5F_HOSTED_CONSOLE", L"R5F_HANDOFF_PIPE", L"R5F_CONSOLE_PIPE", L"R5F_CONSOLE_PIPE_IN" };
	env.clear();
	wchar_t* const pInherit = GetEnvironmentStringsW();
	if (pInherit)
	{
		for (const wchar_t* e = pInherit; *e; e += wcslen(e) + 1)
		{
			bool bStrip = false;
			for (const wchar_t* psz : s_pszStrip)
				bStrip |= Lobby_EnvNameIs(e, psz);
			if (!bStrip)
				env.insert(env.end(), e, e + wcslen(e) + 1);
		}
		FreeEnvironmentStringsW(pInherit);
	}
	wchar_t szLine[160];
	auto add = [&](const wchar_t* psz) { env.insert(env.end(), psz, psz + wcslen(psz) + 1); };
	add(L"VPROJECT=1");
	add(L"FROM_R5F_LAUNCHER=1");
	swprintf_s(szLine, L"R5F_HOST_READY=%hs", pszEvent);
	add(szLine);
	swprintf_s(szLine, L"R5F_LOCAL_RCON=%hs", pszPass);
	add(szLine);
	swprintf_s(szLine, L"R5F_LOCAL_RCON_PORT=%d", nRcon);
	add(szLine);
	SecureZeroMemory(szLine, sizeof(szLine));
	env.push_back(L'\0');
	return env.size() < kEnvChars;
}

// -maxplayers is the engine's hard slot cap. Each map then asks for its player count plus
// 5 reserved slots, and fake clients only get the first player-count slots, so a cap equal
// to the player count leaves bots 5 short.
static int Lobby_SlotCap(int nPlayers)
{
	return nPlayers > 1 ? (std::min)(nPlayers + 5, 128) : nPlayers;
}

// Starts a hidden dedi; pszTail is the validated end of its command line. Called under s_cs.
static ServerPtr Lobby_Spawn(const std::wstring& tail, int nMaxPlayers, bool bSmallPool, bool bMatch, std::string& why)
{
	wchar_t szExe[MAX_PATH];
	const DWORD n = GetModuleFileNameW(nullptr, szExe, MAX_PATH);
	wchar_t* const pSlash = (n && n < MAX_PATH) ? wcsrchr(szExe, L'\\') : nullptr;
	if (!pSlash || wcschr(szExe, L'"'))
	{
		why = "install path unusable";
		return nullptr;
	}
	*pSlash = L'\0';
	const std::wstring dir = szExe;
	const std::wstring exe = dir + L"\\r5apex_ds.exe";
	const DWORD nExeAttr = GetFileAttributesW(exe.c_str());
	const DWORD nDllAttr = GetFileAttributesW((dir + L"\\server.dll").c_str());
	if (nExeAttr == INVALID_FILE_ATTRIBUTES || (nExeAttr & FILE_ATTRIBUTE_DIRECTORY))
	{
		why = "r5apex_ds.exe missing";
		return nullptr;
	}
	if (nDllAttr == INVALID_FILE_ATTRIBUTES || (nDllAttr & FILE_ATTRIBUTE_DIRECTORY))
	{
		why = "server.dll missing";
		return nullptr;
	}
	if (!Lobby_EnsureJob())
	{
		why = "job failed";
		return nullptr;
	}
	const int nGame = Lobby_FirstFreePort(kGamePortFirst, kGamePortLast, false);
	const int nRcon = nGame ? Lobby_FirstFreePort(kRconPortFirst, kRconPortLast, true) : 0;
	if (!nGame || !nRcon)
	{
		why = nGame ? "no free rcon port" : "no free game port";
		return nullptr;
	}
	char szPass[49], szEventHex[33];
	if (!Lobby_RandomHex(24, szPass, sizeof(szPass)) || !Lobby_RandomHex(16, szEventHex, sizeof(szEventHex)))
	{
		why = "random failed";
		return nullptr;
	}
	char szEvent[64];
	snprintf(szEvent, sizeof(szEvent), "Local\\r5f-host-%s", szEventHex);
	SetLastError(0);
	HANDLE hReady = CreateEventA(nullptr, TRUE, FALSE, szEvent);
	if (!hReady || GetLastError() == ERROR_ALREADY_EXISTS)
	{
		if (hReady)
			CloseHandle(hReady);
		SecureZeroMemory(szPass, sizeof(szPass));
		why = "event failed";
		return nullptr;
	}

	if (!bMatch && Lobby_VarInt("cl_local_host_inprocess", 1) && S30ListenHost_CanBoot())
	{
		// The same server later hosts every match, so it boots with the match settings.
		// It shares this process, so its 120 Hz priority-class raise would only lift
		// the whole game above every other program; normal keeps the client stock.
		const int nTickRate = Lobby_TickRate();
		char szArgs[1024];
		const int nArgs = snprintf(szArgs, sizeof(szArgs),
			"-dedicated -noconsole -port %d +sv_allowSendTableTransmitToClients 1 +stringtable_compress 1 -offline +sv_onlineAuthEnable 0"
			" +spire_host_visibility 0 +sv_loopback_only 1 +sv_bridge_admin_elevation 1 +sv_modPolicy 0 +sv_engine_mods 2 +sdk_pak_load_flowstate 0 +timeout_during_load 600"
			" +server_priority_class 0%s -maxplayers %d%s%s%s %s",
			nGame, S30DevMode_IsEnabled() ? " -devfeatures" : "", Lobby_SlotCap(kInProcessMaxPlayers), Lobby_CheatsRequested() ? " +sv_cheats 1" : "", nTickRate > 20 ? " -parallel_commands +bridge_netmode 1 +bridge_tickrate " : "",
			nTickRate > 20 ? std::to_string(nTickRate).c_str() : "", Lobby_Narrow(tail).c_str());
		if (nArgs < 0 || nArgs >= static_cast<int>(sizeof(szArgs)))
		{
			SecureZeroMemory(szPass, sizeof(szPass));
			CloseHandle(hReady);
			why = "command line too long";
			return nullptr;
		}

		const HANDLE hThread = S30ListenHost_Boot(szArgs, nGame, nRcon, szPass, szEvent);
		if (!hThread)
		{
			SecureZeroMemory(szPass, sizeof(szPass));
			CloseHandle(hReady);
			why = "in-process server failed to start";
			return nullptr;
		}
		S30HostCtl_Attach(nRcon, szPass);
		SecureZeroMemory(szPass, sizeof(szPass));

		ServerPtr p = std::make_shared<Server_t>();
		p->hProcess = hThread;
		p->hReady = hReady;
		p->nPid = GetCurrentProcessId();
		p->nGamePort = nGame;
		p->nRconPort = nRcon;
		p->bHosted = true;
		p->nTimeoutMs = kMatchTimeoutMs;
		s_hosted = p;
		s_hostedMap = "mp_lobby";
		s_nLiveTickRate = nTickRate;
		S30Log("[LOCAL-LOBBY] in-process server port=%d rcon=%d cheats=%d tickrate=%d\n", nGame, nRcon, Lobby_CheatsRequested() ? 1 : 0, nTickRate);
		return p;
	}

	std::vector<wchar_t> cmd(kCmdChars);
	const int nCmd = _snwprintf_s(cmd.data(), kCmdChars, _TRUNCATE,
		L"\"%s\" -dedicated -port %d +sv_allowSendTableTransmitToClients 1 +stringtable_compress 1 -offline +sv_onlineAuthEnable 0"
		L" +spire_host_visibility 0 +sv_loopback_only 1 +sv_bridge_admin_elevation 1 +sv_modPolicy 0 +sv_engine_mods 2 +sdk_pak_load_flowstate 0%s -maxplayers %d%s%s %s",
		exe.c_str(), nGame, S30DevMode_IsEnabled() ? L" -devfeatures" : L"", Lobby_SlotCap(nMaxPlayers), Lobby_CheatsRequested() ? L" +sv_cheats 1" : L"", bSmallPool ? L" +mp_huge_threshold 999" : L"",
		tail.c_str());
	std::vector<wchar_t> env;
	const bool bEnv = Lobby_BuildEnv(env, szEvent, szPass, nRcon);
	if (nCmd < 0 || !bEnv)
	{
		SecureZeroMemory(env.data(), env.size() * sizeof(wchar_t));
		SecureZeroMemory(szPass, sizeof(szPass));
		CloseHandle(hReady);
		why = nCmd < 0 ? "command line too long" : "env failed";
		return nullptr;
	}

	STARTUPINFOW si = {};
	si.cb = sizeof(si);
	si.dwFlags = STARTF_USESHOWWINDOW;
	si.wShowWindow = Lobby_VarInt("cl_local_lobby_show_console", 0) ? SW_SHOWNORMAL : SW_HIDE;
	PROCESS_INFORMATION pi = {};
	const DWORD nFlags = CREATE_SUSPENDED | CREATE_UNICODE_ENVIRONMENT | CREATE_NEW_PROCESS_GROUP | BELOW_NORMAL_PRIORITY_CLASS;
	const BOOL bSpawned = CreateProcessW(exe.c_str(), cmd.data(), nullptr, nullptr, FALSE, nFlags, env.data(), dir.c_str(), &si, &pi);
	const DWORD nSpawnError = GetLastError();
	SecureZeroMemory(env.data(), env.size() * sizeof(wchar_t));
	if (!bSpawned)
	{
		SecureZeroMemory(szPass, sizeof(szPass));
		CloseHandle(hReady);
		S30Log("[LOCAL-LOBBY] spawn failed (%lu)\n", nSpawnError);
		why = "spawn failed";
		return nullptr;
	}
	if (!AssignProcessToJobObject(s_hJob, pi.hProcess) || ResumeThread(pi.hThread) == static_cast<DWORD>(-1))
	{
		TerminateProcess(pi.hProcess, 1);
		CloseHandle(pi.hThread);
		CloseHandle(pi.hProcess);
		CloseHandle(hReady);
		SecureZeroMemory(szPass, sizeof(szPass));
		why = "job assign failed";
		return nullptr;
	}
	CloseHandle(pi.hThread);
	// The host console follows the newest local server (one loopback RCON session).
	S30HostCtl_Attach(nRcon, szPass);
	SecureZeroMemory(szPass, sizeof(szPass));

	ServerPtr p = std::make_shared<Server_t>();
	p->hProcess = pi.hProcess;
	p->hReady = hReady;
	p->nPid = pi.dwProcessId;
	p->nGamePort = nGame;
	p->nRconPort = nRcon;
	p->bMatch = bMatch;
	p->nTimeoutMs = bMatch ? kMatchTimeoutMs : kLobbyTimeoutMs;
	S30Log("[LOCAL-%s] spawned pid=%lu port=%d rcon=%d\n", bMatch ? "HOST" : "LOBBY", pi.dwProcessId, nGame, nRcon);
	return p;
}

static void Lobby_Stop(const ServerPtr& p)
{
	if (!p || (p->bHosted && !p->bMatch))
		return; // the in-process server stays up for the next local match
	if (InterlockedExchange(&p->bStopped, 1) || p->bHosted)
		return;
	TerminateProcess(p->hProcess, 0);
}

static void Lobby_Connect(int nPort)
{
	// A server started with the process can be ready before the engine can connect.
	for (int i = 0; !s_bUiReady && i < 6000; ++i)
		Sleep(50);

	// The engine rearms the netchan timeout from this on every signon step.
	if (!S30Console_SendToEngine("timeout_during_load 600"))
		S30Log("[LOCAL-LOBBY] engine command buffer not ready, load timeout stays at its default\n");

	EnterCriticalSection(&s_cs);
	s_ullJoinAt = GetTickCount64();
	LeaveCriticalSection(&s_cs);

	char szTarget[32];
	snprintf(szTarget, sizeof(szTarget), "127.0.0.1:%d", nPort);
	S30Bridge_Connect(szTarget);
}

//-----------------------------------------------------------------------------
// Watcher: one thread per server, from spawn to exit.
//-----------------------------------------------------------------------------
static DWORD WINAPI Lobby_Watch(LPVOID pParam)
{
	ServerPtr* const pHeld = static_cast<ServerPtr*>(pParam);
	const ServerPtr p = *pHeld;
	delete pHeld;

	const HANDLE handles[2] = { p->hProcess, p->hReady };
	const DWORD nWait = WaitForMultipleObjects(2, handles, FALSE, p->nTimeoutMs);
	bool bConnect = false, bReturnLobby = false;
	std::string matchPlaylist, matchMap;
	EnterCriticalSection(&s_cs);
	if (nWait != WAIT_OBJECT_0 + 1 && !p->bMatch && s_lobby == p && !p->map.empty() && s_eMatch == MATCH_STARTING && !s_match)
	{
		s_eMatch = MATCH_FAILED;
		s_matchReason = nWait == WAIT_TIMEOUT ? "timeout" : "server exited before the match was ready";
	}
	if (nWait == WAIT_OBJECT_0 + 1 && !p->bStopped)
	{
		if (p->bMatch && s_match == p)
		{
			s_eMatch = MATCH_CONNECTING;
			s_ullJoinAt = GetTickCount64();
			bConnect = true;
			// The match took the player; the lobby server is no longer needed.
			Lobby_Stop(s_lobby);
		}
		else if (!p->bMatch && s_lobby == p && !p->map.empty())
		{
			// Booted straight on a match: join it as one; Leave Match brings the lobby later.
			s_eLobby = LOBBY_READY;
			s_bConnectWhenReady = false;
			s_nFails = 0;
			s_pendingPlaylist.clear();
			s_pendingMap.clear();
			if (s_eMatch == MATCH_STARTING && !s_match)
			{
				s_match = Hosted_NewTicket(p->map, {}, true);
				if (!Hosted_StartSwitch(s_match))
				{
					s_match.reset();
					s_eMatch = MATCH_FAILED;
					s_matchReason = "could not join the match";
				}
			}
			else
				bReturnLobby = true;
		}
		else if (!p->bMatch && s_lobby == p)
		{
			s_eLobby = s_bConnectWhenReady ? LOBBY_CONNECTING : LOBBY_READY;
			s_ullJoinAt = GetTickCount64();
			bConnect = s_bConnectWhenReady;
			s_nFails = 0;
			if (!s_pendingMap.empty())
			{
				matchPlaylist.swap(s_pendingPlaylist);
				matchMap.swap(s_pendingMap);
				s_eLobby = LOBBY_READY;
				s_bConnectWhenReady = false;
				bConnect = false;
			}
		}
	}
	else if (nWait == WAIT_TIMEOUT && !p->bStopped)
	{
		Lobby_Stop(p);
		if (p->bMatch && s_match == p)
		{
			s_eMatch = MATCH_FAILED;
			s_matchReason = "timeout";
		}
		else if (!p->bMatch && s_lobby == p)
		{
			s_eLobby = LOBBY_FAILED;
			s_lobbyReason = "timeout";
			++s_nFails;
		}
	}
	LeaveCriticalSection(&s_cs);
	S30Log("[LOCAL-%s] pid=%lu %s\n", p->bMatch ? "HOST" : "LOBBY", p->nPid,
		nWait == WAIT_OBJECT_0 + 1 ? "ready" : nWait == WAIT_TIMEOUT ? "timed out" : "exited before ready");
	if (bConnect)
		Lobby_Connect(p->nGamePort);
	else if (bReturnLobby)
		LocalLobby_Start(true);
	else if (!matchMap.empty())
	{
		const std::string why = LocalHost_StartMatch(matchPlaylist, matchMap, {}, {});
		if (!why.empty())
		{
			S30Log("[LOCAL-HOST] refused %s on %s: %s\n", matchPlaylist.c_str(), matchMap.c_str(), why.c_str());
			LocalLobby_Start(true);
		}
	}

	WaitForSingleObject(p->hProcess, INFINITE);
	DWORD nCode = 0;
	GetExitCodeProcess(p->hProcess, &nCode);
	bool bReturnToLobby = false;
	EnterCriticalSection(&s_cs);
	if (p->bMatch && s_match == p)
	{
		const bool bWasPlaying = s_eMatch == MATCH_CONNECTING;
		s_match.reset();
		if (p->bStopped || bWasPlaying)
			s_eMatch = MATCH_IDLE;
		else
		{
			s_eMatch = MATCH_FAILED;
			char sz[48];
			snprintf(sz, sizeof(sz), "server exited %lu", nCode);
			s_matchReason = sz;
		}
		bReturnToLobby = bWasPlaying && !p->bStopped && Lobby_VarInt("cl_local_lobby_return", 1) && Lobby_VarInt("cl_local_lobby_enable", 1);
	}
	else if (!p->bMatch && s_lobby == p)
	{
		s_lobby.reset();
		if (s_hosted == p)
			s_hosted.reset();
		if (s_eLobby != LOBBY_FAILED)
			s_eLobby = LOBBY_IDLE;
		if (!p->bStopped && nWait != WAIT_OBJECT_0 + 1)
		{
			char sz[48];
			snprintf(sz, sizeof(sz), "server exited %lu", nCode);
			s_lobbyReason = sz;
			s_eLobby = LOBBY_FAILED;
			++s_nFails;
		}
	}
	LeaveCriticalSection(&s_cs);
	S30Log("[LOCAL-%s] pid=%lu exited (%lu)%s\n", p->bMatch ? "HOST" : "LOBBY", p->nPid, nCode,
		bReturnToLobby ? ", back to the lobby" : "");
	if (bReturnToLobby)
		LocalLobby_Start(true);
	return 0;
}

static bool Lobby_StartWatch(const ServerPtr& p)
{
	ServerPtr* const pHeld = new ServerPtr(p);
	const HANDLE hThread = CreateThread(nullptr, 0, Lobby_Watch, pHeld, 0, nullptr);
	if (!hThread)
	{
		delete pHeld;
		Lobby_Stop(p);
		return false;
	}
	CloseHandle(hThread);
	return true;
}

//-----------------------------------------------------------------------------
// Lobby
//-----------------------------------------------------------------------------
static bool Hosted_ExecWait(const std::string& line)
{
	for (int i = 0; i < 250; ++i)
	{
		if (S30HostCtl_Exec(line.c_str()))
			return true;
		Sleep(20);
	}
	S30Log("[LISTEN-HOST] server command not sent: %s\n", line.c_str());
	return false;
}

static bool Hosted_InLevel(const char* const pszMap)
{
	char szMap[64], szMode[64];
	S30Bridge_AcceptedLevel(szMap, sizeof(szMap), szMode, sizeof(szMode));
	return !_stricmp(szMap, pszMap);
}

// Moves the in-process server to another level with the client out of the way, then joins.
static DWORD WINAPI Hosted_SwitchAndJoin(LPVOID pParam)
{
	ServerPtr* const pHeld = static_cast<ServerPtr*>(pParam);
	const ServerPtr p = *pHeld;
	delete pHeld;

	// Joined to this server: it keeps the player through the level change and walks the
	// signon again, as a listen server does. Leaving first would leave the old slot behind,
	// and the rejoin then reads as a second copy of the same account.
	const bool bInPlace = !strcmp(S30Bridge_StateName(), "accepted") && S30LocalLobby_IsOwnConnection();
	if (!bInPlace && strcmp(S30Bridge_StateName(), "idle") != 0)
	{
		S30Bridge_Disconnect();
		Sleep(250);
	}

	if (!p->commands.empty())
	{
		ResetEvent(p->hReady);
		for (const std::string& line : p->commands)
			Hosted_ExecWait(line);
		S30Log("[LISTEN-HOST] switch to %s\n", p->map.c_str());
	}

	const HANDLE handles[2] = { p->hProcess, p->hReady };
	const DWORD nWait = WaitForMultipleObjects(2, handles, FALSE, kMatchTimeoutMs);
	if (nWait != WAIT_OBJECT_0 + 1 || p->bStopped)
	{
		EnterCriticalSection(&s_cs);
		if (p->bMatch && s_match == p)
		{
			s_match.reset();
			s_eMatch = p->bStopped ? MATCH_IDLE : MATCH_FAILED;
			s_matchReason = p->bStopped ? "" : "server did not change level";
		}
		else if (!p->bMatch)
		{
			s_eLobby = LOBBY_FAILED;
			s_lobbyReason = "server did not change level";
		}
		LeaveCriticalSection(&s_cs);
		S30Log("[LISTEN-HOST] switch to %s failed (%lu)\n", p->map.c_str(), nWait);
		return 0;
	}

	EnterCriticalSection(&s_cs);
	if (p->bMatch)
		s_eMatch = MATCH_CONNECTING;
	else
		s_eLobby = LOBBY_CONNECTING;
	s_ullJoinAt = GetTickCount64();
	LeaveCriticalSection(&s_cs);
	S30Log("[LOCAL-%s] %s ready on the in-process server%s\n", p->bMatch ? "HOST" : "LOBBY", p->map.c_str(),
		bInPlace ? ", player kept through the level change" : "");
	if (!bInPlace)
		Lobby_Connect(p->nGamePort);
	if (!p->bMatch)
		return 0;

	// A match lasts until the client leaves it, or until another switch replaces it.
	char szClosed[256];
	S30Netchan_TakeServerCloseReason(szClosed, sizeof(szClosed));
	bool bJoined = false, bReplaced = false;
	const ULONGLONG ullStart = GetTickCount64();
	while (WaitForSingleObject(p->hProcess, 200) == WAIT_TIMEOUT)
	{
		EnterCriticalSection(&s_cs);
		bReplaced = s_match != p;
		LeaveCriticalSection(&s_cs);
		if (bReplaced)
			break;
		const bool bIdle = !strcmp(S30Bridge_StateName(), "idle");
		const bool bHere = Hosted_InLevel(p->map.c_str());
		bJoined |= bHere;
		if ((bJoined && (bIdle || !bHere)) || (!bJoined && GetTickCount64() - ullStart > kMatchTimeoutMs))
			break;
	}
	if (bReplaced)
		return 0;

	// The host says why it dropped the player; a plain end of match says nothing worth a dialog.
	const bool bDropped = S30Netchan_TakeServerCloseReason(szClosed, sizeof(szClosed)) && bJoined
		&& strcmp(szClosed, "#DISCONNECT_GAMESHUTTINGDOWN") != 0;
	bool bReturn = false;
	EnterCriticalSection(&s_cs);
	if (s_match == p)
	{
		s_match.reset();
		s_eMatch = bJoined && !bDropped ? MATCH_IDLE : MATCH_FAILED;
		s_matchReason = !bJoined ? "could not join the match" : bDropped ? szClosed : "";
		bReturn = Lobby_VarInt("cl_local_lobby_return", 1) && Lobby_VarInt("cl_local_lobby_enable", 1);
	}
	LeaveCriticalSection(&s_cs);
	S30Log("[LOCAL-HOST] match on %s ended%s%s%s\n", p->map.c_str(), bReturn ? ", back to the lobby" : "",
		bDropped ? ", host closed it: " : "", bDropped ? szClosed : "");
	if (bReturn)
		LocalLobby_Start(true);
	return 0;
}

static bool Hosted_StartSwitch(const ServerPtr& p)
{
	ServerPtr* const pHeld = new ServerPtr(p);
	const HANDLE hThread = CreateThread(nullptr, 0, Hosted_SwitchAndJoin, pHeld, 0, nullptr);
	if (!hThread)
	{
		delete pHeld;
		return false;
	}
	CloseHandle(hThread);
	return true;
}

static HANDLE Hosted_Dup(const HANDLE h)
{
	HANDLE hDup = nullptr;
	return DuplicateHandle(GetCurrentProcess(), h, GetCurrentProcess(), &hDup, 0, FALSE, DUPLICATE_SAME_ACCESS) ? hDup : nullptr;
}

// Called under s_cs with the in-process server alive.
static ServerPtr Hosted_NewTicket(const std::string& map, const std::vector<std::string>& commands, bool bMatch)
{
	ServerPtr p = std::make_shared<Server_t>();
	p->hProcess = Hosted_Dup(s_hosted->hProcess);
	p->hReady = Hosted_Dup(s_hosted->hReady);
	p->nPid = s_hosted->nPid;
	p->nGamePort = s_hosted->nGamePort;
	p->nRconPort = s_hosted->nRconPort;
	p->bMatch = bMatch;
	p->bHosted = true;
	p->commands = commands;
	p->map = map;
	s_hostedMap = map;
	return p;
}

// Manage Local: moves the in-process server to another level the same way Play does, so
// the client leaves, waits for the level and rejoins. False when no in-process server runs.
bool S30LocalLobby_SwitchLevel(const char* pszPlaylist, const char* pszMap, std::string& why)
{
	why.clear();
	if (!s_bInit)
		return false;
	std::vector<std::string> server;
	S30LobbyModes_ServerMaps(server);
	bool bMapOk = false;
	for (const std::string& m : server)
		bMapOk = bMapOk || !_stricmp(m.c_str(), pszMap);

	EnterCriticalSection(&s_cs);
	if (!s_hosted || WaitForSingleObject(s_hosted->hProcess, 0) != WAIT_TIMEOUT)
	{
		LeaveCriticalSection(&s_cs);
		return false;
	}
	if (!bMapOk)
		why = std::string(pszMap) + " has no server map VPK";
	else if (s_eMatch == MATCH_STARTING)
		why = "a level change is already running";
	if (!why.empty())
	{
		LeaveCriticalSection(&s_cs);
		S30Log("[LOCAL-HOST] switch refused: %s\n", why.c_str());
		return true;
	}

	const bool bLobby = !_stricmp(pszMap, "mp_lobby");
	std::vector<std::string> commands;
	commands.push_back("playlist_override_clear");
	commands.push_back(std::string("bridge_setmode ") + pszPlaylist + " " + pszMap);
	const ServerPtr ticket = Hosted_NewTicket(pszMap, commands, !bLobby);
	if (bLobby)
	{
		s_match.reset();
		s_eMatch = MATCH_IDLE;
		s_bConnectWhenReady = true;
		s_lobbyReason.clear();
	}
	else
	{
		s_match = ticket;
		s_eMatch = MATCH_STARTING;
		s_matchReason.clear();
		s_eLobby = LOBBY_READY;
		s_bConnectWhenReady = false;
	}
	const bool bStarted = Hosted_StartSwitch(ticket);
	LeaveCriticalSection(&s_cs);
	S30Log("[LOCAL-HOST] switch %s on %s from Manage Local%s\n", pszPlaylist, pszMap, bStarted ? "" : " -- could not start");
	if (!bStarted)
		why = "could not start the level change";
	return true;
}

bool S30LocalLobby_IsOwnConnection(void)
{
	if (!s_bInit || !S30ListenHost_IsAlive())
		return false;
	char szHost[64];
	if (!S30Bridge_LastConnectHost(szHost, sizeof(szHost)))
		return false;
	const char* const pszColon = strrchr(szHost, ':');
	if (!pszColon || (strncmp(szHost, "127.0.0.1:", 10) != 0 && strncmp(szHost, "[::1]:", 6) != 0 && strncmp(szHost, "localhost:", 10) != 0))
		return false;
	EnterCriticalSection(&s_cs);
	const bool bOwn = s_hosted && s_hosted->nGamePort == atoi(pszColon + 1);
	LeaveCriticalSection(&s_cs);
	return bOwn;
}

void S30LocalLobby_OnLeft(void)
{
	if (!s_bInit)
		return;
	EnterCriticalSection(&s_cs);
	if (s_lobby && s_eLobby == LOBBY_CONNECTING)
	{
		s_eLobby = LOBBY_READY;
		s_bConnectWhenReady = false;
	}
	LeaveCriticalSection(&s_cs);
}

static void LocalLobby_Start(bool bConnect)
{
	if (!s_bInit)
		return;
	EnterCriticalSection(&s_cs);
	if (s_hosted && s_lobby == s_hosted && s_eLobby != LOBBY_STARTING)
	{
		// Up already: join it, moving it back to the lobby level if a match left it elsewhere.
		const bool bThere = Hosted_InLevel("mp_lobby") && strcmp(S30Bridge_StateName(), "idle") != 0;
		if (bConnect && !bThere)
		{
			S30Log("[LOCAL-HOST] start lobby on mp_lobby in process\n");
			std::vector<std::string> commands;
			if (_stricmp(s_hostedMap.c_str(), "mp_lobby") != 0)
			{
				commands.push_back("playlist_override_clear");
				commands.push_back(std::string("bridge_setmode ") + kHostedDefaultPlaylist + " mp_lobby");
			}
			s_bConnectWhenReady = true;
			s_lobbyReason.clear();
			const ServerPtr ticket = Hosted_NewTicket("mp_lobby", commands, false);
			Hosted_StartSwitch(ticket);
		}
		LeaveCriticalSection(&s_cs);
		return;
	}
	if (s_lobby)
	{
		// Already starting or up: join it when it is ready (or now).
		if (bConnect && !s_bConnectWhenReady)
		{
			s_bConnectWhenReady = true;
			if (s_eLobby == LOBBY_READY)
			{
				s_eLobby = LOBBY_CONNECTING;
				s_ullJoinAt = GetTickCount64();
				const int nPort = s_lobby->nGamePort;
				LeaveCriticalSection(&s_cs);
				Lobby_Connect(nPort);
				return;
			}
		}
		LeaveCriticalSection(&s_cs);
		return;
	}
	const char* pszRefusal = nullptr;
	if (!Lobby_VarInt("cl_local_lobby_enable", 1))
		pszRefusal = "disabled";
	else if (s_nFails >= kFailCap)
		pszRefusal = "too many failed starts";
	else if (S30HostCtl_IsLauncherSession())
		pszRefusal = "launcher already hosts";
	else if (strstr(GetCommandLineA(), "+connect"))
		pszRefusal = "command line has +connect";
	if (pszRefusal)
	{
		s_lobbyReason = pszRefusal;
		s_eLobby = LOBBY_FAILED;
		LeaveCriticalSection(&s_cs);
		S30Log("[LOCAL-LOBBY] refused: %s\n", pszRefusal);
		return;
	}
	// A match asked for before the in-process server exists is its first level, so the
	// lobby is not loaded only to be thrown away.
	std::wstring tail = L"+map mp_lobby";
	std::string bootPlaylist, bootMap, why;
	if (!s_pendingMap.empty() && Lobby_VarInt("cl_local_host_inprocess", 1) && S30ListenHost_CanBoot())
	{
		bootPlaylist.swap(s_pendingPlaylist);
		bootMap.swap(s_pendingMap);
		for (char& c : bootPlaylist)
			c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
		for (char& c : bootMap)
			c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
		if (Lobby_IdentOk(bootPlaylist, 63) && Lobby_IdentOk(bootMap, 63) && S30LobbyModes_IsHostable(bootPlaylist.c_str(), bootMap.c_str(), why))
			tail = L"+launchplaylist " + Lobby_Widen(bootPlaylist) + L" +map " + Lobby_Widen(bootMap);
		else
		{
			S30Log("[LOCAL-HOST] refused %s on %s: %s -- booting the lobby\n", bootPlaylist.c_str(), bootMap.c_str(), why.empty() ? "bad mode or map" : why.c_str());
			bootMap.clear();
			bConnect = true;
		}
		why.clear();
	}
	ServerPtr p = Lobby_Spawn(tail, kLobbyMaxPlayers, Lobby_VarInt("cl_local_lobby_small_pool", 1) != 0, false, why);
	if (!p)
	{
		s_lobbyReason = why;
		s_eLobby = LOBBY_FAILED;
		++s_nFails;
		LeaveCriticalSection(&s_cs);
		S30Log("[LOCAL-LOBBY] refused: %s\n", why.c_str());
		return;
	}
	s_lobby = p;
	s_bConnectWhenReady = bConnect;
	s_eLobby = LOBBY_STARTING;
	s_lobbyReason.clear();
	if (!bootMap.empty() && p->bHosted)
	{
		p->map = bootMap;
		s_hostedMap = bootMap;
		s_bConnectWhenReady = false;
		s_eMatch = MATCH_STARTING;
		s_matchReason.clear();
		S30Log("[LOCAL-LOBBY] in-process server boots on %s %s (no lobby first)\n", bootPlaylist.c_str(), bootMap.c_str());
	}
	LeaveCriticalSection(&s_cs);
	Lobby_StartWatch(p);
}

static void LocalLobby_StopCmd(void)
{
	EnterCriticalSection(&s_cs);
	Lobby_Stop(s_lobby);
	LeaveCriticalSection(&s_cs);
}

static void Cmd_LocalLobbyStart(int nArgs, const char* const*)
{
	if (nArgs != 1)
		return;
	LocalLobby_Start(true);
}

static void Cmd_LocalLobbyStop(int nArgs, const char* const*)
{
	if (nArgs != 1)
		return;
	LocalLobby_StopCmd();
}

static const char* Lobby_StateName(void)
{
	switch (s_eLobby)
	{
	case LOBBY_STARTING: return "starting";
	case LOBBY_READY: return "ready";
	case LOBBY_CONNECTING:
	{
		char szMap[64], szMode[64];
		S30Bridge_AcceptedLevel(szMap, sizeof(szMap), szMode, sizeof(szMode));
		return !_stricmp(szMap, "mp_lobby") ? "in_lobby" : "connecting";
	}
	case LOBBY_FAILED: return "failed";
	default: return "idle";
	}
}

static int64_t UIScript_LocalLobby_GetState(HSQUIRRELVM_S30 v)
{
	EnterCriticalSection(&s_cs);
	const std::string state = Lobby_StateName();
	LeaveCriticalSection(&s_cs);
	return S30Sq_ReturnString(v, state.c_str());
}

static int64_t UIScript_LocalLobby_GetReason(HSQUIRRELVM_S30 v)
{
	EnterCriticalSection(&s_cs);
	const std::string reason = s_lobbyReason;
	LeaveCriticalSection(&s_cs);
	return S30Sq_ReturnString(v, reason.c_str());
}

// A local session is on its way in without the player asking again: the server boots
// toward a join, or the join is in flight. Under s_cs.
static bool Lobby_IsJoining(void)
{
	if (s_bBootPending || s_eMatch == MATCH_STARTING || (s_eLobby == LOBBY_STARTING && s_bConnectWhenReady))
		return true;
	if (s_eLobby != LOBBY_CONNECTING && s_eMatch != MATCH_CONNECTING)
		return false;
	const char* const pszState = S30Bridge_StateName();
	if (!strcmp(pszState, "accepted"))
	{
		// Accepted still has the level load and signon ahead; the menus must stay down until full (8).
		const int nSignon = S30Signon_EngineSignonState();
		if (nSignon >= 8)
			return false;
		if (nSignon > 0)
			return true;
		return GetTickCount64() - s_ullJoinAt < kJoinGraceMs;
	}
	if (strcmp(pszState, "idle") != 0 || S30Bridge_IsJoinPending())
		return true;
	return GetTickCount64() - s_ullJoinAt < kJoinGraceMs;
}

// The main menu's Continue. A script cannot run cl_local_lobby_start for this: at the main menu the
// engine drops a script's ClientCommand unless the command is flagged CLIENTCMD_CAN_EXECUTE.
static int64_t UIScript_LocalLobby_Start(HSQUIRRELVM_S30 v)
{
	LocalLobby_Start(true);
	return S30Sq_ReturnVoid(v);
}

static int64_t UIScript_LocalLobby_IsJoining(HSQUIRRELVM_S30 v)
{
	EnterCriticalSection(&s_cs);
	const bool bJoining = Lobby_IsJoining();
	LeaveCriticalSection(&s_cs);
	return S30Sq_ReturnBool(v, bJoining);
}

static int64_t UIScript_LocalLobby_Prewarm(HSQUIRRELVM_S30 v)
{
	// An in-process server only starts when the player asks for a local match.
	if (Lobby_VarInt("cl_local_lobby_enable", 1) && Lobby_VarInt("cl_local_lobby_prewarm", 1)
		&& !(Lobby_VarInt("cl_local_host_inprocess", 1) && (S30ListenHost_CanBoot() || S30ListenHost_IsAlive())))
		LocalLobby_Start(false);
	return S30Sq_ReturnVoid(v);
}

// Once per process, so leaving the lobby for the main menu stays on the main menu.
void S30LocalLobby_OnUiReady(void)
{
	static bool s_bTaken = false;
	if (s_bTaken)
		return;
	s_bTaken = true;
	s_bUiReady = true;

	// The launcher's Watch: -replay <name> [-replay_seek <seconds>] plays instead of joining the lobby.
	std::string replay;
	if (Lobby_CmdValue("-replay", replay))
	{
		std::string seek;
		const float flSeek = Lobby_CmdValue("-replay_seek", seek) ? static_cast<float>(atof(seek.c_str())) : 0.0f;
		S30Log("[LOCAL-LOBBY] -replay %s at %.1f s: playing it instead of joining the lobby\n", replay.c_str(), flSeek);
		if (!S30DemoPlay_Start(replay.c_str(), flSeek))
			S30Log("[LOCAL-LOBBY] -replay %s could not start (see [DEMO-PLAY])\n", replay.c_str());
		return;
	}

	if (s_bBootedEarly)
	{
		EnterCriticalSection(&s_cs);
		const bool bMatchAsked = !s_pendingMap.empty() || s_eMatch != MATCH_IDLE;
		LeaveCriticalSection(&s_cs);
		if (!bMatchAsked)
			LocalLobby_Start(true);
		return;
	}

	if (!Lobby_VarInt("cl_local_lobby_enable", 1) || S30HostCtl_IsLauncherSession()
		|| strstr(GetCommandLineA(), "+connect"))
		return;

	std::string playlist, map;
	if (Lobby_CmdValue("-local_playlist", playlist) && Lobby_CmdValue("-local_map", map))
	{
		S30Log("[LOCAL-LOBBY] booting for %s on %s\n", playlist.c_str(), map.c_str());
		EnterCriticalSection(&s_cs);
		s_pendingPlaylist = playlist;
		s_pendingMap = map;
		LeaveCriticalSection(&s_cs);
		LocalLobby_Start(false);
		return;
	}

	if (!Lobby_VarInt("cl_local_lobby_autoplay", 0))
		return;

	// The agreement is shown from the main menu, so a player who has not accepted it stays there.
	if (Lobby_VarInt("eula_version_accepted", 0) < Lobby_VarInt("eula_version", 1))
	{
		S30Log("[LOCAL-LOBBY] autoplay skipped: the agreement is not accepted yet\n");
		return;
	}

	S30Log("[LOCAL-LOBBY] going to the lobby without Continue\n");
	LocalLobby_Start(true);
}

static BOOL CALLBACK Lobby_FindGameWindow(HWND hWnd, LPARAM lParam)
{
	DWORD nPid = 0;
	GetWindowThreadProcessId(hWnd, &nPid);
	wchar_t szClass[16];
	if (nPid != GetCurrentProcessId() || !GetClassNameW(hWnd, szClass, _countof(szClass)) || wcscmp(szClass, L"Respawn001"))
		return TRUE;
	*reinterpret_cast<bool*>(lParam) = true;
	return FALSE;
}

// A server that gets ahead of the engine's video init makes that init fail
// ("Failed to set video mode", then "Invalid resolution (0x0)"), so it starts once
// the game window exists.
static DWORD WINAPI Lobby_BootThread(LPVOID)
{
	bool bWindow = false;
	for (int i = 0; !bWindow && i < kBootWindowTries; ++i)
	{
		EnumWindows(Lobby_FindGameWindow, reinterpret_cast<LPARAM>(&bWindow));
		if (!bWindow)
			Sleep(100);
	}
	if (bWindow)
	{
		S30Log("[LOCAL-LOBBY] game window up, server starting\n");
		LocalLobby_Start(false);
	}
	else
		S30Log("[LOCAL-LOBBY] no game window in 10 minutes -- server not started\n");
	EnterCriticalSection(&s_cs);
	s_bBootPending = false;
	LeaveCriticalSection(&s_cs);
	return 0;
}

void S30LocalLobby_BootEarly(void)
{
	std::string replay;
	if (!s_bInit || S30HostCtl_IsLauncherSession() || strstr(GetCommandLineA(), "+connect")
		|| !strstr(GetCommandLineA(), "-local_boot") || Lobby_CmdValue("-replay", replay))
		return;

	std::string playlist, map;
	EnterCriticalSection(&s_cs);
	if (Lobby_CmdValue("-local_playlist", playlist) && Lobby_CmdValue("-local_map", map))
	{
		s_pendingPlaylist = playlist;
		s_pendingMap = map;
	}
	s_bBootedEarly = true;
	s_bBootPending = true;
	LeaveCriticalSection(&s_cs);
	S30Log("[LOCAL-LOBBY] server waits for the game window\n");
	const HANDLE hThread = CreateThread(nullptr, 0, Lobby_BootThread, nullptr, 0, nullptr);
	if (hThread)
		CloseHandle(hThread);
	else
	{
		EnterCriticalSection(&s_cs);
		s_bBootPending = false;
		LeaveCriticalSection(&s_cs);
	}
}

//-----------------------------------------------------------------------------
// Local host: a match server for a catalog mode. Nothing from script reaches
// the command line unless it is a catalog playlist, one of its maps, or a
// declared setting value.
//-----------------------------------------------------------------------------
static bool Lobby_IdentOk(const std::string& s, size_t nMax)
{
	if (s.empty() || s.size() > nMax)
		return false;
	for (const char c : s)
	{
		if (!isalnum(static_cast<unsigned char>(c)) && c != '_')
			return false;
	}
	return true;
}

static int Lobby_TickRate(void)
{
	if (s_nTickPick)
		return s_nTickPick;
	std::string value;
	const int nHz = Lobby_CmdValue("-local_tickrate", value) ? atoi(value.c_str()) : Lobby_VarInt("cl_local_match_tickrate", 120);
	return (std::min)(120, (std::max)(20, nHz));
}

static int Lobby_SlotInt(const std::string& s, int nMin, int nMax, int nFallback)
{
	char* pEnd = nullptr;
	const long n = strtol(s.c_str(), &pEnd, 10);
	return (s.empty() || !pEnd || *pEnd != '\0' || n < nMin || n > nMax) ? nFallback : static_cast<int>(n);
}

static std::wstring Lobby_Widen(const std::string& s)
{
	return std::wstring(s.begin(), s.end()); // validated ASCII
}

static std::string Lobby_Narrow(const std::wstring& s)
{
	std::string out;
	out.reserve(s.size());
	for (const wchar_t c : s)
		out.push_back(static_cast<char>(c)); // built from validated ASCII
	return out;
}

static std::string LocalHost_StartMatch(std::string playlist, std::string map, const std::vector<std::string>& names,
	const std::vector<std::string>& values)
{
	if (!s_bInit)
		return "local hosting unavailable";
	EnterCriticalSection(&s_cs);
	const int eMatch = s_eMatch;
	LeaveCriticalSection(&s_cs);
	if (eMatch == MATCH_STARTING)
		return "a match is already starting";
	if (eMatch == MATCH_CONNECTING)
		return "already in a match";
	if (S30HostCtl_IsLauncherSession())
		return "launcher already hosts";
	if (!Lobby_IdentOk(playlist, 63) || !Lobby_IdentOk(map, 63) || map.size() < 3)
		return "bad mode or map";
	for (char& c : playlist)
		c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
	for (char& c : map)
		c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
	std::string why;
	if (!S30LobbyModes_IsHostable(playlist.c_str(), map.c_str(), why))
		return why;
	if (names.size() > kMaxMatchSettings || names.size() != values.size())
		return "too many settings";

	const int nTickRate = Lobby_TickRate();
	std::wstring tail = nTickRate > 20
		? L"-parallel_commands +bridge_netmode 1 +bridge_tickrate " + std::to_wstring(nTickRate) + L" +launchplaylist " + Lobby_Widen(playlist)
		: L"+launchplaylist " + Lobby_Widen(playlist);
	int nPlayers = -1, nTeams = -1;
	bool bSawSquad = false;
	for (size_t i = 0; i < names.size(); ++i)
	{
		if (!Lobby_IdentOk(names[i], 127))
			return "bad setting name";
		for (size_t j = 0; j < i; ++j)
		{
			if (!_stricmp(names[i].c_str(), names[j].c_str()))
				return "setting given twice";
		}
		const std::string bad = S30LobbyModes_CheckSetting(playlist.c_str(), names[i].c_str(), values[i].c_str());
		if (!bad.empty())
			return bad;
		if (!_stricmp(names[i].c_str(), "max_players"))
			nPlayers = Lobby_SlotInt(values[i], 1, 128, -1);
		else if (!_stricmp(names[i].c_str(), "max_teams"))
			nTeams = Lobby_SlotInt(values[i], 1, 126, -1);
		else if (!_stricmp(names[i].c_str(), "max_team_size"))
			bSawSquad = true;
		tail += L" +playlist_override_set " + Lobby_Widen(names[i]) + L" " + Lobby_Widen(values[i]);
	}
	// Squad fill on the server reads max_team_size: keep it players / teams when the host changed one of those.
	if (!bSawSquad && (nPlayers > 0 || nTeams > 0))
	{
		const int nPlayersEff = nPlayers > 0 ? nPlayers : S30LobbyModes_MaxPlayers(playlist.c_str(), kMatchFallbackPlayers);
		const int nTeamsEff = nTeams > 0 ? nTeams : S30LobbyModes_MaxTeams(playlist.c_str(), 2);
		if (nTeamsEff >= 1 && nTeamsEff <= nPlayersEff)
		{
			const std::string squad = std::to_string(nPlayersEff / nTeamsEff);
			if (S30LobbyModes_CheckSetting(playlist.c_str(), "max_team_size", squad.c_str()).empty())
				tail += L" +playlist_override_set max_team_size " + Lobby_Widen(squad);
		}
	}
	tail += L" +map " + Lobby_Widen(map);
	if (tail.size() > kCmdChars / 2)
		return "command line too long";
	const int nMaxPlayers = nPlayers > 0 ? nPlayers : S30LobbyModes_MaxPlayers(playlist.c_str(), kMatchFallbackPlayers);

	EnterCriticalSection(&s_cs);
	if (s_hosted && WaitForSingleObject(s_hosted->hProcess, 0) == WAIT_TIMEOUT)
	{
		std::vector<std::string> commands;
		commands.push_back("playlist_override_clear");
		for (size_t i = 0; i < names.size(); ++i)
			commands.push_back("playlist_override_set " + names[i] + " " + values[i]);
		// Tail tokens past the caller's names: the derived squad size.
		const size_t nSquad = tail.find(L"+playlist_override_set max_team_size ");
		if (!bSawSquad && nSquad != std::wstring::npos)
		{
			const std::wstring rest = tail.substr(nSquad + 1, tail.find(L" +map ", nSquad) - nSquad - 1);
			commands.push_back(Lobby_Narrow(rest));
		}
		commands.push_back(Lobby_CheatsRequested() ? "sv_cheats 1" : "sv_cheats 0");
		commands.push_back("bridge_setmode " + playlist + " " + map);

		const ServerPtr ticket = Hosted_NewTicket(map, commands, true);
		s_match = ticket;
		s_eMatch = MATCH_STARTING;
		s_matchReason.clear();
		s_eLobby = LOBBY_READY;
		s_bConnectWhenReady = false;
		const bool bStarted = Hosted_StartSwitch(ticket);
		LeaveCriticalSection(&s_cs);
		S30Log("[LOCAL-HOST] start %s on %s in process settings=%zu\n", playlist.c_str(), map.c_str(), names.size());
		return bStarted ? "" : "could not start the level change";
	}
	ServerPtr p = Lobby_Spawn(tail, nMaxPlayers, false, true, why);
	if (!p)
	{
		s_eMatch = MATCH_FAILED;
		s_matchReason = why;
		LeaveCriticalSection(&s_cs);
		S30Log("[LOCAL-HOST] refused: %s\n", why.c_str());
		return why;
	}
	s_match = p;
	s_eMatch = MATCH_STARTING;
	s_matchReason.clear();
	LeaveCriticalSection(&s_cs);
	S30Log("[LOCAL-HOST] start %s on %s players=%d settings=%zu\n", playlist.c_str(), map.c_str(), nMaxPlayers, names.size());
	Lobby_StartWatch(p);
	return "";
}

static void Cmd_LocalHostStart(int nArgs, const char* const* ppszArgs)
{
	if (nArgs != 3)
	{
		S30Log("[LOCAL-HOST] usage: local_host_start <playlist> <map>\n");
		return;
	}
	const std::string playlist = ppszArgs[1];
	const std::string map = ppszArgs[2];
	if (!_stricmp(map.c_str(), "mp_lobby"))
	{
		LocalLobby_Start(true);
		return;
	}
	if (!Lobby_IdentOk(playlist, 63) || !Lobby_IdentOk(map, 63) || map.size() < 3)
	{
		S30Log("[LOCAL-HOST] refused: bad mode or map\n");
		return;
	}

	EnterCriticalSection(&s_cs);
	const bool bBooting = s_lobby && s_eLobby == LOBBY_STARTING;
	const bool bWillBoot = !s_hosted && !s_lobby && Lobby_VarInt("cl_local_host_inprocess", 1) && S30ListenHost_CanBoot();
	const bool bInMatch = s_eMatch == MATCH_CONNECTING && s_hosted;
	if (bBooting || bWillBoot)
	{
		s_pendingPlaylist = playlist;
		s_pendingMap = map;
	}
	LeaveCriticalSection(&s_cs);

	if (bWillBoot)
		LocalLobby_Start(false);
	if (bBooting || bWillBoot)
		return;

	if (bInMatch)
	{
		std::string why;
		if (!S30LobbyModes_IsHostable(playlist.c_str(), map.c_str(), why))
		{
			S30Log("[LOCAL-HOST] refused: %s\n", why.c_str());
			return;
		}
		if (S30LocalLobby_SwitchLevel(playlist.c_str(), map.c_str(), why))
			return;
	}

	const std::string why = LocalHost_StartMatch(playlist, map, {}, {});
	if (!why.empty())
		S30Log("[LOCAL-HOST] refused: %s\n", why.c_str());
}

static int64_t UIScript_LocalHost_StartMatch(HSQUIRRELVM_S30 v)
{
	std::string playlist, map;
	std::vector<std::string> names, values;
	if (!S30Sq_GetStringBounded(v, 1, playlist, 63) || !S30Sq_GetStringBounded(v, 2, map, 63)
		|| !S30Sq_GetStringArray(v, 3, names, kMaxMatchSettings, 127) || !S30Sq_GetStringArray(v, 4, values, kMaxMatchSettings, 63)
		|| names.size() != values.size())
	{
		S30Log("[LOCAL-HOST] refused args\n");
		return S30Sq_ReturnString(v, "bad arguments");
	}
	const std::string why = LocalHost_StartMatch(playlist, map, names, values);
	if (!why.empty())
		S30Log("[LOCAL-HOST] Play refused %s on %s: %s\n", playlist.c_str(), map.c_str(), why.c_str());
	return S30Sq_ReturnString(v, why.c_str());
}

// "tickrate" is the rate the next server boot uses, "tickrate_live" the rate the running
// in-process server booted with (0 when none runs), "cheats" what the next match gets.
static int64_t UIScript_LocalHost_GetOption(HSQUIRRELVM_S30 v)
{
	std::string name;
	if (!S30Sq_GetStringBounded(v, 1, name, 31))
		return S30Sq_ReturnInt(v, 0);
	if (name == "tickrate")
		return S30Sq_ReturnInt(v, Lobby_TickRate());
	if (name == "tickrate_live")
		return S30Sq_ReturnInt(v, s_nLiveTickRate);
	if (name == "cheats")
		return S30Sq_ReturnInt(v, Lobby_CheatsRequested() ? 1 : 0);
	return S30Sq_ReturnInt(v, 0);
}

static int64_t UIScript_LocalHost_SetOption(HSQUIRRELVM_S30 v)
{
	std::string name;
	if (!S30Sq_GetStringBounded(v, 1, name, 31))
		return S30Sq_ReturnBool(v, false);
	const int nValue = S30Sq_GetInt(v, 2);
	char szLine[64];
	if (name == "tickrate" && (nValue == 20 || nValue == 60 || nValue == 120))
	{
		s_nTickPick = nValue;
		snprintf(szLine, sizeof(szLine), "cl_local_match_tickrate %d", nValue);
	}
	else if (name == "cheats" && (nValue == 0 || nValue == 1))
	{
		s_nCheatsPick = nValue;
		snprintf(szLine, sizeof(szLine), "cl_local_match_cheats %d", nValue);
	}
	else
	{
		S30Log("[LOCAL-HOST] refused option %s=%d\n", name.c_str(), nValue);
		return S30Sq_ReturnBool(v, false);
	}
	S30Console_Submit(szLine);
	S30LauncherHandoff_SendLocalOptions(Lobby_TickRate(), Lobby_CheatsRequested() ? 1 : 0);
	S30Log("[LOCAL-HOST] option %s=%d\n", name.c_str(), nValue);
	return S30Sq_ReturnBool(v, true);
}

static int64_t UIScript_LocalHost_GetState(HSQUIRRELVM_S30 v)
{
	EnterCriticalSection(&s_cs);
	const char* psz = "idle";
	switch (s_eMatch)
	{
	case MATCH_STARTING: psz = "starting"; break;
	case MATCH_FAILED: psz = "failed"; break;
	case MATCH_CONNECTING:
	{
		char szMap[64], szMode[64];
		S30Bridge_AcceptedLevel(szMap, sizeof(szMap), szMode, sizeof(szMode));
		psz = szMap[0] ? "in_match" : "connecting";
		break;
	}
	default: break;
	}
	LeaveCriticalSection(&s_cs);
	return S30Sq_ReturnString(v, psz);
}

static int64_t UIScript_LocalHost_GetReason(HSQUIRRELVM_S30 v)
{
	EnterCriticalSection(&s_cs);
	const std::string reason = s_matchReason;
	LeaveCriticalSection(&s_cs);
	return S30Sq_ReturnString(v, reason.c_str());
}

static int64_t UIScript_LocalHost_Cancel(HSQUIRRELVM_S30 v)
{
	EnterCriticalSection(&s_cs);
	if (s_eMatch == MATCH_STARTING)
	{
		S30Log("[LOCAL-HOST] cancel\n");
		Lobby_Stop(s_match);
		s_matchReason.clear();
		// A server still booting onto its first match goes to the lobby once it is up.
		if (!s_match && s_lobby && !s_lobby->map.empty())
			s_eMatch = MATCH_IDLE;
	}
	LeaveCriticalSection(&s_cs);
	return S30Sq_ReturnVoid(v);
}

static int64_t UIScript_LocalHost_Dismiss(HSQUIRRELVM_S30 v)
{
	EnterCriticalSection(&s_cs);
	if (s_eMatch == MATCH_FAILED)
	{
		s_eMatch = MATCH_IDLE;
		s_matchReason.clear();
	}
	LeaveCriticalSection(&s_cs);
	return S30Sq_ReturnVoid(v);
}

// Selecting a playlist in the lobby would otherwise preload the map its rotation clock
// picks. A pak this install lacks then disconnects the client with DISCONNECT_RPAK_ERROR.
static void Lobby_DisableMapPrecache(void)
{
	const int nOldFlags = S30ConCommand_ClearFlags("match_precachemap", 0x2 /*DEVELOPMENTONLY*/);
	if (nOldFlags < 0 || !S30Console_SendToEngine("match_precachemap 0"))
		S30Log("[LOCAL-LOBBY] match_precachemap not turned off (flags %d)\n", nOldFlags);
}

int S30NativeFamilies_RegisterLobbyConVars(void)
{
	Lobby_DisableMapPrecache();
	const int nRelease = S30_FCVAR_RELEASE | S30_FCVAR_CLIENTDLL;
	int n = 0;
	n += S30ConCommand_RegisterConVarEx("cl_local_lobby_enable", "1", "When 1, the main menu Play button starts a hidden local lobby server.",
		nRelease, true, 0.0f, true, 1.0f);
	n += S30ConCommand_RegisterConVarEx("cl_local_host_inprocess", "1", "Run local servers inside the game process. 0 = a hidden server process.",
		nRelease, true, 0.0f, true, 1.0f);
	n += S30ConCommand_RegisterConVarEx("cl_local_lobby_autoplay", "0", "When 1, go straight to the local lobby once the main menu is ready, without Continue.",
		nRelease, true, 0.0f, true, 1.0f);
	n += S30ConCommand_RegisterConVarEx("cl_local_lobby_prewarm", "1",
		"When 1, start the hidden lobby server as soon as the main menu is ready.", nRelease, true, 0.0f, true, 1.0f);
	n += S30ConCommand_RegisterConVarEx("cl_local_lobby_return", "1", "When 1, leaving a local match starts the local lobby again.",
		nRelease, true, 0.0f, true, 1.0f);
	n += S30ConCommand_RegisterConVarEx("cl_local_lobby_small_pool", "1", "When 1, the local lobby server uses the small snapshot pool.",
		nRelease, true, 0.0f, true, 1.0f);
	n += S30ConCommand_RegisterConVarEx("cl_local_match_tickrate", "120", "Tick and snapshot rate of local matches in Hz (20 = stock netcode).",
		nRelease | S30_FCVAR_ARCHIVE, true, 20.0f, true, 120.0f);
	n += S30ConCommand_RegisterConVarEx("cl_local_match_cheats", "0", "When 1, local matches run with sv_cheats 1.",
		nRelease | S30_FCVAR_ARCHIVE, true, 0.0f, true, 1.0f);
	n += S30ConCommand_RegisterConVarEx("cl_local_lobby_show_console", "0", "If 1, the local lobby server window is visible.",
		S30_FCVAR_DEVELOPMENTONLY | S30_FCVAR_CLIENTDLL, true, 0.0f, true, 1.0f);
	return n;
}

// Leave Match: back to the local lobby. On this process's server the level changes with the
// player kept; from a remote match the client leaves and joins (or boots) the local lobby.
// False lets the script's stock leave run.
static int64_t UIScript_LocalLobby_LeaveMatch(HSQUIRRELVM_S30 v)
{
	if (!s_bInit || !Lobby_VarInt("cl_local_lobby_return", 1) || !Lobby_VarInt("cl_local_lobby_enable", 1)
		|| strcmp(S30Bridge_StateName(), "accepted") != 0)
		return S30Sq_ReturnBool(v, false);
	char szMap[64], szMode[64];
	S30Bridge_AcceptedLevel(szMap, sizeof(szMap), szMode, sizeof(szMode));
	if (!_stricmp(szMap, "mp_lobby"))
		return S30Sq_ReturnBool(v, false);

	if (S30LocalLobby_IsOwnConnection())
	{
		std::string why;
		const bool bHosted = S30LocalLobby_SwitchLevel(kHostedDefaultPlaylist, "mp_lobby", why);
		S30Log("[LOCAL-LOBBY] leave %s: %s\n", szMap, !bHosted ? "no in-process server" : why.empty() ? "lobby in place" : why.c_str());
		return S30Sq_ReturnBool(v, bHosted && why.empty());
	}

	S30Log("[LOCAL-LOBBY] leave remote match on %s for the local lobby\n", szMap);
	S30Bridge_Disconnect();
	LocalLobby_Start(true);
	return S30Sq_ReturnBool(v, true);
}

void S30LocalLobby_Register(void)
{
	S30Commands_Register("local_host_start", "Start a local match on the in-process server. Usage: local_host_start <playlist> <map>", &Cmd_LocalHostStart);
	InitializeCriticalSection(&s_cs);
	s_bInit = true;
	S30Commands_Register("cl_local_lobby_start", "Start the hidden local lobby and connect when it is ready.", Cmd_LocalLobbyStart);
	S30Commands_Register("cl_local_lobby_stop", "Stop the hidden local lobby server.", Cmd_LocalLobbyStop);

	S30Natives_Add(S30_VM_UI, "LocalLobby_GetState", "string", "", UIScript_LocalLobby_GetState);
	S30Natives_Add(S30_VM_UI, "LocalLobby_GetReason", "string", "", UIScript_LocalLobby_GetReason);
	S30Natives_Add(S30_VM_UI, "LocalLobby_Prewarm", "void", "", UIScript_LocalLobby_Prewarm);
	S30Natives_Add(S30_VM_UI, "LocalLobby_Start", "void", "", UIScript_LocalLobby_Start);
	S30Natives_Add(S30_VM_UI, "LocalLobby_IsJoining", "bool", "", UIScript_LocalLobby_IsJoining);
	S30Natives_Add(S30_VM_UI, "LocalHost_StartMatch", "string", "string playlist, string map, array< string > names, array< string > values",
		UIScript_LocalHost_StartMatch);
	S30Natives_Add(S30_VM_UI, "LocalHost_GetState", "string", "", UIScript_LocalHost_GetState);
	S30Natives_Add(S30_VM_UI, "LocalHost_GetOption", "int", "string name", UIScript_LocalHost_GetOption);
	S30Natives_Add(S30_VM_UI, "LocalHost_SetOption", "bool", "string name, int value", UIScript_LocalHost_SetOption);
	S30Natives_Add(S30_VM_UI, "LocalHost_GetReason", "string", "", UIScript_LocalHost_GetReason);
	S30Natives_Add(S30_VM_UI, "LocalHost_Cancel", "void", "", UIScript_LocalHost_Cancel);
	S30Natives_Add(S30_VM_UI, "LocalHost_Dismiss", "void", "", UIScript_LocalHost_Dismiss);
	S30Natives_Add(S30_VM_UI, "LocalLobby_LeaveMatch", "bool", "", UIScript_LocalLobby_LeaveMatch);
}
