#include <windows.h>
#include <cstdint>
#include "thirdparty/detours/include/detours.h"
#include "persistence_def_guard.h"
#include "s30_log.h"
#include "s30_pattern.h"

// The parser only logs when a definition outgrows the item pool or the enum-name
// pool, then keeps carving slices past the end. Every slice is refused here instead,
// which fails the load the same way any other malformed definition does.

static const char* const s_pszPatternAddVar =
	"48 89 4C 24 08 53 55 57 41 55 41 57 48 83 EC 40 48 8B 42 08 48 81 C1 88 9D 14 00";

// Interior anchors: "mov r14,[rdi+47970h] ; cmp r14,38h" and "mov rsi,[rdi+46EE8h] ; cmp rsi,0C0h".
static const char* const s_pszPatternStructStart =
	"48 89 5C 24 18 48 89 6C 24 20 57 48 83 EC 20 49 8B E8 48 8B FA 48 8B D9 E8 ?? ?? ?? ?? "
	"48 85 C0 74 21 48 8B D3 48 8D 0D ?? ?? ?? ?? E8 ?? ?? ?? ?? 33 C0 48 8B 5C 24 40 48 8B 6C 24 48 "
	"48 83 C4 20 5F C3 48 8B D7 48 8B CB E8 ?? ?? ?? ?? 48 85 C0 74 21 48 8B D3 48 8D 0D ?? ?? ?? ?? "
	"E8 ?? ?? ?? ?? 33 C0 48 8B 5C 24 40 48 8B 6C 24 48 48 83 C4 20 5F C3 4C 89 74 24 38 "
	"4C 8B B7 70 79 04 00 49 83 FE 38 72";

static const char* const s_pszPatternEnumStart =
	"48 89 5C 24 18 48 89 7C 24 20 41 57 48 83 EC 20 48 8B DA 48 8B F9 48 8B D1 4D 8B F8 48 8B CB "
	"E8 ?? ?? ?? ?? 48 85 C0 74 22 48 8B D3 48 8D 0D ?? ?? ?? ?? E8 ?? ?? ?? ?? 33 C0 48 8B 5C 24 40 "
	"48 8B 7C 24 48 48 83 C4 20 41 5F C3 48 8B D7 48 8B CB E8 ?? ?? ?? ?? 48 85 C0 74 22 48 8B D3 "
	"48 8D 0D ?? ?? ?? ?? E8 ?? ?? ?? ?? 33 C0 48 8B 5C 24 40 48 8B 7C 24 48 48 83 C4 20 41 5F C3 "
	"48 89 74 24 30 48 8B B7 E8 6E 04 00 48 81 FE C0 00 00 00 72";

// Definition object.
static const uint64_t kItemPoolUsed = 0x3C0C0;      // items carved from the 48-byte item pool at +0
static const uint64_t kEnumNamesUsed = 0x450C8;     // names carved from the 8-byte enum-name pool
static const uint64_t kRootStruct = 0x46EF0;        // root struct; its items stay on the parser stack until the end
static const uint64_t kItemPoolCapacity = 5124;
static const uint64_t kEnumNameCapacity = 4608;
static const uint64_t kDatadefMaxBytes = 0x28000;

// Struct definition.
static const uint64_t kStructSize = 0x10;
static const uint64_t kStructItemsUsed = 0x28;

typedef char (*AddVarToStruct_t)(uintptr_t pDef, uintptr_t pStruct, int nType,
	uint64_t nTypeInfo, const char* pszName, const char* pszArray);
typedef uintptr_t (*StructStart_t)(const char* pszName, uintptr_t pDef, uint64_t nItems);
typedef uintptr_t (*EnumStart_t)(uintptr_t pDef, const char* pszName, uint64_t nEntries);

static AddVarToStruct_t v_AddVarToStruct = nullptr;
static StructStart_t v_StructStart = nullptr;
static EnumStart_t v_EnumStart = nullptr;
static volatile LONG s_nRejected = 0;

static uint64_t Def_Read(uintptr_t pDef, uint64_t nOffset)
{
	return *reinterpret_cast<const uint64_t*>(pDef + nOffset);
}

static void PersistenceGuard_Reject(const char* pszWhat, const char* pszName, uint64_t nNeed, uint64_t nCapacity)
{
	if (InterlockedIncrement(&s_nRejected) <= 16)
	{
		S30Log("[PDEF-GUARD] rejected %s '%.32s': needs %llu of %llu\n", pszWhat, pszName ? pszName : "",
			static_cast<unsigned long long>(nNeed), static_cast<unsigned long long>(nCapacity));
	}
}

// Root items are copied into the pool after parsing, so the pool always keeps room for them.
static uint64_t Def_ItemsCommitted(uintptr_t pDef)
{
	return Def_Read(pDef, kItemPoolUsed) + Def_Read(pDef, kRootStruct + kStructItemsUsed);
}

static uintptr_t h_StructStart(const char* pszName, uintptr_t pDef, uint64_t nItems)
{
	const uint64_t nCommitted = Def_ItemsCommitted(pDef);
	if (nItems > kItemPoolCapacity || nCommitted + nItems > kItemPoolCapacity)
	{
		PersistenceGuard_Reject("struct", pszName, nCommitted + nItems, kItemPoolCapacity);
		return 0;
	}
	return v_StructStart(pszName, pDef, nItems);
}

static uintptr_t h_EnumStart(uintptr_t pDef, const char* pszName, uint64_t nEntries)
{
	const uint64_t nUsed = Def_Read(pDef, kEnumNamesUsed);
	if (nEntries > kEnumNameCapacity || nUsed + nEntries > kEnumNameCapacity)
	{
		PersistenceGuard_Reject("enum", pszName, nUsed + nEntries, kEnumNameCapacity);
		return 0;
	}
	return v_EnumStart(pDef, pszName, nEntries);
}

// Each add grows the struct by at most INT_MAX * INT_MAX bytes, so a struct held under
// the datadef cap after every add cannot wrap its size and slip under the final check.
static char h_AddVarToStruct(uintptr_t pDef, uintptr_t pStruct, int nType,
	uint64_t nTypeInfo, const char* pszName, const char* pszArray)
{
	if (pStruct == pDef + kRootStruct && Def_ItemsCommitted(pDef) + 1 > kItemPoolCapacity)
	{
		PersistenceGuard_Reject("root var", pszName, Def_ItemsCommitted(pDef) + 1, kItemPoolCapacity);
		return 0;
	}

	const char bAdded = v_AddVarToStruct(pDef, pStruct, nType, nTypeInfo, pszName, pszArray);
	if (bAdded && Def_Read(pStruct, kStructSize) > kDatadefMaxBytes)
	{
		PersistenceGuard_Reject("var", pszName, Def_Read(pStruct, kStructSize), kDatadefMaxBytes);
		return 0;
	}
	return bAdded;
}

static bool PersistenceGuard_Resolve(const char* pszLabel, const char* pszPattern, void** ppTarget)
{
	int nMatches = 0;
	*ppTarget = S30Pattern_FindUnique(pszPattern, &nMatches);
	if (!*ppTarget)
		S30Log("[PDEF-GUARD] %s unresolved (matches=%d)\n", pszLabel, nMatches);
	return *ppTarget != nullptr;
}

bool S30PersistenceGuard_Install(void)
{
	const bool bResolved =
		PersistenceGuard_Resolve("AddVarToStruct", s_pszPatternAddVar, reinterpret_cast<void**>(&v_AddVarToStruct)) &
		PersistenceGuard_Resolve("StructStart", s_pszPatternStructStart, reinterpret_cast<void**>(&v_StructStart)) &
		PersistenceGuard_Resolve("EnumStart", s_pszPatternEnumStart, reinterpret_cast<void**>(&v_EnumStart));

	// All three or none: a partial guard leaves the pools open through the unhooked path.
	if (!bResolved)
	{
		S30Log("[PDEF-GUARD] NOT installed -- persistence definition pools unbounded\n");
		return false;
	}

	DetourTransactionBegin();
	DetourUpdateThread(GetCurrentThread());
	DetourAttach(&reinterpret_cast<PVOID&>(v_AddVarToStruct), h_AddVarToStruct);
	DetourAttach(&reinterpret_cast<PVOID&>(v_StructStart), h_StructStart);
	DetourAttach(&reinterpret_cast<PVOID&>(v_EnumStart), h_EnumStart);
	const LONG nError = DetourTransactionCommit();

	S30Log("[PDEF-GUARD] item/enum pools and struct size bounded (%s)\n",
		nError == NO_ERROR ? "hooked" : "attach failed");
	return nError == NO_ERROR;
}
