//=============================================================================//
//
// Purpose: Bound the engine's token parser and fail CCommand::Tokenize closed.
//
// The parser stores a break-character token and its terminator without checking
// the room it was given, and the tokenizer spends two bytes of its argv buffer
// on that one input byte. The write offset can therefore pass the end of the
// buffer, where the remaining length is zero or negative and no longer bounds
// the parser. Every token needs room for at least one byte and a terminator.
//
//=============================================================================//
#include <windows.h>
#include <cstdint>
#include "thirdparty/detours/include/detours.h"
#include "tokenize_bounds.h"
#include "s30_log.h"
#include "s30_pattern.h"

static constexpr int64_t kMinTokenRoom = 2;

// CCommand: target at +0x00, argc at +0x04, argv0 size at +0x08, argument buffer
// at +0x10.
static constexpr size_t kCommandTargetOffset = 0x00;
static constexpr size_t kCommandArgcOffset   = 0x04;
static constexpr size_t kCommandArgv0Offset  = 0x08;
static constexpr size_t kCommandBufferOffset = 0x10;

typedef int64_t(__fastcall* PFN_ParseToken)(void* pBuffer, const void* pBreakSet,
	char* pToken, int64_t nMaxLen);
static PFN_ParseToken v_ParseToken = nullptr;

typedef bool(__fastcall* PFN_CCommandTokenize)(void* pCommand, const char* pszCommand,
	const void* pBreakSet);
static PFN_CCommandTokenize v_CCommandTokenize = nullptr;

static thread_local bool t_bTokenRefused = false;

static int64_t __fastcall h_ParseToken(void* pBuffer, const void* pBreakSet,
	char* pToken, int64_t nMaxLen)
{
	if (nMaxLen < kMinTokenRoom)
	{
		t_bTokenRefused = true;

		static volatile LONG s_nWarn = 0;
		const LONG n = InterlockedIncrement(&s_nWarn);
		if (n <= 8)
			S30Log("[CMD-BOUNDS] refused a token with %lld bytes of room (#%ld)\n",
				static_cast<long long>(nMaxLen), n);
		return -1;
	}

	return v_ParseToken(pBuffer, pBreakSet, pToken, nMaxLen);
}

static bool __fastcall h_CCommandTokenize(void* pCommand, const char* pszCommand,
	const void* pBreakSet)
{
	t_bTokenRefused = false;
	const bool bResult = v_CCommandTokenize(pCommand, pszCommand, pBreakSet);
	if (!t_bTokenRefused)
		return bResult;

	// The tokens parsed so far are not a command; leave what the native overflow
	// path leaves.
	char* const pBytes = reinterpret_cast<char*>(pCommand);
	*reinterpret_cast<int*>(pBytes + kCommandTargetOffset) = -1;
	*reinterpret_cast<int*>(pBytes + kCommandArgcOffset) = 0;
	*reinterpret_cast<int64_t*>(pBytes + kCommandArgv0Offset) = 0;
	pBytes[kCommandBufferOffset] = '\0';
	return false;
}

bool S30TokenizeBounds_Install(void)
{
	v_ParseToken = reinterpret_cast<PFN_ParseToken>(S30Pattern_FindUnique(
		"48 89 5C 24 08 48 89 6C 24 18 48 89 74 24 20 48 89 54 24 10 "
		"57 41 54 41 55 41 56 41 57 48 83 EC 20 41 C6 00 00 4D 8B E1 80 79 28 00"));
	v_CCommandTokenize = reinterpret_cast<PFN_CCommandTokenize>(S30Pattern_FindUnique(
		"40 53 57 41 55 41 56 41 57 48 81 EC 80 00 00 00 45 33 ED "
		"C7 01 FF FF FF FF 44 89 69 04 4C 8D 79 10 4C 89 69 08"));

	if (!v_ParseToken || !v_CCommandTokenize)
	{
		S30Log("[CMD-BOUNDS] unresolved (parser %p, tokenize %p) -- tokens are unbounded\n",
			v_ParseToken, v_CCommandTokenize);
		return false;
	}

	DetourTransactionBegin();
	DetourUpdateThread(GetCurrentThread());
	DetourAttach(&reinterpret_cast<PVOID&>(v_ParseToken), h_ParseToken);
	DetourAttach(&reinterpret_cast<PVOID&>(v_CCommandTokenize), h_CCommandTokenize);
	const LONG nError = DetourTransactionCommit();
	if (nError != NO_ERROR)
	{
		S30Log("[CMD-BOUNDS] attach failed (%ld) -- tokens are unbounded\n", nError);
		return false;
	}

	S30Log("[CMD-BOUNDS] token parser bounded\n");
	return true;
}
