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
#include "core/stdafx.h"
#include "tier0/dbg.h"
#include "tier0/module.h"
#include "tier1/convar.h"
#include "public/tier0/memaddr.h"
#include "thirdparty/detours/include/detours.h"
#include "net_cmd_tokenize.h"

#include <cstdint>

static constexpr int64_t kMinTokenRoom = 2;

// CCommand: target at +0x00, argc at +0x04, argv0 size at +0x08, argument buffer
// at +0x10.
static constexpr size_t kCommandTargetOffset = 0x00;
static constexpr size_t kCommandArgcOffset   = 0x04;
static constexpr size_t kCommandArgv0Offset  = 0x08;
static constexpr size_t kCommandBufferOffset = 0x10;

static ConVar sdk_tokenize_bounds("sdk_tokenize_bounds", "1",
	FCVAR_DEVELOPMENTONLY,
	"Refuse a token with no room for itself and a terminator. 0 = native parser.");

typedef int64_t(__fastcall* PFN_ParseToken)(void* pBuffer, const void* pBreakSet,
	char* pToken, int64_t nMaxLen);
static PFN_ParseToken v_ParseToken = nullptr;

typedef bool(__fastcall* PFN_CCommandTokenize)(void* pCommand, const char* pszCommand);
static PFN_CCommandTokenize v_CCommandTokenize = nullptr;

static thread_local bool t_bTokenRefused = false;

static int64_t __fastcall Hook_ParseToken(void* pBuffer, const void* pBreakSet,
	char* pToken, int64_t nMaxLen)
{
	if (nMaxLen < kMinTokenRoom && sdk_tokenize_bounds.GetBool())
	{
		t_bTokenRefused = true;

		static volatile LONG s_nWarn = 0;
		const LONG n = InterlockedIncrement(&s_nWarn);
		if (n <= 8)
		{
			Warning(eDLL_T::ENGINE,
				"[CMD-BOUNDS] refused a token with %lld bytes of room (#%ld)\n",
				static_cast<long long>(nMaxLen), n);
		}
		return -1;
	}

	return v_ParseToken(pBuffer, pBreakSet, pToken, nMaxLen);
}

static bool __fastcall Hook_CCommandTokenize(void* pCommand, const char* pszCommand)
{
	t_bTokenRefused = false;
	const bool bResult = v_CCommandTokenize(pCommand, pszCommand);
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

void VNetCmdTokenize::GetAdr(void) const
{
	LogFunAdr("CCommand::Tokenize", v_CCommandTokenize);
	LogFunAdr("TokenParser", v_ParseToken);
}

void VNetCmdTokenize::GetFun(void) const
{
	// r5apex_ds: strlen-by-hand, the 511 limit, then the byte compare that keeps
	// the loop on the input pointer.
	Module_FindPattern(g_GameDll,
		"40 53 57 48 81 EC ?? ?? ?? ?? 48 8B D9 48 C7 C7 FF FF FF FF "
		"48 FF C7 80 3C 3A 00 75 F7")
		.GetPtr(v_CCommandTokenize);

	if (!v_CCommandTokenize)
	{
		// r5apex_dx12: the client build clears the CCommand first, so the
		// prologue carries the target/argc/argv0 stores before the same walk.
		Module_FindPattern(g_GameDll,
			"48 89 5C 24 ?? 57 41 54 41 56 48 81 EC ?? 00 00 00 45 33 E4 "
			"C7 01 FF FF FF FF 44 89 61 04 4C 8D 71 10")
			.GetPtr(v_CCommandTokenize);
	}

	// Prologue, *token = 0, then the error-byte test at +0x28. The two builds
	// differ only in which registers keep the arguments.
	Module_FindPattern(g_GameDll,
		"48 89 5C 24 10 48 89 6C 24 18 48 89 74 24 20 41 56 48 83 EC 20 "
		"41 C6 00 00 4D 8B F1 80 79 28 00 49 8B F0 48 8B EA 48 8B D9")
		.GetPtr(v_ParseToken);

	if (!v_ParseToken)
	{
		Module_FindPattern(g_GameDll,
			"48 89 5C 24 10 48 89 6C 24 18 48 89 74 24 20 41 56 48 83 EC 20 "
			"41 C6 00 00 49 8B E9 80 79 28 00 4D 8B F0 48 8B F2 48 8B D9")
			.GetPtr(v_ParseToken);
	}

	if (!v_ParseToken)
		Warning(eDLL_T::ENGINE, "[CMD-BOUNDS] token parser unresolved -- tokens are unbounded\n");
	if (!v_CCommandTokenize)
		Warning(eDLL_T::ENGINE, "[CMD-BOUNDS] CCommand::Tokenize unresolved -- refused commands keep their partial tokens\n");
}

void VNetCmdTokenize::Detour(const bool bAttach) const
{
	if (v_ParseToken)
		DetourSetup(&v_ParseToken, &Hook_ParseToken, bAttach);
	if (v_CCommandTokenize)
		DetourSetup(&v_CCommandTokenize, &Hook_CCommandTokenize, bAttach);
}
