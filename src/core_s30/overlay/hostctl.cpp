//=============================================================================//
//
// Purpose: host console for a local dedicated server (see the header).
//
// The dedi's RCON wire: an 8-byte frame header (magic "RCon", big-endian
// length) then a protobuf netcon.envelope { header { seqNr, sessionId },
// iv, tag, data } whose data is a netcon.request / netcon.response. A
// launcher-hosted session runs plaintext frames on loopback. Each direction
// numbers its frames from 1; the first server frame (an empty AUTH reply)
// announces the server's session id. The four messages are small enough to
// encode here by hand.
//
//=============================================================================//
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <cstdio>
#include <cstdint>
#include <cstring>
#include <algorithm>
#include <string>
#include <vector>
#include "thirdparty/imgui/imgui.h"
#include "bridge_handshake.h"
#include "hostctl.h"
#include "kv.h"
#include "listen_host.h"
#include "lobby_modes.h"
#include "mods_playlists.h"
#include "concommand.h"
#include "console.h"
#include "s30_log.h"
#include "sdk_commands.h"

static const uint32_t kFrameMagic = 'R' + ('C' << 8) + ('o' << 16) + ('n' << 24);
static const uint32_t kMaxFrame = 4096;
static const int kDefaultPort = 37017;
static const int kQueueCap = 8;
static const int kLineMax = 511;
static const int kMaxAuthFails = 3;

enum NetconRequest_t { REQUEST_EXECCOMMAND = 0, REQUEST_AUTH = 1, REQUEST_SEND_CONSOLE_LOG = 2 };
enum NetconResponse_t { RESPONSE_AUTH = 0, RESPONSE_CONSOLE_LOG = 1 };

static SRWLOCK s_lock = SRWLOCK_INIT;
static char s_szPassword[128] = {};
static int s_nPort = kDefaultPort;
static bool s_bLauncherSession = false;
static volatile LONG s_nGeneration = 0;
static volatile LONG s_eState = S30_HOSTCTL_OFF;
static char s_szQueue[kQueueCap][kLineMax + 1] = {};
static int s_nQueueHead = 0;
static int s_nQueueCount = 0;
static HANDLE s_hWorker = NULL;
static char s_szHostMessage[256] = {};

//-----------------------------------------------------------------------------
// protobuf (proto3 wire) helpers
//-----------------------------------------------------------------------------
static void Pb_Varint(std::string& out, uint64_t v)
{
	while (v >= 0x80)
	{
		out.push_back(static_cast<char>((v & 0x7F) | 0x80));
		v >>= 7;
	}
	out.push_back(static_cast<char>(v));
}

static void Pb_KeyVarint(std::string& out, int nField, uint64_t v)
{
	Pb_Varint(out, static_cast<uint64_t>(nField) << 3);
	Pb_Varint(out, v);
}

static void Pb_KeyBytes(std::string& out, int nField, const void* pData, size_t nLen)
{
	Pb_Varint(out, (static_cast<uint64_t>(nField) << 3) | 2);
	Pb_Varint(out, nLen);
	out.append(static_cast<const char*>(pData), nLen);
}

struct PbReader_t
{
	const uint8_t* p;
	const uint8_t* end;

	bool Varint(uint64_t& v)
	{
		v = 0;
		for (int nShift = 0; nShift < 64; nShift += 7)
		{
			if (p >= end)
				return false;
			const uint8_t b = *p++;
			v |= static_cast<uint64_t>(b & 0x7F) << nShift;
			if (!(b & 0x80))
				return true;
		}
		return false;
	}

	// Next field; for wire type 2 pData/nLen are set, for 0 v is set. Others are refused.
	bool Next(int& nField, int& nType, uint64_t& v, const uint8_t*& pData, size_t& nLen)
	{
		uint64_t nKey = 0;
		if (!Varint(nKey))
			return false;
		nField = static_cast<int>(nKey >> 3);
		nType = static_cast<int>(nKey & 7);
		if (nType == 0)
			return Varint(v);
		if (nType != 2)
			return false;
		uint64_t n = 0;
		if (!Varint(n) || n > static_cast<uint64_t>(end - p))
			return false;
		pData = p;
		nLen = static_cast<size_t>(n);
		p += n;
		return true;
	}
};

static std::string Netcon_BuildFrame(uint64_t nSeq, int nRequestType, const char* pszMsg, const char* pszVal)
{
	std::string request;
	Pb_KeyVarint(request, 1, static_cast<uint64_t>(static_cast<int64_t>(-1))); // messageId
	Pb_KeyVarint(request, 3, static_cast<uint64_t>(nRequestType));
	Pb_KeyBytes(request, 4, pszMsg, strlen(pszMsg));
	Pb_KeyBytes(request, 5, pszVal, strlen(pszVal));

	std::string header;
	Pb_KeyVarint(header, 1, nSeq); // a client's sessionId is 0, omitted as the proto3 default

	std::string envelope;
	Pb_KeyBytes(envelope, 1, header.data(), header.size());
	Pb_KeyBytes(envelope, 4, request.data(), request.size());

	std::string frame(8, '\0');
	const uint32_t nMagic = htonl(kFrameMagic);
	const uint32_t nLen = htonl(static_cast<uint32_t>(envelope.size()));
	memcpy(&frame[0], &nMagic, 4);
	memcpy(&frame[4], &nLen, 4);
	frame += envelope;
	return frame;
}

struct NetconResponseMsg_t
{
	uint64_t nSeq = 0;
	uint64_t nSession = 0;
	int nType = -1;
	int nContext = static_cast<int>(S30LogContext_t::SERVER);
	int nLogType = static_cast<int>(S30LogType_t::LOG_INFO);
	std::string msg;
	std::string val;
};

static bool Netcon_ParseEnvelope(const uint8_t* pData, size_t nLen, NetconResponseMsg_t& out)
{
	PbReader_t env{ pData, pData + nLen };
	const uint8_t* pBody = nullptr;
	size_t nBody = 0;
	bool bEncrypted = false;
	while (env.p < env.end)
	{
		int nField, nType;
		uint64_t v = 0;
		const uint8_t* p = nullptr;
		size_t n = 0;
		if (!env.Next(nField, nType, v, p, n))
			return false;
		if (nField == 1 && nType == 2)
		{
			PbReader_t hdr{ p, p + n };
			while (hdr.p < hdr.end)
			{
				int f, t;
				uint64_t hv = 0;
				const uint8_t* hp = nullptr;
				size_t hn = 0;
				if (!hdr.Next(f, t, hv, hp, hn))
					return false;
				if (f == 1 && t == 0)
					out.nSeq = hv;
				else if (f == 2 && t == 0)
					out.nSession = hv;
			}
		}
		else if ((nField == 2 || nField == 3) && nType == 2 && n)
			bEncrypted = true;
		else if (nField == 4 && nType == 2)
		{
			pBody = p;
			nBody = n;
		}
	}
	if (bEncrypted || !pBody)
		return false;
	PbReader_t body{ pBody, pBody + nBody };
	while (body.p < body.end)
	{
		int nField, nType;
		uint64_t v = 0;
		const uint8_t* p = nullptr;
		size_t n = 0;
		if (!body.Next(nField, nType, v, p, n))
			return false;
		if (nField == 1 && nType == 0)
			out.nContext = static_cast<int>(v);
		else if (nField == 2 && nType == 0)
			out.nLogType = static_cast<int>(v);
		else if (nField == 3 && nType == 0)
			out.nType = static_cast<int>(v);
		else if (nField == 4 && nType == 2)
			out.msg.assign(reinterpret_cast<const char*>(p), n);
		else if (nField == 5 && nType == 2)
			out.val.assign(reinterpret_cast<const char*>(p), n);
	}
	return true;
}

// A host line keeps the server's own channel and severity on this console.
void S30HostCtl_LogServerLine(const int nContext, const int nLogType, const char* const pszText)
{
	if (!pszText || !pszText[0])
		return;

	const bool bKnownContext = nContext >= static_cast<int>(S30LogContext_t::SCRIPT_SERVER)
		&& nContext <= static_cast<int>(S30LogContext_t::STEAM);
	const bool bKnownType = nLogType >= static_cast<int>(S30LogType_t::LOG_INFO)
		&& nLogType <= static_cast<int>(S30LogType_t::SQ_WARNING);
	const S30LogContext_t eContext = bKnownContext ? static_cast<S30LogContext_t>(nContext) : S30LogContext_t::SERVER;
	const S30LogType_t eType = bKnownType ? static_cast<S30LogType_t>(nLogType) : S30LogType_t::LOG_INFO;

	S30LogFile("%s%s", pszText, pszText[strlen(pszText) - 1] == '\n' ? "" : "\n");
	S30Console_Log(eContext, eType, pszText);
}

//-----------------------------------------------------------------------------
// Session worker
//-----------------------------------------------------------------------------
static bool HostCtl_SendAll(SOCKET s, const std::string& data)
{
	size_t nSent = 0;
	while (nSent < data.size())
	{
		const int n = send(s, data.data() + nSent, static_cast<int>(data.size() - nSent), 0);
		if (n <= 0)
			return false;
		nSent += static_cast<size_t>(n);
	}
	return true;
}

// One frame, waiting at most nWaitMs for its first byte. 0 = timeout, -1 = error.
static int HostCtl_RecvFrame(SOCKET s, std::vector<uint8_t>& out, int nWaitMs)
{
	fd_set set;
	FD_ZERO(&set);
	FD_SET(s, &set);
	timeval tv{ nWaitMs / 1000, (nWaitMs % 1000) * 1000 };
	const int nReady = select(0, &set, nullptr, nullptr, &tv);
	if (nReady <= 0)
		return nReady < 0 ? -1 : 0;
	uint8_t header[8];
	for (int nGot = 0; nGot < 8;)
	{
		const int n = recv(s, reinterpret_cast<char*>(header) + nGot, 8 - nGot, 0);
		if (n <= 0)
			return -1;
		nGot += n;
	}
	uint32_t nMagic, nLen;
	memcpy(&nMagic, header, 4);
	memcpy(&nLen, header + 4, 4);
	nLen = ntohl(nLen);
	if (ntohl(nMagic) != kFrameMagic || nLen == 0 || nLen > kMaxFrame)
		return -1;
	out.resize(nLen);
	for (uint32_t nGot = 0; nGot < nLen;)
	{
		const int n = recv(s, reinterpret_cast<char*>(out.data()) + nGot, static_cast<int>(nLen - nGot), 0);
		if (n <= 0)
			return -1;
		nGot += static_cast<uint32_t>(n);
	}
	return 1;
}

static void HostCtl_SetMessage(const char* psz)
{
	AcquireSRWLockExclusive(&s_lock);
	strncpy_s(s_szHostMessage, psz, _TRUNCATE);
	ReleaseSRWLockExclusive(&s_lock);
}

static bool HostCtl_PopLine(char (&szLine)[kLineMax + 1])
{
	AcquireSRWLockExclusive(&s_lock);
	const bool bHave = s_nQueueCount > 0;
	if (bHave)
	{
		strcpy_s(szLine, s_szQueue[s_nQueueHead]);
		s_szQueue[s_nQueueHead][0] = '\0';
		s_nQueueHead = (s_nQueueHead + 1) % kQueueCap;
		--s_nQueueCount;
	}
	ReleaseSRWLockExclusive(&s_lock);
	return bHave;
}

static SOCKET HostCtl_ConnectLoopback(int nPort, bool bIPv6)
{
	const SOCKET s = socket(bIPv6 ? AF_INET6 : AF_INET, SOCK_STREAM, IPPROTO_TCP);
	if (s == INVALID_SOCKET)
		return INVALID_SOCKET;
	int nResult;
	if (bIPv6)
	{
		sockaddr_in6 addr = {};
		addr.sin6_family = AF_INET6;
		addr.sin6_port = htons(static_cast<u_short>(nPort));
		addr.sin6_addr = in6addr_loopback;
		nResult = connect(s, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr));
	}
	else
	{
		sockaddr_in addr = {};
		addr.sin_family = AF_INET;
		addr.sin_port = htons(static_cast<u_short>(nPort));
		addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
		nResult = connect(s, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr));
	}
	if (nResult != 0)
	{
		closesocket(s);
		return INVALID_SOCKET;
	}
	return s;
}

static DWORD WINAPI HostCtl_Worker(LPVOID pParam)
{
	const LONG nGeneration = static_cast<LONG>(reinterpret_cast<intptr_t>(pParam));
	int nAuthFails = 0;
	while (s_nGeneration == nGeneration)
	{
		InterlockedExchange(&s_eState, S30_HOSTCTL_CONNECTING);
		char szPassword[sizeof(s_szPassword)];
		int nPort;
		AcquireSRWLockShared(&s_lock);
		strcpy_s(szPassword, s_szPassword);
		nPort = s_nPort;
		ReleaseSRWLockShared(&s_lock);

		// The dedi's host console binds [::1] when the system has IPv6, else 127.0.0.1.
		SOCKET s = HostCtl_ConnectLoopback(nPort, true);
		if (s == INVALID_SOCKET)
			s = HostCtl_ConnectLoopback(nPort, false);
		if (s == INVALID_SOCKET)
		{
			static volatile LONG s_nLogged = 0;
			if (InterlockedIncrement(&s_nLogged) <= 3)
				S30Log("[HOSTCTL] no host console on [::1] or 127.0.0.1 port %d yet -- retrying\n", nPort);
			SecureZeroMemory(szPassword, sizeof(szPassword));
			Sleep(1500);
			continue;
		}

		uint64_t nSendSeq = 1, nRecvSeq = 0, nSession = 0;
		bool bSessionKnown = false, bAuthSent = false, bAuthorized = false, bDrop = false;
		std::vector<uint8_t> frame;
		while (s_nGeneration == nGeneration && !bDrop)
		{
			const int nGot = HostCtl_RecvFrame(s, frame, 50);
			if (nGot < 0)
				break;
			if (nGot > 0)
			{
				NetconResponseMsg_t msg;
				if (!Netcon_ParseEnvelope(frame.data(), frame.size(), msg) || msg.nSeq != nRecvSeq + 1
					|| (bSessionKnown && msg.nSession != nSession))
				{
					HostCtl_SetMessage("Host console rejected a frame (encrypted or out of order).");
					break;
				}
				nRecvSeq = msg.nSeq;
				nSession = msg.nSession;
				bSessionKnown = true;
				if (msg.nType == RESPONSE_CONSOLE_LOG && bAuthorized && !msg.msg.empty())
				{
					S30HostCtl_LogServerLine(msg.nContext, msg.nLogType, msg.msg.c_str());
				}
				else if (msg.nType == RESPONSE_AUTH && bAuthSent && !bAuthorized)
				{
					if (strstr(msg.msg.c_str(), "successful") || strstr(msg.msg.c_str(), "Successful"))
					{
						bAuthorized = true;
						nAuthFails = 0;
						InterlockedExchange(&s_eState, S30_HOSTCTL_READY);
						HostCtl_SetMessage("");
						S30Log("[HOSTCTL] host console ready (loopback port %d)\n", nPort);
						const std::string logs = Netcon_BuildFrame(nSendSeq++, REQUEST_SEND_CONSOLE_LOG, "", s_bLauncherSession ? "0" : "1");
						HostCtl_SendAll(s, logs);
					}
					else if (!msg.msg.empty())
					{
						++nAuthFails;
						HostCtl_SetMessage("Host console refused the password.");
						bDrop = true;
					}
				}
			}
			if (bSessionKnown && !bAuthSent)
			{
				// Only ever to loopback: the socket above connects to [::1] or 127.0.0.1.
				const std::string auth = Netcon_BuildFrame(nSendSeq++, REQUEST_AUTH, szPassword, "");
				bAuthSent = HostCtl_SendAll(s, auth);
				if (!bAuthSent)
					break;
			}
			char szLine[kLineMax + 1];
			while (bAuthorized && HostCtl_PopLine(szLine))
			{
				char szName[64] = {};
				sscanf_s(szLine, "%63s", szName, static_cast<unsigned>(sizeof(szName)));
				if (!HostCtl_SendAll(s, Netcon_BuildFrame(nSendSeq++, REQUEST_EXECCOMMAND, szName, szLine)))
				{
					bDrop = true;
					break;
				}
				if (s_bLauncherSession)
					S30Log("[HOSTCTL] %s\n", szLine);
			}
		}
		closesocket(s);
		SecureZeroMemory(szPassword, sizeof(szPassword));
		if (nAuthFails >= kMaxAuthFails || (bDrop && nAuthFails))
		{
			InterlockedExchange(&s_eState, S30_HOSTCTL_REFUSED);
			return 0;
		}
		if (s_nGeneration == nGeneration)
			Sleep(1500);
	}
	return 0;
}

static void HostCtl_Start(int nPort, const char* pszPassword, bool bLauncher)
{
	const LONG nGeneration = InterlockedIncrement(&s_nGeneration);
	AcquireSRWLockExclusive(&s_lock);
	strncpy_s(s_szPassword, pszPassword, _TRUNCATE);
	s_nPort = nPort;
	s_bLauncherSession = bLauncher;
	s_nQueueHead = s_nQueueCount = 0;
	s_szHostMessage[0] = '\0';
	ReleaseSRWLockExclusive(&s_lock);
	if (s_hWorker)
		CloseHandle(s_hWorker);
	s_hWorker = CreateThread(NULL, 0, HostCtl_Worker, reinterpret_cast<LPVOID>(static_cast<intptr_t>(nGeneration)), 0, NULL);
}

void S30HostCtl_Init(void)
{
	char szFrom[8] = {}, szPassword[128] = {}, szPort[16] = {};
	GetEnvironmentVariableA("FROM_R5F_LAUNCHER", szFrom, sizeof(szFrom));
	GetEnvironmentVariableA("R5F_LOCAL_RCON", szPassword, sizeof(szPassword));
	GetEnvironmentVariableA("R5F_LOCAL_RCON_PORT", szPort, sizeof(szPort));
	SetEnvironmentVariableA("R5F_LOCAL_RCON", nullptr);
	SetEnvironmentVariableA("R5F_LOCAL_RCON_PORT", nullptr);
	const size_t nLen = strlen(szPassword);
	if (strcmp(szFrom, "1") == 0 && nLen >= 8 && nLen < sizeof(s_szPassword))
	{
		const int nParsed = atoi(szPort);
		const int nPort = nParsed >= 1 && nParsed <= 65535 ? nParsed : kDefaultPort;
		HostCtl_Start(nPort, szPassword, true);
		S30Log("[HOSTCTL] launcher session latched (loopback port %d)\n", nPort);
	}
	SecureZeroMemory(szPassword, sizeof(szPassword));
}

void S30HostCtl_Attach(int nPort, const char* pszPassword)
{
	if (nPort < 1 || nPort > 65535 || !pszPassword || !pszPassword[0])
		return;
	HostCtl_Start(nPort, pszPassword, false);
}

void S30HostCtl_Detach(void)
{
	InterlockedIncrement(&s_nGeneration);
	InterlockedExchange(&s_eState, S30_HOSTCTL_OFF);
	AcquireSRWLockExclusive(&s_lock);
	SecureZeroMemory(s_szPassword, sizeof(s_szPassword));
	s_bLauncherSession = false;
	ReleaseSRWLockExclusive(&s_lock);
}

bool S30HostCtl_Exec(const char* pszLine)
{
	if ((s_eState != S30_HOSTCTL_READY && s_eState != S30_HOSTCTL_CONNECTING) || !pszLine || !pszLine[0] || strlen(pszLine) > kLineMax
		|| strpbrk(pszLine, "\r\n"))
		return false;
	AcquireSRWLockExclusive(&s_lock);
	const bool bRoom = s_nQueueCount < kQueueCap;
	if (bRoom)
	{
		strcpy_s(s_szQueue[(s_nQueueHead + s_nQueueCount) % kQueueCap], pszLine);
		++s_nQueueCount;
	}
	ReleaseSRWLockExclusive(&s_lock);
	return bRoom;
}

int S30HostCtl_State(void)
{
	return s_eState;
}

//-----------------------------------------------------------------------------
// Which console verbs the host runs (the S21 client's rules)
//-----------------------------------------------------------------------------
static const int kFlagGameDll = 1 << 2;
static const int kFlagClientDll = 1 << 3;
static const int kFlagNotify = 1 << 8;
static const int kFlagUserInfo = 1 << 9;
static const int kFlagReplicated = 1 << 13;

static bool HostCtl_HasPrefix(const char* psz, const char* pszPrefix)
{
	return !_strnicmp(psz, pszPrefix, strlen(pszPrefix));
}

static bool HostCtl_IsServerAuthority(const char* pszArg0)
{
	static const char* const kServerCmds[] =
	{
		"changelevel", "map", "map_background", "ss_map", "script", "reload", "status", "sv_cheats", "sv_playlist",
		"sv_addbot", "hostname", "hostport", "mp_gamemode", "bridge_setmode", "weapon_reparse",
	};
	for (const char* psz : kServerCmds)
		if (!_stricmp(pszArg0, psz))
			return true;
	return false;
}

// Engine client convars carry no CLIENTDLL bit, so these stay local by name.
static bool HostCtl_IsClientLocal(const char* pszArg0)
{
	static const char* const kKeep[] =
	{
		"quit", "_restart", "disconnect", "connect", "reconnect", "rcon", "bridge_rcon", "bridge_connect",
		"toggleconsole", "clear", "bind", "unbind",
	};
	for (const char* psz : kKeep)
		if (!_stricmp(pszArg0, psz))
			return true;
	static const char* const kPrefix[] =
	{
		"fps_", "cl_", "mat_", "r_", "hud_", "rui_", "model_", "gamepad_", "joy_", "imgui_", "miles_", "snd_",
		"showfps", "net_graph",
	};
	for (const char* psz : kPrefix)
		if (HostCtl_HasPrefix(pszArg0, psz))
			return true;
	return false;
}

bool S30HostCtl_ShouldForward(const char* pszArg0)
{
	if (!pszArg0 || !pszArg0[0] || pszArg0[0] == '+' || pszArg0[0] == '-')
		return false;
	// The client has its own "script"/"reload", run on the wrong VM.
	if (!_stricmp(pszArg0, "script") || !_stricmp(pszArg0, "reload"))
		return true;
	if (HostCtl_IsClientLocal(pszArg0) || S30Commands_Exists(pszArg0))
		return false;
	S30ConCommandInfo_t info;
	// A name the client lacks is usually a script client command, which only runs as the player:
	// the console sends it as a StringCmd, and the host elevates the server commands among those.
	if (!S30ConCommand_GetInfo(pszArg0, info))
		return HostCtl_HasPrefix(pszArg0, "sv_") || HostCtl_IsServerAuthority(pszArg0);
	if (info.nFlags & kFlagUserInfo)
		return false;
	if (info.bConVar)
		return HostCtl_IsServerAuthority(pszArg0) || HostCtl_HasPrefix(pszArg0, "sv_")
			|| (info.nFlags & (kFlagReplicated | kFlagNotify))
			|| ((info.nFlags & kFlagGameDll) && !(info.nFlags & kFlagClientDll));
	if ((info.nFlags & kFlagGameDll) && !(info.nFlags & kFlagClientDll))
		return true;
	return HostCtl_IsServerAuthority(pszArg0);
}

bool S30HostCtl_ForwardLine(const char* pszLine)
{
	const int nState = s_eState;
	if ((nState != S30_HOSTCTL_READY && nState != S30_HOSTCTL_CONNECTING) || !pszLine)
		return false;
	while (*pszLine == ' ' || *pszLine == '\t')
		++pszLine;
	char szArg0[128];
	const size_t nArg0 = strcspn(pszLine, " \t;");
	if (nArg0 == 0 || nArg0 >= sizeof(szArg0))
		return false;
	memcpy(szArg0, pszLine, nArg0);
	szArg0[nArg0] = '\0';
	if (!S30HostCtl_ShouldForward(szArg0))
		return false;
	if (strlen(pszLine) > kLineMax)
		S30Log("[HOSTCTL] line longer than %d characters -- not sent to the host\n", kLineMax);
	else if (!S30HostCtl_Exec(pszLine))
		S30Log("[HOSTCTL] host console busy -- '%s' not sent\n", pszLine);
	return true;
}

int S30HostCtl_Port(void)
{
	return s_nPort;
}

bool S30HostCtl_IsLauncherSession(void)
{
	return s_bLauncherSession;
}

//-----------------------------------------------------------------------------
// Playlist catalog: the playlists file the client was launched with, read as
// KeyValues text. Playlist names are the children of "Playlists"; a playlist's
// maps are every key under a "maps" block inside it.
//-----------------------------------------------------------------------------
static void Kv_CollectMaps(const KvNode_t& node, std::vector<std::string>& out, int nDepth)
{
	if (nDepth > 32)
		return;
	for (const KvNode_t& child : node.children)
	{
		if (!_stricmp(child.key.c_str(), "maps"))
		{
			for (const KvNode_t& map : child.children)
				if (std::find(out.begin(), out.end(), map.key) == out.end())
					out.push_back(map.key);
		}
		else
			Kv_CollectMaps(child, out, nDepth + 1);
	}
}

struct PlaylistEntry_t
{
	std::string name;
	std::vector<std::string> maps;
};

static std::vector<PlaylistEntry_t> s_catalog;
static bool s_bCatalogLoaded = false;

static bool HostCtl_IsSafeIdent(const char* psz)
{
	const size_t n = strlen(psz);
	if (n < 3 || n > 63)
		return false;
	for (const char* p = psz; *p; ++p)
		if (!((*p >= 'a' && *p <= 'z') || (*p >= '0' && *p <= '9') || *p == '_'))
			return false;
	return true;
}

struct PlaylistRaw_t
{
	std::string name;
	std::string inherit;
	std::string pinned;
	std::vector<std::string> maps;
	bool bMode = false;
};

static const KvNode_t* Kv_FindVar(const KvNode_t& playlist, const char* pszVar)
{
	const KvNode_t* const pVars = Kv_Find(playlist, "vars");
	return pVars ? Kv_Find(*pVars, pszVar) : nullptr;
}

static bool HostCtl_HasMap(const std::vector<std::string>& v, const std::string& s)
{
	for (const std::string& e : v)
		if (!_stricmp(e.c_str(), s.c_str()))
			return true;
	return false;
}

// Same rule as the lobby picker: maps are inherited; a mode pinned to one map offers that
// map only, and a mode declaring fewer than two maps runs on any level.
static std::vector<std::string> HostCtl_ResolveMaps(const std::vector<PlaylistRaw_t>& raw, const PlaylistRaw_t& start,
	const std::vector<std::string>& server)
{
	if (!start.pinned.empty())
		return { start.pinned };
	std::vector<std::string> maps;
	if (start.bMode && start.maps.size() < 2)
		maps = server;
	const PlaylistRaw_t* pCur = &start;
	for (int nDepth = 0; pCur && nDepth < 16; ++nDepth)
	{
		for (const std::string& m : pCur->maps)
			if (!HostCtl_HasMap(maps, m))
				maps.push_back(m);
		const PlaylistRaw_t* pNext = nullptr;
		for (const PlaylistRaw_t& r : raw)
			if (!pCur->inherit.empty() && !_stricmp(r.name.c_str(), pCur->inherit.c_str()))
				pNext = &r;
		pCur = pNext;
	}
	return maps;
}

static void HostCtl_LoadCatalog(void)
{
	s_bCatalogLoaded = true;
	char szFile[MAX_PATH] = "playlists_r5_patch.txt";
	const char* const pszCommandLine = GetCommandLineA();
	if (const char* pArg = pszCommandLine ? strstr(pszCommandLine, "-playlistFile") : nullptr)
	{
		pArg += strlen("-playlistFile");
		while (*pArg == ' ' || *pArg == '"')
			++pArg;
		size_t n = 0;
		while (pArg[n] && pArg[n] != '"' && pArg[n] != ' ' && n + 1 < sizeof(szFile))
			++n;
		if (n)
		{
			memcpy(szFile, pArg, n);
			szFile[n] = '\0';
		}
	}
	if (strstr(szFile, "..") || strchr(szFile, ':') || strchr(szFile, '/') || strchr(szFile, '\\'))
		return;
	char szPath[MAX_PATH];
	snprintf(szPath, sizeof(szPath), "platform\\%s", szFile);
	// The engine reads the copy with the enabled mods' playlists merged in.
	const std::string& merged = S30ModPlaylists_MergedPath();
	if (!merged.empty())
		snprintf(szPath, sizeof(szPath), "%s", merged.c_str());
	KvNode_t root;
	if (!Kv_ParseFile(szPath, root, 8u << 20))
	{
		S30Log("[HOSTCTL] playlist catalog %s not readable or does not parse\n", szPath);
		return;
	}
	const KvNode_t* pTop = root.children.empty() ? nullptr : &root.children[0];
	const KvNode_t* const pPlaylists = pTop ? Kv_Find(*pTop, "Playlists") : nullptr;
	if (!pPlaylists)
		return;
	// Offer only levels the server can load; the rest would be refused on arrival.
	std::vector<std::string> server;
	S30LobbyModes_ServerMaps(server);
	std::vector<PlaylistRaw_t> raw;
	for (const KvNode_t& playlist : pPlaylists->children)
	{
		if (playlist.children.empty() || raw.size() >= 1024)
			continue;
		PlaylistRaw_t r;
		r.name = playlist.key;
		if (const KvNode_t* const pInherit = Kv_Find(playlist, "inherit"))
			r.inherit = pInherit->value;
		if (const KvNode_t* const pMode = Kv_FindVar(playlist, "r5f_mode"))
			r.bMode = pMode->value == "1";
		if (const KvNode_t* const pPinned = Kv_FindVar(playlist, "r5f_mode_map"))
			r.pinned = pPinned->value;
		Kv_CollectMaps(playlist, r.maps, 0);
		raw.push_back(std::move(r));
	}
	for (const PlaylistRaw_t& r : raw)
	{
		if (!HostCtl_IsSafeIdent(r.name.c_str()))
			continue;
		PlaylistEntry_t entry;
		entry.name = r.name;
		const bool bLobby = !_stricmp(r.name.c_str(), "lobby");
		for (const std::string& m : HostCtl_ResolveMaps(raw, r, server))
		{
			if (!bLobby && !_stricmp(m.c_str(), "mp_lobby"))
				continue;
			if (server.empty() || HostCtl_HasMap(server, m))
				entry.maps.push_back(m);
		}
		std::sort(entry.maps.begin(), entry.maps.end(),
			[](const std::string& a, const std::string& b) { return _stricmp(a.c_str(), b.c_str()) < 0; });
		if (!entry.maps.empty())
			s_catalog.push_back(std::move(entry));
	}
	S30Log("[HOSTCTL] playlist catalog: %d playlists from %s\n", static_cast<int>(s_catalog.size()), szPath);
}

//-----------------------------------------------------------------------------
// Panel
//-----------------------------------------------------------------------------
static int s_nPlaylist = -1;
static int s_nMap = -1;
static char s_szPlaylistFilter[64] = {};
static char s_szMapFilter[64] = {};
static char s_szAutoSelected[64] = {};
static char s_szAttachPassword[128] = {};
static int s_nAttachPort = kDefaultPort;
static char s_szPanelMessage[160] = {};
static ImVec4 s_panelMessageColor;

static void HostCtl_Report(bool bOk, const char* pszOk, const char* pszFail)
{
	strncpy_s(s_szPanelMessage, bOk ? pszOk : pszFail, _TRUNCATE);
	s_panelMessageColor = bOk ? ImVec4(0.35f, 0.85f, 0.40f, 1.0f) : ImVec4(1.0f, 0.40f, 0.40f, 1.0f);
}

void S30HostCtl_DrawPanel(void)
{
	if (!s_bCatalogLoaded)
		HostCtl_LoadCatalog();

	char szMap[64], szMode[64], szPlaylist[64];
	S30Bridge_AcceptedLevel(szMap, sizeof(szMap), szMode, sizeof(szMode));
	S30Bridge_AcceptedPlaylist(szPlaylist, sizeof(szPlaylist));
	if (szPlaylist[0] && _stricmp(szPlaylist, s_szAutoSelected))
	{
		strcpy_s(s_szAutoSelected, szPlaylist);
		for (int i = 0; i < static_cast<int>(s_catalog.size()); ++i)
		{
			if (_stricmp(s_catalog[i].name.c_str(), szPlaylist))
				continue;
			s_nPlaylist = i;
			s_nMap = -1;
			for (int j = 0; j < static_cast<int>(s_catalog[i].maps.size()); ++j)
				if (!_stricmp(s_catalog[i].maps[j].c_str(), szMap))
					s_nMap = j;
		}
	}
	if (szMap[0])
		ImGui::Text("Now: %s  /  %s", szMap, szPlaylist[0] ? szPlaylist : (szMode[0] ? szMode : "unknown"));
	else
		ImGui::TextDisabled("Not connected.");
	ImGui::SameLine();
	const int nState = S30HostCtl_State();
	switch (nState)
	{
	case S30_HOSTCTL_READY:
		ImGui::TextColored(ImVec4(0.35f, 0.85f, 0.40f, 1.0f), "  host console ready (port %d)", S30HostCtl_Port());
		break;
	case S30_HOSTCTL_CONNECTING:
		ImGui::TextColored(ImVec4(0.95f, 0.75f, 0.20f, 1.0f), "  host console connecting (port %d)...", S30HostCtl_Port());
		break;
	case S30_HOSTCTL_REFUSED:
		ImGui::TextColored(ImVec4(1.0f, 0.40f, 0.40f, 1.0f), "  host console refused");
		break;
	default:
		ImGui::TextDisabled("  host console offline");
		break;
	}
	AcquireSRWLockShared(&s_lock);
	char szHostMessage[256];
	strcpy_s(szHostMessage, s_szHostMessage);
	ReleaseSRWLockShared(&s_lock);
	if (szHostMessage[0])
		ImGui::TextColored(ImVec4(1.0f, 0.40f, 0.40f, 1.0f), "%s", szHostMessage);
	if (s_szPanelMessage[0])
		ImGui::TextColored(s_panelMessageColor, "%s", s_szPanelMessage);

	if (!S30HostCtl_IsLauncherSession() && nState != S30_HOSTCTL_READY)
	{
		ImGui::SetNextItemWidth(90.0f);
		ImGui::InputInt("Port", &s_nAttachPort, 0, 0);
		ImGui::SameLine();
		ImGui::SetNextItemWidth(200.0f);
		ImGui::InputTextWithHint("##rconpw", "dedi rcon_password", s_szAttachPassword, sizeof(s_szAttachPassword), ImGuiInputTextFlags_Password);
		ImGui::SameLine();
		if (ImGui::Button("Attach"))
		{
			S30HostCtl_Attach(s_nAttachPort, s_szAttachPassword);
			SecureZeroMemory(s_szAttachPassword, sizeof(s_szAttachPassword));
		}
		if (ImGui::IsItemHovered())
			ImGui::SetTooltip("Attach to a dedicated server running on this PC.");
	}
	ImGui::Separator();

	const float flButtons = ImGui::GetFrameHeightWithSpacing() + 4.0f;
	const float flListHeight = ImGui::GetContentRegionAvail().y - flButtons;
	const float flColumn = (ImGui::GetContentRegionAvail().x - ImGui::GetStyle().ItemSpacing.x) * 0.5f;
	if (s_nPlaylist >= static_cast<int>(s_catalog.size()))
		s_nPlaylist = -1;

	ImGui::BeginChild("##playlists", ImVec2(flColumn, flListHeight), ImGuiChildFlags_Borders);
	ImGui::TextUnformatted("Playlist");
	ImGui::SetNextItemWidth(-1.0f);
	ImGui::InputTextWithHint("##ml_plfilter", "Filter...", s_szPlaylistFilter, sizeof(s_szPlaylistFilter));
	if (ImGui::BeginListBox("##pllist", ImVec2(-1.0f, -1.0f)))
	{
		for (int i = 0; i < static_cast<int>(s_catalog.size()); ++i)
		{
			if (s_szPlaylistFilter[0] && !strstr(s_catalog[i].name.c_str(), s_szPlaylistFilter))
				continue;
			if (ImGui::Selectable(s_catalog[i].name.c_str(), s_nPlaylist == i))
			{
				s_nPlaylist = i;
				s_nMap = -1;
			}
		}
		ImGui::EndListBox();
	}
	ImGui::EndChild();
	ImGui::SameLine();

	ImGui::BeginChild("##maps", ImVec2(0.0f, flListHeight), ImGuiChildFlags_Borders);
	ImGui::TextUnformatted("Map");
	ImGui::SetNextItemWidth(-1.0f);
	ImGui::InputTextWithHint("##ml_mapfilter", "Filter...", s_szMapFilter, sizeof(s_szMapFilter));
	if (ImGui::BeginListBox("##maplist", ImVec2(-1.0f, -1.0f)))
	{
		if (s_nPlaylist >= 0)
		{
			const std::vector<std::string>& maps = s_catalog[s_nPlaylist].maps;
			for (int i = 0; i < static_cast<int>(maps.size()); ++i)
			{
				if (s_szMapFilter[0] && !strstr(maps[i].c_str(), s_szMapFilter))
					continue;
				if (ImGui::Selectable(maps[i].c_str(), s_nMap == i))
					s_nMap = i;
			}
		}
		ImGui::EndListBox();
	}
	ImGui::EndChild();

	const bool bReady = nState == S30_HOSTCTL_READY;
	const float flButton = (ImGui::GetContentRegionAvail().x - ImGui::GetStyle().ItemSpacing.x * 2.0f) / 3.0f;
	ImGui::BeginDisabled(!bReady);
	const bool bHaveChoice = s_nPlaylist >= 0 && s_nMap >= 0 && s_nMap < static_cast<int>(s_catalog[s_nPlaylist].maps.size());
	ImGui::BeginDisabled(!bHaveChoice);
	if (ImGui::Button("Change level", ImVec2(flButton, 0.0f)))
	{
		const std::string& mode = s_catalog[s_nPlaylist].name;
		const std::string& map = s_catalog[s_nPlaylist].maps[s_nMap];
		if (!HostCtl_IsSafeIdent(mode.c_str()) || !HostCtl_IsSafeIdent(map.c_str()))
			HostCtl_Report(false, "", "Map and playlist must be [a-z0-9_] (3-63).");
		else
		{
			std::string why;
			if (S30LocalLobby_SwitchLevel(mode.c_str(), map.c_str(), why))
				HostCtl_Report(why.empty(), "Changing level; rejoining when the server is ready.", why.c_str());
			else
			{
				char szCommand[160];
				snprintf(szCommand, sizeof(szCommand), "bridge_setmode %s %s", mode.c_str(), map.c_str());
				HostCtl_Report(S30HostCtl_Exec(szCommand), "Change level sent to host.", "Failed to queue change level.");
			}
		}
	}
	ImGui::EndDisabled();
	ImGui::SameLine();
	if (ImGui::Button("Reload", ImVec2(flButton, 0.0f)))
		HostCtl_Report(S30HostCtl_Exec("reload"), "Reload sent to host.", "Failed to queue reload.");
	ImGui::SameLine();
	if (ImGui::Button("Reparse weapons", ImVec2(flButton, 0.0f)))
		HostCtl_Report(S30HostCtl_Exec("weapon_reparse"), "Weapon reparse sent to host.", "Failed to queue weapon reparse.");
	ImGui::EndDisabled();
	if (!bReady && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
		ImGui::SetTooltip("Requires the host console of a server on this PC.");
}
