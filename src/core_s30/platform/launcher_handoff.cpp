//=============================================================================//
//
// Purpose: client -> launcher requests over the per-launch handoff pipe.
// The launcher names the pipe in R5F_HANDOFF_PIPE and serves one line per
// request: "join_mods <host[:port]>\n" or "local_options <hz> <cheats>\n".
//
//=============================================================================//
#include <windows.h>
#include <cstdio>
#include <cstring>
#include "launcher_handoff.h"
#include "s30_log.h"

static const char* const kPipeEnv = "R5F_HANDOFF_PIPE";
static const char kPipePrefix[] = "\\\\.\\pipe\\r5f-handoff-";
static const size_t kPipeIdLen = 32;
static const size_t kTargetMax = 255;
static const ULONGLONG kCooldownMs = 3000;

static ULONGLONG s_nLastRequestMs = 0;

// Whoever serves the pipe may identify this process but never act as it.
static const DWORD s_nPipeFlags = SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION;

// The name comes from the environment the launcher gave us; anything but its
// exact shape could point the write at another process's pipe.
static bool Handoff_GetPipe(char* const pszOut, const size_t nSize)
{
	const DWORD nLen = GetEnvironmentVariableA(kPipeEnv, pszOut, static_cast<DWORD>(nSize));
	if (nLen == 0 || nLen >= nSize)
		return false;

	const size_t nPrefix = sizeof(kPipePrefix) - 1;
	if (nLen != nPrefix + kPipeIdLen || strncmp(pszOut, kPipePrefix, nPrefix) != 0)
		return false;

	for (size_t i = nPrefix; i < nLen; ++i)
	{
		const char c = pszOut[i];
		if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f')))
			return false;
	}
	return true;
}

static bool Handoff_TargetOk(const char* const pszTarget)
{
	if (!pszTarget || !pszTarget[0] || strnlen(pszTarget, kTargetMax + 1) > kTargetMax)
		return false;

	for (const unsigned char* p = reinterpret_cast<const unsigned char*>(pszTarget); *p; ++p)
	{
		const unsigned char c = *p;
		const bool bOk = (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z')
			|| c == '.' || c == ':' || c == '[' || c == ']' || c == '-' || c == '_';
		if (!bOk)
			return false;
	}
	return true;
}

static bool Handoff_WriteLine(const char* const pszPipe, const char* const pszLine, const int nLine)
{
	HANDLE hPipe = CreateFileA(pszPipe, GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, s_nPipeFlags, nullptr);
	if (hPipe == INVALID_HANDLE_VALUE && GetLastError() == ERROR_PIPE_BUSY && WaitNamedPipeA(pszPipe, 500))
		hPipe = CreateFileA(pszPipe, GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, s_nPipeFlags, nullptr);
	if (hPipe == INVALID_HANDLE_VALUE)
	{
		S30Log("[LAUNCHER-HANDOFF] launcher pipe unavailable (error %lu)\n", GetLastError());
		return false;
	}

	DWORD nWritten = 0;
	const bool bOk = WriteFile(hPipe, pszLine, static_cast<DWORD>(nLine), &nWritten, nullptr) && nWritten == static_cast<DWORD>(nLine);
	CloseHandle(hPipe);
	return bOk;
}

bool S30LauncherHandoff_SendLocalOptions(const int nTickRate, const int nCheats)
{
	if ((nTickRate != 20 && nTickRate != 60 && nTickRate != 120) || (nCheats != 0 && nCheats != 1))
		return false;

	char szPipe[128];
	if (!Handoff_GetPipe(szPipe, sizeof(szPipe)))
		return false;

	char szLine[48];
	const int nLine = snprintf(szLine, sizeof(szLine), "local_options %d %d\n", nTickRate, nCheats);
	return nLine > 0 && nLine < static_cast<int>(sizeof(szLine)) && Handoff_WriteLine(szPipe, szLine, nLine);
}

bool S30LauncherHandoff_IsAvailable(void)
{
	char szPipe[128];
	return Handoff_GetPipe(szPipe, sizeof(szPipe));
}

bool S30LauncherHandoff_RequestModJoin(const char* const pszTarget)
{
	if (!Handoff_TargetOk(pszTarget))
	{
		S30Log("[LAUNCHER-HANDOFF] refused malformed target\n");
		return false;
	}

	char szPipe[128];
	if (!Handoff_GetPipe(szPipe, sizeof(szPipe)))
	{
		S30Log("[LAUNCHER-HANDOFF] not started by the launcher\n");
		return false;
	}

	const ULONGLONG nNow = GetTickCount64();
	if (s_nLastRequestMs && nNow - s_nLastRequestMs < kCooldownMs)
		return false;
	s_nLastRequestMs = nNow;

	char szLine[kTargetMax + 32];
	const int nLine = snprintf(szLine, sizeof(szLine), "join_mods %s\n", pszTarget);
	const bool bOk = nLine > 0 && nLine < static_cast<int>(sizeof(szLine)) && Handoff_WriteLine(szPipe, szLine, nLine);

	if (bOk)
		S30Log("[LAUNCHER-HANDOFF] asked the launcher to install mods for '%s'\n", pszTarget);
	else
		S30Log("[LAUNCHER-HANDOFF] write failed (error %lu)\n", GetLastError());
	return bOk;
}
