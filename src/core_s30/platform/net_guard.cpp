//=============================================================================//
//
// Purpose: default-deny network guard for the S30 client.
//
// The S30 client tries to reach Respawn (stryder stats, fastpatch rules) and EA
// (telemetry, EOS) during boot. Every connect, send and name lookup is refused
// and logged with its caller unless it is loopback or the SDK opened it: the
// EA sign-in host (online), the master server, and the server the player joins.
// Addresses are allowed when an allowed name resolved to them. WinHTTP is
// gated by name at WinHttpConnect, its only way to open a connection, so its
// own sockets pass (opened by winhttp.dll or its transport, webio.dll).
//
//=============================================================================//
#include <winsock2.h>
#include <ws2tcpip.h>
#include <mswsock.h>
#include <windows.h>
#include <winhttp.h>
#include <wininet.h>
#include <intrin.h>
#include <cstdio>
#include "thirdparty/detours/include/detours.h"
#include "s30_log.h"
#include "net_guard.h"
#include "bridge_signon.h"
#include "identity.h"

#pragma intrinsic(_ReturnAddress)

static volatile LONG s_nBlocked = 0;

//-----------------------------------------------------------------------------
// Policy
//-----------------------------------------------------------------------------
static bool NetGuard_IsLoopback(const sockaddr* pAddr)
{
	if (!pAddr)
		return true; // connected socket: its connect() was already checked
	if (pAddr->sa_family == AF_INET)
	{
		const sockaddr_in* p4 = reinterpret_cast<const sockaddr_in*>(pAddr);
		return (ntohl(p4->sin_addr.s_addr) >> 24) == 127;
	}
	if (pAddr->sa_family == AF_INET6)
	{
		const sockaddr_in6* p6 = reinterpret_cast<const sockaddr_in6*>(pAddr);
		if (IN6_IS_ADDR_LOOPBACK(&p6->sin6_addr))
			return true;
		if (IN6_IS_ADDR_V4MAPPED(&p6->sin6_addr))
			return p6->sin6_addr.u.Byte[12] == 127;
		return false;
	}
	return false;
}

static bool NetGuard_IsLocalName(const char* pszName)
{
	if (!pszName || !_stricmp(pszName, "localhost") || !strcmp(pszName, "::1"))
		return true;
	// Loopback by strict IPv4 literal only: a "127." prefix is also a legal host
	// name (127.example.net resolves wherever its owner says).
	in_addr addr = {};
	if (inet_pton(AF_INET, pszName, &addr) != 1)
		return false;
	return (ntohl(addr.s_addr) >> 24) == 127;
}

//-----------------------------------------------------------------------------
// Allow lists. Fixed tables, no allocation; a full table refuses new entries.
//-----------------------------------------------------------------------------
static const int kMaxAllowedHosts = 32;
static const int kMaxAllowedAddrs = 256;
static SRWLOCK s_allowLock = SRWLOCK_INIT;
static char s_szAllowedHosts[kMaxAllowedHosts][128] = {};
static int s_nAllowedHosts = 0;
static uint8_t s_allowedAddrs[kMaxAllowedAddrs][16] = {}; // IPv6, IPv4 as v4-mapped
static int s_nAllowedAddrs = 0;
static int s_nNextAddrSlot = 0;
struct NetGuardModuleRange_t
{
	uintptr_t nBase;
	uintptr_t nEnd;
};
static NetGuardModuleRange_t s_winHttpRanges[2] = {};

static void NetGuard_RecordRange(const HMODULE hModule, NetGuardModuleRange_t& range)
{
	if (!hModule)
		return;
	const auto* pDos = reinterpret_cast<const IMAGE_DOS_HEADER*>(hModule);
	const auto* pNt = reinterpret_cast<const IMAGE_NT_HEADERS*>(reinterpret_cast<const uint8_t*>(hModule) + pDos->e_lfanew);
	range.nBase = reinterpret_cast<uintptr_t>(hModule);
	range.nEnd = range.nBase + pNt->OptionalHeader.SizeOfImage;
}

// Online sign-in: the Origin poll trades the platform auth code for the EA
// access token here.
static const char* const s_ppszOnlineHosts[] = { "accounts.ea.com" };

static bool NetGuard_AddrKey(const sockaddr* pAddr, uint8_t (&key)[16])
{
	memset(key, 0, sizeof(key));
	if (pAddr->sa_family == AF_INET)
	{
		key[10] = key[11] = 0xFF;
		memcpy(&key[12], &reinterpret_cast<const sockaddr_in*>(pAddr)->sin_addr, 4);
		return true;
	}
	if (pAddr->sa_family == AF_INET6)
	{
		memcpy(key, &reinterpret_cast<const sockaddr_in6*>(pAddr)->sin6_addr, 16);
		return true;
	}
	return false;
}

static bool NetGuard_IsAllowedName(const char* pszName)
{
	if (NetGuard_IsLocalName(pszName))
		return true;
	if (!S30Platform_IsOffline())
	{
		for (const char* pszHost : s_ppszOnlineHosts)
			if (!_stricmp(pszName, pszHost))
				return true;
	}
	AcquireSRWLockShared(&s_allowLock);
	bool bAllowed = false;
	for (int i = 0; i < s_nAllowedHosts && !bAllowed; ++i)
		bAllowed = !_stricmp(s_szAllowedHosts[i], pszName);
	ReleaseSRWLockShared(&s_allowLock);
	return bAllowed;
}

static bool NetGuard_IsAllowedAddr(const sockaddr* pAddr)
{
	if (NetGuard_IsLoopback(pAddr))
		return true;
	uint8_t key[16];
	if (!NetGuard_AddrKey(pAddr, key))
		return false;
	AcquireSRWLockShared(&s_allowLock);
	bool bAllowed = false;
	for (int i = 0; i < s_nAllowedAddrs && !bAllowed; ++i)
		bAllowed = !memcmp(s_allowedAddrs[i], key, sizeof(key));
	ReleaseSRWLockShared(&s_allowLock);
	return bAllowed;
}

static void NetGuard_RecordAddr(const sockaddr* pAddr)
{
	uint8_t key[16];
	if (!pAddr || !NetGuard_AddrKey(pAddr, key) || NetGuard_IsLoopback(pAddr))
		return;
	AcquireSRWLockExclusive(&s_allowLock);
	bool bKnown = false;
	for (int i = 0; i < s_nAllowedAddrs && !bKnown; ++i)
		bKnown = !memcmp(s_allowedAddrs[i], key, sizeof(key));
	if (!bKnown)
	{
		// A full table recycles the oldest entry: names are re-resolved before use.
		memcpy(s_allowedAddrs[s_nNextAddrSlot], key, sizeof(key));
		s_nNextAddrSlot = (s_nNextAddrSlot + 1) % kMaxAllowedAddrs;
		if (s_nAllowedAddrs < kMaxAllowedAddrs)
			++s_nAllowedAddrs;
	}
	ReleaseSRWLockExclusive(&s_allowLock);
}

void S30NetGuard_AllowHost(const char* pszHost)
{
	if (!pszHost || !pszHost[0] || NetGuard_IsLocalName(pszHost) || strlen(pszHost) >= sizeof(s_szAllowedHosts[0]))
		return;
	sockaddr_in addr4 = {};
	addr4.sin_family = AF_INET;
	if (inet_pton(AF_INET, pszHost, &addr4.sin_addr) == 1)
	{
		NetGuard_RecordAddr(reinterpret_cast<const sockaddr*>(&addr4));
		return;
	}
	AcquireSRWLockExclusive(&s_allowLock);
	bool bKnown = false;
	for (int i = 0; i < s_nAllowedHosts && !bKnown; ++i)
		bKnown = !_stricmp(s_szAllowedHosts[i], pszHost);
	if (!bKnown && s_nAllowedHosts < kMaxAllowedHosts)
		strcpy_s(s_szAllowedHosts[s_nAllowedHosts++], pszHost);
	ReleaseSRWLockExclusive(&s_allowLock);
	if (!bKnown)
		S30Log("[NET-GUARD] allowed host %s\n", pszHost);
}

// The allow list is process wide, so a mod or a server address naming one of the game's
// own service hosts would reopen it for the game as well.
void S30NetGuard_AllowModHost(const char* pszHost)
{
	static const char* const s_ppszServiceDomains[] = { "ea.com", "respawn.com", "origin.com", "epicgames.com", "epicgames.dev" };
	if (!pszHost)
		return;
	const size_t nHost = strlen(pszHost);
	for (const char* const pszDomain : s_ppszServiceDomains)
	{
		const size_t nDomain = strlen(pszDomain);
		if (nHost < nDomain || _stricmp(pszHost + nHost - nDomain, pszDomain) != 0)
			continue;
		if (nHost == nDomain || pszHost[nHost - nDomain - 1] == '.')
		{
			S30Log("[NET-GUARD] game service host %s stays blocked\n", pszHost);
			return;
		}
	}
	S30NetGuard_AllowHost(pszHost);
}

void S30NetGuard_AllowAddress(const sockaddr* pAddr)
{
	NetGuard_RecordAddr(pAddr);
}

static void NetGuard_RecordResultsA(const ADDRINFOA* pResult)
{
	for (const ADDRINFOA* p = pResult; p; p = p->ai_next)
		NetGuard_RecordAddr(p->ai_addr);
}

static void NetGuard_RecordResultsW(const ADDRINFOW* pResult)
{
	for (const ADDRINFOW* p = pResult; p; p = p->ai_next)
		NetGuard_RecordAddr(p->ai_addr);
}

static bool NetGuard_IsWinHttpCaller(const void* pCaller)
{
	const uintptr_t n = reinterpret_cast<uintptr_t>(pCaller);
	for (const NetGuardModuleRange_t& range : s_winHttpRanges)
	{
		if (range.nBase && n >= range.nBase && n < range.nEnd)
			return true;
	}
	return false;
}

static void NetGuard_FormatAddr(const sockaddr* pAddr, char* pszOut, size_t nOut)
{
	pszOut[0] = '\0';
	if (!pAddr)
		return;
	char szHost[INET6_ADDRSTRLEN] = {};
	USHORT nPort = 0;
	if (pAddr->sa_family == AF_INET)
	{
		const sockaddr_in* p4 = reinterpret_cast<const sockaddr_in*>(pAddr);
		inet_ntop(AF_INET, &p4->sin_addr, szHost, sizeof(szHost));
		nPort = ntohs(p4->sin_port);
	}
	else if (pAddr->sa_family == AF_INET6)
	{
		const sockaddr_in6* p6 = reinterpret_cast<const sockaddr_in6*>(pAddr);
		inet_ntop(AF_INET6, &p6->sin6_addr, szHost, sizeof(szHost));
		nPort = ntohs(p6->sin6_port);
	}
	else
	{
		snprintf(pszOut, nOut, "family=%d", pAddr->sa_family);
		return;
	}
	snprintf(pszOut, nOut, "%s:%u", szHost, nPort);
}

// Rate limit: the first few hits of a key are logged, then every 500th. Fixed
// table, no allocation; a hash collision merges counts. The key is the call
// plus the destination host for lookups and connects, but the caller module
// for datagram sends: Steam's relay pings spray dozens of hosts.
static volatile LONG s_nHitsByKey[512] = {};

static void NetGuard_Block(const char* pszWhat, const char* pszTarget, const void* pCaller)
{
	InterlockedIncrement(&s_nBlocked);
	char szCaller[MAX_PATH];
	S30Log_FormatAddress(pCaller, szCaller, sizeof(szCaller));
	const bool bDatagram = !strcmp(pszWhat, "sendto") || !strcmp(pszWhat, "WSASendTo");

	unsigned int nHash = 2166136261u;
	for (const char* p = pszWhat; *p; ++p)
		nHash = (nHash ^ static_cast<unsigned char>(*p)) * 16777619u;
	// Datagrams: module name only (stop at '+'); otherwise host without the port.
	const char* pszKey = bDatagram ? szCaller : (pszTarget ? pszTarget : "");
	const char cStop = bDatagram ? '+' : ':';
	for (const char* p = pszKey; *p && *p != cStop; ++p)
		nHash = (nHash ^ static_cast<unsigned char>(*p)) * 16777619u;
	const LONG nHits = InterlockedIncrement(&s_nHitsByKey[nHash % 512]);
	if (nHits > 3 && nHits % 500 != 0)
		return;

	S30Log("[NET-GUARD] BLOCKED %s %s (caller %s)%s\n", pszWhat, pszTarget ? pszTarget : "(null)", szCaller,
		nHits == 3 ? (bDatagram ? " -- further sends from this module are counted, not logged"
			: " -- further hits of this destination are counted, not logged") : "");
}

static void NetGuard_Narrow(PCWSTR pwszIn, char* pszOut, int nOut)
{
	pszOut[0] = '\0';
	if (pwszIn)
		WideCharToMultiByte(CP_UTF8, 0, pwszIn, -1, pszOut, nOut - 1, NULL, NULL);
}

//-----------------------------------------------------------------------------
// Hooks
//-----------------------------------------------------------------------------
static decltype(&connect) v_connect = connect;
static decltype(&WSAConnect) v_WSAConnect = WSAConnect;
static decltype(&sendto) v_sendto = sendto;
static decltype(&WSASendTo) v_WSASendTo = WSASendTo;
static decltype(&getaddrinfo) v_getaddrinfo = getaddrinfo;
static decltype(&GetAddrInfoW) v_GetAddrInfoW = GetAddrInfoW;
static decltype(&GetAddrInfoExW) v_GetAddrInfoExW = GetAddrInfoExW;
static decltype(&gethostbyname) v_gethostbyname = gethostbyname;
static decltype(&WSAIoctl) v_WSAIoctl = WSAIoctl;
static LPFN_CONNECTEX v_ConnectEx = nullptr;

typedef HINTERNET(WINAPI* WinHttpConnect_t)(HINTERNET, LPCWSTR, INTERNET_PORT, DWORD);
typedef HINTERNET(WINAPI* InternetConnectW_t)(HINTERNET, LPCWSTR, INTERNET_PORT, LPCWSTR, LPCWSTR, DWORD, DWORD, DWORD_PTR);
typedef HINTERNET(WINAPI* InternetConnectA_t)(HINTERNET, LPCSTR, INTERNET_PORT, LPCSTR, LPCSTR, DWORD, DWORD, DWORD_PTR);
static WinHttpConnect_t v_WinHttpConnect = nullptr;
static InternetConnectW_t v_InternetConnectW = nullptr;
static InternetConnectA_t v_InternetConnectA = nullptr;

static int WSAAPI h_connect(SOCKET s, const sockaddr* pName, int nNameLen)
{
	if (!NetGuard_IsAllowedAddr(pName) && !NetGuard_IsWinHttpCaller(_ReturnAddress()))
	{
		char sz[96];
		NetGuard_FormatAddr(pName, sz, sizeof(sz));
		NetGuard_Block("connect", sz, _ReturnAddress());
		WSASetLastError(WSAENETUNREACH);
		return SOCKET_ERROR;
	}
	return v_connect(s, pName, nNameLen);
}

static int WSAAPI h_WSAConnect(SOCKET s, const sockaddr* pName, int nNameLen, LPWSABUF a, LPWSABUF b, LPQOS c, LPQOS d)
{
	if (!NetGuard_IsAllowedAddr(pName) && !NetGuard_IsWinHttpCaller(_ReturnAddress()))
	{
		char sz[96];
		NetGuard_FormatAddr(pName, sz, sizeof(sz));
		NetGuard_Block("WSAConnect", sz, _ReturnAddress());
		WSASetLastError(WSAENETUNREACH);
		return SOCKET_ERROR;
	}
	return v_WSAConnect(s, pName, nNameLen, a, b, c, d);
}

static BOOL PASCAL h_ConnectEx(SOCKET s, const sockaddr* pName, int nNameLen, PVOID pSend, DWORD nSend, LPDWORD pSent, LPOVERLAPPED pOv)
{
	if (!NetGuard_IsAllowedAddr(pName) && !NetGuard_IsWinHttpCaller(_ReturnAddress()))
	{
		char sz[96];
		NetGuard_FormatAddr(pName, sz, sizeof(sz));
		NetGuard_Block("ConnectEx", sz, _ReturnAddress());
		WSASetLastError(WSAENETUNREACH);
		return FALSE;
	}
	return v_ConnectEx(s, pName, nNameLen, pSend, nSend, pSent, pOv);
}

// ConnectEx is reached through a pointer handed out by WSAIoctl; hand out ours.
static int WSAAPI h_WSAIoctl(SOCKET s, DWORD nCode, LPVOID pIn, DWORD nIn, LPVOID pOut, DWORD nOut, LPDWORD pRet,
	LPWSAOVERLAPPED pOv, LPWSAOVERLAPPED_COMPLETION_ROUTINE pfnCompletion)
{
	const int nResult = v_WSAIoctl(s, nCode, pIn, nIn, pOut, nOut, pRet, pOv, pfnCompletion);
	static const GUID s_connectExGuid = WSAID_CONNECTEX;
	if (nResult == 0 && nCode == SIO_GET_EXTENSION_FUNCTION_POINTER && pIn && nIn >= sizeof(GUID)
		&& pOut && nOut >= sizeof(void*) && !memcmp(pIn, &s_connectExGuid, sizeof(GUID)))
	{
		v_ConnectEx = *reinterpret_cast<LPFN_CONNECTEX*>(pOut);
		*reinterpret_cast<LPFN_CONNECTEX*>(pOut) = &h_ConnectEx;
	}
	return nResult;
}

//-----------------------------------------------------------------------------
// -s30_nettrace: loopback datagrams in both directions, size + first bytes in
// hex, capped so a session cannot flood the log. Protocol work starts here.
//-----------------------------------------------------------------------------
static bool s_bTrace = false;
static volatile LONG s_nTraced = 0;
static const LONG s_nMaxTraced = 400;

static void NetGuard_TracePacket(const char* pszDir, const sockaddr* pAddr, const char* pBuf, int nLen)
{
	if (!s_bTrace || nLen <= 0 || InterlockedIncrement(&s_nTraced) > s_nMaxTraced)
		return;
	char szAddr[96];
	NetGuard_FormatAddr(pAddr, szAddr, sizeof(szAddr));
	char szHex[48 * 3 + 1];
	const int nShow = nLen < 48 ? nLen : 48;
	for (int i = 0; i < nShow; ++i)
		snprintf(szHex + i * 3, 4, "%02X ", static_cast<unsigned char>(pBuf[i]));
	szHex[nShow * 3] = '\0';
	S30LogFile("[NET-TRACE] %s %s len=%d %s\n", pszDir, szAddr, nLen, szHex);
}

static decltype(&recvfrom) v_recvfrom = recvfrom;
static decltype(&WSARecvFrom) v_WSARecvFrom = WSARecvFrom;

static int WSAAPI h_recvfrom(SOCKET s, char* pBuf, int nLen, int nFlags, sockaddr* pFrom, int* pnFromLen)
{
	const int nInjected = S30Signon_InjectRecv(s, pBuf, nLen, pFrom, pnFromLen);
	if (nInjected > 0)
	{
		NetGuard_TracePacket("recv(bridge)", pFrom, pBuf, nInjected);
		return nInjected;
	}
	const int nResult = v_recvfrom(s, pBuf, nLen, nFlags, pFrom, pnFromLen);
	if (nResult > 0)
		NetGuard_TracePacket("recv", pFrom, pBuf, nResult);
	return nResult;
}

static int WSAAPI h_WSARecvFrom(SOCKET s, LPWSABUF pBufs, DWORD nBufs, LPDWORD pRecvd, LPDWORD pFlags, sockaddr* pFrom, LPINT pnFromLen,
	LPWSAOVERLAPPED pOv, LPWSAOVERLAPPED_COMPLETION_ROUTINE pfnCompletion)
{
	const int nResult = v_WSARecvFrom(s, pBufs, nBufs, pRecvd, pFlags, pFrom, pnFromLen, pOv, pfnCompletion);
	// Overlapped receives complete later; only synchronous results are traced.
	if (nResult == 0 && !pOv && pRecvd && nBufs)
		NetGuard_TracePacket("recv", pFrom, pBufs[0].buf, static_cast<int>(*pRecvd));
	return nResult;
}

static int WSAAPI h_sendto(SOCKET s, const char* pBuf, int nLen, int nFlags, const sockaddr* pTo, int nToLen)
{
	if (S30Signon_FilterSendTo(s, pBuf, nLen, pTo, nToLen))
		return nLen; // engine datagram to the dedi: the bridge speaks S3 for it
	if (!NetGuard_IsAllowedAddr(pTo))
	{
		char sz[96];
		NetGuard_FormatAddr(pTo, sz, sizeof(sz));
		NetGuard_Block("sendto", sz, _ReturnAddress());
		return nLen; // reported as sent: a refused datagram makes some callers spin
	}
	NetGuard_TracePacket("send", pTo, pBuf, nLen);
	return v_sendto(s, pBuf, nLen, nFlags, pTo, nToLen);
}

static int WSAAPI h_WSASendTo(SOCKET s, LPWSABUF pBufs, DWORD nBufs, LPDWORD pSent, DWORD nFlags, const sockaddr* pTo, int nToLen,
	LPWSAOVERLAPPED pOv, LPWSAOVERLAPPED_COMPLETION_ROUTINE pfnCompletion)
{
	if (!NetGuard_IsAllowedAddr(pTo) && !NetGuard_IsWinHttpCaller(_ReturnAddress()))
	{
		char sz[96];
		NetGuard_FormatAddr(pTo, sz, sizeof(sz));
		NetGuard_Block("WSASendTo", sz, _ReturnAddress());
		WSASetLastError(WSAENETUNREACH);
		return SOCKET_ERROR;
	}
	if (nBufs)
		NetGuard_TracePacket("send", pTo, pBufs[0].buf, static_cast<int>(pBufs[0].len));
	return v_WSASendTo(s, pBufs, nBufs, pSent, nFlags, pTo, nToLen, pOv, pfnCompletion);
}

static int WSAAPI h_getaddrinfo(PCSTR pszNode, PCSTR pszService, const ADDRINFOA* pHints, PADDRINFOA* ppResult)
{
	if (!NetGuard_IsAllowedName(pszNode))
	{
		NetGuard_Block("getaddrinfo", pszNode, _ReturnAddress());
		return EAI_NONAME;
	}
	const int nResult = v_getaddrinfo(pszNode, pszService, pHints, ppResult);
	if (nResult == 0 && ppResult)
		NetGuard_RecordResultsA(*ppResult);
	return nResult;
}

static int WSAAPI h_GetAddrInfoW(PCWSTR pwszNode, PCWSTR pwszService, const ADDRINFOW* pHints, PADDRINFOW* ppResult)
{
	char sz[256];
	NetGuard_Narrow(pwszNode, sz, sizeof(sz));
	if (!NetGuard_IsAllowedName(pwszNode ? sz : nullptr))
	{
		NetGuard_Block("GetAddrInfoW", sz, _ReturnAddress());
		return EAI_NONAME;
	}
	const int nResult = v_GetAddrInfoW(pwszNode, pwszService, pHints, ppResult);
	if (nResult == 0 && ppResult)
		NetGuard_RecordResultsW(*ppResult);
	return nResult;
}

static INT WSAAPI h_GetAddrInfoExW(PCWSTR pwszNode, PCWSTR pwszService, DWORD nNameSpace, LPGUID pNspId, const ADDRINFOEXW* pHints,
	PADDRINFOEXW* ppResult, timeval* pTimeout, LPOVERLAPPED pOv, LPLOOKUPSERVICE_COMPLETION_ROUTINE pfnCompletion, LPHANDLE pHandle)
{
	char sz[256];
	NetGuard_Narrow(pwszNode, sz, sizeof(sz));
	if (!NetGuard_IsAllowedName(pwszNode ? sz : nullptr))
	{
		NetGuard_Block("GetAddrInfoExW", sz, _ReturnAddress());
		return EAI_NONAME;
	}
	// An overlapped lookup completes later; its addresses are not recorded.
	const INT nResult = v_GetAddrInfoExW(pwszNode, pwszService, nNameSpace, pNspId, pHints, ppResult, pTimeout, pOv, pfnCompletion, pHandle);
	if (nResult == 0 && !pOv && ppResult)
	{
		for (const ADDRINFOEXW* p = *ppResult; p; p = p->ai_next)
			NetGuard_RecordAddr(p->ai_addr);
	}
	return nResult;
}

static hostent* WSAAPI h_gethostbyname(const char* pszName)
{
	if (!NetGuard_IsAllowedName(pszName))
	{
		NetGuard_Block("gethostbyname", pszName, _ReturnAddress());
		WSASetLastError(WSAHOST_NOT_FOUND);
		return nullptr;
	}
	hostent* const pResult = v_gethostbyname(pszName);
	if (pResult && pResult->h_addrtype == AF_INET && pResult->h_length == 4)
	{
		for (char** pp = pResult->h_addr_list; pp && *pp; ++pp)
		{
			sockaddr_in addr4 = {};
			addr4.sin_family = AF_INET;
			memcpy(&addr4.sin_addr, *pp, 4);
			NetGuard_RecordAddr(reinterpret_cast<const sockaddr*>(&addr4));
		}
	}
	return pResult;
}

static HINTERNET WINAPI h_WinHttpConnect(HINTERNET hSession, LPCWSTR pwszServer, INTERNET_PORT nPort, DWORD nReserved)
{
	char sz[256];
	NetGuard_Narrow(pwszServer, sz, sizeof(sz));
	if (!NetGuard_IsAllowedName(sz))
	{
		NetGuard_Block("WinHttpConnect", sz, _ReturnAddress());
		SetLastError(ERROR_WINHTTP_NAME_NOT_RESOLVED);
		return NULL;
	}
	return v_WinHttpConnect(hSession, pwszServer, nPort, nReserved);
}

static HINTERNET WINAPI h_InternetConnectW(HINTERNET hInternet, LPCWSTR pwszServer, INTERNET_PORT nPort, LPCWSTR pwszUser,
	LPCWSTR pwszPassword, DWORD nService, DWORD nFlags, DWORD_PTR nContext)
{
	char sz[256];
	NetGuard_Narrow(pwszServer, sz, sizeof(sz));
	if (!NetGuard_IsAllowedName(sz))
	{
		NetGuard_Block("InternetConnectW", sz, _ReturnAddress());
		SetLastError(ERROR_INTERNET_NAME_NOT_RESOLVED);
		return NULL;
	}
	return v_InternetConnectW(hInternet, pwszServer, nPort, pwszUser, pwszPassword, nService, nFlags, nContext);
}

static HINTERNET WINAPI h_InternetConnectA(HINTERNET hInternet, LPCSTR pszServer, INTERNET_PORT nPort, LPCSTR pszUser,
	LPCSTR pszPassword, DWORD nService, DWORD nFlags, DWORD_PTR nContext)
{
	if (!NetGuard_IsAllowedName(pszServer))
	{
		NetGuard_Block("InternetConnectA", pszServer, _ReturnAddress());
		SetLastError(ERROR_INTERNET_NAME_NOT_RESOLVED);
		return NULL;
	}
	return v_InternetConnectA(hInternet, pszServer, nPort, pszUser, pszPassword, nService, nFlags, nContext);
}

//-----------------------------------------------------------------------------
bool S30NetGuard_Install(void)
{
	const HMODULE hWinHttp = LoadLibraryW(L"winhttp.dll");
	const HMODULE hWinInet = LoadLibraryW(L"wininet.dll");
	if (hWinHttp)
	{
		v_WinHttpConnect = reinterpret_cast<WinHttpConnect_t>(GetProcAddress(hWinHttp, "WinHttpConnect"));
		NetGuard_RecordRange(hWinHttp, s_winHttpRanges[0]);
		NetGuard_RecordRange(LoadLibraryW(L"webio.dll"), s_winHttpRanges[1]);
	}
	if (hWinInet)
	{
		v_InternetConnectW = reinterpret_cast<InternetConnectW_t>(GetProcAddress(hWinInet, "InternetConnectW"));
		v_InternetConnectA = reinterpret_cast<InternetConnectA_t>(GetProcAddress(hWinInet, "InternetConnectA"));
	}

	DetourTransactionBegin();
	DetourUpdateThread(GetCurrentThread());
	DetourAttach(&reinterpret_cast<PVOID&>(v_connect), h_connect);
	DetourAttach(&reinterpret_cast<PVOID&>(v_WSAConnect), h_WSAConnect);
	DetourAttach(&reinterpret_cast<PVOID&>(v_sendto), h_sendto);
	DetourAttach(&reinterpret_cast<PVOID&>(v_WSASendTo), h_WSASendTo);
	DetourAttach(&reinterpret_cast<PVOID&>(v_getaddrinfo), h_getaddrinfo);
	DetourAttach(&reinterpret_cast<PVOID&>(v_GetAddrInfoW), h_GetAddrInfoW);
	DetourAttach(&reinterpret_cast<PVOID&>(v_GetAddrInfoExW), h_GetAddrInfoExW);
	DetourAttach(&reinterpret_cast<PVOID&>(v_gethostbyname), h_gethostbyname);
	DetourAttach(&reinterpret_cast<PVOID&>(v_WSAIoctl), h_WSAIoctl);
	s_bTrace = strstr(GetCommandLineA(), "-s30_nettrace") != nullptr;
	// recvfrom always: the bridge delivers dedi datagrams to the engine through it.
	DetourAttach(&reinterpret_cast<PVOID&>(v_recvfrom), h_recvfrom);
	if (s_bTrace)
		DetourAttach(&reinterpret_cast<PVOID&>(v_WSARecvFrom), h_WSARecvFrom);
	if (v_WinHttpConnect)
		DetourAttach(&reinterpret_cast<PVOID&>(v_WinHttpConnect), h_WinHttpConnect);
	if (v_InternetConnectW)
		DetourAttach(&reinterpret_cast<PVOID&>(v_InternetConnectW), h_InternetConnectW);
	if (v_InternetConnectA)
		DetourAttach(&reinterpret_cast<PVOID&>(v_InternetConnectA), h_InternetConnectA);
	const LONG nError = DetourTransactionCommit();

	S30Log("[NET-GUARD] %s (commit %ld) winhttp=%d wininet=%d, %s\n", nError == NO_ERROR ? "armed" : "FAILED", nError,
		v_WinHttpConnect != nullptr, v_InternetConnectW != nullptr,
		S30Platform_IsOffline() ? "offline: loopback only" : "online: EA sign-in, master server and joined servers");
	return nError == NO_ERROR;
}

void* S30NetGuard_GetRawFn(const char* const pszName)
{
	if (!strcmp(pszName, "connect"))        return reinterpret_cast<void*>(v_connect);
	if (!strcmp(pszName, "WSAConnect"))     return reinterpret_cast<void*>(v_WSAConnect);
	if (!strcmp(pszName, "sendto"))         return reinterpret_cast<void*>(v_sendto);
	if (!strcmp(pszName, "WSASendTo"))      return reinterpret_cast<void*>(v_WSASendTo);
	if (!strcmp(pszName, "recvfrom"))       return reinterpret_cast<void*>(v_recvfrom);
	if (!strcmp(pszName, "WSARecvFrom"))    return reinterpret_cast<void*>(v_WSARecvFrom);
	if (!strcmp(pszName, "getaddrinfo"))    return reinterpret_cast<void*>(v_getaddrinfo);
	if (!strcmp(pszName, "GetAddrInfoW"))   return reinterpret_cast<void*>(v_GetAddrInfoW);
	if (!strcmp(pszName, "GetAddrInfoExW")) return reinterpret_cast<void*>(v_GetAddrInfoExW);
	if (!strcmp(pszName, "gethostbyname"))  return reinterpret_cast<void*>(v_gethostbyname);
	if (!strcmp(pszName, "WSAIoctl"))       return reinterpret_cast<void*>(v_WSAIoctl);
	return nullptr;
}

long S30NetGuard_BlockedCount(void)
{
	return s_nBlocked;
}
