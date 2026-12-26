//=============================================================================//
//
// Purpose: capture the S30 engine's log (CLoggingSystem::LogDirect).
//
// S30.1 0x5C6C40, LogDirect(pSystem, channel, severity, color, pszText): writes
// to stdout (+0xFE49 -logtostdout), the -logtofile handle (+0xFE40) and
// OutputDebugStringA (+0xFE38 -logtodebugoutput), then calls every registered
// listener; severity 3 ends the process. *(int*)pSystem is the channel count
// and the channels are 56-byte LoggingChannel_t records from +8
// (id, flags, minimum severity, color, name[32], next), so a channel's name is
// at pSystem + 24 + 56 * channel.
//
//=============================================================================//
#include <windows.h>
#include <shlwapi.h>
#include <cstdio>
#include <cstring>
#include <cstdarg>
#include "thirdparty/detours/include/detours.h"
#include "s30_log.h"
#include "s30_pattern.h"
#include "console.h"
#include "mods.h"
#include "script_print.h"
#include "engine_log.h"

typedef int (*LogDirect_t)(void* pSystem, int nChannel, int nSeverity, int nColor, const char* pszText);

static const char* const s_pszPatternLogDirect =
	"48 89 5C 24 10 48 89 6C 24 18 44 89 4C 24 20 56 57 41 57 48 83 EC 50 48 8B F9 48 63 F2 8B 0D";
// cmp [rdi+0FE49h], r15b -- the -logtostdout check, at +97 from the entry.
static const uint8_t s_expectStdoutCheck[7] = { 0x44, 0x38, 0xBF, 0x49, 0xFE, 0x00, 0x00 };
static const int s_nStdoutCheckOffset = 97;

static LogDirect_t v_LogDirect = nullptr;

// S30.1 0xD39C30, the engine's print dispatcher CoreMsgV(type, fmt, args), behind
// the variadic CoreMsg at 0x269B40 (241 references). Types 0-2 go on to
// LoggingSystem_LogV (0x5C7680), which drops anything below the channel's
// minimum severity -- in the stock build that is nearly everything; 3/4 are formatted
// and dropped; 5 is a fatal Error(); 9 is ignored. Capturing here sees the text
// before any of that filtering.
typedef void (*CoreMsgV_t)(char nType, const char* pszFormat, va_list args);
static const char* const s_pszPatternCoreMsgV =
	"48 89 5C 24 10 48 89 6C 24 18 56 B8 40 27 00 00 E8 ?? ?? ?? ?? 48 2B E0 0F B6 D9 49 8B F0 48 8B EA 80 FB 09 0F 84";
static CoreMsgV_t v_CoreMsgV = nullptr;
// Set while inside CoreMsgV, so its own trip through LogDirect is not logged twice.
static thread_local bool s_bInCoreMsgV = false;

enum : int
{
	LS_MESSAGE = 0,
	LS_WARNING = 1,
	LS_ASSERT = 2,
	LS_ERROR = 3,
};

static const char* EngineLog_ChannelName(void* pSystem, int nChannel)
{
	const int nChannels = *reinterpret_cast<const int*>(pSystem);
	if (nChannel < 0 || nChannel >= nChannels || nChannels > 1024)
		return "?";
	const char* const pszName = reinterpret_cast<const char*>(pSystem) + 24 + 56 * nChannel;
	// Only trust a short, printable, terminated name.
	for (int i = 0; i < 32; ++i)
	{
		if (pszName[i] == '\0')
			return i ? pszName : "?";
		if (pszName[i] < 0x20 || pszName[i] > 0x7E)
			return "?";
	}
	return "?";
}

// The engine's logging channel, by name, as the S21 console context.
static S30LogContext_t EngineLog_ChannelContext(const char* pszChannel)
{
	struct ChannelContext_t { const char* pszName; S30LogContext_t eContext; };
	static const ChannelContext_t s_map[] =
	{
		{ "SCRIPT_SERVER", S30LogContext_t::SCRIPT_SERVER }, { "SCRIPT_CLIENT", S30LogContext_t::SCRIPT_CLIENT },
		{ "SCRIPT_UI", S30LogContext_t::SCRIPT_UI }, { "SERVER", S30LogContext_t::SERVER }, { "CLIENT", S30LogContext_t::CLIENT },
		{ "UI", S30LogContext_t::UI }, { "FILESYSTEM", S30LogContext_t::FS }, { "RTECH", S30LogContext_t::RTECH },
		{ "PAK", S30LogContext_t::RTECH }, { "MATERIAL", S30LogContext_t::MS }, { "RENDER", S30LogContext_t::MS },
		{ "AUDIO", S30LogContext_t::AUDIO }, { "MILES", S30LogContext_t::AUDIO }, { "SOUND", S30LogContext_t::AUDIO },
		{ "VIDEO", S30LogContext_t::VIDEO }, { "BINK", S30LogContext_t::VIDEO },
	};
	for (const ChannelContext_t& e : s_map)
		if (!_stricmp(pszChannel, e.pszName))
			return e.eContext;
	for (const ChannelContext_t& e : s_map)
		if (strlen(e.pszName) > 3 && StrStrIA(pszChannel, e.pszName))
			return e.eContext;
	return S30LogContext_t::ENGINE;
}

// Asset fixups raise "Pak file consistency error" for a guid no loaded pak owns. At that call the
// guid is in rdi and the referencing asset record (guid at +0) in rbp; the engine prints neither.
static const char* const s_pszPatternFixupError =
	"48 8D 15 ?? ?? ?? ?? B9 05 00 00 00 E8 ?? ?? ?? ?? 48 8B 8C 24 88 00 00 00";
static const ptrdiff_t FIXUP_ERROR_RETURN = 0x11;
static uintptr_t s_nFixupErrorReturn = 0;

static void EngineLog_FixupErrorDiag(void)
{
	CONTEXT ctx;
	RtlCaptureContext(&ctx);
	for (int i = 0; i < 4; ++i)
	{
		DWORD64 nImageBase = 0;
		const PRUNTIME_FUNCTION pFunc = RtlLookupFunctionEntry(ctx.Rip, &nImageBase, nullptr);
		if (!pFunc)
			break;
		void* pHandlerData = nullptr;
		DWORD64 nEstablisher = 0;
		RtlVirtualUnwind(UNW_FLAG_NHANDLER, nImageBase, ctx.Rip, pFunc, &ctx, &pHandlerData, &nEstablisher, nullptr);
		if (ctx.Rip != s_nFixupErrorReturn)
			continue;
		uint64_t nAsset = 0;
		if (ctx.Rbp)
			memcpy(&nAsset, reinterpret_cast<const void*>(ctx.Rbp), sizeof(nAsset));
		S30Log("[PAK-FIXUP] unresolved guid 0x%016llX referenced by asset 0x%016llX\n",
			static_cast<unsigned long long>(ctx.Rdi), static_cast<unsigned long long>(nAsset));
		return;
	}
	S30Log("[PAK-FIXUP] consistency error raised outside the asset fixups (guid unknown)\n");
}

// -moddev: script compile/runtime errors logged through the engine logger.
static bool StrContainsCI(const char* const pszText, const char* const pszNeedle)
{
	const size_t nNeedle = strlen(pszNeedle);
	for (const char* p = pszText; *p; ++p)
		if (!_strnicmp(p, pszNeedle, nNeedle))
			return true;
	return false;
}

static void EngineLog_DevScriptError(const char* const pszText)
{
	if (!pszText || !S30Mods_DevMode())
		return;
	if (!StrContainsCI(pszText, ".nut") && !StrContainsCI(pszText, ".gnut"))
		return;
	if (!StrContainsCI(pszText, "error") && !StrContainsCI(pszText, "line"))
		return;
	S30ScriptPrint_NoteErrorText(pszText);
}

static void h_CoreMsgV(char nType, const char* pszFormat, va_list args)
{
	if (nType == 5 && s_nFixupErrorReturn && pszFormat && !strcmp(pszFormat, "PAK_LOAD: Pak file consistency error."))
		EngineLog_FixupErrorDiag();
	if (pszFormat && nType != 9)
	{
		char szText[4096];
		vsnprintf(szText, sizeof(szText), pszFormat, args); // MSVC x64 va_list is a pointer: args stays valid below
		const size_t nLen = strlen(szText);
		const bool bNewline = nLen && szText[nLen - 1] == '\n';
		S30LogFile("[ENGINE][t%d] %s%s", nType, szText, bNewline ? "" : "\n");

		S30LogType_t eType = S30LogType_t::LOG_INFO;
		if (nType == 1)
			eType = S30LogType_t::LOG_WARNING;
		else if (nType == 5 || nType == 6)
			eType = S30LogType_t::LOG_ERROR;
		S30Console_Log(S30LogContext_t::ENGINE, eType, szText);
		EngineLog_DevScriptError(szText);
	}
	s_bInCoreMsgV = true;
	v_CoreMsgV(nType, pszFormat, args);
	s_bInCoreMsgV = false;
}

static int h_LogDirect(void* pSystem, int nChannel, int nSeverity, int nColor, const char* pszText)
{
	if (pszText && !s_bInCoreMsgV)
	{
		const char* const pszChannel = EngineLog_ChannelName(pSystem, nChannel);
		const size_t nLen = strlen(pszText);
		const bool bNewline = nLen && pszText[nLen - 1] == '\n';
		S30LogFile("[ENGINE][%s]%s %s%s", pszChannel, nSeverity == LS_WARNING ? "[W]" : nSeverity >= LS_ASSERT ? "[E]" : "",
			pszText, bNewline ? "" : "\n");

		S30LogType_t eType = S30LogType_t::LOG_INFO;
		if (nSeverity == LS_WARNING)
			eType = S30LogType_t::LOG_WARNING;
		else if (nSeverity >= LS_ASSERT)
			eType = S30LogType_t::LOG_ERROR;
		S30Console_Log(EngineLog_ChannelContext(pszChannel), eType, pszText);
		EngineLog_DevScriptError(pszText);
	}
	return v_LogDirect(pSystem, nChannel, nSeverity, nColor, pszText);
}

// S30.1 0x4165E0 Host_Error(fmt, ...): formats into a stack buffer, runs
// Host_Disconnect (0x271EE0) and longjmps back to the frame loop -- the engine
// prints the text nowhere, so it is logged here.
typedef void (*HostError_t)(const char* pszFormat, ...);
static const char* const s_pszPatternHostError =
	"48 89 4C 24 08 48 89 54 24 10 4C 89 44 24 18 4C 89 4C 24 20 53 57 48 81 EC 38 04 00 00 80 3D ?? ?? ?? ?? 00 48 8B D9 74 14 48 8D 0D";
static HostError_t v_HostError = nullptr;

static void h_HostError(const char* pszFormat, ...)
{
	char szText[1024];
	va_list args;
	va_start(args, pszFormat);
	vsnprintf(szText, sizeof(szText), pszFormat ? pszFormat : "", args);
	va_end(args);
	S30Log("[ENGINE] Host_Error: %s\n", szText);
	v_HostError("%s", szText);
}

// S30.1 0x4164D0 Host_EndGame(bShowMainMenu, fmt, ...): the same, with the
// reason going only to the disconnect printer (0x24C700).
typedef void (*HostEndGame_t)(unsigned char bShowMainMenu, const char* pszFormat, ...);
static const char* const s_pszPatternHostEndGame =
	"48 8B C4 48 89 50 10 4C 89 40 18 4C 89 48 20 53 56 57 48 81 EC 30 04 00 00 48 8B DA 48 8D 70 18 0F B6 F9 E8";
static HostEndGame_t v_HostEndGame = nullptr;

static void h_HostEndGame(unsigned char bShowMainMenu, const char* pszFormat, ...)
{
	char szText[1024];
	va_list args;
	va_start(args, pszFormat);
	vsnprintf(szText, sizeof(szText), pszFormat ? pszFormat : "", args);
	va_end(args);
	S30Log("[ENGINE] Host_EndGame: %s\n", szText);
	v_HostEndGame(bShowMainMenu, "%s", szText);
}

// S30.1 0x251220: the datatable code's warning ("No matching RecvTable ...",
// "SetupClientSendTableHierarchy: ..."), formatted on the stack and dropped.
typedef int (*DataTableWarning_t)(const char* pszFormat, ...);
static const char* const s_pszPatternDataTableWarning =
	"48 89 4C 24 08 48 89 54 24 10 4C 89 44 24 18 4C 89 4C 24 20 53 57 B8 38 10 00 00 E8 ?? ?? ?? ?? 48 2B E0 48 8B D9 48 8D BC 24 58 10 00 00 E8";
static DataTableWarning_t v_DataTableWarning = nullptr;

static int h_DataTableWarning(const char* pszFormat, ...)
{
	char szText[1024];
	va_list args;
	va_start(args, pszFormat);
	vsnprintf(szText, sizeof(szText), pszFormat ? pszFormat : "", args);
	va_end(args);
	const size_t nLen = strlen(szText);
	S30Log("[ENGINE] DataTable: %s%s", szText, nLen && szText[nLen - 1] == '\n' ? "" : "\n");
	return v_DataTableWarning("%s", szText);
}

// Disconnect with a reason (nType, pszSound, fmt, ...): stores the reason the
// error dialog shows, then drops the connection. The engine never logs the text.
typedef __int64 (*Disconnect_t)(unsigned char nType, const char* pszSound, const char* pszFormat, ...);
static const char* const s_pszPatternDisconnect =
	"48 8B C4 4C 89 40 18 4C 89 48 20 48 81 EC 68 04 00 00 48 89 58 F8 49 8B D8 48 89 68 F0 48 89 78 E0 48 8D 78 20 4C 89 78 D0 4C 8B FA E8";
static Disconnect_t v_Disconnect = nullptr;

static __int64 h_Disconnect(unsigned char nType, const char* pszSound, const char* pszFormat, ...)
{
	char szText[1024];
	va_list args;
	va_start(args, pszFormat);
	vsnprintf(szText, sizeof(szText), pszFormat ? pszFormat : "", args);
	va_end(args);
	const size_t nLen = strlen(szText);
	S30Log("[ENGINE] Disconnect: %s%s", szText, nLen && szText[nLen - 1] == '\n' ? "" : "\n");
	char szLine[1100];
	snprintf(szLine, sizeof(szLine), "Disconnect: %s", szText);
	S30Console_Log(S30LogContext_t::CLIENT, S30LogType_t::LOG_ERROR, szLine);
	return v_Disconnect(nType, pszSound, "%s", szText);
}

// Pak teardown of an async load slot (0x168-byte entry: status at +4, name at
// +0x18). The load pump calls it once when a pak lands in LOADED (10) or
// FAILED (14); the unload path calls it for earlier states, which stay silent.
typedef void (*PakLoadFinish_t)(void* pPakInfo);
static const char* const s_pszPatternPakLoadFinish =
	"48 83 EC 68 48 89 5C 24 70 48 8B D9 48 89 6C 24 78 33 ED 48 89 B4 24 80 00 00 00 39 A9 90 00 00 00";
static PakLoadFinish_t v_PakLoadFinish = nullptr;

static void h_PakLoadFinish(void* pPakInfo)
{
	const int nStatus = *reinterpret_cast<int*>(static_cast<char*>(pPakInfo) + 0x4);
	const char* const pszName = *reinterpret_cast<const char**>(static_cast<char*>(pPakInfo) + 0x18);
	if (pszName && (nStatus == 10 || nStatus == 14))
	{
		char szLine[300];
		snprintf(szLine, sizeof(szLine), nStatus == 10 ? "pak loaded. '%s'\n" : "pak load failed. '%s'\n", pszName);
		S30Console_Log(S30LogContext_t::RTECH, nStatus == 10 ? S30LogType_t::LOG_INFO : S30LogType_t::LOG_WARNING, szLine);
		// Also on the log file's clock, where the in-process server's pak lines land too.
		S30LogFile("[PAK-CL] %s", szLine);
	}
	v_PakLoadFinish(pPakInfo);
}

bool S30EngineLog_Install(void)
{
	int nMatches = 0;
	uint8_t* const pTarget = S30Pattern_FindUnique(s_pszPatternLogDirect, &nMatches);
	if (!pTarget || memcmp(pTarget + s_nStdoutCheckOffset, s_expectStdoutCheck, sizeof(s_expectStdoutCheck)) != 0)
	{
		S30Log("[ENGINE-LOG] LogDirect unresolved or body mismatch (matches=%d) -- engine log not captured\n", nMatches);
		return false;
	}

	uint8_t* const pCoreMsgV = S30Pattern_FindUnique(s_pszPatternCoreMsgV, &nMatches);
	if (!pCoreMsgV)
		S30Log("[ENGINE-LOG] CoreMsgV unresolved (matches=%d) -- only LogDirect captured\n", nMatches);
	if (const uint8_t* const pFixup = S30Pattern_FindUnique(s_pszPatternFixupError, &nMatches))
		s_nFixupErrorReturn = reinterpret_cast<uintptr_t>(pFixup) + FIXUP_ERROR_RETURN;
	else
		S30Log("[ENGINE-LOG] pak fixup error site unresolved (matches=%d) -- [PAK-FIXUP] off\n", nMatches);

	v_HostError = reinterpret_cast<HostError_t>(S30Pattern_FindUnique(s_pszPatternHostError, &nMatches));
	if (!v_HostError)
		S30Log("[ENGINE-LOG] Host_Error unresolved (matches=%d)\n", nMatches);
	v_HostEndGame = reinterpret_cast<HostEndGame_t>(S30Pattern_FindUnique(s_pszPatternHostEndGame, &nMatches));
	if (!v_HostEndGame)
		S30Log("[ENGINE-LOG] Host_EndGame unresolved (matches=%d)\n", nMatches);
	v_DataTableWarning = reinterpret_cast<DataTableWarning_t>(S30Pattern_FindUnique(s_pszPatternDataTableWarning, &nMatches));
	if (!v_DataTableWarning)
		S30Log("[ENGINE-LOG] DataTable warning unresolved (matches=%d)\n", nMatches);
	v_PakLoadFinish = reinterpret_cast<PakLoadFinish_t>(S30Pattern_FindUnique(s_pszPatternPakLoadFinish, &nMatches));
	if (!v_PakLoadFinish)
		S30Log("[ENGINE-LOG] pak load finish unresolved (matches=%d) -- no pak load lines\n", nMatches);
	v_Disconnect = reinterpret_cast<Disconnect_t>(S30Pattern_FindUnique(s_pszPatternDisconnect, &nMatches));
	if (!v_Disconnect)
		S30Log("[ENGINE-LOG] disconnect unresolved (matches=%d) -- disconnect reasons not logged\n", nMatches);

	v_LogDirect = reinterpret_cast<LogDirect_t>(pTarget);
	v_CoreMsgV = reinterpret_cast<CoreMsgV_t>(pCoreMsgV);
	DetourTransactionBegin();
	DetourUpdateThread(GetCurrentThread());
	DetourAttach(&reinterpret_cast<PVOID&>(v_LogDirect), h_LogDirect);
	if (v_CoreMsgV)
		DetourAttach(&reinterpret_cast<PVOID&>(v_CoreMsgV), h_CoreMsgV);
	if (v_HostError)
		DetourAttach(&reinterpret_cast<PVOID&>(v_HostError), h_HostError);
	if (v_HostEndGame)
		DetourAttach(&reinterpret_cast<PVOID&>(v_HostEndGame), h_HostEndGame);
	if (v_DataTableWarning)
		DetourAttach(&reinterpret_cast<PVOID&>(v_DataTableWarning), h_DataTableWarning);
	if (v_PakLoadFinish)
		DetourAttach(&reinterpret_cast<PVOID&>(v_PakLoadFinish), h_PakLoadFinish);
	if (v_Disconnect)
		DetourAttach(&reinterpret_cast<PVOID&>(v_Disconnect), h_Disconnect);
	const LONG nError = DetourTransactionCommit();
	S30Log("[ENGINE-LOG] LogDirect @ 0x%llX, CoreMsgV @ 0x%llX %s (commit %ld)\n",
		static_cast<unsigned long long>(S30Pattern_Rva(pTarget)),
		static_cast<unsigned long long>(pCoreMsgV ? S30Pattern_Rva(pCoreMsgV) : 0),
		nError == NO_ERROR ? "hooked" : "FAILED", nError);
	return nError == NO_ERROR;
}
