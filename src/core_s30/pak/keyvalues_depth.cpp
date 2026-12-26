//=============================================================================//
//
// Purpose: cap KeyValues parse recursion.
//
// KeyValues::RecursiveLoadFromBuffer recurses once per nested object and has no
// depth limit; its only 0x40 compares bound the 64-entry diagnostic error stack,
// not the recursion. A file with deeply nested objects (a mod weapon .txt reaches
// this parser through weaponkv_disk_s30) grows the stack until the thread dies.
// The S21 client carries the same cap in its own KeyValues copy (100 levels).
//
//=============================================================================//
#include <windows.h>
#include <cstdint>
#include "thirdparty/detours/include/detours.h"
#include "concommand.h"
#include "keyvalues_depth.h"
#include "s30_log.h"
#include "s30_pattern.h"

// KeyValues::RecursiveLoadFromBuffer: spills r9/r8/rcx into the home space, then
// pushes rbp/rbx/rsi/rdi/r12/r13/r14 and builds a 0xE0 frame.
static const char* const s_pszPatternRecursiveLoad =
	"4C 89 4C 24 ? 48 89 54 24 ? 48 89 4C 24 ? 55 53 56 57 41 54 41 55 41 56 48 8D 6C 24";

typedef void (__fastcall* KeyValuesRecursiveLoad_t)(void* pThis, const char* pszResourceName,
	void* pTokenReader, void* pfnEvaluateSymbolProc, void* pErrorStack);

static KeyValuesRecursiveLoad_t v_RecursiveLoad = nullptr;
static thread_local int t_nDepth = 0;
static volatile LONG s_nRefused = 0;
static int s_nMaxDepth = 100;

static void __fastcall h_RecursiveLoad(void* pThis, const char* pszResourceName,
	void* pTokenReader, void* pfnEvaluateSymbolProc, void* pErrorStack)
{
	if (t_nDepth >= s_nMaxDepth)
	{
		const LONG n = InterlockedIncrement(&s_nRefused);
		if (n <= 8 || (n % 256) == 0)
			S30Log("[KV-DEPTH] refused at level %d (total %ld)\n", t_nDepth + 1, n);
		return;
	}

	++t_nDepth;
	v_RecursiveLoad(pThis, pszResourceName, pTokenReader, pfnEvaluateSymbolProc, pErrorStack);
	--t_nDepth;
}

bool S30KeyValuesDepth_Install(void)
{
	S30ConCommand_RegisterConVar("sdk_kv_depth_max", "100",
		"Maximum KeyValues object nesting accepted from a file. Deeper parses are refused.");
	const char* const pszMax = S30ConCommand_GetString("sdk_kv_depth_max");
	if (pszMax && pszMax[0])
		s_nMaxDepth = atoi(pszMax);
	if (s_nMaxDepth < 8)
		s_nMaxDepth = 8;

	int nMatches = 0;
	v_RecursiveLoad = reinterpret_cast<KeyValuesRecursiveLoad_t>(
		S30Pattern_FindUnique(s_pszPatternRecursiveLoad, &nMatches));
	if (!v_RecursiveLoad)
	{
		S30Log("[KV-DEPTH] RecursiveLoadFromBuffer unresolved (matches=%d) -- nested files can exhaust the stack\n", nMatches);
		return false;
	}

	DetourTransactionBegin();
	DetourUpdateThread(GetCurrentThread());
	DetourAttach(&reinterpret_cast<PVOID&>(v_RecursiveLoad), &h_RecursiveLoad);
	const LONG nError = DetourTransactionCommit();
	if (nError != NO_ERROR)
	{
		S30Log("[KV-DEPTH] attach failed (%ld) -- nested files can exhaust the stack\n", nError);
		v_RecursiveLoad = nullptr;
		return false;
	}

	S30Log("[KV-DEPTH] KeyValues recursion capped at %d levels (r5apex+0x%llX)\n",
		s_nMaxDepth, static_cast<unsigned long long>(S30Pattern_Rva(reinterpret_cast<void*>(v_RecursiveLoad))));
	return true;
}
