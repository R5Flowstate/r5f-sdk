//=============================================================================//
//
// Purpose: client_s30 log file.
//
// One file per run under platform/logs/client_s30/, opened share-read so it can
// be read while the client runs. Lines are queued and written by one thread, so
// a slow disk never stalls the caller; crash and exit paths call S30Log_Flush.
//
//=============================================================================//
#include <windows.h>
#include <cstdio>
#include <cstdarg>
#include <cstring>
#include <share.h>
#include "s30_log.h"
#include "console.h"

static constexpr int LOG_SINK_COUNT = static_cast<int>(S30LogSink_t::COUNT);
static constexpr size_t LOG_SINK_BUFFER = 1 << 20;
static constexpr DWORD LOG_FLUSH_WAIT_MS = 2000;

struct LogSink_t
{
	FILE* pFile;
	char buffers[2][LOG_SINK_BUFFER];
	size_t nPending; // bytes queued in buffers[nFill]
	int nFill;
};

static LogSink_t s_logSinks[LOG_SINK_COUNT];
static CRITICAL_SECTION s_logLock; // queue state; held for a memcpy only
static CRITICAL_SECTION s_logIoLock; // file writes; always taken before s_logLock
static HANDLE s_hLogWake = NULL;
static HANDLE s_hLogThread = NULL;
static bool s_bLogInit = false;
static ULONGLONG s_nLogStartMs = 0;

static bool Log_ArgIs(const char* pszArg, const size_t nLen, const char* pszWanted)
{
	return strlen(pszWanted) == nLen && !_strnicmp(pszArg, pszWanted, nLen);
}

// Command-line opt-out (-nologfiles or -s30_nologfile): console logging stays,
// the file sink is not opened.
static bool Log_FileOptedOut(void)
{
	const char* psz = GetCommandLineA();
	while (psz && *psz)
	{
		while (*psz == ' ' || *psz == '\t')
			++psz;
		if (!*psz)
			break;
		bool bQuoted = false;
		if (*psz == '"')
		{
			bQuoted = true;
			++psz;
		}
		const char* const pszStart = psz;
		while (*psz && (bQuoted ? *psz != '"' : (*psz != ' ' && *psz != '\t')))
			++psz;
		const size_t nLen = static_cast<size_t>(psz - pszStart);
		if (Log_ArgIs(pszStart, nLen, "-nologfiles") || Log_ArgIs(pszStart, nLen, "-s30_nologfile"))
			return true;
		if (*psz)
			++psz;
	}
	return false;
}

// Caller holds s_logIoLock.
static void Log_Drain(void)
{
	for (LogSink_t& sink : s_logSinks)
	{
		EnterCriticalSection(&s_logLock);
		const char* const pData = sink.buffers[sink.nFill];
		const size_t nBytes = sink.nPending;
		if (nBytes)
		{
			sink.nFill ^= 1;
			sink.nPending = 0;
		}
		LeaveCriticalSection(&s_logLock);
		if (!nBytes || !sink.pFile)
			continue;
		fwrite(pData, 1, nBytes, sink.pFile);
		fflush(sink.pFile);
	}
}

static DWORD WINAPI Log_WriterThread(LPVOID)
{
	for (;;)
	{
		WaitForSingleObject(s_hLogWake, INFINITE);
		EnterCriticalSection(&s_logIoLock);
		Log_Drain();
		LeaveCriticalSection(&s_logIoLock);
	}
}

// The writer can be gone (process detach) while it owns the lock, so the wait is bounded.
static bool Log_AcquireIo(void)
{
	const ULONGLONG nGiveUpMs = GetTickCount64() + LOG_FLUSH_WAIT_MS;
	while (!TryEnterCriticalSection(&s_logIoLock))
	{
		if (GetTickCount64() >= nGiveUpMs)
			return false;
		Sleep(1);
	}
	return true;
}

void S30Log_Flush(void)
{
	if (!s_bLogInit || !Log_AcquireIo())
		return;
	Log_Drain();
	LeaveCriticalSection(&s_logIoLock);
}

bool S30LogSink_Open(const S30LogSink_t eSink, const char* pszPath)
{
	if (!s_bLogInit)
		return false;
	LogSink_t& sink = s_logSinks[static_cast<int>(eSink)];
	if (!sink.pFile)
		sink.pFile = _fsopen(pszPath, "w", _SH_DENYNO);
	return sink.pFile != nullptr;
}

void S30LogSink_Write(const S30LogSink_t eSink, const char* pszLine)
{
	LogSink_t& sink = s_logSinks[static_cast<int>(eSink)];
	if (!s_bLogInit || !sink.pFile)
		return;

	const size_t nBytes = strnlen(pszLine, LOG_SINK_BUFFER);
	for (int i = 0; i < 2; ++i)
	{
		EnterCriticalSection(&s_logLock);
		const bool bFits = sink.nPending + nBytes <= LOG_SINK_BUFFER;
		if (bFits)
		{
			memcpy(sink.buffers[sink.nFill] + sink.nPending, pszLine, nBytes);
			sink.nPending += nBytes;
		}
		LeaveCriticalSection(&s_logLock);
		if (bFits)
			break;
		S30Log_Flush();
	}
	SetEvent(s_hLogWake);
}

void S30Log_Init(void)
{
	if (s_bLogInit)
		return;
	InitializeCriticalSection(&s_logLock);
	InitializeCriticalSection(&s_logIoLock);
	s_hLogWake = CreateEventA(NULL, FALSE, FALSE, NULL);
	s_hLogThread = CreateThread(NULL, 0, Log_WriterThread, NULL, 0, NULL);
	s_nLogStartMs = GetTickCount64();
	s_bLogInit = true;

	if (Log_FileOptedOut())
		return;

	CreateDirectoryA("platform", NULL);
	CreateDirectoryA("platform\\logs", NULL);
	CreateDirectoryA("platform\\logs\\client_s30", NULL);

	SYSTEMTIME st;
	GetLocalTime(&st);
	char szPath[MAX_PATH];
	snprintf(szPath, sizeof(szPath), "platform\\logs\\client_s30\\%04u%02u%02u_%02u%02u%02u.log",
		st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
	S30LogSink_Open(S30LogSink_t::MAIN, szPath);
}

void S30Log_Shutdown(void)
{
	if (!s_bLogInit)
		return;
	S30Log_Flush();
}

static void Log_Write(const bool bConsole, const char* pszFormat, va_list args)
{
	if (!s_bLogInit)
		return;

	char szLine[4096];
	const int nPrefix = snprintf(szLine, sizeof(szLine), "[%9.3f] [%5lu] ",
		(GetTickCount64() - s_nLogStartMs) / 1000.0, GetCurrentThreadId());
	vsnprintf(szLine + nPrefix, sizeof(szLine) - nPrefix, pszFormat, args);

	S30LogSink_Write(S30LogSink_t::MAIN, szLine);
	if (bConsole)
		S30Console_Log(S30LogContext_t::CLIENT, S30LogType_t::LOG_INFO, szLine + nPrefix);
}

void S30Log(const char* pszFormat, ...)
{
	va_list args;
	va_start(args, pszFormat);
	Log_Write(true, pszFormat, args);
	va_end(args);
}

void S30LogFile(const char* pszFormat, ...)
{
	va_list args;
	va_start(args, pszFormat);
	Log_Write(false, pszFormat, args);
	va_end(args);
}

void S30Log_FormatAddress(const void* pAddress, char* pszOut, unsigned long nOut)
{
	HMODULE hModule = NULL;
	pszOut[0] = '\0';
	if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
		reinterpret_cast<LPCSTR>(pAddress), &hModule) && hModule)
	{
		char szPath[MAX_PATH];
		if (GetModuleFileNameA(hModule, szPath, MAX_PATH))
		{
			const char* pszLeaf = strrchr(szPath, '\\');
			snprintf(pszOut, nOut, "%s+0x%llX", pszLeaf ? pszLeaf + 1 : szPath,
				static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(pAddress) - reinterpret_cast<uintptr_t>(hModule)));
			return;
		}
	}
	snprintf(pszOut, nOut, "%p", pAddress);
}
