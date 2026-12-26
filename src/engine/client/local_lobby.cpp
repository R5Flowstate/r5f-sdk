//=============================================================================//
//
// Purpose: Spawn a hidden loopback dedi and land the menu in mp_lobby; host
//          the match a player picks there on a second one.
//
//=============================================================================//
#include "core/stdafx.h"
#include "engine/client/local_lobby.h"
#include "engine/client/listen_host.h"
#include "engine/client/lobby_modes.h"
#include "engine/client/mod_manager.h"
#include "engine/client/cl_rcon_launcher.h"
#include "engine/client/bridge_join_auth.h"
#include "engine/client/demo_bridge.h"
#include "common/protocol.h"
#include "tier0/dbg.h"
#include "tier0/commandline.h"
#include "tier1/cvar.h"
#include "tier1/convar.h"
#include "tier1/strtools.h"
#include "rtech/playlists/playlists.h"
#include "vscript/languages/squirrel_re/include/sqvm.h"
#include "vscript/vsquirrel_s21.h"
#include "vscript/languages/squirrel_re/vsquirrel.h"
#include "vscript/languages/squirrel_re/include/sqobject.h"
#include "vscript/languages/squirrel_re/include/sqstring.h"
#include "vscript/languages/squirrel_re/include/sqarray.h"

#include <bcrypt.h>
#include <new>
#include <psapi.h>
#include <ws2tcpip.h>

#pragma comment(lib, "bcrypt.lib")
#pragma comment(lib, "psapi.lib")

static ConVar cl_local_lobby_enable("cl_local_lobby_enable", "1", FCVAR_RELEASE,
	"When 1, the main menu Play button starts a hidden local lobby server.");

static ConVar cl_local_lobby_prewarm("cl_local_lobby_prewarm", "1", FCVAR_RELEASE,
	"When 1, start the hidden lobby server as soon as the main menu is ready.");

static ConVar cl_local_lobby_autoplay("cl_local_lobby_autoplay", "1", FCVAR_RELEASE,
	"When 1, go straight to the local lobby once the main menu is ready, without Continue.");

static ConVar cl_local_lobby_return("cl_local_lobby_return", "1", FCVAR_RELEASE,
	"When 1, leaving a remote match starts the local lobby again.");

static ConVar cl_local_lobby_timeout("cl_local_lobby_timeout", "60", FCVAR_RELEASE,
	"Seconds to wait for the local lobby server before it is stopped.");

static ConVar cl_local_lobby_small_pool("cl_local_lobby_small_pool", "1", FCVAR_RELEASE,
	"When 1, the local lobby server uses the small snapshot pool.");

static ConVar cl_local_match_tickrate("cl_local_match_tickrate", "120", FCVAR_RELEASE | FCVAR_ARCHIVE,
	"Tick and snapshot rate of local matches in Hz (20 = stock netcode).", true, 20.f, true, 120.f);
static ConVar cl_local_lobby_show_console("cl_local_lobby_show_console", "0", FCVAR_DEVELOPMENTONLY,
	"If 1, the local lobby server window is visible.");

static ConVar cl_local_match_timeout("cl_local_match_timeout", "600", FCVAR_RELEASE,
	"Seconds to wait for a local match server before it is stopped.");

static constexpr int kGamePortFirst = 37100;
static constexpr int kGamePortLast = 37199;
static constexpr int kRconPortFirst = 37200;
static constexpr int kRconPortLast = 37299;
static constexpr int kFailCap = 3;
static constexpr int kLocalLobbyMaxPlayers = 8;
static constexpr int kInProcessMaxPlayers = 60;
static constexpr size_t kEnvWchars = 32768;
static constexpr int kMaxMatchSettings = 32;
static constexpr int kMatchFallbackPlayers = 8;
static constexpr size_t kCmdWchars = 8192;
static constexpr uint32_t kShareMagic =
	(static_cast<uint32_t>('R') << 24) |
	(static_cast<uint32_t>('5') << 16) |
	(static_cast<uint32_t>('L') << 8) |
	static_cast<uint32_t>('L');
static constexpr uint32_t kShareVersion = 1;

enum class eLocalLobbyState : int
{
	Idle = 0,
	Starting,
	Ready,
	Connecting,
	InLobby,
	Joined,
	Failed,
	Stopping,
};

static eLocalLobbyState s_eState = eLocalLobbyState::Idle;
static char s_szReason[96] = {};
static int s_nFails = 0;
static int s_nGamePort = 0;
static int s_nRconPort = 0;
static bool s_bConnectWhenReady = false;
static bool s_bWantReturn = false;
static bool s_bOwnLobbySession = false;
static bool s_bRemoteSession = false;
static bool s_bReturnSpent = false;
static bool s_bIgnoreNextEnd = false;
static bool s_bShutdown = false;
static unsigned long long s_ullStartMs = 0;
static unsigned long long s_ullStopDeadline = 0;
static char s_szStopReason[64] = {};
static HANDLE s_hJob = nullptr;
static HANDLE s_hProcess = nullptr;
static HANDLE s_hReady = nullptr;
static HANDLE s_hShared = nullptr;
static DWORD s_dwDediPid = 0;
static bool s_bAwaitShared = false;
static bool s_bShareBusy = false;
static bool s_bJoinedFull = false;

enum class eMatchState : int
{
	Idle = 0,
	Starting,
	Connecting,
	InMatch,
	Stopping,
	Failed,
};

static eMatchState s_eMatch = eMatchState::Idle;
static char s_szMatchReason[96] = {};
static HANDLE s_hMatchProcess = nullptr;
static HANDLE s_hMatchReady = nullptr;
static int s_nMatchPort = 0;
static int s_nMatchRcon = 0;
static char s_szMatchPass[49] = {};
static bool s_bMatchAdoptPending = false;
static bool s_bMatchRconOwned = false;
static bool s_bMatchFull = false;
static bool s_bMatchWantLobby = false;
static unsigned long long s_ullMatchStartMs = 0;
static unsigned long long s_ullMatchStopDeadline = 0;
static unsigned long long s_ullMatchNoneSince = 0;

// One in-process server per client process; it stays up across lobby and matches.
static bool s_bHosted = false;
static bool s_bHostedMatch = false;
static bool s_bHostedSawDrop = false;
static bool s_bHostedTargetLocked = false;
static HANDLE s_hHostedThread = nullptr;
static HANDLE s_hHostedReady = nullptr;
static int s_nHostedPort = 0;
static char s_szHostedMap[64] = {};
static char s_szHostedTarget[64] = "mp_lobby";
static unsigned long long s_ullHostedReadyMs = 0;

static const char* const kHostedDefaultPlaylist = "dev_default";

static void StopMatch(bool bReturnToLobby, bool bNow);
static void PollMatch(void);

struct LocalLobbyShare_s
{
	uint32_t magic;
	uint32_t version;
	uint32_t ownerPid;
	uint32_t dediPid;
	uint16_t gamePort;
	uint16_t reserved;
	uint32_t ready;
};
static_assert(sizeof(LocalLobbyShare_s) == 24, "local lobby share record");

static const char* StateName(eLocalLobbyState e)
{
	switch (e)
	{
	case eLocalLobbyState::Idle: return "idle";
	case eLocalLobbyState::Starting: return "starting";
	case eLocalLobbyState::Ready: return "ready";
	case eLocalLobbyState::Connecting: return "connecting";
	case eLocalLobbyState::InLobby: return "in_lobby";
	case eLocalLobbyState::Joined: return "joined";
	case eLocalLobbyState::Failed: return "failed";
	case eLocalLobbyState::Stopping: return "stopping";
	}
	return "idle";
}

const char* LocalLobby_GetState(void)
{
	return StateName(s_eState);
}

const char* LocalLobby_GetReason(void)
{
	return s_szReason;
}

static void SetReason(const char* psz)
{
	V_strncpy(s_szReason, psz ? psz : "", sizeof(s_szReason));
}

static bool ChildAlive(void)
{
	return s_hProcess && WaitForSingleObject(s_hProcess, 0) == WAIT_TIMEOUT;
}

static bool MatchAlive(void)
{
	return s_hMatchProcess && WaitForSingleObject(s_hMatchProcess, 0) == WAIT_TIMEOUT;
}

bool LocalLobby_HoldsServer(void)
{
	return ChildAlive() || s_eState == eLocalLobbyState::Starting || s_eState == eLocalLobbyState::Stopping
		|| MatchAlive() || s_eMatch == eMatchState::Starting || s_eMatch == eMatchState::Stopping;
}

static void CloseShared(void);

static void CloseChildHandles(void)
{
	if (s_hProcess)
	{
		CloseHandle(s_hProcess);
		s_hProcess = nullptr;
	}
	if (s_hReady)
	{
		CloseHandle(s_hReady);
		s_hReady = nullptr;
	}
	CloseShared();
	s_nGamePort = 0;
	s_nRconPort = 0;
}

static bool EnsureJob(void)
{
	if (s_hJob)
		return true;

	s_hJob = CreateJobObjectW(nullptr, nullptr);
	if (!s_hJob)
		return false;

	JOBOBJECT_EXTENDED_LIMIT_INFORMATION info;
	memset(&info, 0, sizeof(info));
	info.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
	if (!SetInformationJobObject(s_hJob, JobObjectExtendedLimitInformation, &info, sizeof(info)))
	{
		CloseHandle(s_hJob);
		s_hJob = nullptr;
		return false;
	}
	return true;
}

static bool RandomBytes(unsigned char* p, ULONG n)
{
	return BCryptGenRandom(nullptr, p, n, BCRYPT_USE_SYSTEM_PREFERRED_RNG) == 0;
}

static void BytesToHex(const unsigned char* p, int n, char* out)
{
	static const char kHex[] = "0123456789abcdef";
	for (int i = 0; i < n; ++i)
	{
		out[i * 2] = kHex[p[i] >> 4];
		out[i * 2 + 1] = kHex[p[i] & 0xF];
	}
	out[n * 2] = '\0';
}

static bool ProbeBind(int nFamily, int nSockType, int nProto, int nPort, bool bDualStack)
{
	const SOCKET s = socket(nFamily, nSockType, nProto);
	if (s == INVALID_SOCKET)
		return false;

	int nExclusive = 1;
	if (setsockopt(s, SOL_SOCKET, SO_EXCLUSIVEADDRUSE,
			reinterpret_cast<const char*>(&nExclusive), sizeof(nExclusive)) != 0)
	{
		closesocket(s);
		return false;
	}

	if (bDualStack)
	{
		int nV6Only = 0;
		if (setsockopt(s, IPPROTO_IPV6, IPV6_V6ONLY,
				reinterpret_cast<const char*>(&nV6Only), sizeof(nV6Only)) != 0)
		{
			closesocket(s);
			return false;
		}
	}

	int nRc = SOCKET_ERROR;
	if (nFamily == AF_INET)
	{
		sockaddr_in addr;
		memset(&addr, 0, sizeof(addr));
		addr.sin_family = AF_INET;
		addr.sin_addr.s_addr = htonl(INADDR_ANY);
		addr.sin_port = htons(static_cast<u_short>(nPort));
		nRc = bind(s, reinterpret_cast<sockaddr*>(&addr), sizeof(addr));
	}
	else
	{
		sockaddr_in6 addr;
		memset(&addr, 0, sizeof(addr));
		addr.sin6_family = AF_INET6;
		addr.sin6_addr = in6addr_any;
		addr.sin6_port = htons(static_cast<u_short>(nPort));
		nRc = bind(s, reinterpret_cast<sockaddr*>(&addr), sizeof(addr));
	}

	closesocket(s);
	return nRc == 0;
}

static bool PortIsFree(int nPort, int nSockType, int nProto)
{
	if (!ProbeBind(AF_INET, nSockType, nProto, nPort, false))
		return false;
	return ProbeBind(AF_INET6, nSockType, nProto, nPort, true);
}

// A server we spawned a moment ago may not have bound its ports yet, so a bind
// probe alone would hand the lobby's port to the match server too.
static bool PortIsOurs(const int nPort)
{
	return nPort == s_nGamePort || nPort == s_nRconPort || nPort == s_nMatchPort || nPort == s_nMatchRcon;
}

static int FirstFreePort(int nFirst, int nLast, int nSockType, int nProto)
{
	for (int n = nFirst; n <= nLast; ++n)
	{
		if (!PortIsOurs(n) && PortIsFree(n, nSockType, nProto))
			return n;
	}
	return 0;
}

static int HostPortOf(const char* pszHost)
{
	if (!pszHost || !pszHost[0])
		return -1;

	if (pszHost[0] == '[')
	{
		const char* br = strchr(pszHost, ']');
		if (!br || br[1] != ':')
			return -1;
		return atoi(br + 2);
	}

	const char* colon = strchr(pszHost, ':');
	if (!colon || strchr(colon + 1, ':'))
		return -1;
	return atoi(colon + 1);
}

static bool HostIsOurs(const char* pszHost)
{
	if (s_nGamePort <= 0)
		return false;
	if (!s_hProcess && s_eState != eLocalLobbyState::Joined)
		return false;
	if (!Bridge_IsTrueLoopbackHost(pszHost))
		return false;

	const int nPort = HostPortOf(pszHost);
	if (nPort > 0)
		return nPort == s_nGamePort;

	ConVar* const pHostPort = g_pCVar ? g_pCVar->FindVar("hostport") : nullptr;
	return pHostPort && pHostPort->GetInt() == s_nGamePort;
}

static bool MatchHostIsOurs(const char* pszHost)
{
	if (s_nMatchPort <= 0 || !s_hMatchProcess)
		return false;
	if (!Bridge_IsTrueLoopbackHost(pszHost))
		return false;
	return HostPortOf(pszHost) == s_nMatchPort;
}

bool LocalLobby_IsOwnHost(const char* pszHost)
{
	return HostIsOurs(pszHost) || MatchHostIsOurs(pszHost);
}

static bool ReasonBlocksReturn(const char* psz)
{
	if (!psz || !psz[0])
		return false;
	if (!V_stricmp(psz, "new connect"))
		return true;
	if (V_stristr(psz, "ban") || V_stristr(psz, "auth") || V_stristr(psz, "version") || V_stristr(psz, "protocol"))
		return true;
	return false;
}

static bool InstallPaths(wchar_t* pszDir, size_t nDir, wchar_t* pszExe, size_t nExe)
{
	wchar_t szMod[1024];
	const DWORD n = GetModuleFileNameW(nullptr, szMod, static_cast<DWORD>(sizeof(szMod) / sizeof(szMod[0])));
	if (n == 0 || n >= (sizeof(szMod) / sizeof(szMod[0])) - 1)
		return false;

	wchar_t* slash = wcsrchr(szMod, L'\\');
	if (!slash)
		slash = wcsrchr(szMod, L'/');
	if (!slash || slash == szMod)
		return false;
	*slash = L'\0';

	if (wcschr(szMod, L'"'))
		return false;

	if (_snwprintf_s(pszDir, nDir, _TRUNCATE, L"%s", szMod) < 0)
		return false;
	if (_snwprintf_s(pszExe, nExe, _TRUNCATE, L"%s\\r5apex_ds.exe", szMod) < 0)
		return false;
	return true;
}

static bool FileExistsW(const wchar_t* psz)
{
	const DWORD attr = GetFileAttributesW(psz);
	return attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY) == 0;
}

static bool ServerDllPresent(const wchar_t* pszDir)
{
	wchar_t sz[1024];
	if (_snwprintf_s(sz, sizeof(sz) / sizeof(sz[0]), _TRUNCATE, L"%s\\server.dll", pszDir) >= 0 && FileExistsW(sz))
		return true;
	if (_snwprintf_s(sz, sizeof(sz) / sizeof(sz[0]), _TRUNCATE, L"%s\\game\\server.dll", pszDir) >= 0 && FileExistsW(sz))
		return true;
	return false;
}

static void CloseShared(void)
{
	if (!s_hShared)
		return;

	void* p = MapViewOfFile(s_hShared, FILE_MAP_WRITE, 0, 0, sizeof(LocalLobbyShare_s));
	if (p)
	{
		static_cast<LocalLobbyShare_s*>(p)->ready = 0;
		UnmapViewOfFile(p);
	}
	CloseHandle(s_hShared);
	s_hShared = nullptr;
	s_dwDediPid = 0;
}

static void MarkSharedReady(void)
{
	if (!s_hShared)
		return;

	void* p = MapViewOfFile(s_hShared, FILE_MAP_WRITE, 0, 0, sizeof(LocalLobbyShare_s));
	if (!p)
		return;
	static_cast<LocalLobbyShare_s*>(p)->ready = 1;
	UnmapViewOfFile(p);
}

enum class eShare_t : int
{
	Spawn = 0,
	Wait,
	Join,
	Block,
};

struct ShareDecision_s
{
	eShare_t kind;
	uint32_t ownerPid;
	int port;
	char reason[48];
};

static bool ShareName(wchar_t* pszName, size_t nName, wchar_t* pszExe, size_t nExe)
{
	wchar_t szDir[1024];
	if (!InstallPaths(szDir, sizeof(szDir) / sizeof(szDir[0]), pszExe, nExe))
		return false;

	unsigned long long h = 14695981039346656037ULL;
	for (const wchar_t* p = szDir; *p; ++p)
	{
		wchar_t c = *p;
		if (c >= L'A' && c <= L'Z')
			c = static_cast<wchar_t>(c - L'A' + L'a');
		const unsigned char* b = reinterpret_cast<const unsigned char*>(&c);
		for (int i = 0; i < static_cast<int>(sizeof(wchar_t)); ++i)
		{
			h ^= b[i];
			h *= 1099511628211ULL;
		}
	}

	char hex[17];
	V_snprintf(hex, sizeof(hex), "%016llx", h);
	wchar_t whex[17];
	for (int i = 0; i < 16; ++i)
		whex[i] = static_cast<wchar_t>(static_cast<unsigned char>(hex[i]));
	whex[16] = L'\0';
	return _snwprintf_s(pszName, nName, _TRUNCATE, L"Local\\r5f-local-lobby-%s", whex) >= 0;
}

static bool ReadShare(HANDLE h, LocalLobbyShare_s* pOut)
{
	void* p = MapViewOfFile(h, FILE_MAP_READ, 0, 0, sizeof(LocalLobbyShare_s));
	if (!p)
		return false;
	memcpy(pOut, p, sizeof(*pOut));
	UnmapViewOfFile(p);
	return true;
}

static bool PidAlive(DWORD dwPid)
{
	if (dwPid == 0)
		return false;
	HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, dwPid);
	if (!h)
		return GetLastError() == ERROR_ACCESS_DENIED;
	DWORD dwCode = 0;
	const BOOL bOk = GetExitCodeProcess(h, &dwCode);
	CloseHandle(h);
	return bOk && dwCode == STILL_ACTIVE;
}

static bool DediImageMatches(DWORD dwPid, const wchar_t* pszExe, char* pszWhy, size_t nWhy)
{
	HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, dwPid);
	if (!h)
	{
		V_strncpy(pszWhy, "dedi image unreadable", nWhy);
		return false;
	}

	wchar_t szImage[1024];
	DWORD n = static_cast<DWORD>(sizeof(szImage) / sizeof(szImage[0]));
	const BOOL bOk = QueryFullProcessImageNameW(h, 0, szImage, &n);
	CloseHandle(h);
	if (!bOk)
	{
		V_strncpy(pszWhy, "dedi image unreadable", nWhy);
		return false;
	}
	if (_wcsicmp(szImage, pszExe) != 0)
	{
		V_strncpy(pszWhy, "dedi image", nWhy);
		return false;
	}
	return true;
}

static void InspectShared(ShareDecision_s* pOut)
{
	pOut->kind = eShare_t::Spawn;
	pOut->ownerPid = 0;
	pOut->port = 0;
	pOut->reason[0] = '\0';

	wchar_t szName[96];
	wchar_t szExe[1024];
	if (!ShareName(szName, sizeof(szName) / sizeof(szName[0]), szExe, sizeof(szExe) / sizeof(szExe[0])))
		return;

	HANDLE h = OpenFileMappingW(FILE_MAP_READ, FALSE, szName);
	if (!h)
		return;

	LocalLobbyShare_s rec;
	memset(&rec, 0, sizeof(rec));
	const bool bRead = ReadShare(h, &rec);
	CloseHandle(h);
	if (!bRead)
	{
		V_strncpy(pOut->reason, "unreadable", sizeof(pOut->reason));
		return;
	}

	pOut->ownerPid = rec.ownerPid;
	pOut->port = static_cast<int>(rec.gamePort);

	const bool bOwnerAlive = PidAlive(rec.ownerPid);
	const bool bSelf = rec.ownerPid == GetCurrentProcessId();

	if (rec.magic != kShareMagic)
	{
		V_strncpy(pOut->reason, "magic", sizeof(pOut->reason));
		pOut->kind = (bOwnerAlive && !bSelf) ? eShare_t::Block : eShare_t::Spawn;
		return;
	}
	if (rec.version != kShareVersion)
	{
		V_strncpy(pOut->reason, "version", sizeof(pOut->reason));
		pOut->kind = (bOwnerAlive && !bSelf) ? eShare_t::Block : eShare_t::Spawn;
		return;
	}
	if (bSelf)
	{
		V_strncpy(pOut->reason, "self", sizeof(pOut->reason));
		pOut->kind = eShare_t::Block;
		return;
	}
	if (rec.gamePort < kGamePortFirst || rec.gamePort > kGamePortLast)
	{
		V_strncpy(pOut->reason, "port", sizeof(pOut->reason));
		pOut->kind = bOwnerAlive ? eShare_t::Block : eShare_t::Spawn;
		return;
	}
	if (!bOwnerAlive)
	{
		V_strncpy(pOut->reason, "owner dead", sizeof(pOut->reason));
		pOut->kind = eShare_t::Spawn;
		return;
	}
	if (!PidAlive(rec.dediPid))
	{
		V_strncpy(pOut->reason, "dedi dead", sizeof(pOut->reason));
		pOut->kind = eShare_t::Spawn;
		return;
	}

	char szWhy[48];
	szWhy[0] = '\0';
	if (!DediImageMatches(rec.dediPid, szExe, szWhy, sizeof(szWhy)))
	{
		V_strncpy(pOut->reason, szWhy[0] ? szWhy : "dedi image", sizeof(pOut->reason));
		pOut->kind = eShare_t::Block;
		return;
	}
	if (rec.ready != 1)
	{
		pOut->kind = eShare_t::Wait;
		return;
	}
	pOut->kind = eShare_t::Join;
}

static bool PublishShared(DWORD dwDediPid, int nGamePort)
{
	s_bShareBusy = false;

	wchar_t szName[96];
	wchar_t szExe[1024];
	if (!ShareName(szName, sizeof(szName) / sizeof(szName[0]), szExe, sizeof(szExe) / sizeof(szExe[0])))
		return false;

	SetLastError(0);
	HANDLE h = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0,
		static_cast<DWORD>(sizeof(LocalLobbyShare_s)), szName);
	if (!h)
	{
		Warning(eDLL_T::CLIENT, "[LOCAL-LOBBY] share map failed gle=%lu\n", GetLastError());
		return false;
	}

	const DWORD dwErr = GetLastError();
	if (dwErr == ERROR_ALREADY_EXISTS)
	{
		LocalLobbyShare_s cur;
		memset(&cur, 0, sizeof(cur));
		if (ReadShare(h, &cur)
			&& cur.magic == kShareMagic
			&& cur.version == kShareVersion
			&& cur.ownerPid != GetCurrentProcessId()
			&& PidAlive(cur.ownerPid))
		{
			CloseHandle(h);
			s_bShareBusy = true;
			return false;
		}
	}

	void* p = MapViewOfFile(h, FILE_MAP_WRITE, 0, 0, sizeof(LocalLobbyShare_s));
	if (!p)
	{
		CloseHandle(h);
		Warning(eDLL_T::CLIENT, "[LOCAL-LOBBY] share map failed gle=%lu\n", GetLastError());
		return false;
	}

	LocalLobbyShare_s rec;
	memset(&rec, 0, sizeof(rec));
	rec.magic = kShareMagic;
	rec.version = kShareVersion;
	rec.ownerPid = GetCurrentProcessId();
	rec.dediPid = dwDediPid;
	rec.gamePort = static_cast<uint16_t>(nGamePort);
	rec.reserved = 0;
	rec.ready = 0;
	memcpy(p, &rec, sizeof(rec));
	UnmapViewOfFile(p);

	s_hShared = h;
	s_dwDediPid = dwDediPid;
	return true;
}

static void JoinNow(uint32_t dwOwner, int nPort)
{
	s_nGamePort = nPort;
	s_nRconPort = 0;
	s_bAwaitShared = false;
	s_bConnectWhenReady = false;
	s_bOwnLobbySession = false;
	s_bJoinedFull = false;
	s_eState = eLocalLobbyState::Joined;
	SetReason("");
	Warning(eDLL_T::CLIENT, "[LOCAL-LOBBY] join port=%d owner=%lu\n",
		nPort, static_cast<unsigned long>(dwOwner));
	Bridge_ConnectToHost("127.0.0.1", nPort);
}

static void Refuse(const char* psz);

static bool TryAttachShared(bool bConnect)
{
	ShareDecision_s d;
	memset(&d, 0, sizeof(d));
	InspectShared(&d);

	if (d.kind == eShare_t::Join)
	{
		if (!bConnect)
			return true;
		JoinNow(d.ownerPid, d.port);
		return true;
	}
	if (d.kind == eShare_t::Wait)
	{
		s_bAwaitShared = true;
		s_bConnectWhenReady = bConnect;
		s_ullStartMs = GetTickCount64();
		s_eState = eLocalLobbyState::Starting;
		s_nGamePort = 0;
		s_nRconPort = 0;
		SetReason("");
		Warning(eDLL_T::CLIENT, "[LOCAL-LOBBY] join wait owner=%lu\n",
			static_cast<unsigned long>(d.ownerPid));
		return true;
	}
	if (d.kind == eShare_t::Block)
	{
		Warning(eDLL_T::CLIENT, "[LOCAL-LOBBY] join reject %s\n", d.reason);
		Refuse(d.reason[0] ? d.reason : "share rejected");
		return true;
	}
	if (d.reason[0])
		Warning(eDLL_T::CLIENT, "[LOCAL-LOBBY] join reject %s\n", d.reason);
	return false;
}

struct EnvBuf_s
{
	wchar_t* p;
	size_t cap;
	size_t used;
};

static bool EnvAppend(EnvBuf_s* b, const wchar_t* s)
{
	const size_t n = wcslen(s);
	if (b->used + n + 2 >= b->cap)
		return false;
	memcpy(b->p + b->used, s, (n + 1) * sizeof(wchar_t));
	b->used += n + 1;
	return true;
}

static bool EnvNameIs(const wchar_t* entry, const wchar_t* name)
{
	const size_t n = wcslen(name);
	return _wcsnicmp(entry, name, n) == 0 && entry[n] == L'=';
}

static void Refuse(const char* psz)
{
	SetReason(psz);
	s_eState = eLocalLobbyState::Failed;
	s_bConnectWhenReady = false;
	Warning(eDLL_T::CLIENT, "[LOCAL-LOBBY] refuse %s\n", s_szReason);
}

static void FailCounted(const char* psz)
{
	SetReason(psz);
	s_eState = eLocalLobbyState::Failed;
	s_bConnectWhenReady = false;
	if (s_nFails < kFailCap)
		++s_nFails;
}

static unsigned long long CommitMb(HANDLE h)
{
	PROCESS_MEMORY_COUNTERS_EX pmc;
	memset(&pmc, 0, sizeof(pmc));
	pmc.cb = sizeof(pmc);
	if (!GetProcessMemoryInfo(h, reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pmc), sizeof(pmc)))
		return ~0ull;
	return static_cast<unsigned long long>(pmc.PrivateUsage / (1024ull * 1024ull));
}

static bool Hosted_Alive(void)
{
	return s_bHosted && s_hHostedThread && WaitForSingleObject(s_hHostedThread, 0) == WAIT_TIMEOUT;
}

static HANDLE Hosted_Dup(const HANDLE h)
{
	HANDLE hDup = nullptr;
	if (!DuplicateHandle(GetCurrentProcess(), h, GetCurrentProcess(), &hDup, 0, FALSE, DUPLICATE_SAME_ACCESS))
		return nullptr;
	return hDup;
}

static void Hosted_Switch(const char* const pszPlaylist, const char* const pszMap)
{
	ResetEvent(s_hHostedReady);
	V_strncpy(s_szHostedMap, pszMap, sizeof(s_szHostedMap));

	char szLine[192];
	V_snprintf(szLine, sizeof(szLine), "bridge_setmode %s %s", pszPlaylist, pszMap);
	ListenHost_QueueCommand(szLine);
	Warning(eDLL_T::CLIENT, "[LISTEN-HOST] switch to %s on %s\n", pszPlaylist, pszMap);
}

static void ConnectNow(void)
{
	if (s_nGamePort <= 0)
		return;

	if (s_bHosted && V_stricmp(s_szHostedMap, s_szHostedTarget) != 0)
	{
		ListenHost_QueueCommand("playlist_override_clear");
		Hosted_Switch(kHostedDefaultPlaylist, s_szHostedTarget);

		// Without the host link the switch has to follow the connect; the client
		// then rides the server's level change.
		if (RCON_LauncherClient_Ready())
		{
			s_eState = eLocalLobbyState::Starting;
			s_bConnectWhenReady = true;
			s_ullStartMs = GetTickCount64();
			return;
		}
	}

	s_eState = eLocalLobbyState::Connecting;
	s_bConnectWhenReady = false;
	Warning(eDLL_T::CLIENT, "[LOCAL-LOBBY] connect 127.0.0.1:%d\n", s_nGamePort);
	Bridge_ConnectToHost("127.0.0.1", s_nGamePort);
}

static const char* LocalHost_StartMatch(const char* pszPlaylist, const char* pszMap,
	const char (*names)[128], const char (*values)[64], int nSettings);

// Asked for before the server is up: it boots on the lobby, then switches straight here.
static char s_szPendingPlaylist[64];
static char s_szPendingMap[64];

static void Pending_TakeCommandLine(void)
{
	static bool s_bRead = false;
	if (s_bRead || !CommandLine())
		return;
	s_bRead = true;
	const char* const pszPlaylist = CommandLine()->ParmValue("-local_playlist", "");
	const char* const pszMap = CommandLine()->ParmValue("-local_map", "");
	if (!pszPlaylist[0] || !pszMap[0])
		return;
	V_strncpy(s_szPendingPlaylist, pszPlaylist, sizeof(s_szPendingPlaylist));
	V_strncpy(s_szPendingMap, pszMap, sizeof(s_szPendingMap));
}

static int LocalMatch_TickRate(void)
{
	const int nHz = CommandLine() ? CommandLine()->ParmValue("-local_tickrate", cl_local_match_tickrate.GetInt())
		: cl_local_match_tickrate.GetInt();
	return Clamp(nHz, 20, 120);
}

static void OnReady(void)
{
	const unsigned long long ms = GetTickCount64() - s_ullStartMs;
	const unsigned long long mb = s_hProcess ? CommitMb(s_hProcess) : ~0ull;
	if (mb == ~0ull)
		Warning(eDLL_T::CLIENT, "[LOCAL-LOBBY] ready %llums commit unavailable\n", ms);
	else
		Warning(eDLL_T::CLIENT, "[LOCAL-LOBBY] ready %llums commit %lluMB\n", ms, mb);

	MarkSharedReady();
	s_eState = eLocalLobbyState::Ready;
	SetReason("");
	if (s_szPendingMap[0])
	{
		char szPlaylist[64], szMap[64];
		V_strncpy(szPlaylist, s_szPendingPlaylist, sizeof(szPlaylist));
		V_strncpy(szMap, s_szPendingMap, sizeof(szMap));
		s_szPendingPlaylist[0] = s_szPendingMap[0] = '\0';
		const char* const pszWhy = LocalHost_StartMatch(szPlaylist, szMap, nullptr, nullptr, 0);
		if (!pszWhy || !pszWhy[0])
			return;
		Warning(eDLL_T::CLIENT, "[LOCAL-HOST] refused %s on %s: %s\n", szPlaylist, szMap, pszWhy);
		s_bConnectWhenReady = true;
	}
	if (s_bConnectWhenReady)
		ConnectNow();
}

static void OnProcessExit(void)
{
	DWORD code = 0;
	if (s_hProcess)
		GetExitCodeProcess(s_hProcess, &code);

	const eLocalLobbyState was = s_eState;
	CloseChildHandles();
	s_bHosted = false;
	if (!s_bMatchRconOwned)
		RCON_LauncherClient_ClearLocal();

	char sz[64];
	V_snprintf(sz, sizeof(sz), "server exited %lu", static_cast<unsigned long>(code));
	SetReason(sz);
	s_bConnectWhenReady = false;
	Warning(eDLL_T::CLIENT, "[LOCAL-LOBBY] stop %s graceful=0\n", sz);

	if (was == eLocalLobbyState::Starting)
		FailCounted(sz);
	else if (was == eLocalLobbyState::Connecting)
		s_eState = eLocalLobbyState::Failed;
	else
		s_eState = eLocalLobbyState::Idle;
}

static void FinishStop(bool bGraceful)
{
	if (!bGraceful && s_hProcess && WaitForSingleObject(s_hProcess, 0) == WAIT_TIMEOUT)
		TerminateProcess(s_hProcess, 1);

	Warning(eDLL_T::CLIENT, "[LOCAL-LOBBY] stop %s graceful=%d\n",
		s_szStopReason[0] ? s_szStopReason : "stop", bGraceful ? 1 : 0);

	CloseChildHandles();
	if (!s_bMatchRconOwned)
		RCON_LauncherClient_ClearLocal();
	s_eState = eLocalLobbyState::Idle;
	s_ullStopDeadline = 0;
	s_bConnectWhenReady = false;
	SetReason("");
}

static void PollStopping(void)
{
	if (s_eState != eLocalLobbyState::Stopping || s_bShutdown)
		return;
	if (!s_hProcess)
	{
		s_eState = eLocalLobbyState::Idle;
		s_ullStopDeadline = 0;
		return;
	}
	if (WaitForSingleObject(s_hProcess, 0) == WAIT_OBJECT_0)
	{
		FinishStop(true);
		return;
	}
	if (s_ullStopDeadline != 0 && GetTickCount64() >= s_ullStopDeadline)
		FinishStop(false);
}

void LocalLobby_Stop(const char* pszReason)
{
	if (!pszReason || !pszReason[0])
		pszReason = "stop";

	const bool bShutdown = V_strcmp(pszReason, "shutdown") == 0;
	if (bShutdown)
	{
		s_bShutdown = true;
		StopMatch(false, true);
	}

	if (!bShutdown && s_eState == eLocalLobbyState::Stopping)
		return;

	if (s_eState == eLocalLobbyState::Joined || s_bAwaitShared)
	{
		Warning(eDLL_T::CLIENT, "[LOCAL-LOBBY] stop %s joiner=1\n", pszReason);
		s_bAwaitShared = false;
		s_bJoinedFull = false;
		s_bConnectWhenReady = false;
		s_bOwnLobbySession = false;
		s_bWantReturn = false;
		s_nGamePort = 0;
		s_nRconPort = 0;
		s_eState = eLocalLobbyState::Idle;
		SetReason("");
		return;
	}

	if (s_bHosted)
	{
		Warning(eDLL_T::CLIENT, "[LOCAL-LOBBY] stop %s: in-process server stays up\n", pszReason);
		if (s_bOwnLobbySession)
			s_bIgnoreNextEnd = true;
		s_bOwnLobbySession = false;
		s_bWantReturn = false;
		s_bConnectWhenReady = false;
		if (bShutdown)
		{
			CloseChildHandles();
			s_eState = eLocalLobbyState::Idle;
		}
		else if (Hosted_Alive() && s_eState != eLocalLobbyState::Starting)
		{
			s_eState = eLocalLobbyState::Ready;
		}
		return;
	}

	CloseShared();

	if (!s_hProcess && s_eState != eLocalLobbyState::Starting && s_eState != eLocalLobbyState::Ready
		&& s_eState != eLocalLobbyState::Connecting && s_eState != eLocalLobbyState::InLobby
		&& s_eState != eLocalLobbyState::Stopping)
	{
		return;
	}

	if (s_bOwnLobbySession)
		s_bIgnoreNextEnd = true;
	s_bOwnLobbySession = false;
	s_bWantReturn = false;
	s_bConnectWhenReady = false;
	V_strncpy(s_szStopReason, pszReason, sizeof(s_szStopReason));

	if (bShutdown)
	{
		if (!s_bMatchRconOwned)
			RCON_LauncherClient_RequestHostQuit();
		FinishStop(false);
		return;
	}

	if (!s_bMatchRconOwned)
		RCON_LauncherClient_RequestHostQuit();
	s_eState = eLocalLobbyState::Stopping;
	s_ullStopDeadline = GetTickCount64() + 3000;
}

void LocalLobby_OnConnectRequest(const char* pszHost)
{
	if (s_bShutdown)
		return;
	if (s_eMatch != eMatchState::Idle && s_eMatch != eMatchState::Failed && !MatchHostIsOurs(pszHost))
		StopMatch(false, false);
	if (s_eState == eLocalLobbyState::Joined || s_bAwaitShared)
	{
		if (HostIsOurs(pszHost))
			return;
		s_bAwaitShared = false;
		s_bJoinedFull = false;
		s_bConnectWhenReady = false;
		s_bOwnLobbySession = false;
		s_bWantReturn = false;
		s_nGamePort = 0;
		s_nRconPort = 0;
		s_eState = eLocalLobbyState::Idle;
		SetReason("");
		return;
	}
	if (!s_hProcess)
		return;
	if (HostIsOurs(pszHost))
		return;
	LocalLobby_Stop("connect elsewhere");
}

void LocalLobby_OnSessionEnded(const char* pszReason)
{
	if (s_bShutdown)
		return;

	if (!pszReason)
		pszReason = "";

	if (s_bIgnoreNextEnd)
	{
		s_bIgnoreNextEnd = false;
		s_bOwnLobbySession = false;
		s_bWantReturn = false;
		return;
	}

	if (!V_stricmp(pszReason, "new connect"))
	{
		s_bRemoteSession = false;
		s_bWantReturn = false;
		return;
	}

	// A connecting match is judged by its signon watchdog: a host switch ends
	// the old session more than once, and those ends are not the match's.
	if (s_eMatch == eMatchState::InMatch)
	{
		Warning(eDLL_T::CLIENT, "[LOCAL-HOST] match ended %s\n", pszReason[0] ? pszReason : "?");
		StopMatch(true, false);
		return;
	}

	if (s_eState == eLocalLobbyState::Joined)
	{
		if (!s_bJoinedFull)
			return;
		s_bJoinedFull = false;
		s_bOwnLobbySession = false;
		s_bWantReturn = false;
		s_nGamePort = 0;
		s_eState = eLocalLobbyState::Idle;
		Warning(eDLL_T::CLIENT, "[LOCAL-LOBBY] lobby ended %s\n", pszReason[0] ? pszReason : "?");
		return;
	}

	if (s_bOwnLobbySession || s_eState == eLocalLobbyState::InLobby || s_eState == eLocalLobbyState::Connecting)
	{
		s_bOwnLobbySession = false;
		s_bWantReturn = false;
		if (s_eState == eLocalLobbyState::InLobby && ChildAlive())
		{
			s_eState = eLocalLobbyState::Ready;
			s_bConnectWhenReady = false;
		}
		Warning(eDLL_T::CLIENT, "[LOCAL-LOBBY] lobby ended %s\n", pszReason[0] ? pszReason : "?");
		return;
	}

	if (!s_bRemoteSession || s_bReturnSpent)
		return;

	s_bRemoteSession = false;
	s_bReturnSpent = true;

	if (!cl_local_lobby_return.GetBool() || !cl_local_lobby_enable.GetBool())
	{
		Warning(eDLL_T::CLIENT, "[LOCAL-LOBBY] refuse return off\n");
		return;
	}
	if (ReasonBlocksReturn(pszReason))
	{
		Warning(eDLL_T::CLIENT, "[LOCAL-LOBBY] refuse return %s\n", pszReason);
		return;
	}

	s_bWantReturn = true;
	Warning(eDLL_T::CLIENT, "[LOCAL-LOBBY] return %s\n", pszReason[0] ? pszReason : "?");
}

struct Spawned_s
{
	HANDLE hProcess;
	HANDLE hReady;
	DWORD dwPid;
	int nGamePort;
	int nRconPort;
	char szPass[49];
};

enum class eSpawn_t : int
{
	Ok = 0,
	Refused,
	Failed,
	ShareBusy,
};

// Starts r5apex_ds.exe hidden and suspended in the kill-on-close job, then resumes
// it. pszTail is everything after the shared server arguments; the caller owns
// every identifier in it.
static eSpawn_t SpawnDedi(const wchar_t* pszTail, int nMaxPlayers, bool bSmallPool, bool bAdopt, bool bPublishShare,
	Spawned_s* out, char* pszWhy, size_t nWhy)
{
	memset(out, 0, sizeof(*out));
	pszWhy[0] = '\0';

	wchar_t szDir[1024];
	wchar_t szExe[1024];
	if (!InstallPaths(szDir, sizeof(szDir) / sizeof(szDir[0]), szExe, sizeof(szExe) / sizeof(szExe[0])))
	{
		V_strncpy(pszWhy, "install path unusable", nWhy);
		return eSpawn_t::Refused;
	}
	if (!FileExistsW(szExe))
	{
		V_strncpy(pszWhy, "r5apex_ds.exe missing", nWhy);
		return eSpawn_t::Refused;
	}
	if (!ServerDllPresent(szDir))
	{
		V_strncpy(pszWhy, "server.dll missing", nWhy);
		return eSpawn_t::Refused;
	}
	if (!EnsureJob())
	{
		Warning(eDLL_T::CLIENT, "[LOCAL-LOBBY] refuse job gle=%lu\n", GetLastError());
		V_strncpy(pszWhy, "job failed", nWhy);
		return eSpawn_t::Refused;
	}

	// The server reads mods/ once at boot; land approved mod changes before it does.
	ModManager_BeforeLocalHost();

	const int nGame = FirstFreePort(kGamePortFirst, kGamePortLast, SOCK_DGRAM, IPPROTO_UDP);
	if (!nGame)
	{
		V_strncpy(pszWhy, "no free game port", nWhy);
		return eSpawn_t::Refused;
	}
	const int nRcon = FirstFreePort(kRconPortFirst, kRconPortLast, SOCK_STREAM, IPPROTO_TCP);
	if (!nRcon)
	{
		V_strncpy(pszWhy, "no free rcon port", nWhy);
		return eSpawn_t::Refused;
	}

	unsigned char rndPass[24];
	unsigned char rndEvt[16];
	if (!RandomBytes(rndPass, sizeof(rndPass)) || !RandomBytes(rndEvt, sizeof(rndEvt)))
	{
		SecureZeroMemory(rndPass, sizeof(rndPass));
		SecureZeroMemory(rndEvt, sizeof(rndEvt));
		V_strncpy(pszWhy, "random failed", nWhy);
		return eSpawn_t::Refused;
	}

	char szPass[49];
	char szEvtHex[33];
	BytesToHex(rndPass, 24, szPass);
	BytesToHex(rndEvt, 16, szEvtHex);
	SecureZeroMemory(rndPass, sizeof(rndPass));
	SecureZeroMemory(rndEvt, sizeof(rndEvt));

	char szEvent[64];
	V_snprintf(szEvent, sizeof(szEvent), "Local\\r5f-host-%s", szEvtHex);
	SecureZeroMemory(szEvtHex, sizeof(szEvtHex));

	SetLastError(0);
	HANDLE hReady = CreateEventA(nullptr, TRUE, FALSE, szEvent);
	const DWORD nEventErr = GetLastError();
	if (!hReady || nEventErr == ERROR_ALREADY_EXISTS)
	{
		if (hReady)
			CloseHandle(hReady);
		SecureZeroMemory(szPass, sizeof(szPass));
		SecureZeroMemory(szEvent, sizeof(szEvent));
		V_strncpy(pszWhy, "event failed", nWhy);
		return eSpawn_t::Refused;
	}

	wchar_t* const szCmd = new (std::nothrow) wchar_t[kCmdWchars];
	if (!szCmd || _snwprintf_s(szCmd, kCmdWchars, _TRUNCATE,
		L"\"%s\" -dedicated -port %d +sv_allowSendTableTransmitToClients 1 +stringtable_compress 1 -offline +sv_onlineAuthEnable 0 +spire_host_visibility 0 +sv_loopback_only 1 +sv_modPolicy 0 +sv_engine_mods 2 -maxplayers %d%s %s",
		szExe, nGame, nMaxPlayers, bSmallPool ? L" +mp_huge_threshold 999" : L"", pszTail) < 0)
	{
		delete[] szCmd;
		CloseHandle(hReady);
		SecureZeroMemory(szPass, sizeof(szPass));
		SecureZeroMemory(szEvent, sizeof(szEvent));
		V_strncpy(pszWhy, "command line failed", nWhy);
		return eSpawn_t::Refused;
	}

	wchar_t* pEnv = new (std::nothrow) wchar_t[kEnvWchars];
	if (!pEnv)
	{
		delete[] szCmd;
		CloseHandle(hReady);
		SecureZeroMemory(szPass, sizeof(szPass));
		SecureZeroMemory(szEvent, sizeof(szEvent));
		V_strncpy(pszWhy, "env failed", nWhy);
		return eSpawn_t::Refused;
	}

	EnvBuf_s env;
	env.p = pEnv;
	env.cap = kEnvWchars;
	env.used = 0;
	bool bEnvOk = true;

	wchar_t* pInherit = GetEnvironmentStringsW();
	if (pInherit)
	{
		for (wchar_t* e = pInherit; *e; e += wcslen(e) + 1)
		{
			if (EnvNameIs(e, L"VPROJECT") || EnvNameIs(e, L"FROM_R5F_LAUNCHER")
				|| EnvNameIs(e, L"R5F_HOST_READY") || EnvNameIs(e, L"R5F_LOCAL_RCON")
				|| EnvNameIs(e, L"R5F_LOCAL_RCON_PORT") || EnvNameIs(e, L"R5F_HOSTED_CONSOLE"))
			{
				continue;
			}
			if (!EnvAppend(&env, e))
				bEnvOk = false;
		}
		FreeEnvironmentStringsW(pInherit);
	}

	wchar_t szWEvent[80];
	wchar_t szWPass[64];
	wchar_t szLine[160];
	size_t i = 0;
	for (; szEvent[i] && i + 1 < sizeof(szWEvent) / sizeof(szWEvent[0]); ++i)
		szWEvent[i] = static_cast<wchar_t>(static_cast<unsigned char>(szEvent[i]));
	szWEvent[i] = L'\0';
	i = 0;
	for (; szPass[i] && i + 1 < sizeof(szWPass) / sizeof(szWPass[0]); ++i)
		szWPass[i] = static_cast<wchar_t>(static_cast<unsigned char>(szPass[i]));
	szWPass[i] = L'\0';

	if (_snwprintf_s(szLine, sizeof(szLine) / sizeof(szLine[0]), _TRUNCATE, L"VPROJECT=1") < 0
		|| !EnvAppend(&env, szLine))
		bEnvOk = false;
	if (_snwprintf_s(szLine, sizeof(szLine) / sizeof(szLine[0]), _TRUNCATE, L"FROM_R5F_LAUNCHER=1") < 0
		|| !EnvAppend(&env, szLine))
		bEnvOk = false;
	if (_snwprintf_s(szLine, sizeof(szLine) / sizeof(szLine[0]), _TRUNCATE, L"R5F_HOST_READY=%s", szWEvent) < 0
		|| !EnvAppend(&env, szLine))
		bEnvOk = false;
	if (_snwprintf_s(szLine, sizeof(szLine) / sizeof(szLine[0]), _TRUNCATE, L"R5F_LOCAL_RCON=%s", szWPass) < 0
		|| !EnvAppend(&env, szLine))
		bEnvOk = false;
	if (_snwprintf_s(szLine, sizeof(szLine) / sizeof(szLine[0]), _TRUNCATE, L"R5F_LOCAL_RCON_PORT=%d", nRcon) < 0
		|| !EnvAppend(&env, szLine))
		bEnvOk = false;
	if (env.used + 1 >= env.cap)
		bEnvOk = false;
	else
		env.p[env.used++] = L'\0';

	if (!bEnvOk)
	{
		SecureZeroMemory(pEnv, kEnvWchars * sizeof(wchar_t));
		delete[] pEnv;
		delete[] szCmd;
		SecureZeroMemory(szPass, sizeof(szPass));
		SecureZeroMemory(szWPass, sizeof(szWPass));
		SecureZeroMemory(szEvent, sizeof(szEvent));
		SecureZeroMemory(szWEvent, sizeof(szWEvent));
		SecureZeroMemory(szLine, sizeof(szLine));
		CloseHandle(hReady);
		V_strncpy(pszWhy, "env failed", nWhy);
		return eSpawn_t::Refused;
	}

	STARTUPINFOW si;
	memset(&si, 0, sizeof(si));
	si.cb = sizeof(si);
	si.dwFlags = STARTF_USESHOWWINDOW;
	si.wShowWindow = cl_local_lobby_show_console.GetBool() ? SW_SHOWNORMAL : SW_HIDE;

	PROCESS_INFORMATION pi;
	memset(&pi, 0, sizeof(pi));

	const DWORD nFlags = CREATE_SUSPENDED | CREATE_UNICODE_ENVIRONMENT | CREATE_NEW_PROCESS_GROUP | BELOW_NORMAL_PRIORITY_CLASS;
	const BOOL bSpawned = CreateProcessW(szExe, szCmd, nullptr, nullptr, FALSE, nFlags, env.p, szDir, &si, &pi);
	const DWORD gleSpawn = GetLastError();

	const bool bAdopted = bSpawned && (!bAdopt || RCON_LauncherClient_AdoptLocal(szPass, nRcon));

	SecureZeroMemory(pEnv, kEnvWchars * sizeof(wchar_t));
	delete[] pEnv;
	SecureZeroMemory(szCmd, kCmdWchars * sizeof(wchar_t));
	delete[] szCmd;
	SecureZeroMemory(szWPass, sizeof(szWPass));
	SecureZeroMemory(szEvent, sizeof(szEvent));
	SecureZeroMemory(szWEvent, sizeof(szWEvent));
	SecureZeroMemory(szLine, sizeof(szLine));

	if (!bSpawned || !bAdopted)
	{
		if (bSpawned)
		{
			TerminateProcess(pi.hProcess, 1);
			CloseHandle(pi.hThread);
			CloseHandle(pi.hProcess);
			Warning(eDLL_T::CLIENT, "[LOCAL-LOBBY] refuse adopt failed\n");
		}
		else
		{
			Warning(eDLL_T::CLIENT, "[LOCAL-LOBBY] spawn fail gle=%lu\n", gleSpawn);
		}
		SecureZeroMemory(szPass, sizeof(szPass));
		CloseHandle(hReady);
		V_strncpy(pszWhy, bSpawned ? "adopt failed" : "spawn failed", nWhy);
		return eSpawn_t::Failed;
	}

	if (!AssignProcessToJobObject(s_hJob, pi.hProcess))
	{
		const DWORD gle = GetLastError();
		TerminateProcess(pi.hProcess, 1);
		CloseHandle(pi.hThread);
		CloseHandle(pi.hProcess);
		CloseHandle(hReady);
		SecureZeroMemory(szPass, sizeof(szPass));
		if (bAdopt)
			RCON_LauncherClient_ClearLocal();
		Warning(eDLL_T::CLIENT, "[LOCAL-LOBBY] refuse job assign gle=%lu\n", gle);
		V_strncpy(pszWhy, "job assign failed", nWhy);
		return eSpawn_t::Failed;
	}

	if (bPublishShare && !PublishShared(pi.dwProcessId, nGame) && s_bShareBusy)
	{
		TerminateProcess(pi.hProcess, 1);
		CloseHandle(pi.hThread);
		CloseHandle(pi.hProcess);
		CloseHandle(hReady);
		SecureZeroMemory(szPass, sizeof(szPass));
		if (bAdopt)
			RCON_LauncherClient_ClearLocal();
		return eSpawn_t::ShareBusy;
	}

	if (ResumeThread(pi.hThread) == static_cast<DWORD>(-1))
	{
		const DWORD gle = GetLastError();
		TerminateProcess(pi.hProcess, 1);
		CloseHandle(pi.hThread);
		CloseHandle(pi.hProcess);
		CloseHandle(hReady);
		if (bPublishShare)
			CloseShared();
		SecureZeroMemory(szPass, sizeof(szPass));
		if (bAdopt)
			RCON_LauncherClient_ClearLocal();
		Warning(eDLL_T::CLIENT, "[LOCAL-LOBBY] refuse resume gle=%lu\n", gle);
		V_strncpy(pszWhy, "resume failed", nWhy);
		return eSpawn_t::Failed;
	}

	CloseHandle(pi.hThread);
	out->hProcess = pi.hProcess;
	out->hReady = hReady;
	out->dwPid = pi.dwProcessId;
	out->nGamePort = nGame;
	out->nRconPort = nRcon;
	if (bAdopt)
		SecureZeroMemory(szPass, sizeof(szPass));
	else
		V_strncpy(out->szPass, szPass, sizeof(out->szPass));
	SecureZeroMemory(szPass, sizeof(szPass));
	return eSpawn_t::Ok;
}

// The same server later hosts every match, so it boots with the match settings.
static bool BeginHosted(const bool bConnect)
{
	ModManager_BeforeLocalHost();

	const int nGame = FirstFreePort(kGamePortFirst, kGamePortLast, SOCK_DGRAM, IPPROTO_UDP);
	const int nRcon = FirstFreePort(kRconPortFirst, kRconPortLast, SOCK_STREAM, IPPROTO_TCP);
	if (!nGame || !nRcon)
	{
		Refuse("no free port");
		return false;
	}

	unsigned char rndPass[24];
	unsigned char rndEvt[16];
	if (!RandomBytes(rndPass, sizeof(rndPass)) || !RandomBytes(rndEvt, sizeof(rndEvt)))
	{
		Refuse("random failed");
		return false;
	}
	char szPass[49];
	char szEvtHex[33];
	BytesToHex(rndPass, 24, szPass);
	BytesToHex(rndEvt, 16, szEvtHex);
	SecureZeroMemory(rndPass, sizeof(rndPass));

	char szEvent[64];
	V_snprintf(szEvent, sizeof(szEvent), "Local\\r5f-host-%s", szEvtHex);
	SetLastError(0);
	const HANDLE hReady = CreateEventA(nullptr, TRUE, FALSE, szEvent);
	if (!hReady || GetLastError() == ERROR_ALREADY_EXISTS)
	{
		if (hReady)
			CloseHandle(hReady);
		SecureZeroMemory(szPass, sizeof(szPass));
		Refuse("event failed");
		return false;
	}

	const int nTickRate = LocalMatch_TickRate();
	char szTick[96] = {};
	if (nTickRate > 20)
		V_snprintf(szTick, sizeof(szTick), " -parallel_commands +bridge_netmode 1 +bridge_tickrate %d", nTickRate);

	char szArgs[512];
	V_snprintf(szArgs, sizeof(szArgs),
		"-dedicated -noconsole -port %d +sv_allowSendTableTransmitToClients 1 +stringtable_compress 1 -offline"
		" +sv_onlineAuthEnable 0 +spire_host_visibility 0 +sv_loopback_only 1 +sv_modPolicy 0 +sv_engine_mods 2 +timeout_during_load 600 -maxplayers %d%s +map %s",
		nGame, kInProcessMaxPlayers, szTick, s_szHostedTarget);

	if (ConVar* const pLoadTimeout = g_pCVar ? g_pCVar->FindVar("timeout_during_load") : nullptr)
		pLoadTimeout->SetValue("600");
	else
		Warning(eDLL_T::CLIENT, "[LOCAL-LOBBY] 'timeout_during_load' not registered, load timeout stays at its default\n");

	const HANDLE hThread = ListenHost_Boot(szArgs, nGame, nRcon, szPass, szEvent);
	if (!hThread || !RCON_LauncherClient_AdoptLocal(szPass, nRcon))
	{
		SecureZeroMemory(szPass, sizeof(szPass));
		if (hThread)
			CloseHandle(hThread);
		CloseHandle(hReady);
		FailCounted("in-process server failed to start");
		return false;
	}
	SecureZeroMemory(szPass, sizeof(szPass));

	s_ullStartMs = GetTickCount64();
	s_bHosted = true;
	s_hHostedThread = hThread;
	s_hHostedReady = hReady;
	s_nHostedPort = nGame;
	V_strncpy(s_szHostedMap, s_szHostedTarget, sizeof(s_szHostedMap));

	s_hProcess = Hosted_Dup(hThread);
	s_hReady = Hosted_Dup(hReady);
	s_nGamePort = nGame;
	s_nRconPort = nRcon;
	s_bConnectWhenReady = bConnect;
	s_eState = eLocalLobbyState::Starting;
	SetReason("");
	Warning(eDLL_T::CLIENT, "[LOCAL-LOBBY] start in process port=%d rcon=%d map=%s\n", nGame, nRcon, s_szHostedTarget);
	return true;
}

static bool BeginSpawn(bool bConnect)
{
	s_bShareBusy = false;
	if (s_nFails >= kFailCap)
	{
		Refuse("too many failed starts");
		return false;
	}
	if (!cl_local_lobby_enable.GetBool())
	{
		Refuse("disabled");
		return false;
	}
	if (RCON_LauncherClient_IsLauncherHosted())
	{
		Refuse("launcher already hosts");
		return false;
	}
	if (CommandLine() && CommandLine()->CheckParm("+connect"))
	{
		Refuse("command line has +connect");
		return false;
	}

	if (ListenHost_Wanted())
		return BeginHosted(bConnect);

	const bool bSmall = cl_local_lobby_small_pool.GetBool();
	s_ullStartMs = GetTickCount64();

	Spawned_s sp;
	char szWhy[64];
	const eSpawn_t r = SpawnDedi(L"+map mp_lobby", kLocalLobbyMaxPlayers, bSmall, true, true, &sp, szWhy, sizeof(szWhy));
	if (r == eSpawn_t::Refused)
	{
		Refuse(szWhy);
		return false;
	}
	if (r == eSpawn_t::Failed)
	{
		FailCounted(szWhy);
		return false;
	}
	if (r == eSpawn_t::ShareBusy)
	{
		s_eState = eLocalLobbyState::Idle;
		s_bConnectWhenReady = false;
		return false;
	}

	s_hProcess = sp.hProcess;
	s_hReady = sp.hReady;
	s_nGamePort = sp.nGamePort;
	s_nRconPort = sp.nRconPort;
	s_bConnectWhenReady = bConnect;
	s_eState = eLocalLobbyState::Starting;
	SetReason("");
	Warning(eDLL_T::CLIENT, "[LOCAL-LOBBY] start port=%d rcon=%d small_pool=%d\n",
		sp.nGamePort, sp.nRconPort, bSmall ? 1 : 0);
	Warning(eDLL_T::CLIENT, "[LOCAL-LOBBY] spawn ok pid=%lu\n", static_cast<unsigned long>(sp.dwPid));
	return true;
}

//-----------------------------------------------------------------------------
// Local match: a second hidden server running the mode the player picked.
//-----------------------------------------------------------------------------
static const char* MatchStateName(eMatchState e)
{
	switch (e)
	{
	case eMatchState::Idle: return "idle";
	case eMatchState::Starting: return "starting";
	case eMatchState::Connecting: return "connecting";
	case eMatchState::InMatch: return "in_match";
	case eMatchState::Stopping: return "stopping";
	case eMatchState::Failed: return "failed";
	}
	return "idle";
}

static void SetMatchReason(const char* psz)
{
	V_strncpy(s_szMatchReason, psz ? psz : "", sizeof(s_szMatchReason));
}

static void CloseMatchHandles(void)
{
	if (s_hMatchProcess)
	{
		CloseHandle(s_hMatchProcess);
		s_hMatchProcess = nullptr;
	}
	if (s_hMatchReady)
	{
		CloseHandle(s_hMatchReady);
		s_hMatchReady = nullptr;
	}
	SecureZeroMemory(s_szMatchPass, sizeof(s_szMatchPass));
	s_bMatchAdoptPending = false;
	if (s_bMatchRconOwned)
	{
		s_bMatchRconOwned = false;
		RCON_LauncherClient_ClearLocal();
	}
	s_nMatchPort = 0;
	s_nMatchRcon = 0;
	s_bMatchFull = false;
	s_ullMatchStopDeadline = 0;
}

static void StopMatch(bool bReturnToLobby, bool bNow)
{
	s_bMatchWantLobby = bReturnToLobby && cl_local_lobby_return.GetBool() && cl_local_lobby_enable.GetBool() && !s_bShutdown;
	if (s_bHostedMatch)
	{
		s_bHostedMatch = false;
		CloseMatchHandles();
		s_eMatch = eMatchState::Idle;
		Warning(eDLL_T::CLIENT, "[LOCAL-HOST] stop: in-process server stays up\n");
		return;
	}
	if (!s_hMatchProcess)
	{
		CloseMatchHandles();
		s_eMatch = eMatchState::Idle;
		return;
	}

	const bool bGraceful = !bNow && s_bMatchRconOwned && RCON_LauncherClient_RequestHostQuit();
	if (!bGraceful)
	{
		if (MatchAlive())
			TerminateProcess(s_hMatchProcess, 1);
		Warning(eDLL_T::CLIENT, "[LOCAL-HOST] stop graceful=0\n");
		CloseMatchHandles();
		s_eMatch = eMatchState::Idle;
		return;
	}

	s_eMatch = eMatchState::Stopping;
	s_ullMatchStopDeadline = GetTickCount64() + 3000;
}

static void FailMatch(const char* psz)
{
	if (MatchAlive() && !s_bHostedMatch)
		TerminateProcess(s_hMatchProcess, 1);
	s_bHostedMatch = false;
	CloseMatchHandles();
	SetMatchReason(psz);
	s_eMatch = eMatchState::Failed;
	Warning(eDLL_T::CLIENT, "[LOCAL-HOST] failed %s\n", s_szMatchReason);
}

static void PollMatch(void)
{
	if (s_bShutdown)
		return;

	if (s_eMatch == eMatchState::Stopping)
	{
		const bool bExited = !s_hMatchProcess || WaitForSingleObject(s_hMatchProcess, 0) == WAIT_OBJECT_0;
		if (bExited || (s_ullMatchStopDeadline != 0 && GetTickCount64() >= s_ullMatchStopDeadline))
		{
			if (!bExited)
				TerminateProcess(s_hMatchProcess, 1);
			Warning(eDLL_T::CLIENT, "[LOCAL-HOST] stop graceful=%d\n", bExited ? 1 : 0);
			CloseMatchHandles();
			s_eMatch = eMatchState::Idle;
		}
		return;
	}

	if (s_eMatch == eMatchState::Idle || s_eMatch == eMatchState::Failed)
	{
		if (s_bMatchWantLobby && (s_eState == eLocalLobbyState::Idle || s_bHosted))
		{
			s_bMatchWantLobby = false;
			Warning(eDLL_T::CLIENT, "[LOCAL-HOST] back to the lobby\n");
			LocalLobby_Start(true);
		}
		return;
	}

	if (!s_hMatchProcess)
		return;

	if (WaitForSingleObject(s_hMatchProcess, 0) == WAIT_OBJECT_0)
	{
		DWORD code = 0;
		GetExitCodeProcess(s_hMatchProcess, &code);
		char sz[64];
		V_snprintf(sz, sizeof(sz), "server exited %lu", static_cast<unsigned long>(code));
		const bool bWasPlaying = s_eMatch != eMatchState::Starting;
		FailMatch(sz);
		if (bWasPlaying)
			s_bMatchWantLobby = cl_local_lobby_return.GetBool() && cl_local_lobby_enable.GetBool();
		return;
	}

	// The lobby server's RCON link is released when it stops; only then can
	// this server's take over (one loopback RCON link per client).
	if (s_bMatchAdoptPending && s_eState == eLocalLobbyState::Idle && !s_hProcess)
	{
		s_bMatchAdoptPending = false;
		if (RCON_LauncherClient_AdoptLocal(s_szMatchPass, s_nMatchRcon))
			s_bMatchRconOwned = true;
		else
			Warning(eDLL_T::CLIENT, "[LOCAL-HOST] rcon adopt failed\n");
		SecureZeroMemory(s_szMatchPass, sizeof(s_szMatchPass));
	}

	if (s_eMatch == eMatchState::Connecting)
	{
		// The client normally rides the server's level change; join outright if it did not.
		if (s_bHostedMatch && !s_bHostedSawDrop && s_ullHostedReadyMs != 0 && GetTickCount64() - s_ullHostedReadyMs >= 5000)
		{
			s_ullHostedReadyMs = 0;
			Warning(eDLL_T::CLIENT, "[LOCAL-HOST] client did not follow the level change, joining\n");
			Bridge_ConnectToHost("127.0.0.1", s_nMatchPort);
		}

		// Loading a map keeps signon above NONE; sitting at NONE means the connect
		// was refused or dropped before the match took it.
		if (S21Bridge_GetClientSignonState() > static_cast<int>(SIGNONSTATE::SIGNONSTATE_NONE))
			s_ullMatchNoneSince = 0;
		else if (s_ullMatchNoneSince == 0)
			s_ullMatchNoneSince = GetTickCount64();
		else if (GetTickCount64() - s_ullMatchNoneSince >= 15000)
		{
			FailMatch("could not join the match server");
			s_bMatchWantLobby = cl_local_lobby_return.GetBool() && cl_local_lobby_enable.GetBool();
		}
		return;
	}

	if (s_eMatch != eMatchState::Starting)
		return;

	float flTimeout = cl_local_match_timeout.GetFloat();
	if (flTimeout < 10.0f)
		flTimeout = 10.0f;
	if (flTimeout > 900.0f)
		flTimeout = 900.0f;
	if (GetTickCount64() - s_ullMatchStartMs >= static_cast<unsigned long long>(flTimeout * 1000.0f))
	{
		FailMatch("timeout");
		return;
	}

	if (s_hMatchReady && WaitForSingleObject(s_hMatchReady, 0) == WAIT_OBJECT_0)
	{
		if (s_bHostedMatch)
		{
			Warning(eDLL_T::CLIENT, "[LOCAL-HOST] ready %llums\n", GetTickCount64() - s_ullMatchStartMs);
		}
		else
		{
			const unsigned long long mb = CommitMb(s_hMatchProcess);
			Warning(eDLL_T::CLIENT, "[LOCAL-HOST] ready %llums commit %lluMB\n", GetTickCount64() - s_ullMatchStartMs, mb);
		}
		s_eMatch = eMatchState::Connecting;
		s_bMatchFull = false;
		s_ullMatchNoneSince = 0;
		if (s_bHostedMatch && S21Bridge_GetClientSignonState() > static_cast<int>(SIGNONSTATE::SIGNONSTATE_NONE))
			s_ullHostedReadyMs = GetTickCount64();
		else
			Bridge_ConnectToHost("127.0.0.1", s_nMatchPort);
	}
}

static bool IdentOk(const char* psz, size_t nMax)
{
	if (!psz || !psz[0])
		return false;
	size_t n = 0;
	for (const char* p = psz; *p; ++p, ++n)
	{
		const char c = *p;
		if (n >= nMax || (!isalnum(static_cast<unsigned char>(c)) && c != '_'))
			return false;
	}
	return true;
}

static int SlotInt(const char* psz, int nMin, int nMax, int nFallback)
{
	if (!psz || !psz[0])
		return nFallback;
	char* pEnd = nullptr;
	const long n = strtol(psz, &pEnd, 10);
	if (!pEnd || *pEnd != '\0' || n < nMin || n > nMax)
		return nFallback;
	return static_cast<int>(n);
}

// Validates everything natively and spawns the match server; returns "" when it
// started, else why it was refused. Nothing from script reaches the command line
// unless it is a catalog playlist, one of its maps, or a declared setting value.
static const char* LocalHost_StartMatch(const char* pszPlaylist, const char* pszMap,
	const char (*names)[128], const char (*values)[64], int nSettings)
{
	static char s_szWhy[128];
	s_szWhy[0] = '\0';

	if (s_bShutdown)
		return "shutting down";
	if (s_eMatch == eMatchState::Starting || s_eMatch == eMatchState::Connecting || s_eMatch == eMatchState::Stopping)
		return "a match is already starting";
	if (s_eMatch == eMatchState::InMatch)
		return "already in a match";
	if (RCON_LauncherClient_IsLauncherHosted())
		return "launcher already hosts";
	if (!IdentOk(pszPlaylist, 63) || !Bridge_IsBareMapName(pszMap))
		return "bad mode or map";
	if (!LobbyModes_IsHostable(pszPlaylist, pszMap, s_szWhy, sizeof(s_szWhy)))
		return s_szWhy;
	if (nSettings < 0 || nSettings > kMaxMatchSettings)
		return "too many settings";

	wchar_t* const szTail = new (std::nothrow) wchar_t[kCmdWchars];
	if (!szTail)
		return "out of memory";

	char szPl[64];
	char szMapLow[64];
	V_strncpy(szPl, pszPlaylist, sizeof(szPl));
	V_strncpy(szMapLow, pszMap, sizeof(szMapLow));
	for (char* p = szPl; *p; ++p)
		*p = static_cast<char>(tolower(static_cast<unsigned char>(*p)));
	for (char* p = szMapLow; *p; ++p)
		*p = static_cast<char>(tolower(static_cast<unsigned char>(*p)));

	const int nTickRate = LocalMatch_TickRate();
	int nUsed = (nTickRate > 20)
		? _snwprintf_s(szTail, kCmdWchars, _TRUNCATE, L"-parallel_commands +bridge_netmode 1 +bridge_tickrate %d +launchplaylist %hs", nTickRate, szPl)
		: _snwprintf_s(szTail, kCmdWchars, _TRUNCATE, L"+launchplaylist %hs", szPl);
	int nOverridePlayers = -1;
	int nOverrideTeams = -1;
	bool bSawSquad = false;
	for (int i = 0; i < nSettings && nUsed >= 0; ++i)
	{
		if (!IdentOk(names[i], 127))
		{
			delete[] szTail;
			return "bad setting name";
		}
		for (int j = 0; j < i; ++j)
		{
			if (!V_stricmp(names[i], names[j]))
			{
				delete[] szTail;
				return "setting given twice";
			}
		}
		const char* const pszDecl = Playlists_FindSettingDecl(szPl, names[i]);
		if (!pszDecl)
		{
			delete[] szTail;
			V_snprintf(s_szWhy, sizeof(s_szWhy), "%s is not a setting of this mode", names[i]);
			return s_szWhy;
		}
		char szReason[96];
		if (!Playlists_ValidateSetting(pszDecl, values[i], szReason, sizeof(szReason)))
		{
			delete[] szTail;
			V_snprintf(s_szWhy, sizeof(s_szWhy), "%s: %s", names[i], szReason);
			return s_szWhy;
		}
		if (!V_stricmp(names[i], "max_players"))
			nOverridePlayers = SlotInt(values[i], 1, 128, -1);
		else if (!V_stricmp(names[i], "max_teams"))
			nOverrideTeams = SlotInt(values[i], 1, 126, -1);
		else if (!V_stricmp(names[i], "max_team_size"))
			bSawSquad = true;

		const int n = _snwprintf_s(szTail + nUsed, kCmdWchars - static_cast<size_t>(nUsed), _TRUNCATE,
			L" +playlist_override_set %hs %hs", names[i], values[i]);
		nUsed = n < 0 ? -1 : nUsed + n;
	}
	// Squad fill on the server reads max_team_size. Keep it equal to players/teams
	// when the host changed one of those and the mode does not set squad size itself.
	if (nUsed >= 0 && !bSawSquad && (nOverridePlayers > 0 || nOverrideTeams > 0))
	{
		const int nPlayersEff = nOverridePlayers > 0
			? nOverridePlayers
			: SlotInt(Playlists_FindVar(szPl, "max_players"), 1, 128, kMatchFallbackPlayers);
		const int nTeamsEff = nOverrideTeams > 0
			? nOverrideTeams
			: SlotInt(Playlists_FindVar(szPl, "max_teams"), 1, 126, 2);
		if (nTeamsEff >= 1 && nTeamsEff <= nPlayersEff)
		{
			char szSquad[16];
			V_snprintf(szSquad, sizeof(szSquad), "%d", nPlayersEff / nTeamsEff);
			const char* const pszSquadDecl = Playlists_FindSettingDecl(szPl, "max_team_size");
			char szSquadReason[96];
			if (pszSquadDecl && Playlists_ValidateSetting(pszSquadDecl, szSquad, szSquadReason, sizeof(szSquadReason)))
			{
				const int n = _snwprintf_s(szTail + nUsed, kCmdWchars - static_cast<size_t>(nUsed), _TRUNCATE,
					L" +playlist_override_set max_team_size %hs", szSquad);
				nUsed = n < 0 ? -1 : nUsed + n;
			}
		}
	}
	if (nUsed >= 0)
	{
		const int n = _snwprintf_s(szTail + nUsed, kCmdWchars - static_cast<size_t>(nUsed), _TRUNCATE, L" +map %hs", szMapLow);
		nUsed = n < 0 ? -1 : nUsed + n;
	}
	if (nUsed < 0)
	{
		delete[] szTail;
		return "command line too long";
	}

	CloseMatchHandles();
	s_bMatchWantLobby = false;
	SetMatchReason("");

	const int nPlayers = nOverridePlayers > 0
		? nOverridePlayers
		: LobbyModes_MaxPlayers(szPl, kMatchFallbackPlayers);
	s_ullMatchStartMs = GetTickCount64();

	if (Hosted_Alive())
	{
		ListenHost_QueueCommand("playlist_override_clear");

		// Values were validated above and carry no spaces.
		for (wchar_t* pszContext = nullptr, *pszToken = wcstok_s(szTail, L" ", &pszContext); pszToken; pszToken = wcstok_s(nullptr, L" ", &pszContext))
		{
			if (wcscmp(pszToken, L"+playlist_override_set") != 0)
				continue;
			const wchar_t* const pszName = wcstok_s(nullptr, L" ", &pszContext);
			const wchar_t* const pszValue = pszName ? wcstok_s(nullptr, L" ", &pszContext) : nullptr;
			if (!pszValue)
				break;
			char szLine[192];
			V_snprintf(szLine, sizeof(szLine), "playlist_override_set %ls %ls", pszName, pszValue);
			ListenHost_QueueCommand(szLine);
		}
		delete[] szTail;

		Hosted_Switch(szPl, szMapLow);
		s_hMatchProcess = Hosted_Dup(s_hHostedThread);
		s_hMatchReady = Hosted_Dup(s_hHostedReady);
		s_nMatchPort = s_nHostedPort;
		s_bMatchAdoptPending = false;
		s_bMatchFull = false;
		s_bHostedMatch = true;
		s_bHostedSawDrop = false;
		s_ullHostedReadyMs = 0;
		s_eMatch = eMatchState::Starting;

		// The lobby's server is now the match's.
		s_bOwnLobbySession = false;
		s_bWantReturn = false;
		s_bConnectWhenReady = false;
		if (s_eState == eLocalLobbyState::InLobby)
			s_eState = eLocalLobbyState::Ready;
		Warning(eDLL_T::CLIENT, "[LOCAL-HOST] start %s on %s in process settings=%d\n", szPl, szMapLow, nSettings);
		return "";
	}

	Spawned_s sp;
	char szWhy[64];
	const eSpawn_t r = SpawnDedi(szTail, nPlayers, false, false, false, &sp, szWhy, sizeof(szWhy));
	delete[] szTail;
	if (r != eSpawn_t::Ok)
	{
		SetMatchReason(szWhy[0] ? szWhy : "spawn failed");
		s_eMatch = eMatchState::Failed;
		Warning(eDLL_T::CLIENT, "[LOCAL-HOST] refuse %s\n", s_szMatchReason);
		V_strncpy(s_szWhy, s_szMatchReason, sizeof(s_szWhy));
		return s_szWhy;
	}

	s_hMatchProcess = sp.hProcess;
	s_hMatchReady = sp.hReady;
	s_nMatchPort = sp.nGamePort;
	s_nMatchRcon = sp.nRconPort;
	V_strncpy(s_szMatchPass, sp.szPass, sizeof(s_szMatchPass));
	SecureZeroMemory(sp.szPass, sizeof(sp.szPass));
	s_bMatchAdoptPending = true;
	s_bMatchFull = false;
	s_eMatch = eMatchState::Starting;
	Warning(eDLL_T::CLIENT, "[LOCAL-HOST] start %s on %s port=%d players=%d settings=%d pid=%lu\n",
		szPl, szMapLow, sp.nGamePort, nPlayers, nSettings, static_cast<unsigned long>(sp.dwPid));
	return "";
}

void LocalLobby_Start(bool bConnect)
{
	if (s_bShutdown)
		return;

	Pending_TakeCommandLine();

	if (!s_bHostedTargetLocked)
		V_strncpy(s_szHostedTarget, "mp_lobby", sizeof(s_szHostedTarget));

	s_bWantReturn = false;

	if (s_eState == eLocalLobbyState::Stopping)
	{
		Warning(eDLL_T::CLIENT, "[LOCAL-LOBBY] refuse already stopping\n");
		return;
	}

	if (s_eState == eLocalLobbyState::Joined)
	{
		const int nSignon = S21Bridge_GetClientSignonState();
		if (nSignon >= static_cast<int>(SIGNONSTATE::SIGNONSTATE_FULL))
		{
			Warning(eDLL_T::CLIENT, "[LOCAL-LOBBY] refuse already in lobby\n");
			return;
		}
		if (nSignon > static_cast<int>(SIGNONSTATE::SIGNONSTATE_NONE))
			return;
		s_eState = eLocalLobbyState::Idle;
		s_nGamePort = 0;
		s_bConnectWhenReady = false;
	}

	if (s_eState == eLocalLobbyState::Starting || s_eState == eLocalLobbyState::Ready
		|| s_eState == eLocalLobbyState::Connecting || s_eState == eLocalLobbyState::InLobby)
	{
		if (bConnect && (s_eState == eLocalLobbyState::Starting || s_eState == eLocalLobbyState::Ready))
		{
			s_bConnectWhenReady = true;
			if (s_eState == eLocalLobbyState::Ready)
				ConnectNow();
			return;
		}
		if (bConnect && s_eState == eLocalLobbyState::Connecting)
			return;
		if (s_eState == eLocalLobbyState::InLobby && S21Bridge_GetClientSignonState() >= static_cast<int>(SIGNONSTATE::SIGNONSTATE_FULL))
		{
			Warning(eDLL_T::CLIENT, "[LOCAL-LOBBY] refuse already in lobby\n");
			return;
		}
		Warning(eDLL_T::CLIENT, "[LOCAL-LOBBY] refuse already in flight\n");
		return;
	}

	if (TryAttachShared(bConnect))
		return;
	if (BeginSpawn(bConnect))
		return;
	if (!s_bShareBusy)
		return;
	s_bShareBusy = false;
	if (TryAttachShared(bConnect))
		return;
	if (BeginSpawn(bConnect))
		return;
	if (s_bShareBusy)
	{
		s_bShareBusy = false;
		Refuse("share busy");
	}
}

void LocalLobby_HostMap(const char* const pszMap)
{
	V_strncpy(s_szHostedTarget, pszMap, sizeof(s_szHostedTarget));
	if (Hosted_Alive() && s_eState == eLocalLobbyState::InLobby)
	{
		ListenHost_QueueCommand("playlist_override_clear");
		Hosted_Switch(kHostedDefaultPlaylist, pszMap);
		return;
	}

	s_bHostedTargetLocked = true;
	LocalLobby_Start(true);
	s_bHostedTargetLocked = false;
}

static void PollChild(void)
{
	if (s_eState == eLocalLobbyState::Stopping)
		return;
	if (!s_hProcess)
		return;

	HANDLE hWait[2];
	DWORD nWait = 1;
	hWait[0] = s_hProcess;
	if (s_hReady)
		hWait[nWait++] = s_hReady;

	const DWORD dw = WaitForMultipleObjects(nWait, hWait, FALSE, 0);
	if (dw == WAIT_OBJECT_0)
	{
		OnProcessExit();
		return;
	}

	if (s_eState == eLocalLobbyState::Starting)
	{
		// The in-process server loads its map alongside the client's own boot.
		float flTimeout = s_bHosted ? cl_local_match_timeout.GetFloat() : cl_local_lobby_timeout.GetFloat();
		if (flTimeout < 1.0f)
			flTimeout = 1.0f;
		if (flTimeout > 900.0f)
			flTimeout = 900.0f;
		const unsigned long long nLimit = static_cast<unsigned long long>(flTimeout * 1000.0f);
		if (GetTickCount64() - s_ullStartMs >= nLimit)
		{
			if (ChildAlive() && !s_bHosted)
				TerminateProcess(s_hProcess, 1);
			CloseChildHandles();
			if (!s_bMatchRconOwned)
				RCON_LauncherClient_ClearLocal();
			Warning(eDLL_T::CLIENT, "[LOCAL-LOBBY] stop timeout graceful=0\n");
			FailCounted("timeout");
			return;
		}

		if (dw == WAIT_OBJECT_0 + 1)
			OnReady();
	}
}

static void NoteRemoteOrLobby(void)
{
	const int nSignon = S21Bridge_GetClientSignonState();
	const bool bFull = nSignon >= static_cast<int>(SIGNONSTATE::SIGNONSTATE_FULL);

	// Still full from the lobby until the level change reaches this client.
	if (s_bHostedMatch && !bFull)
		s_bHostedSawDrop = true;
	if (s_bHostedMatch && !s_bHostedSawDrop && s_eMatch != eMatchState::InMatch)
		return;

	if (s_eMatch == eMatchState::Connecting && bFull)
	{
		s_eMatch = eMatchState::InMatch;
		s_bMatchFull = true;
		s_bIgnoreNextEnd = false;
		Warning(eDLL_T::CLIENT, "[LOCAL-HOST] in match port=%d\n", s_nMatchPort);
		return;
	}
	if (s_eMatch == eMatchState::InMatch)
		return;

	if (s_eState == eLocalLobbyState::Joined && bFull)
		s_bJoinedFull = true;

	if (s_eState == eLocalLobbyState::Connecting && bFull)
	{
		s_eState = eLocalLobbyState::InLobby;
		s_bOwnLobbySession = true;
		s_bRemoteSession = false;
		s_bIgnoreNextEnd = false;
		return;
	}

	if (!bFull || s_bOwnLobbySession)
		return;
	if (s_eState == eLocalLobbyState::Starting || s_eState == eLocalLobbyState::Connecting
		|| s_eState == eLocalLobbyState::InLobby || s_eState == eLocalLobbyState::Joined
		|| s_eState == eLocalLobbyState::Stopping)
	{
		return;
	}

	const char* const pszHost = Bridge_LastConnectHost();
	if (!pszHost || !pszHost[0] || Bridge_IsTrueLoopbackHost(pszHost))
		return;

	if (!s_bRemoteSession)
	{
		s_bRemoteSession = true;
		s_bReturnSpent = false;
		s_bIgnoreNextEnd = false;
	}
}

static void PollSharedWait(void)
{
	if (!s_bAwaitShared || s_bShutdown)
		return;
	if (s_eState != eLocalLobbyState::Starting)
	{
		s_bAwaitShared = false;
		return;
	}

	float flTimeout = cl_local_lobby_timeout.GetFloat();
	if (flTimeout < 1.0f)
		flTimeout = 1.0f;
	if (flTimeout > 600.0f)
		flTimeout = 600.0f;
	const unsigned long long nLimit = static_cast<unsigned long long>(flTimeout * 1000.0f);
	if (GetTickCount64() - s_ullStartMs >= nLimit)
	{
		s_bAwaitShared = false;
		Warning(eDLL_T::CLIENT, "[LOCAL-LOBBY] stop timeout graceful=0\n");
		FailCounted("timeout");
		return;
	}

	ShareDecision_s d;
	memset(&d, 0, sizeof(d));
	InspectShared(&d);
	if (d.kind == eShare_t::Wait)
		return;

	const bool bConnect = s_bConnectWhenReady;
	s_bAwaitShared = false;
	if (d.kind == eShare_t::Join)
	{
		if (bConnect)
			JoinNow(d.ownerPid, d.port);
		else
		{
			s_eState = eLocalLobbyState::Idle;
			s_bConnectWhenReady = false;
		}
		return;
	}

	if (d.reason[0])
		Warning(eDLL_T::CLIENT, "[LOCAL-LOBBY] join reject %s\n", d.reason);
	if (d.kind == eShare_t::Block)
	{
		Refuse(d.reason[0] ? d.reason : "share rejected");
		return;
	}
	if (!BeginSpawn(bConnect) && s_bShareBusy)
	{
		s_bShareBusy = false;
		TryAttachShared(bConnect);
	}
}

static void Boot_FromCommandLine(void)
{
	static bool s_bDone = false;
	if (s_bDone)
		return;
	s_bDone = true;
	if (!CommandLine() || !CommandLine()->CheckParm("-local_boot") || CommandLine()->CheckParm("+connect")
		|| RCON_LauncherClient_IsLauncherHosted())
		return;
	Warning(eDLL_T::CLIENT, "[LOCAL-LOBBY] server starting with the process\n");
	LocalLobby_Start(false);
}

void LocalLobby_Think(void)
{
	ListenHost_Think();

	if (s_bShutdown)
		return;

	Boot_FromCommandLine();

	PollStopping();

	if (s_bWantReturn && s_eState == eLocalLobbyState::Idle)
	{
		s_bWantReturn = false;
		LocalLobby_Start(true);
	}

	PollSharedWait();
	PollChild();
	PollMatch();
	NoteRemoteOrLobby();
}

static void CC_LocalLobby_Start(const CCommand& args)
{
	if (args.ArgC() != 1)
	{
		Warning(eDLL_T::CLIENT, "[LOCAL-LOBBY] refuse start args\n");
		return;
	}
	LocalLobby_Start(true);
}

static void CC_LocalHost_Start(const CCommand& args)
{
	if (args.ArgC() != 3)
	{
		Warning(eDLL_T::CLIENT, "[LOCAL-HOST] usage: local_host_start <playlist> <map>\n");
		return;
	}
	const char* const pszPlaylist = args.Arg(1);
	const char* const pszMap = args.Arg(2);
	if (!V_stricmp(pszMap, "mp_lobby"))
	{
		Warning(eDLL_T::CLIENT, "[LOCAL-HOST] start lobby on mp_lobby in process\n");
		LocalLobby_Start(true);
		return;
	}
	if (!IdentOk(pszPlaylist, 63) || !Bridge_IsBareMapName(pszMap))
	{
		Warning(eDLL_T::CLIENT, "[LOCAL-HOST] refused: bad mode or map\n");
		return;
	}

	const bool bBooting = s_eState == eLocalLobbyState::Starting;
	const bool bWillBoot = !Hosted_Alive() && ListenHost_Wanted();
	if (bBooting || bWillBoot)
	{
		V_strncpy(s_szPendingPlaylist, pszPlaylist, sizeof(s_szPendingPlaylist));
		V_strncpy(s_szPendingMap, pszMap, sizeof(s_szPendingMap));
		if (bWillBoot && !bBooting)
			LocalLobby_Start(false);
		return;
	}

	if (s_eMatch == eMatchState::InMatch && Hosted_Alive())
	{
		char szWhy[128] = {};
		if (!LobbyModes_IsHostable(pszPlaylist, pszMap, szWhy, sizeof(szWhy)))
		{
			Warning(eDLL_T::CLIENT, "[LOCAL-HOST] refused: %s\n", szWhy);
			return;
		}
		char szLine[160];
		V_snprintf(szLine, sizeof(szLine), "bridge_setmode %s %s", pszPlaylist, pszMap);
		ListenHost_QueueCommand("playlist_override_clear");
		ListenHost_QueueCommand(szLine);
		Warning(eDLL_T::CLIENT, "[LOCAL-HOST] start %s on %s in process\n", pszPlaylist, pszMap);
		return;
	}

	const char* const pszWhy = LocalHost_StartMatch(pszPlaylist, pszMap, nullptr, nullptr, 0);
	if (pszWhy && pszWhy[0])
		Warning(eDLL_T::CLIENT, "[LOCAL-HOST] refused: %s\n", pszWhy);
}

static void CC_LocalLobby_Stop(const CCommand& args)
{
	if (args.ArgC() != 1)
	{
		Warning(eDLL_T::CLIENT, "[LOCAL-LOBBY] refuse stop args\n");
		return;
	}
	LocalLobby_Stop("command");
}

static ConCommand cl_local_lobby_start("cl_local_lobby_start", CC_LocalLobby_Start,
	"Start the hidden local lobby and connect when it is ready.",
	FCVAR_CLIENTCMD_CAN_EXECUTE | FCVAR_RELEASE);

static ConCommand local_host_start("local_host_start", CC_LocalHost_Start,
	"Start a local match on the in-process server. Usage: local_host_start <playlist> <map>",
	FCVAR_RELEASE);

static ConCommand cl_local_lobby_stop("cl_local_lobby_stop", CC_LocalLobby_Stop,
	"Stop the hidden local lobby server.",
	FCVAR_CLIENTCMD_CAN_EXECUTE | FCVAR_RELEASE);

static SQRESULT Script_LocalLobby_GetState(HSQUIRRELVM v)
{
	const char* const psz = LocalLobby_GetState();
	sq_pushstring(v, psz ? psz : "", -1);
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT Script_LocalLobby_GetReason(HSQUIRRELVM v)
{
	const char* const psz = LocalLobby_GetReason();
	sq_pushstring(v, psz ? psz : "", -1);
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

// Once per process, so leaving the lobby for the main menu stays on the main menu.
static SQRESULT Script_LocalLobby_TakeAutoPlay(HSQUIRRELVM v)
{
	static bool s_bTaken = false;
	// A launcher-chosen match joins by itself once its level is up.
	const bool bMatchAsked = CommandLine() && CommandLine()->CheckParm("-local_map");
	const bool bLobbyAsked = CommandLine() && CommandLine()->CheckParm("-local_boot");
	const bool bPlay = !s_bTaken && !bMatchAsked && (cl_local_lobby_autoplay.GetBool() || bLobbyAsked) && cl_local_lobby_enable.GetBool()
		&& !RCON_LauncherClient_IsLauncherHosted() && !(CommandLine() && CommandLine()->CheckParm("+connect"));
	if (bPlay)
		s_bTaken = true;
	sq_pushbool(v, bPlay ? SQTrue : SQFalse);
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT Script_LocalLobby_Prewarm(HSQUIRRELVM v)
{
	// An in-process server only starts when the player asks for a local match.
	if (cl_local_lobby_enable.GetBool() && cl_local_lobby_prewarm.GetBool() && !ListenHost_Wanted() && !s_bHosted)
		LocalLobby_Start(false);
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static bool HostUiVm(HSQUIRRELVM v)
{
	if (SQVM_GetVMType_S21(v) != eDLL_T::SCRIPT_UI)
	{
		Warning(eDLL_T::CLIENT, "[LOCAL-HOST] refused native on a non-UI VM\n");
		return false;
	}
	return true;
}

static bool HostArgStr(HSQUIRRELVM v, SQInteger idx, char* dst, size_t cap)
{
	dst[0] = '\0';
	SQObject obj;
	if (SQ_FAILED(sq_getstackobj(v, idx, &obj)) || sq_type(obj) != OT_STRING || !_string(obj))
		return false;
	const SQChar* const s = _stringval(obj);
	if (!s || strlen(s) >= cap)
		return false;
	V_strncpy(dst, s, cap);
	return true;
}

template <size_t N>
static bool HostArgStrings(HSQUIRRELVM v, SQInteger idx, char (*out)[N], int cap, int* pCount)
{
	*pCount = 0;
	SQObject obj;
	if (SQ_FAILED(sq_getstackobj(v, idx, &obj)) || sq_type(obj) != OT_ARRAY || !_array(obj))
		return false;

	SQArray* const arr = _array(obj);
	const SQInteger n = arr->Size();
	if (n < 0 || n > cap)
		return false;

	for (SQInteger i = 0; i < n; ++i)
	{
		const SQObjectPtr& el = arr->_values[i];
		if (sq_type(el) != OT_STRING || !_string(el))
			return false;
		const SQChar* const s = _stringval(el);
		if (!s || strlen(s) >= N)
			return false;
		V_strncpy(out[i], s, N);
	}
	*pCount = static_cast<int>(n);
	return true;
}

// "" when the match server started, else why it was refused.
static SQRESULT Script_LocalHost_StartMatch(HSQUIRRELVM v)
{
	if (!HostUiVm(v))
	{
		sq_pushstring(v, "refused", -1);
		return SQ_OK;
	}

	static char s_names[kMaxMatchSettings][128];
	static char s_values[kMaxMatchSettings][64];
	char szPlaylist[64];
	char szMap[64];
	int nNames = 0;
	int nValues = 0;
	if (!HostArgStr(v, 2, szPlaylist, sizeof(szPlaylist)) || !HostArgStr(v, 3, szMap, sizeof(szMap))
		|| !HostArgStrings(v, 4, s_names, kMaxMatchSettings, &nNames)
		|| !HostArgStrings(v, 5, s_values, kMaxMatchSettings, &nValues) || nNames != nValues)
	{
		Warning(eDLL_T::CLIENT, "[LOCAL-HOST] refuse args\n");
		sq_pushstring(v, "bad arguments", -1);
		return SQ_OK;
	}

	const char* const pszWhy = LocalHost_StartMatch(szPlaylist, szMap, s_names, s_values, nNames);
	sq_pushstring(v, pszWhy ? pszWhy : "", -1);
	return SQ_OK;
}

static SQRESULT Script_LocalHost_GetState(HSQUIRRELVM v)
{
	sq_pushstring(v, HostUiVm(v) ? MatchStateName(s_eMatch) : "", -1);
	return SQ_OK;
}

static SQRESULT Script_LocalHost_GetReason(HSQUIRRELVM v)
{
	sq_pushstring(v, HostUiVm(v) ? s_szMatchReason : "", -1);
	return SQ_OK;
}

static SQRESULT Script_LocalHost_Cancel(HSQUIRRELVM v)
{
	if (!HostUiVm(v) || s_eMatch != eMatchState::Starting)
		return SQ_OK;

	Warning(eDLL_T::CLIENT, "[LOCAL-HOST] cancel\n");
	StopMatch(false, true);
	SetMatchReason("");
	return SQ_OK;
}

static SQRESULT Script_LocalHost_Dismiss(HSQUIRRELVM v)
{
	if (!HostUiVm(v) || s_eMatch != eMatchState::Failed)
		return SQ_OK;

	s_eMatch = eMatchState::Idle;
	SetMatchReason("");
	return SQ_OK;
}

void LocalLobby_RegisterUIFunctions(CSquirrelVM* s)
{
	if (!s)
	{
		Warning(eDLL_T::CLIENT, "[LOCAL-LOBBY] UI VM null; natives not registered\n");
		return;
	}

	struct Reg_s
	{
		const char* name;
		void* func;
		const char* ret;
		const char* params;
	};

	static const Reg_s kReg[] =
	{
		{ "LocalLobby_GetState",  (void*)Script_LocalLobby_GetState,  "string", "" },
		{ "LocalLobby_GetReason", (void*)Script_LocalLobby_GetReason, "string", "" },
		{ "LocalLobby_Prewarm",   (void*)Script_LocalLobby_Prewarm,   "void", "" },
		{ "LocalLobby_TakeAutoPlay", (void*)Script_LocalLobby_TakeAutoPlay, "bool", "" },
		{ "LocalHost_StartMatch", (void*)Script_LocalHost_StartMatch, "string",
			"string playlist, string map, array< string > names, array< string > values" },
		{ "LocalHost_GetState",   (void*)Script_LocalHost_GetState,   "string", "" },
		{ "LocalHost_GetReason",  (void*)Script_LocalHost_GetReason,  "string", "" },
		{ "LocalHost_Cancel",     (void*)Script_LocalHost_Cancel,     "void", "" },
		{ "LocalHost_Dismiss",    (void*)Script_LocalHost_Dismiss,    "void", "" },
	};

	for (const Reg_s& n : kReg)
	{
		if (Script_RegisterFuncTC_S21(s, n.name, n.func, n.ret, n.params) == SQ_ERROR)
			Warning(eDLL_T::CLIENT, "[S21-REG] %s registration FAILED\n", n.name);
	}
}
