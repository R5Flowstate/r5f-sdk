#include <windows.h>
#include <stdio.h>
#include <string.h>
#include "pluginsystem/engine_mod_hooks.h"
#include "thirdparty/detours/include/detours.h"
#include "thirdparty/detours/include/idetour.h"

static int s_failed = 0;
static int s_ran = 0;

static void Check(const char* name, bool ok)
{
	++s_ran;
	printf("%s %s\n", ok ? "PASS" : "FAIL", name);
	if (!ok)
		++s_failed;
	fflush(stdout);
}

static void HookLog(int32_t level, const char* modId, const char* text)
{
	(void)level;
	(void)modId;
	(void)text;
}

__declspec(noinline) static int AddOne(int x)
{
	volatile int a = x;
	a += 1;
	a += 0;
	return a;
}

__declspec(noinline) static int AddTwo(int x)
{
	volatile int a = x;
	a += 2;
	a += 0;
	return a;
}

static int (* volatile g_oneNext)(int) = nullptr;
static int (* volatile g_twoNext)(int) = nullptr;
static int (* volatile g_twoNext2)(int) = nullptr;
static int (* volatile g_twoNext3)(int) = nullptr;
static PVOID s_sdkVar = nullptr;

static int DetourOne(int x)
{
	return g_oneNext(x) + 10;
}

static int DetourTwo(int x)
{
	return g_twoNext(x) + 100;
}

static int DetourTwoSecond(int x)
{
	return g_twoNext2(x) + 1000;
}

static int DetourTwoThird(int x)
{
	return g_twoNext3(x) + 10000;
}

static int SdkDetour(int x)
{
	return ((int (*)(int))s_sdkVar)(x) + 5;
}

typedef int (*IntFn)(int);
static int TableOne(int x) { return x + 1; }
static IntFn volatile g_tableNext = nullptr;
static int TableDetour(int x) { return g_tableNext(x) + 50; }
static void* s_threadFail = nullptr;
static volatile LONG s_bStop = 0;

// A call that lands while hooks come and go must never see a null or looping chain.
static DWORD WINAPI Caller(void* fn)
{
	while (!s_bStop)
	{
		const int n = ((int (*)(int))fn)(1);
		if (n != 2 && n != 12 && n != 112 && n != 102)
			InterlockedExchangePointer(&s_threadFail, fn);
	}
	return 0;
}

int main()
{
	EngineModHooks_Reset();
	EngineModHooks_SetContext(nullptr, 0, &HookLog, nullptr);

	FlowstateEngineMod mod;
	memset(&mod, 0, sizeof(mod));
	mod.size = (uint32_t)sizeof(mod);
	mod.id = "test_engine";
	mod.versionString = "1.0.0";

	int (* volatile fnOne)(int) = &AddOne;
	int (* volatile fnTwo)(int) = &AddTwo;
	Check("baseline one", fnOne(1) == 2);
	Check("baseline two", fnTwo(1) == 3);

	Check("hook one", EngineModHooks_HookAdd(&mod, (void*)fnOne, (void*)&DetourOne, (void**)&g_oneNext, "one") == FLOWSTATE_ENGINE_OK);
	Check("one hooked", fnOne(1) == 12);
	Check("hook two", EngineModHooks_HookAdd(&mod, (void*)fnOne, (void*)&DetourTwo, (void**)&g_twoNext, "two") == FLOWSTATE_ENGINE_OK);
	Check("chain order", fnOne(1) == 112);
	Check("remove head", EngineModHooks_HookRemove(&mod, (void*)fnOne, (void*)&DetourOne) == FLOWSTATE_ENGINE_OK);
	Check("remaining hook", fnOne(1) == 102);
	Check("remove last", EngineModHooks_HookRemove(&mod, (void*)fnOne, (void*)&DetourTwo) == FLOWSTATE_ENGINE_OK);
	Check("restored one", fnOne(1) == 2);

	// A real vtable or import table is in a read-only page.
	IntFn* const table = (IntFn*)VirtualAlloc(nullptr, 4096, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
	table[3] = &TableOne;
	DWORD nOld = 0;
	VirtualProtect(table, 4096, PAGE_READONLY, &nOld);
	Check("hook read-only table", EngineModHooks_HookVTable(&mod, table, 3, (void*)&TableDetour, (void**)&g_tableNext, "table") == FLOWSTATE_ENGINE_OK);
	Check("table hooked", table[3](1) == 52);
	Check("table hook removed", EngineModHooks_HookRemove(&mod, &table[3], (void*)&TableDetour) == FLOWSTATE_ENGINE_OK && table[3](1) == 2);

	// The entry jump is in place from the first hook on; only the chain changes from here.
	const HANDLE hCaller = CreateThread(nullptr, 0, &Caller, (void*)fnOne, 0, nullptr);
	bool bAll = true;
	for (int i = 0; i < 20000; ++i)
	{
		bAll &= EngineModHooks_HookAdd(&mod, (void*)fnOne, (void*)&DetourOne, (void**)&g_oneNext, "one") == FLOWSTATE_ENGINE_OK;
		bAll &= EngineModHooks_HookAdd(&mod, (void*)fnOne, (void*)&DetourTwo, (void**)&g_twoNext, "two") == FLOWSTATE_ENGINE_OK;
		EngineModHooks_HookRemove(&mod, (void*)fnOne, (void*)&DetourOne);
		EngineModHooks_HookRemove(&mod, (void*)fnOne, (void*)&DetourTwo);
	}
	InterlockedExchange(&s_bStop, 1);
	WaitForSingleObject(hCaller, 5000);
	Check("hooks change under a running caller", bAll && !s_threadFail && fnOne(1) == 2);

	// SDK already owns AddTwo: attach an SDK detour, link, then append engine hooks after it.
	PVOID pVar = (PVOID)&AddTwo;
	PDETOUR_TRAMPOLINE tramp = nullptr;
	Detour_SetAttachingClass("TestSdk");
	Detour_ResetAttachTargets();
	DetourTransactionBegin();
	DetourUpdateThread(GetCurrentThread());
	Detour_NoteAttachTarget((void*)&AddTwo, (void*)&SdkDetour, &s_sdkVar);
	s_sdkVar = (PVOID)&AddTwo;
	const LONG err = DetourAttachEx(&s_sdkVar, (void*)&SdkDetour, &tramp, nullptr, nullptr);
	if (err == NO_ERROR)
		DetourTransactionCommit();
	else
		DetourTransactionAbort();
	Detour_LinkSharedTargets();
	(void)pVar;
	Check("sdk detour", fnTwo(1) == 8);
	Check("engine hook on sdk target", EngineModHooks_HookAdd(&mod, (void*)fnTwo, (void*)&DetourTwoSecond, (void**)&g_twoNext2, "after sdk") == FLOWSTATE_ENGINE_OK);
	Check("sdk then engine", fnTwo(1) == 1008);
	Check("second engine hook on sdk target", EngineModHooks_HookAdd(&mod, (void*)fnTwo, (void*)&DetourTwoThird, (void**)&g_twoNext3, "after sdk 2") == FLOWSTATE_ENGINE_OK);
	Check("sdk then two engine", fnTwo(1) == 11008);
	Check("remove engine head on sdk", EngineModHooks_HookRemove(&mod, (void*)fnTwo, (void*)&DetourTwoSecond) == FLOWSTATE_ENGINE_OK);
	Check("sdk then last engine", fnTwo(1) == 10008);
	Check("remove last engine on sdk", EngineModHooks_HookRemove(&mod, (void*)fnTwo, (void*)&DetourTwoThird) == FLOWSTATE_ENGINE_OK);
	Check("sdk alone again", fnTwo(1) == 8);

	// patch records and overlap refusal
	uint8_t expect[2] = { 0, 0 };
	uint8_t patchA[2] = { 0x90, 0x90 };
	auto fnBytes = (uint8_t*)VirtualAlloc(nullptr, 64, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
	Check("patch alloc", fnBytes != nullptr);
	if (fnBytes)
	{
		Check("patch apply", EngineModHooks_Patch(&mod, fnBytes, expect, patchA, 2, "p1") == FLOWSTATE_ENGINE_OK);
		FlowstateEngineMod mod2 = mod;
		mod2.id = "other_engine";
		uint8_t expect2[2] = { 0x90, 0x90 };
		uint8_t patchB[2] = { 0xCC, 0xCC };
		Check("overlap refused", EngineModHooks_Patch(&mod2, fnBytes + 1, expect2, patchB, 2, "p2") == FLOWSTATE_ENGINE_REFUSED);
		Check("bad expect refused", EngineModHooks_Patch(&mod2, fnBytes + 8, expect2, patchB, 2, "p3") == FLOWSTATE_ENGINE_REFUSED);
		EngineModHooks_RemoveOwner(&mod);
		Check("patch restored", fnBytes[0] == 0 && fnBytes[1] == 0);
		VirtualFree(fnBytes, 0, MEM_RELEASE);
	}

	FlowstateEngineMod noMod;
	memset(&noMod, 0, sizeof(noMod));
	EngineModHooks_RemoveOwner(&mod);
	EngineModHooks_Reset();
	printf("%d checks, %d failed\n", s_ran, s_failed);
	return s_failed ? 1 : 0;
}
