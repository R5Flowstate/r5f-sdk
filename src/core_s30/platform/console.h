#ifndef CORE_S30_CONSOLE_H
#define CORE_S30_CONSOLE_H
//=============================================================================//
//
// Purpose: SDK terminal console for the S30 client.
//
//=============================================================================//

// The S21 SDK's log contexts and types (dbg.h): a line's "Native(C):" style
// prefix and its color, the same in the terminal and the overlay.
enum class S30LogContext_t : int
{
	SCRIPT_SERVER = -3,
	SCRIPT_CLIENT,
	SCRIPT_UI,
	SERVER,
	CLIENT,
	UI,
	ENGINE,
	FS,
	RTECH,
	MS,
	AUDIO,
	VIDEO,
	NETCON,
	MODSYSTEM,
	STEAM,
	COMMON,
	SYSTEM_WARNING,
	SYSTEM_ERROR,
	NONE,
	BANNER,
};

enum class S30LogType_t : int
{
	LOG_INFO = 0,
	LOG_NET,
	LOG_WARNING,
	LOG_ERROR,
	SQ_INFO,
	SQ_WARNING,
};

// Opens the console window (skipped with -s30_noconsole).
void S30Console_Init(void);
// Starts the input thread; lines go to the engine through Cbuf_AddText.
// Call once Cbuf_AddText is resolved.
void S30Console_StartInput(void);
// One message, possibly several lines. Tagged success chatter ("[TAG] ...")
// stays out of the console as in S21; the caller's log file keeps it.
void S30Console_Log(S30LogContext_t eContext, S30LogType_t eType, const char* pszText);

// Every console line is also kept in a ring of the last lines, which the overlay
// console draws. Visit lines oldest-first under the ring lock (nColor is an ImU32);
// returns the total number of lines ever written (to detect new ones).
typedef void (*S30ConsoleVisit_t)(const char* pszLine, unsigned int nColor, void* pUser);
unsigned long long S30Console_VisitLines(S30ConsoleVisit_t pfnVisit, void* pUser);
// Only lines numbered nSince and later; pnClears receives the clear count, which
// changes whenever S30Console_ClearLines ran.
unsigned long long S30Console_VisitLinesSince(unsigned long long nSince, S30ConsoleVisit_t pfnVisit, void* pUser, unsigned int* pnClears);
void S30Console_ClearLines(void);
// Submits a command line the way the console window does (SDK command or Cbuf_AddText).
void S30Console_Submit(const char* pszLine);
// Straight to the engine command buffer, skipping the SDK dispatcher.
bool S30Console_SendToEngine(const char* pszText);

#endif // CORE_S30_CONSOLE_H
