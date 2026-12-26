//=============================================================================//
//
// Purpose: S3 dedi connection handshake for the S30 client (bridge stage 1).
//
// Port of the S21 bridge handshake (engine/client/net_bridge_install.cpp
// S21Bridge_BuildS3Challenge / StartHandshake, net_bridge_process.cpp
// S21Bridge_OnS2CChallenge). The S3 dedi speaks its own connectionless
// protocol, so the bridge owns the socket:
//   C2S_CHALLENGE  ff ff ff ff 48 "connect\0" <platform user id u64>
//   S2C_CHALLENGE  ff ff ff ff 49 <challenge u32> ...
//   C2S_CONNECT    ff ff ff ff 41 <bitstream, >= 256 bytes, see below>
//   CONNACCEPT     ff ff ff ff 4A <map>\0<mode>\0
// The C2S_CONNECT field layout is the S3 dedi's and is copied as-is from the
// S21 bridge, which is proven against this dedi.
//
// After CONNACCEPT the dedi's netchannel goes to the S30 engine (bridge_signon,
// bridge_netchan).
//
//=============================================================================//
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <cstdio>
#include <cstdint>
#include <cstring>
#include <cstdarg>
#include <cstdlib>
#include <string>
#include "s30_log.h"
#include "bridge_handshake.h"
#include "bridge_bits.h"
#include "bridge_signon.h"
#include "bridge_datablock.h"
#include "bridge_netchan.h"
#include "console.h"
#include "demo_play.h"
#include "demo_record.h"
#include "concommand.h"
#include "identity.h"
#include "listen_host.h"
#include "net_guard.h"
#include "spire.h"
#include "engine/shared/connect_password_tag.h"
#include "engine/shared/client_build.h"
#include "engine/shared/cmdq_shed.h"

#define HOST_PROOF_MAPPING_FMT "Local\\R5F_HostProof_%d" // engine/shared/host_proof.h
#define HOST_PROOF_CONVAR      "cl_hostProof"
#define HOST_PROOF_HEX_LEN     64

enum class BridgeStage_t : int
{
	IDLE = 0,
	CHALLENGE_SENT,
	CONNECT_SENT,
	ACCEPTED,
};

static volatile LONG s_eStage = static_cast<LONG>(BridgeStage_t::IDLE);
static SOCKET s_hSocket = INVALID_SOCKET;
static sockaddr_in6 s_dest = {};
static HANDLE s_hPollThread = NULL;
static volatile LONG s_bStopPoll = 0;
static ULONGLONG s_nStageDeadline = 0;
static char s_szAcceptedMap[64] = {};
static char s_szAcceptedMode[64] = {};
static volatile LONG s_nNetchanPackets = 0;
static volatile LONG s_nBadFragments = 0;

// Identity, join token and password tag of the join in progress.
static uint64_t s_nPlatformUserId = S30_OFFLINE_NUCLEUS_ID;
static char s_szPersona[128] = "unnamed";
static char s_szJoinToken[2048] = {};
static char s_szJoinSig1[256] = {};
static char s_szJoinSig2[256] = {};
static unsigned char s_passwordKey[32] = {};
static bool s_bPasswordKey = false;

static SRWLOCK s_errorLock = SRWLOCK_INIT;
static char s_szLastError[256] = {};
static volatile LONG s_nJoinGeneration = 0;
static volatile LONG s_bJoinPending = 0;
static const ULONGLONG kIdentityWaitMs = 30000;

const char* S30Bridge_StateName(void)
{
	switch (static_cast<BridgeStage_t>(s_eStage))
	{
	case BridgeStage_t::CHALLENGE_SENT: return "challenge sent";
	case BridgeStage_t::CONNECT_SENT:   return "connect sent";
	case BridgeStage_t::ACCEPTED:       return "accepted";
	default:                            return "idle";
	}
}

static int Bridge_Send(const uint8_t* pData, int nLen)
{
	if (S30DemoPlay_IsActive())
	{
		static volatile LONG s_nRefused = 0;
		if (InterlockedIncrement(&s_nRefused) == 1)
			S30Log("[BRIDGE] sends are refused while a demo plays\n");
		return nLen;
	}
	return sendto(s_hSocket, reinterpret_cast<const char*>(pData), nLen, 0, reinterpret_cast<const sockaddr*>(&s_dest), sizeof(s_dest));
}

// The local dedi publishes a host proof in a named mapping; only ever sent to a
// loopback peer (same rule as the S21 bridge).
static bool Bridge_ReadHostProof(char (&szProof)[HOST_PROOF_HEX_LEN + 1])
{
	szProof[0] = '\0';
	static const uint8_t s_v4Mapped[12] = { 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xFF, 0xFF };
	const uint8_t* const pAddr = s_dest.sin6_addr.u.Byte;
	const bool bLoopback = (!memcmp(pAddr, s_v4Mapped, sizeof(s_v4Mapped)) && pAddr[12] == 127) || IN6_IS_ADDR_LOOPBACK(&s_dest.sin6_addr);
	if (!bLoopback)
		return false;

	char szName[64];
	snprintf(szName, sizeof(szName), HOST_PROOF_MAPPING_FMT, static_cast<int>(ntohs(s_dest.sin6_port)));
	const HANDLE hMap = OpenFileMappingA(FILE_MAP_READ, FALSE, szName);
	if (!hMap)
		return false;
	const char* const pView = static_cast<const char*>(MapViewOfFile(hMap, FILE_MAP_READ, 0, 0, HOST_PROOF_HEX_LEN + 1));
	if (pView)
	{
		memcpy(szProof, pView, HOST_PROOF_HEX_LEN);
		szProof[HOST_PROOF_HEX_LEN] = '\0';
		UnmapViewOfFile(pView);
	}
	CloseHandle(hMap);
	return strlen(szProof) == HOST_PROOF_HEX_LEN;
}

//-----------------------------------------------------------------------------
// C2S_CONNECT bitstream (S3 dedi layout)
//-----------------------------------------------------------------------------
struct BitWriter_t
{
	uint32_t dwords[1152 / 4];
	int nBitPos;
	bool bOverflow;

	void Bits(uint64_t nValue, int nBits)
	{
		if (bOverflow || nBits <= 0)
			return;
		if (nBitPos + nBits > static_cast<int>(sizeof(dwords) * 8))
		{
			bOverflow = true;
			return;
		}
		uint64_t v = nValue & (nBits >= 64 ? ~0ULL : ((1ULL << nBits) - 1));
		int nRemaining = nBits;
		while (nRemaining > 0)
		{
			const int nIdx = nBitPos / 32;
			const int nOff = nBitPos % 32;
			const int nTake = nRemaining < 32 - nOff ? nRemaining : 32 - nOff;
			const uint32_t nMask = nTake >= 32 ? 0xFFFFFFFFu : ((1u << nTake) - 1);
			dwords[nIdx] |= static_cast<uint32_t>(v & nMask) << nOff;
			nBitPos += nTake;
			v >>= nTake;
			nRemaining -= nTake;
		}
	}
	void U8(uint8_t v) { Bits(v, 8); }
	void U32(uint32_t v) { Bits(v, 32); }
	void U64(uint64_t v) { Bits(v & 0xFFFFFFFF, 32); Bits(v >> 32, 32); }
	void Str(const char* psz)
	{
		for (const char* p = psz ? psz : ""; *p; ++p)
			U8(static_cast<uint8_t>(*p));
		U8(0);
	}
};

static void Bridge_OnS2CChallenge(uint32_t nChallenge)
{
	S30Log("[BRIDGE] S2C_CHALLENGE received, challenge=0x%08X\n", nChallenge);

	static BitWriter_t s_bw;
	memset(&s_bw, 0, sizeof(s_bw));
	BitWriter_t& bw = s_bw;

	bw.U32(529);                          // protocol
	bw.U32(2001);                         // authChallenge
	bw.U32(nChallenge);                   // challenge echo
	bw.U32(0);                            // reservation
	bw.U8(2);                             // authProtocol (< 8)
	bw.U64(s_nPlatformUserId);            // platform user id (Nucleus)
	bw.Str(s_szPersona);                  // persona name
	// Challenge-bound HMAC tag; the dedi recomputes it from sv_password and the challenge.
	char szPasswordTag[24] = {};
	uint64_t nTag = 0;
	if (s_bPasswordKey && ConnectPw_WireU64(s_passwordKey, nChallenge, &nTag))
		snprintf(szPasswordTag, sizeof(szPasswordTag), "pw:%016llx", static_cast<unsigned long long>(nTag));
	bw.Str(szPasswordTag);
	bw.U64(0);                            // nonce1
	bw.U64(0);                            // nonce2
	bw.U32(0);                            // clientToken
	bw.U64(0xA28012AACDFB8F7EULL);        // sendtableHash: CRC64 the S3 dedi expects
	bw.U64(0);                            // signature blob (64 bits)
	static const uint8_t s_nDlcCount = 31; // must equal the dedi's entitlement slot count
	bw.U8(s_nDlcCount);
	for (int i = 0; i < s_nDlcCount; ++i)
		bw.Bits(0, 16);
	bw.Bits(0, 1); bw.Bits(0, 1); bw.Bits(0, 1); bw.Bits(0, 1); // flags
	bw.Bits(1, 1);                        // hasAuthString
	bw.Str("");                           // authString
	bw.U32(74565);                        // marker 0x12345

	char szHostProof[HOST_PROOF_HEX_LEN + 1];
	const bool bHostProof = Bridge_ReadHostProof(szHostProof);
	bw.U8(bHostProof ? 11 : 10);          // plugin/convar count; each: 6-bit name index (0 = inline), name, value
	bw.Bits(0, 6); bw.Str("nucleus_id"); bw.Str("0");
	bw.Bits(0, 6); bw.Str("nucleus_pid"); bw.Str("0");
	bw.Bits(0, 6); bw.Str("cl_onlineAuthToken"); bw.Str(s_szJoinToken);
	bw.Bits(0, 6); bw.Str("cl_onlineAuthTokenSignature1"); bw.Str(s_szJoinSig1);
	bw.Bits(0, 6); bw.Str("cl_onlineAuthTokenSignature2"); bw.Str(s_szJoinSig2);
	bw.Bits(0, 6); bw.Str(CLIENT_BUILD_CONVAR); bw.Str(CLIENT_BUILD_S30);
	// Prediction trio: the S30 client's own connect userinfo always carries these
	// as "1" (CClientState::Connect); the S3 dedi's CClient::Connect applies the
	// connect-packet userinfo block to the client KV before any NET_SetConVar, so
	// they must be here for the player's prediction fields to be enabled. Without
	// them a later lost/overwritten SetConVar leaves cl_predictweapons empty and
	// m_bPredictWeapons 0 (the server 1p sound leak).
	bw.Bits(0, 6); bw.Str("cl_predict"); bw.Str("1");
	bw.Bits(0, 6); bw.Str("cl_predictweapons"); bw.Str("1");
	bw.Bits(0, 6); bw.Str("cl_lagcompensation"); bw.Str("1");
	bw.Bits(0, 6); bw.Str(CMDQ_SHED_CONVAR); bw.Str("1");
	if (bHostProof)
	{
		bw.Bits(0, 6); bw.Str(HOST_PROOF_CONVAR); bw.Str(szHostProof);
		SecureZeroMemory(szHostProof, sizeof(szHostProof));
	}
	if (bw.bOverflow)
	{
		S30Log("[BRIDGE] C2S_CONNECT bitstream overflow -- connect abandoned\n");
		return;
	}

	int nBytes = (bw.nBitPos + 7) / 8;
	if (nBytes < 256)
		nBytes = 256; // the dedi requires at least 256 payload bytes
	static uint8_t s_packet[5 + 1152];
	memset(s_packet, 0, sizeof(s_packet));
	s_packet[0] = s_packet[1] = s_packet[2] = s_packet[3] = 0xFF;
	s_packet[4] = 0x41; // C2S_CONNECT
	memcpy(s_packet + 5, bw.dwords, nBytes);
	const int nSent = Bridge_Send(s_packet, 5 + nBytes);
	S30Log("[BRIDGE] C2S_CONNECT sent %d/%d bytes (host proof %s)\n", nSent, 5 + nBytes, bHostProof ? "yes" : "no");
	InterlockedExchange(&s_eStage, static_cast<LONG>(BridgeStage_t::CONNECT_SENT));
	s_nStageDeadline = GetTickCount64() + 15000;
}

bool S30Bridge_IsBareMapName(const char* pszName)
{
	if (!pszName || !pszName[0])
		return false;
	size_t n = 0;
	for (; pszName[n]; ++n)
	{
		const char c = pszName[n];
		if (n >= 63 || !((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_'))
			return false;
	}
	return !(n >= 5 && !_strnicmp(pszName, "root_", 5));
}

// CONNACCEPT carries the gamemode only; the playlist arrives with signon and svc_PlaylistChange.
static SRWLOCK s_playlistLock = SRWLOCK_INIT;
static char s_szAcceptedPlaylist[64] = {};

static void Bridge_OnConnAccept(const uint8_t* pBody, int nBody)
{
	s_szAcceptedMap[0] = s_szAcceptedMode[0] = '\0';
	AcquireSRWLockExclusive(&s_playlistLock);
	s_szAcceptedPlaylist[0] = '\0';
	ReleaseSRWLockExclusive(&s_playlistLock);
	int n = 0;
	while (n < nBody && n < static_cast<int>(sizeof(s_szAcceptedMap)) - 1 && pBody[n])
	{
		s_szAcceptedMap[n] = static_cast<char>(pBody[n]);
		++n;
	}
	s_szAcceptedMap[n] = '\0';
	if (!S30Bridge_IsBareMapName(s_szAcceptedMap))
	{
		S30Log("[BRIDGE] CONNACCEPT with a bad map name -- ignored\n");
		return;
	}
	int m = 0;
	for (int i = n + 1; i < nBody && m < static_cast<int>(sizeof(s_szAcceptedMode)) - 1 && pBody[i]; ++i)
		s_szAcceptedMode[m++] = static_cast<char>(pBody[i]);
	s_szAcceptedMode[m] = '\0';
	InterlockedExchange(&s_eStage, static_cast<LONG>(BridgeStage_t::ACCEPTED));
	S30Log("[BRIDGE] CONNACCEPT: map '%s' mode '%s' -- the dedi has the client as connected\n", s_szAcceptedMap, s_szAcceptedMode);
	S30Signon_OnConnAccept(s_szAcceptedMap);
	S30Netchan_OnConnAccept();
}

// The socket is unconnected, so anyone who can reach its port can send to it.
static bool Bridge_FromServer(const sockaddr_in6& from, int nFromLen)
{
	return nFromLen >= static_cast<int>(sizeof(from)) && from.sin6_family == AF_INET6 && from.sin6_port == s_dest.sin6_port
		&& !memcmp(&from.sin6_addr, &s_dest.sin6_addr, sizeof(from.sin6_addr));
}

static DWORD WINAPI Bridge_PollThread(LPVOID)
{
	static uint8_t s_buf[65536];
	while (!s_bStopPoll)
	{
		S30Netchan_Pump();
		sockaddr_in6 from = {};
		int nFromLen = sizeof(from);
		const int nRecv = recvfrom(s_hSocket, reinterpret_cast<char*>(s_buf), sizeof(s_buf), 0, reinterpret_cast<sockaddr*>(&from), &nFromLen);
		if (nRecv <= 0)
		{
			const BridgeStage_t eStage = static_cast<BridgeStage_t>(s_eStage);
			if ((eStage == BridgeStage_t::CHALLENGE_SENT || eStage == BridgeStage_t::CONNECT_SENT) && GetTickCount64() > s_nStageDeadline)
			{
				S30Log("[BRIDGE] handshake timed out in stage '%s'\n", S30Bridge_StateName());
				InterlockedExchange(&s_eStage, static_cast<LONG>(BridgeStage_t::IDLE));
			}
			Sleep(2);
			continue;
		}
		if (!Bridge_FromServer(from, nFromLen))
		{
			static volatile LONG s_nForeign = 0;
			const LONG n = InterlockedIncrement(&s_nForeign);
			if (n <= 8 || n % 1000 == 0)
				S30Log("[BRIDGE] dropped %d bytes from a source other than the server (#%ld)\n", nRecv, n);
			continue;
		}

		const bool bOob = nRecv >= 5 && *reinterpret_cast<const uint32_t*>(s_buf) == 0xFFFFFFFFu;
		if (bOob && s_buf[4] == 0x49 && nRecv >= 9 && s_eStage == static_cast<LONG>(BridgeStage_t::CHALLENGE_SENT))
		{
			uint32_t nChallenge = 0;
			memcpy(&nChallenge, s_buf + 5, sizeof(nChallenge));
			Bridge_OnS2CChallenge(nChallenge);
		}
		else if (bOob && s_buf[4] == 0x4A && s_eStage == static_cast<LONG>(BridgeStage_t::CONNECT_SENT))
		{
			Bridge_OnConnAccept(s_buf + 5, nRecv - 5);
		}
		else if (bOob && s_buf[4] == 0x4F && s_eStage == static_cast<LONG>(BridgeStage_t::ACCEPTED))
		{
			S30Demo_OnSignonFragment(s_buf, nRecv);
			if (!S30DataBlock_OnFragment(s_buf, nRecv))
			{
				const LONG n = InterlockedIncrement(&s_nBadFragments);
				if (n <= 5)
					S30Log("[BRIDGE] malformed DataBlock fragment (%d bytes, #%ld)\n", nRecv, n);
			}
			if (S30DataBlock_TakeWake())
				S30Netchan_WakeForDataBlock();
		}
		else if (bOob && s_buf[4] == 0x49)
		{
			// A second answer to an opening packet that went out more than once.
		}
		else if (bOob && s_buf[4] == 0x4A)
		{
			// CONNACCEPT repeats until the dedi sees the client's signon traffic.
		}
		else if (bOob)
		{
			char szText[96] = {};
			for (int i = 5; i < nRecv && i < 5 + 80; ++i)
				szText[i - 5] = (s_buf[i] >= 0x20 && s_buf[i] < 0x7F) ? static_cast<char>(s_buf[i]) : '.';
			S30Log("[BRIDGE] OOB 0x%02X len=%d in stage '%s': %s\n", s_buf[4], nRecv, S30Bridge_StateName(), szText);
		}
		else if (s_eStage == static_cast<LONG>(BridgeStage_t::ACCEPTED))
		{
			// Netchannel traffic from the dedi: to the engine socket, where the
			// ProcessPacket detour (bridge_netchan) parses it.
			const LONG nCount = InterlockedIncrement(&s_nNetchanPackets);
			// Split fragment: [-2][32 request][8 count][8 number][16 split size][payload];
			// the engine reassembles it (NET_ReceiveSplit 0x2A5650, split size 564..1188).
			if (nRecv >= 12 && *reinterpret_cast<const uint32_t*>(s_buf) == 0xFFFFFFFEu)
			{
				static volatile LONG s_nSplitFragments = 0;
				const LONG n = InterlockedIncrement(&s_nSplitFragments);
				if (n <= 8 || n % 500 == 0)
					S30Log("[BRIDGE] split fragment #%ld: request %d, %u/%u, split size %d, %d bytes\n", n,
						*reinterpret_cast<const int32_t*>(s_buf + 4), s_buf[9], s_buf[8],
						*reinterpret_cast<const int16_t*>(s_buf + 10), nRecv);
			}
			if (!S30Signon_QueueForEngine(s_buf, nRecv) && nCount <= 20)
				S30Log("[BRIDGE] netchan packet #%ld (%d bytes) not queued for the engine\n", nCount, nRecv);
		}
		else
		{
			// Netchannel traffic before CONNACCEPT: not routed.
			// S3 header: [32 seq][32 ack][8 flags] (S21 bridge S21Bridge_Hook_ProcessPacket).
			const LONG nCount = InterlockedIncrement(&s_nNetchanPackets);
			if ((nCount <= 20 || nCount % 500 == 0) && nRecv >= 9)
			{
				int32_t nSeq, nAck;
				memcpy(&nSeq, s_buf, 4);
				memcpy(&nAck, s_buf + 4, 4);
				S30LogFile("[BRIDGE] netchan packet #%ld len=%d seq=%d ack=%d flags=0x%02X (not yet consumed)\n",
					nCount, nRecv, nSeq, nAck, s_buf[8]);
			}
		}
	}
	return 0;
}

// The engine `connect` the bridge itself queues after the handshake: the wrapped
// engine command lets these through (S30Bridge_TakeInternalConnect).
static volatile LONG s_nInternalConnects = 0;

bool S30Bridge_TakeInternalConnect(void)
{
	LONG n = s_nInternalConnects;
	while (n > 0)
	{
		const LONG nSeen = InterlockedCompareExchange(&s_nInternalConnects, n - 1, n);
		if (nSeen == n)
			return true;
		n = nSeen;
	}
	return false;
}

// Leaving a server and the next join's engine connect. A teardown queues one line for the
// engine: `disconnect`, then the two convars put back. The next join comes from a worker thread,
// and while the engine is inside that `disconnect`, Cbuf_AddText puts new commands in front of
// the rest of the line (0x5D74E0, insert point +0x2068). The convars would then go back after
// the connect that needs them, and the engine drops the server-map reply. So the line ends in
// `bridge_left`, and a connect made before every teardown's has run is held for the last one
// (a teardown inside another's `disconnect` finishes first).
static SRWLOCK s_leaveLock = SRWLOCK_INIT;
static int s_nLeaving = 0;
static char s_szHeldConnect[192] = {};

static void Bridge_SendConnect(const char* pszConnect)
{
	InterlockedIncrement(&s_nInternalConnects);
	if (S30Console_SendToEngine(pszConnect))
		return;
	InterlockedDecrement(&s_nInternalConnects);
	S30Log("[BRIDGE] Cbuf_AddText unresolved -- native connect not started\n");
}

static void Bridge_QueueConnect(const char* pszConnect)
{
	AcquireSRWLockExclusive(&s_leaveLock);
	if (s_nLeaving)
	{
		strncpy_s(s_szHeldConnect, pszConnect, _TRUNCATE);
		S30Log("[BRIDGE] native connect waits for the engine to leave the last server\n");
	}
	else
		Bridge_SendConnect(pszConnect);
	ReleaseSRWLockExclusive(&s_leaveLock);
}

// A new join replaces the one whose connect is still held.
static void Bridge_DropHeldConnect(void)
{
	AcquireSRWLockExclusive(&s_leaveLock);
	s_szHeldConnect[0] = '\0';
	ReleaseSRWLockExclusive(&s_leaveLock);
}

// bEngineLeft: the engine is leaving by itself, so only the convars go back.
static void Bridge_QueueLeave(const bool bEngineLeft)
{
	AcquireSRWLockExclusive(&s_leaveLock);
	s_szHeldConnect[0] = '\0';
	// Without the engine command nothing would ever release a held connect.
	const bool bMarked = S30ConCommand_FindCommandBase("bridge_left") != nullptr;
	char szLeave[128];
	snprintf(szLeave, sizeof(szLeave), "%scl_strict_transport_checks 1; net_usesocketsforloopback 0%s",
		bEngineLeft ? "" : "disconnect; ", bMarked ? "; bridge_left" : "");
	if (S30Console_SendToEngine(szLeave) && bMarked)
		++s_nLeaving;
	ReleaseSRWLockExclusive(&s_leaveLock);
}

void S30Bridge_OnLeft(void)
{
	AcquireSRWLockExclusive(&s_leaveLock);
	if (s_nLeaving && --s_nLeaving == 0 && s_szHeldConnect[0])
	{
		Bridge_SendConnect(s_szHeldConnect);
		s_szHeldConnect[0] = '\0';
	}
	ReleaseSRWLockExclusive(&s_leaveLock);
}

static void Bridge_SetError(const char* pszFormat, ...)
{
	char sz[256];
	va_list args;
	va_start(args, pszFormat);
	vsnprintf(sz, sizeof(sz), pszFormat, args);
	va_end(args);
	AcquireSRWLockExclusive(&s_errorLock);
	strcpy_s(s_szLastError, sz);
	ReleaseSRWLockExclusive(&s_errorLock);
	if (sz[0])
		S30Log("[JOIN-AUTH] %s\n", sz);
}

void S30Bridge_LastError(char* pszOut, int nOut)
{
	AcquireSRWLockShared(&s_errorLock);
	strncpy_s(pszOut, static_cast<size_t>(nOut), s_szLastError, _TRUNCATE);
	ReleaseSRWLockShared(&s_errorLock);
}

bool S30Bridge_IsJoinPending(void)
{
	return s_bJoinPending != 0;
}

void S30Bridge_AcceptedLevel(char* pszMap, int nMap, char* pszMode, int nMode)
{
	const bool bAccepted = s_eStage == static_cast<LONG>(BridgeStage_t::ACCEPTED);
	strncpy_s(pszMap, static_cast<size_t>(nMap), bAccepted ? s_szAcceptedMap : "", _TRUNCATE);
	strncpy_s(pszMode, static_cast<size_t>(nMode), bAccepted ? s_szAcceptedMode : "", _TRUNCATE);
}

void S30Bridge_SetPlaylist(const char* pszPlaylist)
{
	const size_t nLen = pszPlaylist ? strlen(pszPlaylist) : 0;
	if (!nLen || nLen >= sizeof(s_szAcceptedPlaylist))
		return;
	for (size_t i = 0; i < nLen; ++i)
	{
		const char c = pszPlaylist[i];
		if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_'))
			return;
	}
	AcquireSRWLockExclusive(&s_playlistLock);
	strcpy_s(s_szAcceptedPlaylist, pszPlaylist);
	ReleaseSRWLockExclusive(&s_playlistLock);
}

void S30Bridge_AcceptedPlaylist(char* pszOut, int nOut)
{
	const bool bAccepted = s_eStage == static_cast<LONG>(BridgeStage_t::ACCEPTED);
	AcquireSRWLockShared(&s_playlistLock);
	strncpy_s(pszOut, static_cast<size_t>(nOut), bAccepted ? s_szAcceptedPlaylist : "", _TRUNCATE);
	ReleaseSRWLockShared(&s_playlistLock);
}

void S30Bridge_SetLevel(const char* pszMap, const char* pszMode)
{
	if (s_eStage != static_cast<LONG>(BridgeStage_t::ACCEPTED) || !pszMap || !S30Bridge_IsBareMapName(pszMap)
		|| !_stricmp(pszMap, s_szAcceptedMap))
		return;
	S30Log("[BRIDGE] level change in place: '%s' -> '%s'\n", s_szAcceptedMap, pszMap);
	strncpy_s(s_szAcceptedMap, pszMap, _TRUNCATE);
	if (pszMode && pszMode[0])
		strncpy_s(s_szAcceptedMode, pszMode, _TRUNCATE);
}

static void Bridge_ClearJoinToken(void)
{
	SecureZeroMemory(s_szJoinToken, sizeof(s_szJoinToken));
	SecureZeroMemory(s_szJoinSig1, sizeof(s_szJoinSig1));
	SecureZeroMemory(s_szJoinSig2, sizeof(s_szJoinSig2));
}

static void Bridge_SetPassword(const char* pszPassword)
{
	SecureZeroMemory(s_passwordKey, sizeof(s_passwordKey));
	s_bPasswordKey = false;
	if (!pszPassword || !pszPassword[0])
		return;
	size_t n = 0;
	for (const unsigned char* p = reinterpret_cast<const unsigned char*>(pszPassword); *p; ++p, ++n)
	{
		if (n >= 128 || *p < 0x20 || *p == 0x7F || *p == '"' || *p == ';' || *p == '\\')
		{
			S30Log("[BRIDGE-PW] password rejected\n");
			return;
		}
	}
	s_bPasswordKey = ConnectPw_DeriveKey(pszPassword, s_passwordKey);
	S30Log(s_bPasswordKey ? "[BRIDGE-PW] connect password set\n" : "[BRIDGE-PW] password rejected\n");
}

// The master server's join token, split at the last '.' into the three userinfo
// convars the dedi reassembles as "%s.%s%s".
static bool Bridge_MintJoinToken(const char* pszAddress)
{
	std::string token, message;
	if (!S30Spire_MintSession(s_nPlatformUserId, pszAddress, s_szPersona, S30Identity_AuthCode(),
		S30Identity_PlatformToken(), token, message))
	{
		Bridge_SetError("Master server authentication failed: %s", message.c_str());
		return false;
	}
	const size_t nDot = token.rfind('.');
	const std::string signature = nDot != std::string::npos && nDot ? token.substr(nDot + 1) : std::string();
	if (signature.empty() || signature.size() > 510 || nDot >= sizeof(s_szJoinToken))
	{
		Bridge_SetError("Malformed authentication token from the master server");
		SecureZeroMemory(&token[0], token.size());
		return false;
	}
	memcpy(s_szJoinToken, token.data(), nDot);
	s_szJoinToken[nDot] = '\0';
	strncpy_s(s_szJoinSig1, signature.substr(0, 255).c_str(), _TRUNCATE);
	strncpy_s(s_szJoinSig2, signature.size() > 255 ? signature.substr(255).c_str() : "", _TRUNCATE);
	SecureZeroMemory(&token[0], token.size());
	return true;
}

static bool Bridge_StartHandshake(const char* szHost, int nPort, const in_addr& addr4);

struct JoinJob_t
{
	char szHost[64];
	int nPort;
	in_addr addr4;
	bool bLoopback;
	LONG nGeneration;
};

static DWORD WINAPI Bridge_JoinWorker(LPVOID pParam)
{
	JoinJob_t job = *static_cast<JoinJob_t*>(pParam);
	delete static_cast<JoinJob_t*>(pParam);

	// The identity callback lands a few seconds into boot; a launcher +connect races it.
	const ULONGLONG nDeadline = GetTickCount64() + kIdentityWaitMs;
	bool bAnnounced = false;
	while (!S30Identity_IsConnectReady() || !S30Identity_PlatformToken()[0])
	{
		if (s_nJoinGeneration != job.nGeneration)
		{
			InterlockedExchange(&s_bJoinPending, 0);
			return 0;
		}
		if (GetTickCount64() > nDeadline)
		{
			if (!S30Identity_IsConnectReady())
			{
				Bridge_SetError("Not signed in to the EA app -- cannot join");
				InterlockedExchange(&s_bJoinPending, 0);
				return 0;
			}
			break; // signed in but no platform token: the server decides
		}
		if (!bAnnounced)
		{
			S30Log("[JOIN-AUTH] waiting for the platform sign-in before joining %s:%d\n", job.szHost, job.nPort);
			bAnnounced = true;
		}
		Sleep(100);
	}

	s_nPlatformUserId = S30Identity_NucleusId();
	strncpy_s(s_szPersona, S30Identity_Persona(), _TRUNCATE);

	char szAddress[96];
	snprintf(szAddress, sizeof(szAddress), "[%s]:%d", job.szHost, job.nPort);
	const bool bMinted = S30Spire_IsEnabled() && Bridge_MintJoinToken(szAddress);
	if (!bMinted && !job.bLoopback)
	{
		if (!S30Spire_IsEnabled())
			Bridge_SetError("Matchmaking is disabled -- cannot authenticate with %s", szAddress);
		InterlockedExchange(&s_bJoinPending, 0);
		return 0;
	}
	S30Log("[JOIN-AUTH] host=%s nucleus=%llu persona=\"%s\" token=%s\n", szAddress,
		static_cast<unsigned long long>(s_nPlatformUserId), s_szPersona, bMinted ? "minted" : "none (loopback)");

	if (s_nJoinGeneration == job.nGeneration)
		Bridge_StartHandshake(job.szHost, job.nPort, job.addr4);
	InterlockedExchange(&s_bJoinPending, 0);
	return 0;
}

static bool Bridge_Connect(const char* pszHostPort);

bool S30Bridge_ConnectWithPassword(const char* pszHostPort, const char* pszPassword)
{
	Bridge_SetPassword(pszPassword);
	return Bridge_Connect(pszHostPort);
}

bool S30Bridge_Connect(const char* pszHostPort)
{
	return S30Bridge_ConnectWithPassword(pszHostPort, nullptr);
}

// The resolved "ip:port" of the last join that parsed; written by any connect thread.
static SRWLOCK s_lastHostLock = SRWLOCK_INIT;
static char s_szLastHost[64] = {};

bool S30Bridge_LastConnectHost(char* pszOut, int nOut)
{
	if (!pszOut || nOut <= 0)
		return false;
	AcquireSRWLockShared(&s_lastHostLock);
	strncpy_s(pszOut, static_cast<size_t>(nOut), s_szLastHost, _TRUNCATE);
	ReleaseSRWLockShared(&s_lastHostLock);
	return pszOut[0] != 0;
}

static bool Bridge_Connect(const char* pszHostPort)
{
	// A new connect replaces a live or half-done bridge (S21 Hook_Connect_Worker).
	const LONG nGeneration = InterlockedIncrement(&s_nJoinGeneration);
	Bridge_DropHeldConnect();
	if (s_eStage != static_cast<LONG>(BridgeStage_t::IDLE))
	{
		S30Log("[BRIDGE] %s -- replacing it with the new connect\n", S30Bridge_StateName());
		// No engine `disconnect` command here: that one shows the main menu and
		// resets the client state while the new map reply is on its way. The
		// engine's own `connect` command tears the old session down with
		// bShowMenu=false (Connect_f -> CL_Disconnect(false)) before it connects.
		if (s_eStage == static_cast<LONG>(BridgeStage_t::ACCEPTED))
		{
			uint8_t bits[64];
			S30BitWriter_t w(bits, sizeof(bits));
			w.Write(1, 7); // net_Disconnect
			w.WriteString("Disconnect by user.", 48);
			if (!w.m_bOverflow && S30Netchan_QueueC2S(bits, w.m_nPos, 1, 0))
				S30Log("[BRIDGE] C2S net_Disconnect sent\n");
		}
		InterlockedExchange(&s_eStage, static_cast<LONG>(BridgeStage_t::IDLE));
		S30Netchan_End();
		S30Signon_End();
		S30Log("[BRIDGE] reset to idle\n");
	}
	Bridge_SetError("");
	Bridge_ClearJoinToken();

	// A +connect on the command line arrives with its quotes ("127.0.0.1:37015").
	while (*pszHostPort == '"' || *pszHostPort == ' ')
		++pszHostPort;
	char szHost[128];
	strncpy_s(szHost, pszHostPort, _TRUNCATE);
	for (size_t n = strlen(szHost); n && (szHost[n - 1] == '"' || szHost[n - 1] == ' '); --n)
		szHost[n - 1] = '\0';
	int nPort = 37015;
	char* const pszColon = strrchr(szHost, ':');
	if (pszColon && !strchr(pszColon + 1, ']'))
	{
		nPort = atoi(pszColon + 1);
		*pszColon = '\0';
	}
	sockaddr_in addr4 = {};
	if (!_stricmp(szHost, "localhost"))
		strcpy_s(szHost, "127.0.0.1");
	const bool bLiteral = inet_pton(AF_INET, szHost, &addr4.sin_addr) == 1;
	if (S30Platform_IsOffline() && !(bLiteral && (ntohl(addr4.sin_addr.s_addr) >> 24) == 127))
	{
		Bridge_SetError("Offline launch cannot join multiplayer (%s)", szHost);
		return false;
	}
	S30NetGuard_AllowModHost(szHost);
	if (!bLiteral)
	{
		// A host name: its IPv4 address (the network guard decides what may resolve).
		addrinfo hints = {};
		hints.ai_family = AF_INET;
		hints.ai_socktype = SOCK_DGRAM;
		addrinfo* pResult = nullptr;
		if (getaddrinfo(szHost, nullptr, &hints, &pResult) == 0 && pResult)
		{
			addr4.sin_addr = reinterpret_cast<const sockaddr_in*>(pResult->ai_addr)->sin_addr;
			inet_ntop(AF_INET, &addr4.sin_addr, szHost, sizeof(szHost));
			freeaddrinfo(pResult);
		}
		else
		{
			Bridge_SetError("Cannot resolve '%s'", szHost);
			return false;
		}
	}
	if (nPort <= 0 || nPort > 65535)
	{
		Bridge_SetError("Cannot parse '%s' (want host:port)", pszHostPort);
		return false;
	}

	AcquireSRWLockExclusive(&s_lastHostLock);
	snprintf(s_szLastHost, sizeof(s_szLastHost), "%s:%d", szHost, nPort);
	ReleaseSRWLockExclusive(&s_lastHostLock);

	const bool bLoopback = (ntohl(addr4.sin_addr.s_addr) >> 24) == 127;
	if (S30Platform_IsOffline())
	{
		s_nPlatformUserId = S30Identity_NucleusId();
		strncpy_s(s_szPersona, S30Identity_Persona(), _TRUNCATE);
		return Bridge_StartHandshake(szHost, nPort, addr4.sin_addr);
	}

	JoinJob_t* const pJob = new JoinJob_t();
	strncpy_s(pJob->szHost, szHost, _TRUNCATE);
	pJob->nPort = nPort;
	pJob->addr4 = addr4.sin_addr;
	pJob->bLoopback = bLoopback;
	pJob->nGeneration = nGeneration;
	InterlockedExchange(&s_bJoinPending, 1);
	const HANDLE hThread = CreateThread(NULL, 0, Bridge_JoinWorker, pJob, 0, NULL);
	if (!hThread)
	{
		delete pJob;
		InterlockedExchange(&s_bJoinPending, 0);
		Bridge_SetError("Could not start the join (%lu)", GetLastError());
		return false;
	}
	CloseHandle(hThread);
	return true;
}

static int Bridge_SendChallenge(void)
{
	uint8_t challenge[21];
	challenge[0] = challenge[1] = challenge[2] = challenge[3] = 0xFF;
	challenge[4] = 0x48; // C2S_CHALLENGE
	memcpy(challenge + 5, "connect", 8);
	memcpy(challenge + 13, &s_nPlatformUserId, 8);
	return Bridge_Send(challenge, sizeof(challenge));
}

// The engine sends its own opening packet until the server answers: twice at once, then every
// cl_resend (0.5 s) until cl_resend_timeout (CheckForResend 0x2FD3B0). Those are dropped for the
// dedi, so ours goes out in their place. With a single send, one lost packet ends the join. The
// dedi gives a repeat the challenge number it already holds for that address (0x30FE40).
void S30Bridge_OnEngineRequest(void)
{
	if (s_eStage != static_cast<LONG>(BridgeStage_t::CHALLENGE_SENT))
		return;
	const int nSent = Bridge_SendChallenge();
	S30LogFile("[BRIDGE] opening packet repeated, no answer yet (%d bytes)\n", nSent);
}

static bool Bridge_StartHandshake(const char* szHost, int nPort, const in_addr& addr4)
{
	memset(&s_dest, 0, sizeof(s_dest));
	s_dest.sin6_family = AF_INET6;
	s_dest.sin6_port = htons(static_cast<u_short>(nPort));
	s_dest.sin6_addr.u.Byte[10] = 0xFF;
	s_dest.sin6_addr.u.Byte[11] = 0xFF;
	memcpy(&s_dest.sin6_addr.u.Byte[12], &addr4, 4);

	if (s_hSocket == INVALID_SOCKET)
	{
		s_hSocket = socket(AF_INET6, SOCK_DGRAM, IPPROTO_UDP);
		if (s_hSocket == INVALID_SOCKET)
		{
			S30Log("[BRIDGE] socket() failed (%d)\n", WSAGetLastError());
			return false;
		}
		DWORD nV6Only = 0;
		setsockopt(s_hSocket, IPPROTO_IPV6, IPV6_V6ONLY, reinterpret_cast<const char*>(&nV6Only), sizeof(nV6Only));
		u_long nNonBlocking = 1;
		ioctlsocket(s_hSocket, FIONBIO, &nNonBlocking);
	}
	if (!s_hPollThread)
	{
		s_bStopPoll = 0;
		s_hPollThread = CreateThread(NULL, 0, Bridge_PollThread, NULL, 0, NULL);
	}

	// Stage 2: the engine connects natively to the same address (server address
	// and signon 1 in CClientState); its own datagrams to the dedi are dropped and
	// the dedi's connection is handed to it on CONNACCEPT (bridge_signon_s30).
	// net_usesocketsforloopback 1: without it a 127.0.0.1 connect never touches a
	// socket (DEVELOPMENTONLY in S30.1). cl_strict_transport_checks 0: the
	// connectionless wrapper (0x3F2FB0) otherwise drops a reply that did not come
	// through DTLS; it is read nowhere else. Both are restored on disconnect.
	S30Signon_Begin(s_dest, s_hSocket);
	S30DataBlock_Reset(Bridge_Send);
	S30Netchan_Begin(Bridge_Send);
	static const char* const s_pszBridgeVars[] = { "net_usesocketsforloopback", "cl_strict_transport_checks" };
	for (const char* pszVar : s_pszBridgeVars)
	{
		const int nOld = S30ConCommand_ClearFlags(pszVar, 0x2 /*DEVELOPMENTONLY*/ | 0x10 /*HIDDEN*/);
		S30Log("[BRIDGE] %s: flags 0x%X%s\n", pszVar, nOld, nOld < 0 ? " (not found)" : "");
	}
	char szConnect[192];
	snprintf(szConnect, sizeof(szConnect),
		"net_usesocketsforloopback 1; cl_strict_transport_checks 0; connect %s:%d", szHost, nPort);
	Bridge_QueueConnect(szConnect);

	s_nStageDeadline = GetTickCount64() + 15000;
	InterlockedExchange(&s_eStage, static_cast<LONG>(BridgeStage_t::CHALLENGE_SENT));
	const int nSent = Bridge_SendChallenge();
	S30Log("[BRIDGE] C2S_CHALLENGE sent %d/21 bytes to %s:%d\n", nSent, szHost, nPort);
	return nSent == 21;
}

// A joined client tells the dedi it is leaving, so its slot frees at once; otherwise
// the slot lingers until the timeout and a rejoin reads as a second copy of the account.
static void Bridge_Release(void)
{
	if (s_eStage == static_cast<LONG>(BridgeStage_t::ACCEPTED))
	{
		uint8_t bits[64];
		S30BitWriter_t w(bits, sizeof(bits));
		w.Write(1, 7); // net_Disconnect
		w.WriteString("Disconnect by user.", 48);
		if (!w.m_bOverflow && S30Netchan_QueueC2S(bits, w.m_nPos, 1, 0))
			S30Log("[BRIDGE] C2S net_Disconnect sent\n");
	}
	InterlockedExchange(&s_eStage, static_cast<LONG>(BridgeStage_t::IDLE));
	S30Netchan_End();
	S30Signon_End();
}

void S30Bridge_Disconnect(void)
{
	Bridge_Release();
	Bridge_QueueLeave(false);
	S30Log("[BRIDGE] reset to idle\n");
}

// The engine leaves without the bridge: a typed or scripted `disconnect`, a timeout, a
// Host_Error. Left accepted, the bridge would keep the player's slot on the server and the
// next join would take the player as still there.
void S30Bridge_OnEngineLeave(void)
{
	if (s_eStage == static_cast<LONG>(BridgeStage_t::IDLE))
		return;
	// The bridge's own teardown, or the old session ending under a join whose native
	// connect is still to run: the live stage belongs to the new join.
	AcquireSRWLockExclusive(&s_leaveLock);
	const bool bOldSession = s_nLeaving > 0 || s_nInternalConnects > 0;
	ReleaseSRWLockExclusive(&s_leaveLock);
	if (bOldSession)
		return;
	S30Log("[BRIDGE] %s -- the engine left the server by itself\n", S30Bridge_StateName());
	Bridge_Release();
	Bridge_QueueLeave(true);
	S30LocalLobby_OnLeft();
	S30Log("[BRIDGE] reset to idle\n");
}

// Demo replay: the engine connects natively to loopback on the recorded port; the
// bridge opens no socket, and the caller injects the recorded inbound stream.
bool S30Bridge_BeginReplay(const char* pszHostPort)
{
	if (!pszHostPort || s_eStage != static_cast<LONG>(BridgeStage_t::IDLE))
		return false;
	char szHost[32] = {};
	const char* const pColon = strrchr(pszHostPort, ':');
	if (!pColon || pColon == pszHostPort || pColon - pszHostPort >= static_cast<ptrdiff_t>(sizeof(szHost)))
		return false;
	memcpy(szHost, pszHostPort, static_cast<size_t>(pColon - pszHostPort));
	const int nPort = atoi(pColon + 1);
	in_addr addr4 = {};
	if (nPort <= 0 || nPort > 65535 || inet_pton(AF_INET, szHost, &addr4) != 1)
		return false;
	// The file names the address, so it must not choose a host the engine would then take packets from as the server.
	strcpy_s(szHost, "127.0.0.1");
	inet_pton(AF_INET, szHost, &addr4);

	memset(&s_dest, 0, sizeof(s_dest));
	s_dest.sin6_family = AF_INET6;
	s_dest.sin6_port = htons(static_cast<u_short>(nPort));
	s_dest.sin6_addr.u.Byte[10] = 0xFF;
	s_dest.sin6_addr.u.Byte[11] = 0xFF;
	memcpy(&s_dest.sin6_addr.u.Byte[12], &addr4, 4);

	S30Signon_Begin(s_dest, static_cast<uintptr_t>(INVALID_SOCKET));
	S30DataBlock_Reset(Bridge_Send);
	S30Netchan_Begin(Bridge_Send);
	static const char* const s_pszReplayVars[] = { "net_usesocketsforloopback", "cl_strict_transport_checks" };
	for (const char* pszVar : s_pszReplayVars)
		S30ConCommand_ClearFlags(pszVar, 0x2 /*DEVELOPMENTONLY*/ | 0x10 /*HIDDEN*/);
	char szConnect[192];
	snprintf(szConnect, sizeof(szConnect),
		"net_usesocketsforloopback 1; cl_strict_transport_checks 0; connect %s:%d", szHost, nPort);
	if (!S30Console_SendToEngine(szConnect))
	{
		S30Netchan_End();
		S30Signon_End();
		return false;
	}
	S30Log("[BRIDGE] replay connect to %s:%d\n", szHost, nPort);
	return true;
}

void S30Bridge_EndReplay(void)
{
	// The engine dispatches its disconnect a frame later; sends stay refused until then.
	S30Console_SendToEngine("disconnect; cl_strict_transport_checks 1; net_usesocketsforloopback 0");
	Sleep(400);
	S30Netchan_End();
	S30Signon_End();
	S30Log("[BRIDGE] replay ended\n");
}
