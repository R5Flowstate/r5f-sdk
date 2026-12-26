//=============================================================================//
//
// Purpose: stop string table user-data reads from dereferencing a bad entry.
//
// GetEntryUserData(table, index, pLength) asks the table's item dictionary for
// the entry (m_pItems +0x48, or m_pItemsClientSide +0x50 for index < -1, which
// is negated) and reads its data pointer and length without checking it. An
// empty dictionary hands back a near-null pointer, so a lookup into a table the
// server left empty faults. The lookup is repeated here (it only reads) and a
// bad entry returns no data.
//
//=============================================================================//
#include <windows.h>
#include <cstdint>
#include "thirdparty/detours/include/detours.h"
#include "s30_log.h"
#include "s30_pattern.h"
#include "stringtable_guard.h"

typedef const void* (*GetEntryUserData_t)(void* pTable, int nIndex, int* pnLength);
typedef void* (*DictGetEntry_t)(void* pDict, int nIndex);

static const char* const s_pszPatternGetEntryUserData =
	"40 53 48 83 EC 20 48 8B 41 50 49 8B D8 4C 8B 49 48 48 85 C0 74 0A 83 FA FF 7D 05 4C 8B C8 F7 DA 49 8B 01 49 8B C9 FF 50 48";
static GetEntryUserData_t v_GetEntryUserData = nullptr;

static const int kTableItems = 0x48;
static const int kTableItemsClient = 0x50;
static const int kDictGetEntrySlot = 0x48 / 8;
static const uintptr_t kLowestValidEntry = 0x10000;

static const void* h_GetEntryUserData(void* pTable, int nIndex, int* pnLength)
{
	if (!pTable)
		return nullptr;
	void* pDict = *reinterpret_cast<void**>(static_cast<char*>(pTable) + kTableItems);
	void* const pClient = *reinterpret_cast<void**>(static_cast<char*>(pTable) + kTableItemsClient);
	int nLookup = nIndex;
	if (pClient && nIndex < -1)
	{
		pDict = pClient;
		nLookup = -nIndex;
	}
	const uintptr_t pEntry = pDict
		? reinterpret_cast<uintptr_t>((*reinterpret_cast<DictGetEntry_t* const*>(pDict))[kDictGetEntrySlot](pDict, nLookup))
		: 0;
	if (pEntry < kLowestValidEntry)
	{
		static volatile LONG s_nRefused = 0;
		if (InterlockedIncrement(&s_nRefused) <= 16)
			S30Log("[STBL-GUARD] user data for index %d of an empty or missing table refused (entry 0x%llX)\n", nIndex,
				static_cast<unsigned long long>(pEntry));
		if (pnLength)
			*pnLength = 0;
		return nullptr;
	}
	return v_GetEntryUserData(pTable, nIndex, pnLength);
}

bool S30StringTableGuard_Install(void)
{
	int nMatches = 0;
	v_GetEntryUserData = reinterpret_cast<GetEntryUserData_t>(S30Pattern_FindUnique(s_pszPatternGetEntryUserData, &nMatches));
	if (!v_GetEntryUserData)
	{
		S30Log("[STBL-GUARD] GetEntryUserData unresolved (matches=%d) -- not guarded\n", nMatches);
		return false;
	}
	const uintptr_t nRva = S30Pattern_Rva(reinterpret_cast<void*>(v_GetEntryUserData));
	DetourTransactionBegin();
	DetourUpdateThread(GetCurrentThread());
	DetourAttach(&reinterpret_cast<PVOID&>(v_GetEntryUserData), h_GetEntryUserData);
	const LONG nError = DetourTransactionCommit();
	S30Log("[STBL-GUARD] GetEntryUserData @ 0x%llX %s (commit %ld)\n", static_cast<unsigned long long>(nRva),
		nError == NO_ERROR ? "guarded" : "FAILED", nError);
	return nError == NO_ERROR;
}
