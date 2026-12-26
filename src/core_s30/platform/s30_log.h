#ifndef CORE_S30_LOG_H
#define CORE_S30_LOG_H
//=============================================================================//
//
// Purpose: client_s30 log file (platform/logs/client_s30/<time>.log).
//
//=============================================================================//

void S30Log_Init(void);
void S30Log_Shutdown(void);
// Writes every queued line before returning. Call on paths that end the process.
void S30Log_Flush(void);

enum class S30LogSink_t
{
	MAIN = 0,
	PRED_DIFF,
	COUNT
};
bool S30LogSink_Open(S30LogSink_t eSink, const char* pszPath);
void S30LogSink_Write(S30LogSink_t eSink, const char* pszLine);
// File + SDK console.
void S30Log(const char* pszFormat, ...);
// File only (lines the console already shows in their own form, e.g. engine log).
void S30LogFile(const char* pszFormat, ...);

// Module + offset of an address ("r5apex_dx12.exe+0x588C50"), for blame lines.
void S30Log_FormatAddress(const void* pAddress, char* pszOut, unsigned long nOut);

#endif // CORE_S30_LOG_H
