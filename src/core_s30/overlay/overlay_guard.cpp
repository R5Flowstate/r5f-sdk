//=============================================================================//
//
// Purpose: keep the EA and Discord overlays out of the process. They hook
//          Present and mouse input and conflict with the client's own cursor handling.
//          Opt out with -sdk_allow_igo or -sdk_allow_discord_overlay.
//
//=============================================================================//
#include <windows.h>
#include <cstdint>
#include <cstring>
#include "thirdparty/detours/include/detours.h"
#include "s30_log.h"
#include "s30_pattern.h"
#include "overlay_guard.h"

typedef HMODULE(WINAPI* LoadLibraryA_t)(LPCSTR);
typedef HMODULE(WINAPI* LoadLibraryW_t)(LPCWSTR);
typedef HMODULE(WINAPI* LoadLibraryExA_t)(LPCSTR, HANDLE, DWORD);
typedef HMODULE(WINAPI* LoadLibraryExW_t)(LPCWSTR, HANDLE, DWORD);
typedef int64_t(__fastcall* OverlayStart_t)(void* pThis, uint8_t bUseApi, char bDebug);

static LoadLibraryA_t v_LoadLibraryA = nullptr;
static LoadLibraryW_t v_LoadLibraryW = nullptr;
static LoadLibraryExA_t v_LoadLibraryExA = nullptr;
static LoadLibraryExW_t v_LoadLibraryExW = nullptr;
static OverlayStart_t v_OverlayStart = nullptr;

static bool s_bBlockIgo = true;
static bool s_bBlockDiscord = true;
static volatile LONG s_nBlockedLogs = 0;

static const char* const s_pszStartPattern =
	"48 89 5C 24 08 55 56 57 48 8D AC 24 ?? ?? ?? ?? 48 81 EC ?? ?? ?? ?? 48 8B 05 ?? ?? ?? ?? 48 33 C4 48 89 85 ?? ?? ?? ?? 0F B6 F2";

static const char* OverlayGuard_BaseNameA(const char* const pszPath)
{
	const char* pszBase = pszPath;
	for (const char* p = pszPath; *p; ++p)
	{
		if (*p == '\\' || *p == '/')
			pszBase = p + 1;
	}
	return pszBase;
}

static bool OverlayGuard_IsBlockedA(const char* const pszPath)
{
	if (!pszPath)
		return false;
	const char* const pszBase = OverlayGuard_BaseNameA(pszPath);
	if (s_bBlockIgo && (!_stricmp(pszBase, "IGO64.dll") || !_stricmp(pszBase, "IGO64d.dll")))
		return true;
	return s_bBlockDiscord && !_stricmp(pszBase, "DiscordHook64.dll");
}

static bool OverlayGuard_IsBlockedW(const wchar_t* const pszPath)
{
	if (!pszPath)
		return false;
	char szPath[MAX_PATH * 2];
	if (!WideCharToMultiByte(CP_UTF8, 0, pszPath, -1, szPath, sizeof(szPath), nullptr, nullptr))
		return false;
	return OverlayGuard_IsBlockedA(szPath);
}

static HMODULE OverlayGuard_Refuse(const char* const pszWho)
{
	if (InterlockedIncrement(&s_nBlockedLogs) <= 8)
		S30Log("[OVERLAY-GUARD] blocked %s\n", pszWho);
	SetLastError(ERROR_MOD_NOT_FOUND);
	return nullptr;
}

static HMODULE WINAPI h_LoadLibraryA(LPCSTR pszPath)
{
	if (OverlayGuard_IsBlockedA(pszPath))
		return OverlayGuard_Refuse(OverlayGuard_BaseNameA(pszPath));
	return v_LoadLibraryA(pszPath);
}

static HMODULE WINAPI h_LoadLibraryW(LPCWSTR pszPath)
{
	if (OverlayGuard_IsBlockedW(pszPath))
		return OverlayGuard_Refuse("an overlay module");
	return v_LoadLibraryW(pszPath);
}

static HMODULE WINAPI h_LoadLibraryExA(LPCSTR pszPath, HANDLE hFile, DWORD nFlags)
{
	if (OverlayGuard_IsBlockedA(pszPath))
		return OverlayGuard_Refuse(OverlayGuard_BaseNameA(pszPath));
	return v_LoadLibraryExA(pszPath, hFile, nFlags);
}

static HMODULE WINAPI h_LoadLibraryExW(LPCWSTR pszPath, HANDLE hFile, DWORD nFlags)
{
	if (OverlayGuard_IsBlockedW(pszPath))
		return OverlayGuard_Refuse("an overlay module");
	return v_LoadLibraryExW(pszPath, hFile, nFlags);
}

// 0 is the platform SDK's success code; the caller goes on without an overlay.
static int64_t __fastcall h_OverlayStart(void*, uint8_t, char)
{
	if (InterlockedIncrement(&s_nBlockedLogs) <= 8)
		S30Log("[OVERLAY-GUARD] EA overlay start skipped\n");
	return 0;
}

void S30OverlayGuard_Install(void)
{
	const char* const pszCmd = GetCommandLineA();
	s_bBlockIgo = !strstr(pszCmd, "-sdk_allow_igo");
	s_bBlockDiscord = !strstr(pszCmd, "-sdk_allow_discord_overlay");
	if (!s_bBlockIgo && !s_bBlockDiscord)
	{
		S30Log("[OVERLAY-GUARD] off by command line\n");
		return;
	}

	const HMODULE hKernel = GetModuleHandleA("kernel32.dll");
	v_LoadLibraryA = reinterpret_cast<LoadLibraryA_t>(GetProcAddress(hKernel, "LoadLibraryA"));
	v_LoadLibraryW = reinterpret_cast<LoadLibraryW_t>(GetProcAddress(hKernel, "LoadLibraryW"));
	v_LoadLibraryExA = reinterpret_cast<LoadLibraryExA_t>(GetProcAddress(hKernel, "LoadLibraryExA"));
	v_LoadLibraryExW = reinterpret_cast<LoadLibraryExW_t>(GetProcAddress(hKernel, "LoadLibraryExW"));
	if (!v_LoadLibraryA || !v_LoadLibraryW || !v_LoadLibraryExA || !v_LoadLibraryExW)
	{
		S30Log("[OVERLAY-GUARD] LoadLibrary exports missing -- overlays can load\n");
		return;
	}

	int nMatches = 0;
	uint8_t* const pStart = s_bBlockIgo ? S30Pattern_FindUnique(s_pszStartPattern, &nMatches) : nullptr;
	if (s_bBlockIgo && !pStart)
		S30Log("[OVERLAY-GUARD] EA overlay start not found (%d matches) -- module block still active\n", nMatches);
	v_OverlayStart = reinterpret_cast<OverlayStart_t>(pStart);

	DetourTransactionBegin();
	DetourUpdateThread(GetCurrentThread());
	DetourAttach(&reinterpret_cast<PVOID&>(v_LoadLibraryA), h_LoadLibraryA);
	DetourAttach(&reinterpret_cast<PVOID&>(v_LoadLibraryW), h_LoadLibraryW);
	DetourAttach(&reinterpret_cast<PVOID&>(v_LoadLibraryExA), h_LoadLibraryExA);
	DetourAttach(&reinterpret_cast<PVOID&>(v_LoadLibraryExW), h_LoadLibraryExW);
	if (v_OverlayStart)
		DetourAttach(&reinterpret_cast<PVOID&>(v_OverlayStart), h_OverlayStart);
	const LONG nError = DetourTransactionCommit();
	if (nError != NO_ERROR)
	{
		S30Log("[OVERLAY-GUARD] hooks failed (%ld) -- overlays can load\n", nError);
		return;
	}

	S30Log("[OVERLAY-GUARD] active: EA %s, Discord %s\n", s_bBlockIgo ? "blocked" : "allowed", s_bBlockDiscord ? "blocked" : "allowed");
	if (GetModuleHandleA("IGO64.dll") || GetModuleHandleA("DiscordHook64.dll"))
		S30Log("[OVERLAY-GUARD] an overlay loaded before the guard (IGO64 %d, DiscordHook64 %d)\n",
			GetModuleHandleA("IGO64.dll") != nullptr, GetModuleHandleA("DiscordHook64.dll") != nullptr);
}
