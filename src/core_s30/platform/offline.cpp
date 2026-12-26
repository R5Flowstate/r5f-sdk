//=============================================================================//
//
// Purpose: keep an offline S30 client from starting the EA platform client, and
// keep every S30 client from opening web pages.
//
// Offline (-offline / -noorigin) every spawn or shell open of the EA app is
// refused; online it is only logged, since the EA app is what signs the player
// in. Names and URL schemes match the S21 SDK's origin_offline.cpp.
//
//=============================================================================//
#include <windows.h>
#include <shellapi.h>
#include <shlwapi.h>
#include <intrin.h>
#include <cstring>
#include "thirdparty/detours/include/detours.h"
#include "s30_log.h"
#include "s30_image.h"
#include "s30_pattern.h"
#include "identity.h"
#include "offline.h"

#pragma intrinsic(_ReturnAddress)

static decltype(&CreateProcessA) v_CreateProcessA = CreateProcessA;
static decltype(&CreateProcessW) v_CreateProcessW = CreateProcessW;
static decltype(&ShellExecuteA) v_ShellExecuteA = ShellExecuteA;
static decltype(&ShellExecuteW) v_ShellExecuteW = ShellExecuteW;
static decltype(&ShellExecuteExA) v_ShellExecuteExA = ShellExecuteExA;
static decltype(&ShellExecuteExW) v_ShellExecuteExW = ShellExecuteExW;

static bool Offline_IsPlatformTarget(const char* pszDisplay)
{
	static const char* const s_ppszNames[] =
	{
		"EADesktop",
		"EALaunchHelper",
		"EABackgroundService",
		"EACoreServer",
		"EALocalHostSvc",
		"Origin.exe",
		"OriginClient",
		"EAAppLauncher",
		"link2ea:",
		"origin2:",
		"origin:",
	};
	if (!pszDisplay || !pszDisplay[0])
		return false;
	for (const char* pszName : s_ppszNames)
	{
		if (StrStrIA(pszDisplay, pszName))
			return true;
	}
	return false;
}

// A URL's query carries account parameters; only the scheme and path are logged.
static void Offline_StripQuery(char* pszDisplay)
{
	if (char* const pQuery = strchr(pszDisplay, '?'))
		*pQuery = '\0';
}

static void Offline_Narrow(const wchar_t* pwsz, char* pszOut, int nOut)
{
	pszOut[0] = '\0';
	if (pwsz)
		WideCharToMultiByte(CP_UTF8, 0, pwsz, -1, pszOut, nOut - 1, NULL, NULL);
}

// True when the launch must be refused.
static bool Offline_Check(const char* pszKind, char* pszDisplay, const void* pCaller)
{
	if (!Offline_IsPlatformTarget(pszDisplay))
		return false;
	Offline_StripQuery(pszDisplay);
	char szCaller[MAX_PATH];
	S30Log_FormatAddress(pCaller, szCaller, sizeof(szCaller));
	if (!S30Platform_IsOffline())
	{
		S30Log("[OFFLINE] platform client %s observed (online): %s (caller %s)\n", pszKind, pszDisplay, szCaller);
		return false;
	}
	S30Log("[OFFLINE] BLOCKED platform client %s: %s (caller %s)\n", pszKind, pszDisplay, szCaller);
	return true;
}

static BOOL WINAPI h_CreateProcessA(LPCSTR pszApp, LPSTR pszCmd, LPSECURITY_ATTRIBUTES pProcAttr, LPSECURITY_ATTRIBUTES pThreadAttr,
	BOOL bInherit, DWORD nFlags, LPVOID pEnv, LPCSTR pszDir, LPSTARTUPINFOA pStartup, LPPROCESS_INFORMATION pInfo)
{
	char szDisplay[512] = {};
	const char* const pszSrc = pszApp ? pszApp : pszCmd;
	if (pszSrc)
		strncpy_s(szDisplay, pszSrc, _TRUNCATE);
	if (Offline_Check("spawn", szDisplay, _ReturnAddress()))
	{
		SetLastError(ERROR_ACCESS_DENIED);
		return FALSE;
	}
	return v_CreateProcessA(pszApp, pszCmd, pProcAttr, pThreadAttr, bInherit, nFlags, pEnv, pszDir, pStartup, pInfo);
}

static BOOL WINAPI h_CreateProcessW(LPCWSTR pwszApp, LPWSTR pwszCmd, LPSECURITY_ATTRIBUTES pProcAttr, LPSECURITY_ATTRIBUTES pThreadAttr,
	BOOL bInherit, DWORD nFlags, LPVOID pEnv, LPCWSTR pwszDir, LPSTARTUPINFOW pStartup, LPPROCESS_INFORMATION pInfo)
{
	char szDisplay[512];
	Offline_Narrow(pwszApp ? pwszApp : pwszCmd, szDisplay, sizeof(szDisplay));
	if (Offline_Check("spawn", szDisplay, _ReturnAddress()))
	{
		SetLastError(ERROR_ACCESS_DENIED);
		return FALSE;
	}
	return v_CreateProcessW(pwszApp, pwszCmd, pProcAttr, pThreadAttr, bInherit, nFlags, pEnv, pwszDir, pStartup, pInfo);
}

static HINSTANCE WINAPI h_ShellExecuteA(HWND hWnd, LPCSTR pszOp, LPCSTR pszFile, LPCSTR pszParams, LPCSTR pszDir, INT nShow)
{
	char szDisplay[512] = {};
	if (pszFile)
		strncpy_s(szDisplay, pszFile, _TRUNCATE);
	if (Offline_Check("shell open", szDisplay, _ReturnAddress()))
	{
		SetLastError(ERROR_ACCESS_DENIED);
		return reinterpret_cast<HINSTANCE>(static_cast<INT_PTR>(SE_ERR_ACCESSDENIED));
	}
	return v_ShellExecuteA(hWnd, pszOp, pszFile, pszParams, pszDir, nShow);
}

static HINSTANCE WINAPI h_ShellExecuteW(HWND hWnd, LPCWSTR pwszOp, LPCWSTR pwszFile, LPCWSTR pwszParams, LPCWSTR pwszDir, INT nShow)
{
	char szDisplay[512];
	Offline_Narrow(pwszFile, szDisplay, sizeof(szDisplay));
	if (Offline_Check("shell open", szDisplay, _ReturnAddress()))
	{
		SetLastError(ERROR_ACCESS_DENIED);
		return reinterpret_cast<HINSTANCE>(static_cast<INT_PTR>(SE_ERR_ACCESSDENIED));
	}
	return v_ShellExecuteW(hWnd, pwszOp, pwszFile, pwszParams, pwszDir, nShow);
}

static BOOL WINAPI h_ShellExecuteExA(SHELLEXECUTEINFOA* pInfo)
{
	char szDisplay[512] = {};
	if (pInfo && pInfo->lpFile)
		strncpy_s(szDisplay, pInfo->lpFile, _TRUNCATE);
	if (Offline_Check("shell open", szDisplay, _ReturnAddress()))
	{
		pInfo->hInstApp = reinterpret_cast<HINSTANCE>(static_cast<INT_PTR>(SE_ERR_ACCESSDENIED));
		SetLastError(ERROR_ACCESS_DENIED);
		return FALSE;
	}
	return v_ShellExecuteExA(pInfo);
}

static BOOL WINAPI h_ShellExecuteExW(SHELLEXECUTEINFOW* pInfo)
{
	char szDisplay[512];
	Offline_Narrow(pInfo ? pInfo->lpFile : nullptr, szDisplay, sizeof(szDisplay));
	if (Offline_Check("shell open", szDisplay, _ReturnAddress()))
	{
		pInfo->hInstApp = reinterpret_cast<HINSTANCE>(static_cast<INT_PTR>(SE_ERR_ACCESSDENIED));
		SetLastError(ERROR_ACCESS_DENIED);
		return FALSE;
	}
	return v_ShellExecuteExW(pInfo);
}

//-----------------------------------------------------------------------------
// Steam: the depot exe picks the EA app unless launched with -steam, but its
// Steam Datagram Relay still starts on net_use_valve_relay (default "1") and
// pings Valve relays. The convar's static registrar runs after this early
// init, so its default is repointed at a "0" string in the image: the client
// never starts SDR, and a later `net_use_valve_relay 1` is still honoured.
//-----------------------------------------------------------------------------
struct Offline_Section_t
{
	uint8_t* pStart;
	size_t nSize;
};

static bool Offline_Section(const char* pszName, Offline_Section_t& out)
{
	const uintptr_t nBase = S30Image_Base();
	const auto* pNt = reinterpret_cast<const IMAGE_NT_HEADERS*>(nBase + reinterpret_cast<const IMAGE_DOS_HEADER*>(nBase)->e_lfanew);
	const IMAGE_SECTION_HEADER* pSec = IMAGE_FIRST_SECTION(pNt);
	for (WORD i = 0; i < pNt->FileHeader.NumberOfSections; ++i, ++pSec)
	{
		if (!strncmp(reinterpret_cast<const char*>(pSec->Name), pszName, 8))
		{
			out.pStart = reinterpret_cast<uint8_t*>(nBase + pSec->VirtualAddress);
			out.nSize = pSec->Misc.VirtualSize;
			return true;
		}
	}
	return false;
}

// The address of a NUL-terminated pszText preceded by a NUL (a whole string literal).
static const uint8_t* Offline_FindLiteral(const Offline_Section_t& sec, const char* pszText)
{
	const size_t nLen = strlen(pszText) + 1;
	for (size_t i = 1; i + nLen <= sec.nSize; ++i)
	{
		if (sec.pStart[i - 1] == 0 && !memcmp(sec.pStart + i, pszText, nLen))
			return sec.pStart + i;
	}
	return nullptr;
}

static const uint8_t* Offline_LeaTarget(const uint8_t* pInsn)
{
	int32_t nDisp = 0;
	memcpy(&nDisp, pInsn + 3, sizeof(nDisp));
	return pInsn + 7 + nDisp;
}

bool S30Offline_DisableSteamRelay(void)
{
	Offline_Section_t text = {}, rdata = {};
	if (!Offline_Section(".text", text) || !Offline_Section(".rdata", rdata))
		return false;
	const uint8_t* const pName = Offline_FindLiteral(rdata, "net_use_valve_relay");
	const uint8_t* const pZero = Offline_FindLiteral(rdata, "0");
	if (!pName || !pZero)
	{
		S30Log("[STEAM] net_use_valve_relay %s -- Steam relay left at its default\n", pName ? "has no \"0\" literal" : "not found");
		return false;
	}

	// The registrar loads the name with one rip-relative lea; its default ("1") is
	// loaded into r9 by the lea before it.
	const uint8_t* pNameRef = nullptr;
	int nNameRefs = 0;
	for (size_t i = 0; i + 7 <= text.nSize; ++i)
	{
		const uint8_t* const p = text.pStart + i;
		if ((p[0] == 0x48 || p[0] == 0x4C) && p[1] == 0x8D && (p[2] & 0xC7) == 0x05 && Offline_LeaTarget(p) == pName)
		{
			pNameRef = p;
			++nNameRefs;
		}
	}
	uint8_t* pDefault = nullptr;
	for (const uint8_t* p = pNameRef; nNameRefs == 1 && p && p > pNameRef - 0x300 && p > text.pStart; --p)
	{
		const char* const pszTarget = reinterpret_cast<const char*>(Offline_LeaTarget(p));
		if (p[0] == 0x4C && p[1] == 0x8D && p[2] == 0x0D && reinterpret_cast<const uint8_t*>(pszTarget) >= rdata.pStart
			&& reinterpret_cast<const uint8_t*>(pszTarget) < rdata.pStart + rdata.nSize && !strcmp(pszTarget, "1"))
		{
			pDefault = const_cast<uint8_t*>(p);
			break;
		}
	}
	if (!pDefault)
	{
		S30Log("[STEAM] net_use_valve_relay registrar not matched (%d name refs) -- Steam relay left at its default\n", nNameRefs);
		return false;
	}

	const int64_t nDisp = static_cast<int64_t>(pZero - (pDefault + 7));
	const int32_t nDisp32 = static_cast<int32_t>(nDisp);
	DWORD nOld = 0;
	if (nDisp != nDisp32 || !VirtualProtect(pDefault + 3, 4, PAGE_EXECUTE_READWRITE, &nOld))
		return false;
	memcpy(pDefault + 3, &nDisp32, sizeof(nDisp32));
	VirtualProtect(pDefault + 3, 4, nOld, &nOld);
	FlushInstructionCache(GetCurrentProcess(), pDefault, 7);
	S30Log("[STEAM] net_use_valve_relay defaults to 0 (registrar 0x%llX): no Steam Datagram Relay\n",
		static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(pDefault) - S30Image_Base()));
	return true;
}

// The platform selector reads "-steam" (and only it does): with the literal made
// unmatchable the client always takes the EA app path.
bool S30Offline_DisableSteamPlatform(void)
{
	Offline_Section_t rdata = {};
	if (!Offline_Section(".rdata", rdata))
		return false;
	uint8_t* pFound = nullptr;
	int nFound = 0;
	static const char s_szSteamArg[] = "-steam";
	for (size_t i = 1; i + sizeof(s_szSteamArg) <= rdata.nSize; ++i)
	{
		if (rdata.pStart[i - 1] == 0 && !memcmp(rdata.pStart + i, s_szSteamArg, sizeof(s_szSteamArg)))
		{
			pFound = rdata.pStart + i;
			++nFound;
		}
	}
	DWORD nOld = 0;
	if (nFound != 1 || !VirtualProtect(pFound + 1, 1, PAGE_READWRITE, &nOld))
	{
		S30Log("[STEAM] -steam literal %d matches -- left as is\n", nFound);
		return false;
	}
	pFound[1] = 0x01;
	VirtualProtect(pFound + 1, 1, nOld, &nOld);
	S30Log("[STEAM] -steam disabled: the EA app is the only platform\n");
	return true;
}

bool S30Offline_QuietRulesRead(void)
{
	// mov dl, 1 is the file reader's log channel; channel 9 means no message on failure.
	static const int kChannelImm = 8;
	static const uint8_t kChannelSilent = 9;
	int nMatches = 0;
	uint8_t* const pSite = S30Pattern_FindUnique(
		"4C 89 B5 ?? ?? ?? ?? B2 01 48 C7 44 24 20 02 00 00 00 48 8D 8D ?? ?? ?? ?? E8 ?? ?? ?? ?? 48 8B D8 48 85 C0 0F 84", &nMatches);
	DWORD nOld = 0;
	if (!pSite || !VirtualProtect(pSite + kChannelImm, 1, PAGE_EXECUTE_READWRITE, &nOld))
	{
		S30Log("[OFFLINE] rules file read unresolved (%d match(es)) -- its open failure stays logged\n", nMatches);
		return false;
	}
	pSite[kChannelImm] = kChannelSilent;
	VirtualProtect(pSite + kChannelImm, 1, nOld, &nOld);
	FlushInstructionCache(GetCurrentProcess(), pSite + kChannelImm, 1);
	return true;
}

// Every game URL open comes through here, whether it ends in the Origin overlay, the
// Steam overlay or the system browser.
static void* (*v_OpenWebBrowser)(const char* pszUrl, unsigned int nFlags) = nullptr;

static void* h_OpenWebBrowser(const char* pszUrl, unsigned int)
{
	char szDisplay[512] = {};
	if (pszUrl)
		strncpy_s(szDisplay, pszUrl, _TRUNCATE);
	Offline_StripQuery(szDisplay);
	S30Log("[OFFLINE] web browser open refused: %s\n", szDisplay);
	return nullptr;
}

bool S30Offline_Install(void)
{
	int nBrowserMatches = 0;
	v_OpenWebBrowser = reinterpret_cast<decltype(v_OpenWebBrowser)>(S30Pattern_FindUnique(
		"48 89 5C 24 ?? 48 89 74 24 ?? 57 48 83 EC 30 8B DA 48 8B F1 8B 15 ?? ?? ?? ?? 83 FA 01 0F 85", &nBrowserMatches));
	if (!v_OpenWebBrowser)
		S30Log("[OFFLINE] web browser open unresolved (%d match(es)) -- URLs can still open\n", nBrowserMatches);

	DetourTransactionBegin();
	DetourUpdateThread(GetCurrentThread());
	if (v_OpenWebBrowser)
		DetourAttach(&reinterpret_cast<PVOID&>(v_OpenWebBrowser), h_OpenWebBrowser);
	DetourAttach(&reinterpret_cast<PVOID&>(v_CreateProcessA), h_CreateProcessA);
	DetourAttach(&reinterpret_cast<PVOID&>(v_CreateProcessW), h_CreateProcessW);
	DetourAttach(&reinterpret_cast<PVOID&>(v_ShellExecuteA), h_ShellExecuteA);
	DetourAttach(&reinterpret_cast<PVOID&>(v_ShellExecuteW), h_ShellExecuteW);
	DetourAttach(&reinterpret_cast<PVOID&>(v_ShellExecuteExA), h_ShellExecuteExA);
	DetourAttach(&reinterpret_cast<PVOID&>(v_ShellExecuteExW), h_ShellExecuteExW);
	const LONG nError = DetourTransactionCommit();
	S30Log("[OFFLINE] platform client watchdog %s (commit %ld, %s)\n", nError == NO_ERROR ? "armed" : "FAILED", nError,
		S30Platform_IsOffline() ? "refusing" : "observing");
	return nError == NO_ERROR;
}
