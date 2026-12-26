#ifndef LOGGER_H
#define LOGGER_H

void EngineLoggerSink(LogType_t logType, LogLevel_t logLevel, eDLL_T context,
	const char* pszLogger, const char* pszFormat, va_list args,
	const UINT exitCode /*= NO_ERROR*/, const char* pszUptimeOverride /*= nullptr*/);

// Sees every line before it is emitted; returning true swallows the line.
typedef bool (*PFN_LogTap)(eDLL_T context, LogType_t logType, const char* pszText, size_t nLen);
extern PFN_LogTap g_LogTap;

// Set by a client process that runs this server on one of its own threads: the console lines go
// straight to its console instead of waiting for an RCON log subscriber.
typedef void (*PFN_HostLogSink)(int nContext, int nLogType, const char* pszText);
DLL_EXPORT void SDK_SetHostLogSink(PFN_HostLogSink pfnSink);

#endif // LOGGER_H
