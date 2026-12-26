//=============================================================================//
//
// Purpose: platform identity for the S30 client.
//
// S30.1 checks "platform logged in" before it will connect (the two connect
// handlers, CClientState::Connect 0x2FCDB0 via 0x3092C0). The globals come
// from that check itself (0x3092C0), decoded:
//   mov eax,[platState]; cmp eax,1; jnz
//   cmp dword [errorLevel],0; jnz     cmp byte [sdkInit],0; jz
//   cmp qword [nucleusId],0; jz       cmp byte [profileReady],0; jz
//   cmp byte [authCode],0; jz         cmp byte [nucleusToken],0; setnz al
// authCode is a 256-byte buffer, nucleusToken a 10240-byte one.
// The signed platform token is the EA access token the Origin poll stores from
// the connect/token reply (10240 bytes); the persona comes from the profile
// callback (128 bytes). Both are read from their writers.
//
//=============================================================================//
#include <windows.h>
#include <cstdint>
#include <cstring>
#include "s30_log.h"
#include "s30_pattern.h"
#include "identity.h"
#include "sdk_commands.h"

static const char* const s_pszPatternIsLoggedIn =
	"8B 05 ?? ?? ?? ?? 83 F8 01 75 ?? 83 3D ?? ?? ?? ?? 00 75 ?? 80 3D ?? ?? ?? ?? 00 74 ?? "
	"48 83 3D ?? ?? ?? ?? 00 74 ?? 80 3D ?? ?? ?? ?? 00 74 ?? 80 3D ?? ?? ?? ?? 00 74 ?? "
	"80 3D ?? ?? ?? ?? 00 0F 95 C0 C3";
// connect/token reply: mov rbx,[rax+20h]; lea r8,access_token; mov rcx,rbx; lea rdx,"access_token"; mov r9d,2800h
static const char* const s_pszPatternAccessToken =
	"48 8B 58 20 4C 8D 05 ?? ?? ?? ?? 48 8B CB 48 8D 15 ?? ?? ?? ?? 41 B9 00 28 00 00 E8";
// profile callback: lea rcx,persona; mov byte [profileReady],1; mov r8d,80h; mov rdx,[rbx+10h]
static const char* const s_pszPatternPersona =
	"48 8D 0D ?? ?? ?? ?? C6 05 ?? ?? ?? ?? 01 41 B8 80 00 00 00 48 8B 53 10 E8";

static const char s_szOfflineAuthCode[] = "r5f-offline";
static const char s_szOfflineToken[] = "r5f-offline";
// The NucleusToken only authenticates Respawn services, which the network guard
// refuses; CClientState::Connect still needs it non-empty or it silently skips
// the connect (black screen online).
static const char s_szNucleusTokenPlaceholder[] = "INVALID_NUCLEUS_TOKEN";
static char s_szOfflinePersona[33] = "unnamed";
static const ULONGLONG kIdentitySlowMs = 8000;

static int* s_pPlatState = nullptr;
static int* s_pErrorLevel = nullptr;
static uint8_t* s_pSdkInit = nullptr;
static uint64_t* s_pNucleusId = nullptr;
static uint8_t* s_pProfileReady = nullptr;
static char* s_pszAuthCode = nullptr;
static char* s_pszToken = nullptr;
static const char* s_pszAccessToken = nullptr;
static const char* s_pszPersona = nullptr;
static int s_nApplied = 0;
static ULONGLONG s_nFirstPumpMs = 0;

static uint8_t* Identity_RipTarget(uint8_t* pInsn, int nDispOff, int nLen)
{
	int32_t nDisp = 0;
	memcpy(&nDisp, pInsn + nDispOff, sizeof(nDisp));
	return pInsn + nLen + nDisp;
}

static bool Identity_HasToken(const char* pszCommandLine, const char* pszToken)
{
	const size_t nLen = strlen(pszToken);
	for (const char* p = strstr(pszCommandLine, pszToken); p; p = strstr(p + 1, pszToken))
	{
		const bool bStart = p == pszCommandLine || p[-1] == ' ' || p[-1] == '"';
		const char cEnd = p[nLen];
		if (bStart && (cEnd == '\0' || cEnd == ' ' || cEnd == '"'))
			return true;
	}
	return false;
}

bool S30Platform_IsOffline(void)
{
	static const bool s_bOffline = []() -> bool
	{
		const char* const pszCommandLine = GetCommandLineA();
		return pszCommandLine && (Identity_HasToken(pszCommandLine, "-offline") || Identity_HasToken(pszCommandLine, "-noorigin"));
	}();
	return s_bOffline;
}

// What the server accepts as a persona (A-Z a-z 0-9 - _, at most 32); spaces become '_'.
static void Identity_SanitizeName(const char* pszIn, char* pszOut, size_t nOut)
{
	size_t n = 0;
	const size_t nMax = nOut - 1 < 32 ? nOut - 1 : 32;
	for (const unsigned char* p = reinterpret_cast<const unsigned char*>(pszIn); *p && n < nMax; ++p)
	{
		const unsigned char c = *p;
		if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '_')
			pszOut[n++] = static_cast<char>(c);
		else if (c == ' ' && n && pszOut[n - 1] != '_')
			pszOut[n++] = '_';
	}
	while (n && pszOut[n - 1] == '_')
		--n;
	pszOut[n] = '\0';
}

static void Identity_SetOfflinePersona(const char* pszName)
{
	char szName[sizeof(s_szOfflinePersona)];
	Identity_SanitizeName(pszName ? pszName : "", szName, sizeof(szName));
	if (!szName[0])
		strcpy_s(szName, "unnamed");
	strcpy_s(s_szOfflinePersona, szName);
}

// -offlinename <name> or -offlinename "<name with spaces>".
static void Identity_ApplyOfflineNameParm(void)
{
	static const char kParm[] = "-offlinename";
	const char* const pszLine = GetCommandLineA();
	const char* p = pszLine ? strstr(pszLine, kParm) : nullptr;
	for (; p; p = strstr(p + 1, kParm))
	{
		const char cEnd = p[sizeof(kParm) - 1];
		if ((p == pszLine || p[-1] == ' ' || p[-1] == '"') && (cEnd == ' ' || cEnd == '"'))
			break;
	}
	if (!p)
		return;
	p += sizeof(kParm) - 1;
	while (*p == ' ')
		++p;
	const bool bQuoted = *p == '"';
	if (bQuoted)
		++p;
	char szValue[128];
	size_t n = 0;
	for (; *p && n + 1 < sizeof(szValue); ++p)
	{
		if (*p == '"' || (!bQuoted && *p == ' '))
			break;
		szValue[n++] = *p;
	}
	szValue[n] = '\0';
	if (!szValue[0])
		return;
	Identity_SetOfflinePersona(szValue);
	S30Log("[IDENTITY] offline name '%s'\n", s_szOfflinePersona);
}

static void Cmd_SetName(int nArgs, const char* const* ppszArgs)
{
	if (!S30Platform_IsOffline())
	{
		S30Log("cl_setname: only available when playing offline\n");
		return;
	}
	if (nArgs < 2)
	{
		S30Log("cl_setname <name> -- current name '%s'\n", s_szOfflinePersona);
		return;
	}
	char szJoined[128] = "";
	for (int i = 1; i < nArgs; ++i)
	{
		if (i > 1)
			strncat_s(szJoined, " ", _TRUNCATE);
		strncat_s(szJoined, ppszArgs[i], _TRUNCATE);
	}
	Identity_SetOfflinePersona(szJoined);
	S30Log("cl_setname: name is now '%s'; it is sent on the next connect\n", s_szOfflinePersona);
}

void S30Identity_RegisterCommands(void)
{
	S30Commands_Register("cl_setname", "cl_setname <name> -- sets the persona name (offline only)", Cmd_SetName);
}

bool S30Identity_Init(void)
{
	S30Log("[IDENTITY] platform mode: %s\n", S30Platform_IsOffline() ? "offline (fixed identity)" : "online (EA app)");
	if (S30Platform_IsOffline())
		Identity_ApplyOfflineNameParm();

	int nMatches = 0;
	uint8_t* const p = S30Pattern_FindUnique(s_pszPatternIsLoggedIn, &nMatches);
	if (!p)
	{
		S30Log("[IDENTITY] IsPlatformLoggedIn unresolved (matches=%d) -- no platform identity\n", nMatches);
		return false;
	}
	s_pPlatState = reinterpret_cast<int*>(Identity_RipTarget(p + 0x00, 2, 6));
	s_pErrorLevel = reinterpret_cast<int*>(Identity_RipTarget(p + 0x0B, 2, 7));
	s_pSdkInit = Identity_RipTarget(p + 0x14, 2, 7);
	s_pNucleusId = reinterpret_cast<uint64_t*>(Identity_RipTarget(p + 0x1D, 3, 8));
	s_pProfileReady = Identity_RipTarget(p + 0x27, 2, 7);
	s_pszAuthCode = reinterpret_cast<char*>(Identity_RipTarget(p + 0x30, 2, 7));
	s_pszToken = reinterpret_cast<char*>(Identity_RipTarget(p + 0x39, 2, 7));

	int nAccess = 0, nPersona = 0;
	uint8_t* const pAccess = S30Pattern_FindUnique(s_pszPatternAccessToken, &nAccess);
	uint8_t* const pPersona = S30Pattern_FindUnique(s_pszPatternPersona, &nPersona);
	if (pAccess)
		s_pszAccessToken = reinterpret_cast<const char*>(Identity_RipTarget(pAccess + 4, 3, 7));
	if (pPersona)
		s_pszPersona = reinterpret_cast<const char*>(Identity_RipTarget(pPersona, 3, 7));

	S30Log("[IDENTITY] IsPlatformLoggedIn @ 0x%llX; nucleus 0x%llX, platform token %s (%d), persona %s (%d)\n",
		static_cast<unsigned long long>(S30Pattern_Rva(p)), static_cast<unsigned long long>(S30Pattern_Rva(s_pNucleusId)),
		pAccess ? "resolved" : "UNRESOLVED", nAccess, pPersona ? "resolved" : "UNRESOLVED", nPersona);
	if (!S30Platform_IsOffline() && (!s_pszAccessToken || !s_pszPersona))
		S30Log("[IDENTITY] online identity incomplete -- remote servers will refuse this client\n");
	return true;
}

void S30Identity_Print(void)
{
	if (!s_pPlatState)
	{
		S30Log("identity: unresolved\n");
		return;
	}
	S30Log("identity: mode=%s platState=%d errorLevel=0x%X sdkInit=%u nucleus=%llu profile=%u persona=\"%s\" "
		"authCode=<%zu bytes> platformToken=<%zu bytes> state=%d (offline fills %d)\n",
		S30Platform_IsOffline() ? "offline" : "online", *s_pPlatState, *s_pErrorLevel, *s_pSdkInit,
		static_cast<unsigned long long>(*s_pNucleusId), *s_pProfileReady, S30Identity_Persona(),
		strlen(S30Identity_AuthCode()), strlen(S30Identity_PlatformToken()), S30Identity_State(), s_nApplied);
}

void S30Identity_Pump(void)
{
	if (!s_nFirstPumpMs)
		s_nFirstPumpMs = GetTickCount64();
	if (!s_pPlatState || !*s_pSdkInit)
		return;
	if (!S30Platform_IsOffline())
	{
		if (!s_pszToken[0] && *s_pNucleusId && *s_pProfileReady && s_pszAuthCode[0])
		{
			memcpy(s_pszToken, s_szNucleusTokenPlaceholder, sizeof(s_szNucleusTokenPlaceholder));
			S30Log("[IDENTITY] online: NucleusToken placeholder set (Respawn services stay blocked)\n");
		}
		return;
	}
	if (*s_pNucleusId == S30_OFFLINE_NUCLEUS_ID && *s_pProfileReady && s_pszAuthCode[0] && s_pszToken[0] && *s_pErrorLevel == 0)
		return;

	*s_pErrorLevel = 0;
	*s_pNucleusId = S30_OFFLINE_NUCLEUS_ID;
	*s_pProfileReady = 1;
	memcpy(s_pszAuthCode, s_szOfflineAuthCode, sizeof(s_szOfflineAuthCode));
	memcpy(s_pszToken, s_szOfflineToken, sizeof(s_szOfflineToken));
	++s_nApplied;
	S30Log("[IDENTITY] offline identity set (nucleus %llu, platState %d)\n", static_cast<unsigned long long>(S30_OFFLINE_NUCLEUS_ID), *s_pPlatState);
}

uint64_t S30Identity_NucleusId(void)
{
	if (S30Platform_IsOffline())
		return S30_OFFLINE_NUCLEUS_ID;
	return s_pNucleusId ? *s_pNucleusId : 0;
}

const char* S30Identity_Persona(void)
{
	if (S30Platform_IsOffline())
		return s_szOfflinePersona;
	return s_pszPersona ? s_pszPersona : "";
}

const char* S30Identity_AuthCode(void)
{
	if (S30Platform_IsOffline() || !s_pszAuthCode)
		return "";
	return s_pszAuthCode;
}

const char* S30Identity_PlatformToken(void)
{
	if (S30Platform_IsOffline() || !s_pszAccessToken)
		return "";
	return s_pszAccessToken;
}

bool S30Identity_IsConnectReady(void)
{
	if (S30Platform_IsOffline())
		return true;
	const uint64_t nId = S30Identity_NucleusId();
	return nId != 0 && nId != S30_OFFLINE_NUCLEUS_ID && S30Identity_Persona()[0];
}

int S30Identity_State(void)
{
	if (S30Platform_IsOffline())
		return S30_IDENTITY_NOT_REQUIRED;
	if (S30Identity_IsConnectReady() && S30Identity_PlatformToken()[0])
		return S30_IDENTITY_READY;
	if (s_nFirstPumpMs && GetTickCount64() - s_nFirstPumpMs > kIdentitySlowMs)
		return S30_IDENTITY_SLOW;
	return S30_IDENTITY_PENDING;
}
