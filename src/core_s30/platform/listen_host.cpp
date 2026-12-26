//=============================================================================//
//
// Purpose: Runs the server engine inside the client process for a local match.
//
// The server image is r5apex_ds.exe loaded as a DLL on its own thread, with
// server.dll attached to it. Each image keeps its own statics, so the two
// engines only meet at process-wide state, which the import redirects below
// keep apart. Nothing starts until a local match is asked for.
//
// Who can reach this: the local player, through Play or a local match; a server
// cannot. Largest input: the argument string local_lobby_s30.cpp builds from
// validated identifiers. Thread: Boot on the caller's, the rest on the host thread.
//
//=============================================================================//
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <cstdarg>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include "thirdparty/detours/include/detours.h"
#include "hostctl.h"
#include "listen_host.h"
#include "net_guard.h"
#include "s30_log.h"

static const char* const kHostedImageName = "r5apex_listen_host.dll";

namespace
{
	// SizeOfStackReserve of r5apex_ds.exe; this thread stands in for its main thread.
	constexpr SIZE_T kHostStackReserve = 0x7A1200;
	constexpr uint64_t kHostedImageBase = 0x7E0000000000ull;

	constexpr LONGLONG kMaxServerImageBytes = 256ll * 1024 * 1024;
	constexpr int kMaxImportDescriptors = 64;
	constexpr int kMaxImportsPerDll = 8192;

	enum eHostState : LONG
	{
		HOST_IDLE = 0,
		HOST_BOOTING,
		HOST_RUNNING,
		HOST_EXITED,
		HOST_FAILED
	};

	volatile LONG s_nState = HOST_IDLE;
	volatile LONG s_nExitCode = 0;
	ULONGLONG s_ullStartMs = 0;


	HMODULE s_hGame = nullptr;
	wchar_t s_szRoot[MAX_PATH];
	wchar_t s_szExePathW[MAX_PATH];
	char s_szExePathA[MAX_PATH];
	char s_szCmdA[1024];
	wchar_t s_szCmdW[1024];

	int (*v_ServerLauncherMain)(HINSTANCE, HINSTANCE, LPSTR, int) = nullptr;

	DWORD s_nTlsSlot = 0;
	thread_local void* t_pClientTlsBlock = nullptr;

	struct ThreadStart_s
	{
		LPTHREAD_START_ROUTINE m_pfnStart;
		LPVOID m_pArg;
	};

	struct TimerStart_s
	{
		WAITORTIMERCALLBACK m_pfnCallback;
		PVOID m_pArg;
	};
}

//-----------------------------------------------------------------------------
// The server image reads its thread-locals from TLS slot 0, not its assigned
// slot, as an exe may. Slot 0 belongs to the client exe here, so every thread
// that runs server code points slot 0 at the server's block.
//-----------------------------------------------------------------------------
static void** Host_TlsArray(void)
{
	return reinterpret_cast<void**>(__readgsqword(0x58)); // TEB ThreadLocalStoragePointer
}

static bool Host_EnterServerTls(void)
{
	if (t_pClientTlsBlock)
		return false;

	void** const ppTls = Host_TlsArray();
	t_pClientTlsBlock = ppTls[0];
	ppTls[0] = ppTls[s_nTlsSlot];
	return true;
}

static void Host_LeaveServerTls(void)
{
	if (!t_pClientTlsBlock)
		return;

	Host_TlsArray()[0] = t_pClientTlsBlock;
	t_pClientTlsBlock = nullptr;
}

// Logging runs client exe code, which needs slot 0 back for the duration.
static void Host_Warn(const char* const pszFormat, ...)
{
	char szLine[512];
	va_list args;
	va_start(args, pszFormat);
	vsnprintf(szLine, sizeof(szLine), pszFormat, args);
	va_end(args);

	void** const ppTls = Host_TlsArray();
	if (t_pClientTlsBlock)
		ppTls[0] = t_pClientTlsBlock;
	S30Log("%s", szLine);
	if (t_pClientTlsBlock)
		ppTls[0] = ppTls[s_nTlsSlot];
}

// Runs on server threads, from inside the server's logger.
static void Host_LogSink(const int nContext, const int nLogType, const char* const pszText)
{
	void** const ppTls = Host_TlsArray();
	if (t_pClientTlsBlock)
		ppTls[0] = t_pClientTlsBlock;
	S30HostCtl_LogServerLine(nContext, nLogType, pszText);
	if (t_pClientTlsBlock)
		ppTls[0] = ppTls[s_nTlsSlot];
}

//-----------------------------------------------------------------------------
// Process-identity stubs, seen only through the server images' import tables.
//-----------------------------------------------------------------------------
static void Host_LeaveThread(const UINT nCode, const char* const pszHow)
{
	InterlockedExchange(&s_nExitCode, static_cast<LONG>(nCode));
	InterlockedExchange(&s_nState, HOST_EXITED);
	Host_Warn("[LISTEN-HOST] server called %s(%u) on thread %lu; server is gone, the game stays up\n",
		pszHow, nCode, GetCurrentThreadId());
	Host_LeaveServerTls();
	ExitThread(nCode);
}

static LPSTR WINAPI Stub_GetCommandLineA(void)
{
	return s_szCmdA;
}

static LPWSTR WINAPI Stub_GetCommandLineW(void)
{
	return s_szCmdW;
}

// A dedicated server finds no other game exe in its process; keep that true.
template <typename CharT>
static bool Host_ResolveModuleName(const CharT* const pszName, HMODULE* const phOut)
{
	if (!pszName)
	{
		*phOut = s_hGame;
		return true;
	}

	char szLeaf[64];
	size_t n = 0;
	for (const CharT* p = pszName; *p; ++p)
	{
		if (*p == '\\' || *p == '/')
		{
			n = 0;
			continue;
		}
		if (n + 1 < sizeof(szLeaf))
			szLeaf[n++] = static_cast<char>(*p);
	}
	szLeaf[n] = '\0';

	if (_stricmp(szLeaf, "r5apex_ds.exe") == 0 || _stricmp(szLeaf, "r5apex_ds") == 0)
	{
		*phOut = s_hGame;
		return true;
	}
	if (_strnicmp(szLeaf, "r5apex", 6) == 0 && _stricmp(szLeaf, kHostedImageName) != 0)
	{
		*phOut = nullptr;
		SetLastError(ERROR_MOD_NOT_FOUND);
		return true;
	}
	return false;
}

static HMODULE WINAPI Stub_GetModuleHandleA(LPCSTR pszName)
{
	HMODULE h;
	return Host_ResolveModuleName(pszName, &h) ? h : GetModuleHandleA(pszName);
}

static HMODULE WINAPI Stub_GetModuleHandleW(LPCWSTR pszName)
{
	HMODULE h;
	return Host_ResolveModuleName(pszName, &h) ? h : GetModuleHandleW(pszName);
}

static BOOL WINAPI Stub_GetModuleHandleExA(DWORD nFlags, LPCSTR pszName, HMODULE* phOut)
{
	HMODULE h;
	if (!(nFlags & GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS) && phOut && Host_ResolveModuleName(pszName, &h))
	{
		*phOut = h;
		return h != nullptr;
	}
	return GetModuleHandleExA(nFlags, pszName, phOut);
}

static BOOL WINAPI Stub_GetModuleHandleExW(DWORD nFlags, LPCWSTR pszName, HMODULE* phOut)
{
	HMODULE h;
	if (!(nFlags & GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS) && phOut && Host_ResolveModuleName(pszName, &h))
	{
		*phOut = h;
		return h != nullptr;
	}
	return GetModuleHandleExW(nFlags, pszName, phOut);
}

static DWORD WINAPI Stub_GetModuleFileNameA(HMODULE hModule, LPSTR pszOut, DWORD nSize)
{
	if (hModule && hModule != s_hGame)
		return GetModuleFileNameA(hModule, pszOut, nSize);
	if (!pszOut || !nSize)
	{
		SetLastError(ERROR_INSUFFICIENT_BUFFER);
		return 0;
	}
	const DWORD nLen = static_cast<DWORD>(strlen(s_szExePathA));
	const DWORD nCopy = nLen < nSize ? nLen : nSize - 1;
	memcpy(pszOut, s_szExePathA, nCopy);
	pszOut[nCopy] = '\0';
	if (nLen >= nSize)
	{
		SetLastError(ERROR_INSUFFICIENT_BUFFER);
		return nSize;
	}
	return nLen;
}

static DWORD WINAPI Stub_GetModuleFileNameW(HMODULE hModule, LPWSTR pszOut, DWORD nSize)
{
	if (hModule && hModule != s_hGame)
		return GetModuleFileNameW(hModule, pszOut, nSize);
	if (!pszOut || !nSize)
	{
		SetLastError(ERROR_INSUFFICIENT_BUFFER);
		return 0;
	}
	const DWORD nLen = static_cast<DWORD>(wcslen(s_szExePathW));
	const DWORD nCopy = nLen < nSize ? nLen : nSize - 1;
	wmemcpy(pszOut, s_szExePathW, nCopy);
	pszOut[nCopy] = L'\0';
	if (nLen >= nSize)
	{
		SetLastError(ERROR_INSUFFICIENT_BUFFER);
		return nSize;
	}
	return nLen;
}

static VOID WINAPI Stub_ExitProcess(UINT nCode)
{
	Host_LeaveThread(nCode, "ExitProcess");
}

static BOOL WINAPI Stub_TerminateProcess(HANDLE hProcess, UINT nCode)
{
	if (hProcess == GetCurrentProcess() || GetProcessId(hProcess) == GetCurrentProcessId())
		Host_LeaveThread(nCode, "TerminateProcess");
	return TerminateProcess(hProcess, nCode);
}

static DWORD WINAPI Host_ServerThreadEntry(LPVOID pParam)
{
	const ThreadStart_s start = *static_cast<const ThreadStart_s*>(pParam);
	HeapFree(GetProcessHeap(), 0, pParam);

	Host_EnterServerTls();
	const DWORD nResult = start.m_pfnStart(start.m_pArg);
	Host_LeaveServerTls();
	return nResult;
}

static HANDLE WINAPI Stub_CreateThread(LPSECURITY_ATTRIBUTES pAttributes, SIZE_T nStackSize, LPTHREAD_START_ROUTINE pfnStart,
	LPVOID pArg, DWORD nFlags, LPDWORD pnThreadId)
{
	ThreadStart_s* const pStart = static_cast<ThreadStart_s*>(HeapAlloc(GetProcessHeap(), 0, sizeof(ThreadStart_s)));
	if (!pStart)
	{
		SetLastError(ERROR_NOT_ENOUGH_MEMORY);
		return nullptr;
	}
	pStart->m_pfnStart = pfnStart;
	pStart->m_pArg = pArg;

	const HANDLE hThread = CreateThread(pAttributes, nStackSize, &Host_ServerThreadEntry, pStart, nFlags, pnThreadId);
	if (!hThread)
		HeapFree(GetProcessHeap(), 0, pStart);
	return hThread;
}

static VOID WINAPI Stub_ExitThread(DWORD nCode)
{
	Host_LeaveServerTls();
	ExitThread(nCode);
}

static VOID WINAPI Stub_FreeLibraryAndExitThread(HMODULE hModule, DWORD nCode)
{
	Host_LeaveServerTls();
	FreeLibraryAndExitThread(hModule, nCode);
}

// Timer callbacks run on shared OS pool threads, so slot 0 goes back after each one.
static VOID CALLBACK Host_ServerTimerEntry(PVOID pParam, BOOLEAN bFired)
{
	const TimerStart_s* const pStart = static_cast<const TimerStart_s*>(pParam);
	const bool bEntered = Host_EnterServerTls();
	pStart->m_pfnCallback(pStart->m_pArg, bFired);
	if (bEntered)
		Host_LeaveServerTls();
}

static BOOL WINAPI Stub_CreateTimerQueueTimer(PHANDLE phTimer, HANDLE hQueue, WAITORTIMERCALLBACK pfnCallback, PVOID pArg,
	DWORD nDueMs, DWORD nPeriodMs, ULONG nFlags)
{
	TimerStart_s* const pStart = static_cast<TimerStart_s*>(HeapAlloc(GetProcessHeap(), 0, sizeof(TimerStart_s)));
	if (!pStart)
	{
		SetLastError(ERROR_NOT_ENOUGH_MEMORY);
		return FALSE;
	}
	pStart->m_pfnCallback = pfnCallback;
	pStart->m_pArg = pArg;

	const BOOL bOk = CreateTimerQueueTimer(phTimer, hQueue, &Host_ServerTimerEntry, pStart, nDueMs, nPeriodMs, nFlags);
	if (!bOk)
		HeapFree(GetProcessHeap(), 0, pStart);
	return bOk;
}

static LPTOP_LEVEL_EXCEPTION_FILTER WINAPI Stub_SetUnhandledExceptionFilter(LPTOP_LEVEL_EXCEPTION_FILTER)
{
	return nullptr;
}

static BOOL WINAPI Stub_SetPriorityClass(HANDLE, DWORD)
{
	return TRUE;
}

static BOOL WINAPI Stub_SetProcessAffinityMask(HANDLE, DWORD_PTR)
{
	return TRUE;
}

static BOOL WINAPI Stub_SetStdHandle(DWORD, HANDLE)
{
	return TRUE;
}

static BOOL WINAPI Stub_ShowWindow(HWND, int)
{
	return FALSE;
}

// The cursor and focus belong to the game window; the host's window is never shown.
static void Host_LogCursorCall(const char* const pszName)
{
	static volatile LONG s_nLogged = 0;
	if (InterlockedIncrement(&s_nLogged) <= 32)
		S30LogFile("[CURSOR] listen host called %s, ignored\n", pszName);
}

static BOOL WINAPI Stub_SetCursorPos(int x, int y)
{
	static volatile LONG s_nLogged = 0;
	if (InterlockedIncrement(&s_nLogged) <= 8)
		S30LogFile("[CURSOR] listen host SetCursorPos(%d, %d), ignored\n", x, y);
	return TRUE;
}

static BOOL WINAPI Stub_ClipCursor(const RECT* pRect)
{
	Host_LogCursorCall(pRect ? "ClipCursor(rect)" : "ClipCursor(null)");
	return TRUE;
}

static HWND WINAPI Stub_SetCapture(HWND)
{
	Host_LogCursorCall("SetCapture");
	return nullptr;
}

static BOOL WINAPI Stub_ReleaseCapture(void)
{
	Host_LogCursorCall("ReleaseCapture");
	return TRUE;
}

static int WINAPI Stub_ShowCursor(BOOL)
{
	Host_LogCursorCall("ShowCursor");
	return 0;
}

static HCURSOR WINAPI Stub_SetCursor(HCURSOR)
{
	Host_LogCursorCall("SetCursor");
	return nullptr;
}

static BOOL WINAPI Stub_SetForegroundWindow(HWND)
{
	Host_LogCursorCall("SetForegroundWindow");
	return TRUE;
}

static HWND WINAPI Stub_CreateWindowExA(DWORD nExStyle, LPCSTR pszClass, LPCSTR pszName, DWORD nStyle,
	int x, int y, int w, int h, HWND hParent, HMENU hMenu, HINSTANCE hInst, LPVOID pParam)
{
	return CreateWindowExA(nExStyle, pszClass, pszName, nStyle & ~WS_VISIBLE, x, y, w, h, hParent, hMenu, hInst, pParam);
}

//-----------------------------------------------------------------------------
// Matches slots by resolved address, not import name, so ordinal imports count.
//-----------------------------------------------------------------------------
struct ImportRedirect_s
{
	const char* m_pszDll;
	const char* m_pszName;
	void*       m_pStub;  // nullptr: the unhooked socket entry
};

static const ImportRedirect_s s_redirects[] =
{
	{ "kernel32.dll", "GetCommandLineA",            reinterpret_cast<void*>(&Stub_GetCommandLineA) },
	{ "kernel32.dll", "GetCommandLineW",            reinterpret_cast<void*>(&Stub_GetCommandLineW) },
	{ "kernel32.dll", "GetModuleHandleA",           reinterpret_cast<void*>(&Stub_GetModuleHandleA) },
	{ "kernel32.dll", "GetModuleHandleW",           reinterpret_cast<void*>(&Stub_GetModuleHandleW) },
	{ "kernel32.dll", "GetModuleHandleExA",         reinterpret_cast<void*>(&Stub_GetModuleHandleExA) },
	{ "kernel32.dll", "GetModuleHandleExW",         reinterpret_cast<void*>(&Stub_GetModuleHandleExW) },
	{ "kernel32.dll", "GetModuleFileNameA",         reinterpret_cast<void*>(&Stub_GetModuleFileNameA) },
	{ "kernel32.dll", "GetModuleFileNameW",         reinterpret_cast<void*>(&Stub_GetModuleFileNameW) },
	{ "kernel32.dll", "ExitProcess",                reinterpret_cast<void*>(&Stub_ExitProcess) },
	{ "kernel32.dll", "TerminateProcess",           reinterpret_cast<void*>(&Stub_TerminateProcess) },
	{ "kernel32.dll", "CreateThread",               reinterpret_cast<void*>(&Stub_CreateThread) },
	{ "kernel32.dll", "ExitThread",                 reinterpret_cast<void*>(&Stub_ExitThread) },
	{ "kernel32.dll", "FreeLibraryAndExitThread",   reinterpret_cast<void*>(&Stub_FreeLibraryAndExitThread) },
	{ "kernel32.dll", "CreateTimerQueueTimer",      reinterpret_cast<void*>(&Stub_CreateTimerQueueTimer) },
	{ "kernel32.dll", "SetUnhandledExceptionFilter", reinterpret_cast<void*>(&Stub_SetUnhandledExceptionFilter) },
	{ "kernel32.dll", "SetPriorityClass",           reinterpret_cast<void*>(&Stub_SetPriorityClass) },
	{ "kernel32.dll", "SetProcessAffinityMask",     reinterpret_cast<void*>(&Stub_SetProcessAffinityMask) },
	{ "kernel32.dll", "SetStdHandle",               reinterpret_cast<void*>(&Stub_SetStdHandle) },
	{ "user32.dll",   "ShowWindow",                 reinterpret_cast<void*>(&Stub_ShowWindow) },
	{ "user32.dll",   "CreateWindowExA",            reinterpret_cast<void*>(&Stub_CreateWindowExA) },
	{ "user32.dll",   "SetCursorPos",               reinterpret_cast<void*>(&Stub_SetCursorPos) },
	{ "user32.dll",   "ClipCursor",                 reinterpret_cast<void*>(&Stub_ClipCursor) },
	{ "user32.dll",   "SetCapture",                 reinterpret_cast<void*>(&Stub_SetCapture) },
	{ "user32.dll",   "ReleaseCapture",             reinterpret_cast<void*>(&Stub_ReleaseCapture) },
	{ "user32.dll",   "ShowCursor",                 reinterpret_cast<void*>(&Stub_ShowCursor) },
	{ "user32.dll",   "SetCursor",                  reinterpret_cast<void*>(&Stub_SetCursor) },
	{ "user32.dll",   "SetForegroundWindow",        reinterpret_cast<void*>(&Stub_SetForegroundWindow) },
	{ "ws2_32.dll",   "WSASocketW",                 nullptr },
	{ "ws2_32.dll",   "sendto",                     nullptr },
	{ "ws2_32.dll",   "WSASendTo",                  nullptr },
	{ "ws2_32.dll",   "recvfrom",                   nullptr },
	{ "ws2_32.dll",   "WSARecvFrom",                nullptr },
	{ "ws2_32.dll",   "connect",                    nullptr },
	{ "ws2_32.dll",   "WSAConnect",                 nullptr },
	{ "ws2_32.dll",   "getaddrinfo",                nullptr },
	{ "ws2_32.dll",   "GetAddrInfoW",               nullptr },
	{ "ws2_32.dll",   "GetAddrInfoExW",             nullptr },
	{ "ws2_32.dll",   "gethostbyname",              nullptr },
	{ "ws2_32.dll",   "WSAIoctl",                   nullptr },
};

static const IMAGE_NT_HEADERS64* Host_NtHeaders(const HMODULE hImage)
{
	const uint8_t* const pBase = reinterpret_cast<const uint8_t*>(hImage);
	return reinterpret_cast<const IMAGE_NT_HEADERS64*>(pBase + reinterpret_cast<const IMAGE_DOS_HEADER*>(pBase)->e_lfanew);
}

static void* Host_FindExport(const HMODULE hImage, const char* const pszName)
{
	const uint8_t* const pBase = reinterpret_cast<const uint8_t*>(hImage);
	const IMAGE_DATA_DIRECTORY& dir = Host_NtHeaders(hImage)->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT];
	if (!dir.VirtualAddress)
		return nullptr;

	const IMAGE_EXPORT_DIRECTORY* const pExports = reinterpret_cast<const IMAGE_EXPORT_DIRECTORY*>(pBase + dir.VirtualAddress);
	const DWORD* const pNames = reinterpret_cast<const DWORD*>(pBase + pExports->AddressOfNames);
	const WORD* const pOrdinals = reinterpret_cast<const WORD*>(pBase + pExports->AddressOfNameOrdinals);
	const DWORD* const pFuncs = reinterpret_cast<const DWORD*>(pBase + pExports->AddressOfFunctions);
	for (DWORD i = 0; i < pExports->NumberOfNames; ++i)
	{
		if (!strcmp(reinterpret_cast<const char*>(pBase + pNames[i]), pszName))
			return const_cast<uint8_t*>(pBase + pFuncs[pOrdinals[i]]);
	}
	return nullptr;
}

static int Host_RedirectImports(const HMODULE hImage, const char* const pszWhat)
{
	const size_t nRedirects = _countof(s_redirects);
	void* from[_countof(s_redirects)];
	void* to[_countof(s_redirects)];
	for (size_t i = 0; i < nRedirects; ++i)
	{
		const HMODULE hDll = GetModuleHandleA(s_redirects[i].m_pszDll);
		from[i] = hDll ? reinterpret_cast<void*>(GetProcAddress(hDll, s_redirects[i].m_pszName)) : nullptr;
		to[i] = s_redirects[i].m_pStub ? s_redirects[i].m_pStub : S30NetGuard_GetRawFn(s_redirects[i].m_pszName);
	}

	const uint8_t* const pBase = reinterpret_cast<const uint8_t*>(hImage);
	const IMAGE_NT_HEADERS64* const pNt = Host_NtHeaders(hImage);
	const IMAGE_DATA_DIRECTORY& dir = pNt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
	if (!dir.VirtualAddress)
		return 0;

	int nPatched = 0;
	const IMAGE_IMPORT_DESCRIPTOR* pDesc = reinterpret_cast<const IMAGE_IMPORT_DESCRIPTOR*>(pBase + dir.VirtualAddress);
	for (int d = 0; d < kMaxImportDescriptors && pDesc->Name; ++d, ++pDesc)
	{
		void** ppSlot = reinterpret_cast<void**>(const_cast<uint8_t*>(pBase) + pDesc->FirstThunk);
		for (int s = 0; s < kMaxImportsPerDll && *ppSlot; ++s, ++ppSlot)
		{
			for (size_t i = 0; i < nRedirects; ++i)
			{
				if (!from[i] || !to[i] || *ppSlot != from[i])
					continue;

				DWORD nOld = 0;
				if (VirtualProtect(ppSlot, sizeof(void*), PAGE_READWRITE, &nOld))
				{
					*ppSlot = to[i];
					VirtualProtect(ppSlot, sizeof(void*), nOld, &nOld);
					++nPatched;
				}
				break;
			}
		}
	}

	Host_Warn("[LISTEN-HOST] %s: %d imports redirected\n", pszWhat, nPatched);
	return nPatched;
}

//-----------------------------------------------------------------------------
// r5apex_ds.exe as a DLL: DLL flag set, no entry point, no loader.dll import.
//-----------------------------------------------------------------------------
static bool Host_ReadFile(const wchar_t* const pszPath, uint8_t** const ppOut, DWORD* const pnSize)
{
	const HANDLE hFile = CreateFileW(pszPath, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr,
		OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
	if (hFile == INVALID_HANDLE_VALUE)
		return false;

	LARGE_INTEGER size;
	bool bOk = GetFileSizeEx(hFile, &size) && size.QuadPart > 0 && size.QuadPart <= kMaxServerImageBytes;
	uint8_t* pData = nullptr;
	if (bOk)
	{
		pData = static_cast<uint8_t*>(VirtualAlloc(nullptr, static_cast<SIZE_T>(size.QuadPart), MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
		DWORD nRead = 0;
		bOk = pData && ReadFile(hFile, pData, static_cast<DWORD>(size.QuadPart), &nRead, nullptr)
			&& nRead == static_cast<DWORD>(size.QuadPart);
	}
	CloseHandle(hFile);

	if (!bOk)
	{
		if (pData)
			VirtualFree(pData, 0, MEM_RELEASE);
		return false;
	}
	*ppOut = pData;
	*pnSize = static_cast<DWORD>(size.QuadPart);
	return true;
}

static const uint8_t* Host_RvaToFile(const uint8_t* const pData, const DWORD nSize, const IMAGE_NT_HEADERS64* const pNt,
	const DWORD nRva, const DWORD nNeed)
{
	const IMAGE_SECTION_HEADER* pSec = IMAGE_FIRST_SECTION(pNt);
	for (WORD i = 0; i < pNt->FileHeader.NumberOfSections; ++i, ++pSec)
	{
		if (nRva < pSec->VirtualAddress || nRva - pSec->VirtualAddress >= pSec->SizeOfRawData)
			continue;
		const uint64_t nOff = static_cast<uint64_t>(pSec->PointerToRawData) + (nRva - pSec->VirtualAddress);
		return (nOff + nNeed <= nSize) ? pData + nOff : nullptr;
	}
	return nullptr;
}

// Hooks and grown tables must land within 2 GB of the image, so it goes where the
// client's reservations are not. Randomization is off; the loader still relocates if taken.
static bool Host_RebaseImage(uint8_t* const pData, const DWORD nSize, IMAGE_NT_HEADERS64* const pNt)
{
	const uint64_t nDelta = kHostedImageBase - pNt->OptionalHeader.ImageBase;
	const IMAGE_DATA_DIRECTORY& dir = pNt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_BASERELOC];

	DWORD nOffset = 0;
	while (nOffset + sizeof(IMAGE_BASE_RELOCATION) <= dir.Size)
	{
		const IMAGE_BASE_RELOCATION* const pBlock = reinterpret_cast<const IMAGE_BASE_RELOCATION*>(
			Host_RvaToFile(pData, nSize, pNt, dir.VirtualAddress + nOffset, sizeof(IMAGE_BASE_RELOCATION)));
		if (!pBlock || pBlock->SizeOfBlock < sizeof(IMAGE_BASE_RELOCATION) || pBlock->SizeOfBlock > dir.Size - nOffset)
			return false;

		const DWORD nEntries = (pBlock->SizeOfBlock - sizeof(IMAGE_BASE_RELOCATION)) / sizeof(WORD);
		const WORD* const pEntries = reinterpret_cast<const WORD*>(
			Host_RvaToFile(pData, nSize, pNt, dir.VirtualAddress + nOffset + sizeof(IMAGE_BASE_RELOCATION), nEntries * sizeof(WORD)));
		if (nEntries && !pEntries)
			return false;

		for (DWORD i = 0; i < nEntries; ++i)
		{
			const WORD nType = pEntries[i] >> 12;
			if (nType == IMAGE_REL_BASED_ABSOLUTE)
				continue;
			if (nType != IMAGE_REL_BASED_DIR64)
				return false;

			// Targets past the file's raw data are zero-filled at load, and never hold a pointer yet.
			uint8_t* const pTarget = const_cast<uint8_t*>(Host_RvaToFile(pData, nSize, pNt, pBlock->VirtualAddress + (pEntries[i] & 0xFFF), sizeof(uint64_t)));
			if (!pTarget)
				continue;
			uint64_t nValue;
			memcpy(&nValue, pTarget, sizeof(nValue));
			nValue += nDelta;
			memcpy(pTarget, &nValue, sizeof(nValue));
		}
		nOffset += pBlock->SizeOfBlock;
	}

	pNt->OptionalHeader.ImageBase = kHostedImageBase;
	pNt->OptionalHeader.DllCharacteristics &= ~(IMAGE_DLLCHARACTERISTICS_DYNAMIC_BASE);
	return true;
}

static bool Host_DeriveImage(uint8_t* const pData, const DWORD nSize, DWORD* const pnEntryRva)
{
	if (nSize < sizeof(IMAGE_DOS_HEADER))
		return false;
	const IMAGE_DOS_HEADER* const pDos = reinterpret_cast<const IMAGE_DOS_HEADER*>(pData);
	if (pDos->e_magic != IMAGE_DOS_SIGNATURE || pDos->e_lfanew <= 0
		|| static_cast<uint64_t>(pDos->e_lfanew) + sizeof(IMAGE_NT_HEADERS64) > nSize)
		return false;

	IMAGE_NT_HEADERS64* const pNt = reinterpret_cast<IMAGE_NT_HEADERS64*>(pData + pDos->e_lfanew);
	if (pNt->Signature != IMAGE_NT_SIGNATURE || pNt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC)
		return false;

	const uint64_t nSecEnd = static_cast<uint64_t>(pDos->e_lfanew) + offsetof(IMAGE_NT_HEADERS64, OptionalHeader)
		+ pNt->FileHeader.SizeOfOptionalHeader + static_cast<uint64_t>(pNt->FileHeader.NumberOfSections) * sizeof(IMAGE_SECTION_HEADER);
	if (nSecEnd > nSize)
		return false;

	*pnEntryRva = pNt->OptionalHeader.AddressOfEntryPoint;
	pNt->FileHeader.Characteristics |= IMAGE_FILE_DLL;
	pNt->OptionalHeader.AddressOfEntryPoint = 0;
	pNt->OptionalHeader.CheckSum = 0;

	// loader.dll would boot the SDK a second time for the client's role.
	const DWORD nImportRva = pNt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT].VirtualAddress;
	IMAGE_IMPORT_DESCRIPTOR* const pFirst = const_cast<IMAGE_IMPORT_DESCRIPTOR*>(
		reinterpret_cast<const IMAGE_IMPORT_DESCRIPTOR*>(Host_RvaToFile(pData, nSize, pNt, nImportRva, sizeof(IMAGE_IMPORT_DESCRIPTOR))));
	if (!pFirst)
		return false;

	int nKept = 0;
	for (int i = 0; i < kMaxImportDescriptors; ++i)
	{
		// The table can sit at the very end of the file, so check entry by entry.
		if (!Host_RvaToFile(pData, nSize, pNt, nImportRva + i * static_cast<DWORD>(sizeof(IMAGE_IMPORT_DESCRIPTOR)), sizeof(IMAGE_IMPORT_DESCRIPTOR)))
			return false;
		if (!pFirst[i].Name)
			break;

		const char* const pszName = reinterpret_cast<const char*>(Host_RvaToFile(pData, nSize, pNt, pFirst[i].Name, 1));
		if (!pszName)
			return false;
		const size_t nLeft = nSize - static_cast<size_t>(pszName - reinterpret_cast<const char*>(pData));
		if (nLeft < 11 || _strnicmp(pszName, "loader.dll", 11) != 0)
			pFirst[nKept++] = pFirst[i];
	}
	memset(&pFirst[nKept], 0, sizeof(IMAGE_IMPORT_DESCRIPTOR));
	return Host_RebaseImage(pData, nSize, pNt);
}

static bool Host_WriteImage(const wchar_t* const pszPath, const uint8_t* const pData, const DWORD nSize)
{
	uint8_t* pExisting = nullptr;
	DWORD nExisting = 0;
	if (Host_ReadFile(pszPath, &pExisting, &nExisting))
	{
		const bool bSame = nExisting == nSize && memcmp(pExisting, pData, nSize) == 0;
		VirtualFree(pExisting, 0, MEM_RELEASE);
		if (bSame)
			return true;
	}

	wchar_t szTemp[MAX_PATH];
	if (_snwprintf_s(szTemp, _countof(szTemp), _TRUNCATE, L"%s.%lu.tmp", pszPath, GetCurrentProcessId()) < 0)
		return false;

	const HANDLE hFile = CreateFileW(szTemp, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
	if (hFile == INVALID_HANDLE_VALUE)
		return false;
	DWORD nWritten = 0;
	const BOOL bWrote = WriteFile(hFile, pData, nSize, &nWritten, nullptr);
	CloseHandle(hFile);

	if (!bWrote || nWritten != nSize || !MoveFileExW(szTemp, pszPath, MOVEFILE_REPLACE_EXISTING))
	{
		DeleteFileW(szTemp);
		return false;
	}
	return true;
}

static bool Host_BuildImage(const wchar_t* const pszImage, DWORD* const pnEntryRva)
{
	uint8_t* pData = nullptr;
	DWORD nSize = 0;
	if (!Host_ReadFile(s_szExePathW, &pData, &nSize))
	{
		Host_Warn("[LISTEN-HOST] cannot read r5apex_ds.exe gle=%lu\n", GetLastError());
		return false;
	}

	bool bOk = Host_DeriveImage(pData, nSize, pnEntryRva);
	if (!bOk)
		Host_Warn("[LISTEN-HOST] r5apex_ds.exe is not a usable image\n");
	else if (!Host_WriteImage(pszImage, pData, nSize))
	{
		Host_Warn("[LISTEN-HOST] cannot write the server image gle=%lu\n", GetLastError());
		bOk = false;
	}
	VirtualFree(pData, 0, MEM_RELEASE);
	return bOk;
}

//-----------------------------------------------------------------------------
// Host thread
//-----------------------------------------------------------------------------
static void Host_Fail(const char* const pszWhy)
{
	Host_Warn("[LISTEN-HOST] start failed: %s (gle=%lu)\n", pszWhy, GetLastError());
	InterlockedExchange(&s_nState, HOST_FAILED);
}

static int Host_LauncherMain(HINSTANCE hInstance, HINSTANCE hPrev, LPSTR lpCmdLine, int nShowCmd)
{
	wchar_t szServerDll[MAX_PATH];
	if (_snwprintf_s(szServerDll, _countof(szServerDll), _TRUNCATE, L"%sserver.dll", s_szRoot) < 0)
	{
		Host_Fail("server.dll path too long");
		return 1;
	}

	const HMODULE hSdk = LoadLibraryExW(szServerDll, nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
	if (!hSdk)
	{
		Host_Fail("cannot load server.dll");
		return 1;
	}

	typedef void (*PFN_SDK_Init)(void);
	const PFN_SDK_Init pfnInit = reinterpret_cast<PFN_SDK_Init>(GetProcAddress(hSdk, "SDK_Init"));
	if (!pfnInit)
	{
		Host_Fail("server.dll has no SDK_Init");
		return 1;
	}

	if (Host_RedirectImports(hSdk, "server.dll") <= 0)
	{
		Host_Fail("no server.dll imports redirected");
		return 1;
	}

	// Without it the server's lines reach this console only once its RCON is up.
	typedef void (*PFN_SDK_SetHostLogSink)(void (*)(int, int, const char*));
	const PFN_SDK_SetHostLogSink pfnSetSink = reinterpret_cast<PFN_SDK_SetHostLogSink>(GetProcAddress(hSdk, "SDK_SetHostLogSink"));
	if (pfnSetSink)
		pfnSetSink(&Host_LogSink);
	else
		Host_Warn("[LISTEN-HOST] server.dll has no SDK_SetHostLogSink; its console shows once the server is ready\n");

	pfnInit();
	InterlockedExchange(&s_nState, HOST_RUNNING);
	Host_Warn("[LISTEN-HOST] server SDK up in %llu ms\n", GetTickCount64() - s_ullStartMs);
	return v_ServerLauncherMain(hInstance, hPrev, lpCmdLine, nShowCmd);
}

static DWORD WINAPI Host_ThreadMain(LPVOID)
{
	wchar_t szImage[MAX_PATH];
	char szImageLeaf[64];
	snprintf(szImageLeaf, sizeof(szImageLeaf), "%s", kHostedImageName);
	if (_snwprintf_s(szImage, _countof(szImage), _TRUNCATE, L"%s%hs", s_szRoot, szImageLeaf) < 0)
	{
		Host_Fail("image path too long");
		return 1;
	}

	DWORD nEntryRva = 0;
	if (!Host_BuildImage(szImage, &nEntryRva))
	{
		Host_Fail("no server image");
		return 1;
	}

	// Imports are OS-only, so nothing resolves from the game folder.
	s_hGame = LoadLibraryExW(szImage, nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
	if (!s_hGame)
	{
		Host_Fail("cannot load the server image");
		return 1;
	}

	const IMAGE_NT_HEADERS64* const pNt = Host_NtHeaders(s_hGame);
	const IMAGE_DATA_DIRECTORY& tlsDir = pNt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_TLS];
	if (!tlsDir.VirtualAddress)
	{
		Host_Fail("server image has no TLS directory");
		return 1;
	}
	const IMAGE_TLS_DIRECTORY64* const pTls = reinterpret_cast<const IMAGE_TLS_DIRECTORY64*>(
		reinterpret_cast<const uint8_t*>(s_hGame) + tlsDir.VirtualAddress);
	s_nTlsSlot = *reinterpret_cast<const DWORD*>(pTls->AddressOfIndex);
	if (!s_nTlsSlot)
	{
		Host_Fail("server image holds TLS slot 0");
		return 1;
	}

	if (Host_RedirectImports(s_hGame, "server image") <= 0)
	{
		Host_Fail("no server image imports redirected");
		return 1;
	}

	// The export names are unsorted, so GetProcAddress's binary search misses this one.
	v_ServerLauncherMain = reinterpret_cast<int (*)(HINSTANCE, HINSTANCE, LPSTR, int)>(Host_FindExport(s_hGame, "LauncherMain"));
	if (!v_ServerLauncherMain)
	{
		Host_Fail("server image has no LauncherMain");
		return 1;
	}

	DetourTransactionBegin();
	DetourUpdateThread(GetCurrentThread());
	DetourAttach(&reinterpret_cast<PVOID&>(v_ServerLauncherMain), reinterpret_cast<PVOID>(&Host_LauncherMain));
	const LONG nDetour = DetourTransactionCommit();
	if (nDetour != NO_ERROR)
	{
		Host_Warn("[LISTEN-HOST] LauncherMain gate failed hr=%ld\n", nDetour);
		Host_Fail("LauncherMain gate");
		return 1;
	}

	Host_Warn("[LISTEN-HOST] server image at %p, entering\n", static_cast<void*>(s_hGame));

	// The real entry runs the image's CRT startup, which then calls LauncherMain.
	typedef int (*PFN_ImageEntry)(void);
	const PFN_ImageEntry pfnEntry = reinterpret_cast<PFN_ImageEntry>(reinterpret_cast<uint8_t*>(s_hGame) + nEntryRva);
	Host_EnterServerTls();
	const int nResult = pfnEntry();
	Host_LeaveThread(static_cast<UINT>(nResult), "entry return");
	return static_cast<DWORD>(nResult);
}

//-----------------------------------------------------------------------------
// Main thread
//-----------------------------------------------------------------------------
bool S30ListenHost_IsAlive(void)
{
	return s_nState == HOST_BOOTING || s_nState == HOST_RUNNING;
}

bool S30ListenHost_CanBoot(void)
{
	return s_nState == HOST_IDLE;
}

HANDLE S30ListenHost_Boot(const char* const pszServerArgs, const int nGamePort, const int nRconPort,
	const char* const pszRconPass, const char* const pszReadyEvent)
{
	if (s_nState != HOST_IDLE)
		return nullptr;

	const DWORD nExe = GetModuleFileNameW(nullptr, s_szRoot, MAX_PATH);
	if (nExe == 0 || nExe >= MAX_PATH)
		return nullptr;
	for (DWORD i = nExe; i > 0; --i)
	{
		if (s_szRoot[i - 1] == L'\\' || s_szRoot[i - 1] == L'/')
		{
			s_szRoot[i] = L'\0';
			break;
		}
	}

	if (_snwprintf_s(s_szExePathW, _countof(s_szExePathW), _TRUNCATE, L"%sr5apex_ds.exe", s_szRoot) < 0
		|| !WideCharToMultiByte(CP_ACP, 0, s_szExePathW, -1, s_szExePathA, sizeof(s_szExePathA), nullptr, nullptr))
	{
		S30Log("[LISTEN-HOST] install path too long\n");
		return nullptr;
	}

	const char* const pszClientCmd = GetCommandLineA();
	const bool bLogFiles = pszClientCmd && (strstr(pszClientCmd, "-devsdk") || strstr(pszClientCmd, "-dev ")
		|| strstr(pszClientCmd, "-developer") || strstr(pszClientCmd, "-logfiles"));

	const int nCmd = snprintf(s_szCmdA, sizeof(s_szCmdA), "\"%s\"%s %s", s_szExePathA, bLogFiles ? " -logfiles" : "", pszServerArgs);
	if (nCmd < 0 || nCmd >= static_cast<int>(sizeof(s_szCmdA))
		|| !MultiByteToWideChar(CP_ACP, 0, s_szCmdA, -1, s_szCmdW, _countof(s_szCmdW)))
	{
		S30Log("[LISTEN-HOST] command line too long\n");
		return nullptr;
	}

	// The client latched these at boot; the server reads them when it starts and
	// wipes the password.
	char szPort[16];
	snprintf(szPort, sizeof(szPort), "%d", nRconPort);
	SetEnvironmentVariableA("VPROJECT", "1");
	SetEnvironmentVariableA("R5F_HOST_READY", pszReadyEvent);
	SetEnvironmentVariableA("FROM_R5F_LAUNCHER", "1");
	SetEnvironmentVariableA("R5F_LOCAL_RCON", pszRconPass);
	SetEnvironmentVariableA("R5F_LOCAL_RCON_PORT", szPort);
	SetEnvironmentVariableA("R5F_HOSTED_CONSOLE", nullptr);

	s_ullStartMs = GetTickCount64();
	InterlockedExchange(&s_nState, HOST_BOOTING);
	const HANDLE hThread = CreateThread(nullptr, kHostStackReserve, &Host_ThreadMain, nullptr, STACK_SIZE_PARAM_IS_A_RESERVATION, nullptr);
	if (!hThread)
	{
		S30Log("[LISTEN-HOST] thread failed gle=%lu\n", GetLastError());
		SetEnvironmentVariableA("R5F_LOCAL_RCON", nullptr);
		InterlockedExchange(&s_nState, HOST_FAILED);
		return nullptr;
	}

	S30Log("[LISTEN-HOST] starting port=%d\n", nGamePort);
	return hThread;
}
