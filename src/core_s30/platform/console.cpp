//=============================================================================//
//
// Purpose: SDK terminal console for the S30 client.
//
// A Win32 console window, as the S21 client opens in SDK_SetupConsole. Output
// is engine log lines (engine_log_s30) and client_s30's own lines; input is
// read with ReadConsoleA (std::cin misbehaves on injected threads, see S21).
// Every line also goes into a fixed ring the overlay console draws.
//
// Input goes through S30Console_Submit: server-owned lines to the local host
// (hostctl_s30.cpp) when one is attached, then SDK commands (sdk_commands_s30.cpp),
// everything else to the engine's Cbuf_AddText, which takes its own lock.
// Cbuf_AddText on S30.1 is 0x248760, verified against S21 DX12 0x223D90: same
// body, same lock-protected buffer, same 9872-byte per-target stride.
//
//=============================================================================//
#include <windows.h>
#include <cstdio>
#include <cstring>
#include <cstdint>
#include "core/r5dev.h"
#include "s30_log.h"
#include "s30_pattern.h"
#include "concommand.h"
#include "console.h"
#include "hostctl.h"

typedef void (*Cbuf_AddText_t)(int nTarget, const char* pszText, int nSource);

static const char* const s_pszPatternCbufAddText =
	"48 89 5C 24 ?? 48 89 74 24 ?? 57 48 83 EC 20 48 63 D9 41 8B F8 48 8D 0D ?? ?? ?? ?? 48 8B F2 FF 15 ?? ?? ?? ?? 48 8D 05 ?? ?? ?? ?? 41 B9 ?? ?? ?? ??";

extern "C" IMAGE_DOS_HEADER __ImageBase;

static HANDLE s_hConOut = NULL;
// Launcher-hosted session: output and input run over the launcher's pipes instead of the console.
static HANDLE s_hHostOut = NULL;
static HANDLE s_hHostIn = NULL;
static SRWLOCK s_conLock = SRWLOCK_INIT;
static bool s_bConsole = false;
static Cbuf_AddText_t v_Cbuf_AddText = nullptr;

// Overlay ring: the last s_nRingLines lines, fixed storage, no allocation.
static const int s_nRingLines = 2000;
static const int s_nRingLineLen = 512;
static char s_szRing[s_nRingLines][s_nRingLineLen];
static unsigned int s_nRingColor[s_nRingLines];
static unsigned long long s_nRingWritten = 0;
// Lines below the floor were cleared; the written count never goes back.
static unsigned long long s_nRingFloor = 0;
static unsigned int s_nRingClears = 0;
static SRWLOCK s_ringLock = SRWLOCK_INIT;
// A partial line (no newline yet) is held back until it completes.
static char s_szPending[s_nRingLineLen];
static size_t s_nPending = 0;

// SDK commands first (sdk_commands_s30.cpp), then the engine's command buffer.
extern bool S30Commands_Dispatch(const char* pszLine);

static void Console_RingPush(const char* pszText, unsigned int nColor)
{
	AcquireSRWLockExclusive(&s_ringLock);
	for (const char* p = pszText; *p; ++p)
	{
		if (*p == '\r')
			continue;
		if (*p != '\n')
		{
			if (s_nPending < sizeof(s_szPending) - 1)
				s_szPending[s_nPending++] = *p; // an overlong line keeps its head
			continue;
		}
		s_szPending[s_nPending] = '\0';
		const int nSlot = static_cast<int>(s_nRingWritten % s_nRingLines);
		memcpy(s_szRing[nSlot], s_szPending, s_nPending + 1);
		s_nRingColor[nSlot] = nColor;
		++s_nRingWritten;
		s_nPending = 0;
	}
	ReleaseSRWLockExclusive(&s_ringLock);
}

unsigned long long S30Console_VisitLinesSince(unsigned long long nSince, S30ConsoleVisit_t pfnVisit, void* pUser, unsigned int* pnClears)
{
	AcquireSRWLockShared(&s_ringLock);
	const unsigned long long nTotal = s_nRingWritten;
	unsigned long long nFirst = nTotal > s_nRingLines ? nTotal - s_nRingLines : 0;
	if (nFirst < s_nRingFloor)
		nFirst = s_nRingFloor;
	if (nFirst < nSince)
		nFirst = nSince;
	for (unsigned long long i = nFirst; i < nTotal; ++i)
	{
		const int nSlot = static_cast<int>(i % s_nRingLines);
		pfnVisit(s_szRing[nSlot], s_nRingColor[nSlot], pUser);
	}
	if (pnClears)
		*pnClears = s_nRingClears;
	ReleaseSRWLockShared(&s_ringLock);
	return nTotal;
}

unsigned long long S30Console_VisitLines(S30ConsoleVisit_t pfnVisit, void* pUser)
{
	return S30Console_VisitLinesSince(0, pfnVisit, pUser, nullptr);
}

void S30Console_ClearLines(void)
{
	AcquireSRWLockExclusive(&s_ringLock);
	s_nRingFloor = s_nRingWritten;
	++s_nRingClears;
	s_nPending = 0;
	ReleaseSRWLockExclusive(&s_ringLock);
}

static const char s_szHostedPipePrefix[] = "\\\\.\\pipe\\r5f-";

static bool Console_HostedWanted(void)
{
	char szHosted[8] = {};
	return GetEnvironmentVariableA("R5F_HOSTED_CONSOLE", szHosted, sizeof(szHosted)) != 0 && szHosted[0] == '1';
}

// Launcher pipe names are r5f-{con|in}-{s|c}-<id>; only the client letter binds, so a dedi's
// leftover environment can never feed this process.
static HANDLE Console_OpenHostedPipe(const char* pszEnv, DWORD nAccess)
{
	char szRole[8] = {};
	if (GetEnvironmentVariableA("R5F_CONSOLE_ROLE", szRole, sizeof(szRole)) && szRole[0] && (szRole[0] | 32) != 'c')
		return NULL;
	char szPath[MAX_PATH] = {};
	const DWORD n = GetEnvironmentVariableA(pszEnv, szPath, sizeof(szPath));
	if (n == 0 || n >= sizeof(szPath) || strncmp(szPath, s_szHostedPipePrefix, sizeof(s_szHostedPipePrefix) - 1) != 0 ||
		!strstr(szPath, "-c-"))
		return NULL;
	for (int i = 0; i < 40; ++i)
	{
		const HANDLE h = CreateFileA(szPath, nAccess, 0, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
		if (h != INVALID_HANDLE_VALUE)
			return h;
		Sleep(50);
	}
	return NULL;
}

// The launcher starts a hosted process with a hidden show state so the console never flashes. Windows
// applies that state to the first ShowWindow the process makes, which would otherwise be the game window:
// a throwaway window takes it instead.
static void Console_ReleaseHiddenStart(void)
{
	STARTUPINFOA si = {};
	si.cb = sizeof(si);
	GetStartupInfoA(&si);
	if (!(si.dwFlags & STARTF_USESHOWWINDOW))
		return;
	const HWND hWnd = CreateWindowExA(WS_EX_TOOLWINDOW, "STATIC", "", WS_POPUP, 0, 0, 0, 0, NULL, NULL, GetModuleHandleA(NULL), NULL);
	if (!hWnd)
		return;
	ShowWindow(hWnd, SW_SHOWDEFAULT);
	DestroyWindow(hWnd);
}

static void Console_BindHostedSession(void)
{
	if (!Console_HostedWanted())
		return;
	if (const HWND hCon = GetConsoleWindow())
		ShowWindow(hCon, SW_HIDE);
	Console_ReleaseHiddenStart();
	s_hHostOut = Console_OpenHostedPipe("R5F_CONSOLE_PIPE", GENERIC_WRITE);
	s_hHostIn = Console_OpenHostedPipe("R5F_CONSOLE_IN", GENERIC_READ);
	if (!s_hHostOut)
		OutputDebugStringA("R5F S30 hosted console: output pipe not bound\n");
}

void S30Console_Init(void)
{
	if (s_bConsole)
		return;
	if (strstr(GetCommandLineA(), "-s30_noconsole"))
		return;

	FreeConsole();
	if (!AllocConsole())
		return;
	SetConsoleTitleA("R5F S30 Client");
	Console_BindHostedSession();
	s_hConOut = CreateFileA("CONOUT$", GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
	DWORD nMode = 0;
	if (GetConsoleMode(s_hConOut, &nMode))
		SetConsoleMode(s_hConOut, nMode | ENABLE_VIRTUAL_TERMINAL_PROCESSING);
	s_bConsole = true;

	for (const char* pszLine : R5F_EMBLEM)
		S30Console_Log(S30LogContext_t::BANNER, S30LogType_t::LOG_INFO, pszLine);
	const IMAGE_NT_HEADERS* const pNt = reinterpret_cast<const IMAGE_NT_HEADERS*>(
		reinterpret_cast<const uint8_t*>(&__ImageBase) + __ImageBase.e_lfanew);
	char szBanner[128];
	snprintf(szBanner, sizeof(szBanner), "+---- [CLIENT] Apex Legends S30.1 ---------[%010u]--+", pNt->FileHeader.TimeDateStamp);
	S30Console_Log(S30LogContext_t::BANNER, S30LogType_t::LOG_INFO, szBanner);
}

//-----------------------------------------------------------------------------
// Line format as S21: "[uptime] Native(C):text", one color per context, warnings
// and errors recolor the text. Each color is defined once, for the terminal and
// the overlay.
//-----------------------------------------------------------------------------
struct LogColor_t
{
	unsigned char r, g, b;
};

struct LogContextStyle_t
{
	LogColor_t color;
	const char* pszPrefix; // "" for the common/warning/error contexts
};

static const LogColor_t kWarningColor = { 255, 196, 64 };
static const LogColor_t kErrorColor = { 255, 92, 92 };

static LogContextStyle_t Console_Style(S30LogContext_t eContext)
{
	switch (eContext)
	{
	case S30LogContext_t::SCRIPT_SERVER:  return { { 180, 160, 255 }, "Script(S):" };
	case S30LogContext_t::SCRIPT_CLIENT:  return { { 120, 205, 255 }, "Script(C):" };
	case S30LogContext_t::SCRIPT_UI:      return { { 255, 140, 200 }, "Script(U):" };
	case S30LogContext_t::SERVER:         return { { 110, 155, 255 }, "Native(S):" };
	case S30LogContext_t::CLIENT:         return { { 140, 200, 190 }, "Native(C):" };
	case S30LogContext_t::UI:             return { { 225, 130, 170 }, "Native(U):" };
	case S30LogContext_t::ENGINE:         return { { 200, 208, 230 }, "Native(E):" };
	case S30LogContext_t::FS:             return { { 70, 210, 225 }, "Native(F):" };
	case S30LogContext_t::RTECH:          return { { 150, 215, 110 }, "Native(R):" };
	case S30LogContext_t::MS:             return { { 205, 150, 240 }, "Native(M):" };
	case S30LogContext_t::AUDIO:          return { { 255, 160, 100 }, "Native(A):" };
	case S30LogContext_t::VIDEO:          return { { 165, 130, 230 }, "Native(V):" };
	case S30LogContext_t::NETCON:         return { { 175, 182, 210 }, "Netcon(X):" };
	case S30LogContext_t::MODSYSTEM:      return { { 235, 185, 95 }, "Native(M):" };
	case S30LogContext_t::STEAM:          return { { 95, 175, 240 }, "Native(W):" };
	case S30LogContext_t::COMMON:         return { { 255, 205, 165 }, "" };
	case S30LogContext_t::SYSTEM_WARNING: return { kWarningColor, "" };
	case S30LogContext_t::SYSTEM_ERROR:   return { kErrorColor, "" };
	case S30LogContext_t::BANNER:         return { { 90, 160, 255 }, "" };
	default:                              return { { 200, 200, 200 }, "" };
	}
}

// ImU32 (0xAABBGGRR) for the overlay.
static unsigned int Console_Overlay(const LogColor_t& c)
{
	return 0xFF000000u | (static_cast<unsigned int>(c.b) << 16) | (static_cast<unsigned int>(c.g) << 8) | c.r;
}

static void Console_Ansi(const LogColor_t& c, char (&szOut)[32])
{
	snprintf(szOut, sizeof(szOut), "\x1b[38;2;%u;%u;%um", c.r, c.g, c.b);
}

// Script compile lines and SDK "[TAG] ..." success chatter stay in the log file;
// the console keeps failures and untagged lines (the S21 rule).
static bool Console_IsNoise(S30LogContext_t eContext, const char* pszText)
{
	if (eContext == S30LogContext_t::SCRIPT_SERVER || eContext == S30LogContext_t::SCRIPT_CLIENT || eContext == S30LogContext_t::SCRIPT_UI)
		return !strncmp(pszText, "compile scripts/vscripts/", 25);
	if (!strncmp(pszText, "ScriptRemoteServer: registered", 30) || !strncmp(pszText, "ScriptRemoteClient: registered", 30))
		return true;
	if (pszText[0] != '[')
		return false;
	const char* const pszClose = strchr(pszText, ']');
	if (!pszClose || pszClose - pszText < 2 || pszClose - pszText > 64)
		return false;
	if (!strncmp(pszText, "[BRIDGE-READY]", 14) || !strncmp(pszText, "[AUTH]", 6))
		return false;
	static const char* const kKeep[] =
	{
		"FAIL", "FAILED", "unresolved", "CRASH", "FATAL", "DIVERGENT", "OVERRUN", "exception", "not attaching",
		"NON-ZERO", "hold queue full",
	};
	for (const char* pszNeedle : kKeep)
		if (strstr(pszText, pszNeedle))
			return false;
	return true;
}

static ULONGLONG s_nConsoleStartMs = GetTickCount64();
// What a typed SDK command prints is its answer: never filtered as chatter.
static thread_local bool s_bInCommand = false;

void S30Console_Log(S30LogContext_t eContext, S30LogType_t eType, const char* pszText)
{
	if (!pszText)
		return;

	const LogContextStyle_t style = Console_Style(eContext);
	// Script prints arrive with the VM tag already in the text.
	const size_t nTag = strlen(style.pszPrefix);
	if (nTag && !strncmp(pszText, style.pszPrefix, nTag))
		pszText += nTag;
	if (!pszText[0] || (!s_bInCommand && Console_IsNoise(eContext, pszText)))
		return;

	char szPrefixAnsi[32], szBodyAnsi[32];
	Console_Ansi(style.color, szPrefixAnsi);
	szBodyAnsi[0] = '\0';
	unsigned int nOverlay = Console_Overlay(style.color);
	if (eType == S30LogType_t::LOG_WARNING || eType == S30LogType_t::SQ_WARNING)
	{
		Console_Ansi(kWarningColor, szBodyAnsi);
		nOverlay = Console_Overlay(kWarningColor);
	}
	else if (eType == S30LogType_t::LOG_ERROR)
	{
		Console_Ansi(kErrorColor, szBodyAnsi);
		nOverlay = Console_Overlay(kErrorColor);
	}

	char szUptime[32];
	snprintf(szUptime, sizeof(szUptime), "[%.3f] ", (GetTickCount64() - s_nConsoleStartMs) / 1000.0);

	const char* p = pszText;
	while (*p)
	{
		const char* const pEnd = strchr(p, '\n');
		const size_t nLen = pEnd ? static_cast<size_t>(pEnd - p) : strlen(p);
		char szRing[s_nRingLineLen];
		snprintf(szRing, sizeof(szRing), "%s%s%.*s\n", szUptime, style.pszPrefix, static_cast<int>(nLen), p);
		Console_RingPush(szRing, nOverlay);
		if (s_bConsole)
		{
			// The text can come from a server; the terminal interprets escape sequences.
			char szBody[4096];
			const size_t nBody = nLen < sizeof(szBody) ? nLen : sizeof(szBody) - 1;
			for (size_t i = 0; i < nBody; ++i)
				szBody[i] = p[i] == 0x1B ? '?' : p[i];
			char szTerm[4400];
			const int nTerm = snprintf(szTerm, sizeof(szTerm), "%s%s%s%s%.*s\x1b[0m\n", szUptime, szPrefixAnsi, style.pszPrefix,
				szBodyAnsi, static_cast<int>(nBody), szBody);
			const DWORD nBytes = static_cast<DWORD>(nTerm > 0 && nTerm < static_cast<int>(sizeof(szTerm)) ? nTerm : strlen(szTerm));
			AcquireSRWLockExclusive(&s_conLock);
			DWORD nWritten = 0;
			if (s_hHostOut)
				WriteFile(s_hHostOut, szTerm, nBytes, &nWritten, NULL);
			else
				WriteConsoleA(s_hConOut, szTerm, nBytes, &nWritten, NULL);
			ReleaseSRWLockExclusive(&s_conLock);
		}
		if (!pEnd)
			break;
		p = pEnd + 1;
	}
}

bool S30Console_SendToEngine(const char* pszText)
{
	if (!v_Cbuf_AddText)
		return false;
	char szLine[1024];
	snprintf(szLine, sizeof(szLine), "%s\n", pszText);
	v_Cbuf_AddText(0 /*CBUF_FIRST_PLAYER*/, szLine, 0 /*kCommandSrcCode*/);
	return true;
}

void S30Console_Submit(const char* pszLine)
{
	char szLine[1024];
	size_t n = strlen(pszLine);
	if (n > sizeof(szLine) - 2)
		n = sizeof(szLine) - 2;
	memcpy(szLine, pszLine, n);
	while (n > 0 && (szLine[n - 1] == '\n' || szLine[n - 1] == '\r' || szLine[n - 1] == ' '))
		--n;
	if (n == 0)
		return;
	szLine[n] = '\0';

	S30Log("] %s\n", szLine);
	// Before SDK dispatch: the SDK's own "script" is the not-hosting fallback.
	if (S30HostCtl_ForwardLine(szLine))
		return;
	s_bInCommand = true;
	const bool bHandled = S30Commands_Dispatch(szLine);
	s_bInCommand = false;
	if (bHandled)
		return;
	if (!v_Cbuf_AddText)
	{
		S30Log("[CONSOLE] Cbuf_AddText unresolved -- command not sent\n");
		return;
	}
	strcat_s(szLine, "\n");
	v_Cbuf_AddText(0 /*CBUF_FIRST_PLAYER*/, szLine, 0 /*kCommandSrcCode*/);
}

static DWORD WINAPI Console_HostedInputThread(LPVOID)
{
	char szLine[1024];
	size_t nLine = 0;
	char chunk[512];
	DWORD nRead = 0;
	while (ReadFile(s_hHostIn, chunk, sizeof(chunk), &nRead, NULL) && nRead > 0)
	{
		for (DWORD i = 0; i < nRead; ++i)
		{
			if (chunk[i] != '\n')
			{
				if (nLine < sizeof(szLine) - 1)
					szLine[nLine++] = chunk[i];
				continue;
			}
			szLine[nLine] = '\0';
			S30Console_Submit(szLine);
			nLine = 0;
		}
	}
	return 0;
}

static DWORD WINAPI Console_InputThread(LPVOID)
{
	const HANDLE hIn = CreateFileA("CONIN$", GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
	char szLine[1024];
	for (;;)
	{
		DWORD nRead = 0;
		if (!ReadConsoleA(hIn, szLine, sizeof(szLine) - 1, &nRead, NULL))
			break;
		szLine[nRead] = '\0';
		S30Console_Submit(szLine);
	}
	return 0;
}

// -s30_selftest: 20 s after start, run commands through the same path the
// console uses. The stock S30 build compiles echo's body out, so the observable check
// is quit: the [EXIT] line in the log (with the dispatch frames) proves that
// a console line reached the engine and ran.
static DWORD WINAPI Console_SelfTestThread(LPVOID)
{
	Sleep(20000);
	S30Console_Submit("sdk_status");
	S30Console_Submit("echo [S30-SELFTEST] console command reached the engine");
	Sleep(5000);
	S30Console_Submit("quit");
	return 0;
}

// Command drop file: every 500 ms, platform/s30_commands.txt (if present) is
// read, deleted, and each line submitted like console input. Lets tools on this
// machine drive the client without window focus.
static DWORD WINAPI Console_DropFileThread(LPVOID)
{
	static const char s_szDropFile[] = "platform\\s30_commands.txt";
	static const char s_szTaken[] = "platform\\s30_commands.taken";
	for (;;)
	{
		Sleep(500);
		// Rename first, so a writer still filling the file never loses lines.
		if (!MoveFileExA(s_szDropFile, s_szTaken, MOVEFILE_REPLACE_EXISTING))
			continue;
		FILE* pFile = nullptr;
		if (fopen_s(&pFile, s_szTaken, "r") || !pFile)
			continue;
		char szLine[1024];
		while (fgets(szLine, sizeof(szLine), pFile))
			S30Console_Submit(szLine);
		fclose(pFile);
		DeleteFileA(s_szTaken);
	}
}

static bool Console_LaunchedForTools(void)
{
	const char* const pszLine = GetCommandLineA();
	static const char* const s_pszFlags[] = { "-devsdk", "-agentlink" };
	for (const char* pszFlag : s_pszFlags)
	{
		const size_t nLen = strlen(pszFlag);
		for (const char* p = strstr(pszLine, pszFlag); p; p = strstr(p + 1, pszFlag))
			if ((p == pszLine || p[-1] == ' ') && (!p[nLen] || p[nLen] == ' '))
				return true;
	}
	return false;
}

void S30Console_StartInput(void)
{
	if (Console_LaunchedForTools())
		CloseHandle(CreateThread(NULL, 0, Console_DropFileThread, NULL, 0, NULL));

	int nMatches = 0;
	v_Cbuf_AddText = reinterpret_cast<Cbuf_AddText_t>(S30Pattern_FindUnique(s_pszPatternCbufAddText, &nMatches));
	if (!v_Cbuf_AddText)
	{
		S30Log("[CONSOLE] Cbuf_AddText unresolved (matches=%d) -- console is output-only\n", nMatches);
		return;
	}
	S30Log("[CONSOLE] Cbuf_AddText @ 0x%llX\n",
		static_cast<unsigned long long>(S30Pattern_Rva(reinterpret_cast<void*>(v_Cbuf_AddText))));
	if (s_hHostIn)
		CloseHandle(CreateThread(NULL, 0, Console_HostedInputThread, NULL, 0, NULL));
	else if (s_bConsole)
		CloseHandle(CreateThread(NULL, 0, Console_InputThread, NULL, 0, NULL));
	if (strstr(GetCommandLineA(), "-s30_selftest"))
		CloseHandle(CreateThread(NULL, 0, Console_SelfTestThread, NULL, 0, NULL));
}
