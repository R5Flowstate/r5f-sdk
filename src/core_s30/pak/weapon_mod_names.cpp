//=============================================================================//
//
// Purpose: weapon mod-name table on the S30 client: grows the table, keeps the
// index the add routine stores on overflow valid, and refuses mod names that
// the stock name readers cannot copy.
//
//=============================================================================//
#include <windows.h>
#include <algorithm>
#include <atomic>
#include <cstdarg>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include "thirdparty/detours/include/detours.h"
#include "s30_log.h"
#include "s30_pattern.h"
#include "weapon_mod_names.h"

namespace
{
// Descriptor of the engine's table: pool bytes at +0x00, entry pointers at +0x08,
// pool size at +0x10, entry count at +0x14.
struct ModNameTable_t
{
	char*    pPool;
	char**   ppEntries;
	uint32_t nPoolBytes;
	uint32_t nMaxEntries;
};
static_assert(sizeof(ModNameTable_t) == 0x18, "mod-name table descriptor");

constexpr uint32_t kGrownPoolBytes  = 0x20000;
constexpr uint32_t kGrownMaxEntries = 0x2000;
static_assert(kGrownMaxEntries < 0x7FFF, "mod index is a 15-bit value");

// The add routine stores this index for an overflowing name and for a refused one,
// and every reader dereferences the index it finds in a weapon's list.
constexpr uint32_t kOverflowIndex = 0x7FFF;
char s_overflowName[] = "<weapon mod name unavailable>";
char s_emptyName[] = "";

// A name of this length or more does not fit the 63-byte stack buffer that a stock
// reader copies names into, so it never enters the table.
constexpr size_t kMaxModNameBytes = 63;

// The add routine's capacity check; its `add rax, [rip+disp32]` at offset 12 loads the pool base.
constexpr char kCapacityCheck[] =
	"48 FF C7 8B 05 ?? ?? ?? ?? 48 2B C6 48 03 05 ?? ?? ?? ?? 48 3B F8 7E";
constexpr size_t kPoolInsnOff = 12;
constexpr size_t kPoolInsnLen = 7;

// Add routine entry: four argument spills, the callee-saved pushes and the 0x1168-byte frame.
constexpr char kAddModNamePattern[] =
	"4C 89 4C 24 20 4C 89 44 24 18 48 89 54 24 10 48 89 4C 24 08 55 53 56 57 41 54 41 55 41 56 41 57 "
	"48 8D AC 24 98 EF FF FF B8 68 11 00 00";

// The first argument is a mod block; its first field is the mod name.
typedef __int64 (*AddModName_t)(__int64 a1, __int64 a2, const char* a3, __int64 a4, ...);
AddModName_t v_AddModName = nullptr;
ModNameTable_t* s_pTable = nullptr;
std::atomic<bool> s_bGrowDone{false};

ModNameTable_t* TableFromCheck(const uint8_t* pCheck)
{
	const uint8_t* const pInsn = pCheck + kPoolInsnOff;
	int32_t nDisp = 0;
	memcpy(&nDisp, pInsn + 3, sizeof(nDisp));
	return reinterpret_cast<ModNameTable_t*>(const_cast<uint8_t*>(pInsn + kPoolInsnLen) + nDisp);
}

bool GrowTable(ModNameTable_t* const pTable)
{
	if (!pTable->pPool || !pTable->ppEntries || pTable->nMaxEntries == 0)
	{
		S30Log("[MODNAMES] table not initialised (pool %p, entries %p, max %u); left at stock\n",
			static_cast<void*>(pTable->pPool), static_cast<void*>(pTable->ppEntries), pTable->nMaxEntries);
		return false;
	}
	if (pTable->nPoolBytes >= kGrownPoolBytes && pTable->nMaxEntries >= kGrownMaxEntries)
		return true;
	// Entry 0 is null until the first name is added, then points at the pool start.
	if (pTable->ppEntries[0] && pTable->ppEntries[0] != pTable->pPool)
	{
		S30Log("[MODNAMES] entry 0 (%p) does not point at the pool (%p); table left at stock\n",
			static_cast<void*>(pTable->ppEntries[0]), static_cast<void*>(pTable->pPool));
		return false;
	}

	const uint32_t nNewBytes = (std::max)(pTable->nPoolBytes, kGrownPoolBytes);
	const uint32_t nNewMax = (std::max)(pTable->nMaxEntries, kGrownMaxEntries);
	const uint32_t nEntrySlots = (std::max)(nNewMax, kOverflowIndex + 1u);
	char* const pNewPool = static_cast<char*>(calloc(nNewBytes, 1));
	char** const ppNewEntries = static_cast<char**>(calloc(nEntrySlots, sizeof(char*)));
	if (!pNewPool || !ppNewEntries)
	{
		free(pNewPool);
		free(ppNewEntries);
		S30Log("[MODNAMES] allocation failed; table left at stock\n");
		return false;
	}

	char* const pOldPool = pTable->pPool;
	const uint32_t nOldBytes = pTable->nPoolBytes;
	memcpy(pNewPool, pOldPool, nOldBytes);
	for (uint32_t i = 0; i < pTable->nMaxEntries; ++i)
	{
		char* const p = pTable->ppEntries[i];
		ppNewEntries[i] = (p >= pOldPool && p <= pOldPool + nOldBytes) ? pNewPool + (p - pOldPool) : p;
	}
	ppNewEntries[kOverflowIndex] = s_overflowName;

	S30Log("[MODNAMES] weapon mod-name table %u -> %u bytes, %u -> %u names\n",
		nOldBytes, nNewBytes, pTable->nMaxEntries, nNewMax);
	pTable->ppEntries = ppNewEntries;
	pTable->pPool = pNewPool;
	pTable->nMaxEntries = nNewMax;
	pTable->nPoolBytes = nNewBytes;
	return true;
}

// Scans at most kMaxModNameBytes bytes; true when the name terminates before the cap.
bool ModNameWithinCap(const char* pszName)
{
	size_t n = 0;
	while (n < kMaxModNameBytes && pszName[n] != '\0')
		++n;
	return n < kMaxModNameBytes;
}

void RefuseModName(__int64 a1, const char* pszName)
{
	static std::atomic<uint32_t> s_refused{0};
	const uint32_t nSeen = s_refused.fetch_add(1, std::memory_order_relaxed) + 1;
	if (nSeen <= 8 || (nSeen % 64) == 0)
	{
		S30Log("[MODNAMES] refused weapon mod name of %u or more bytes: '%.80s' (#%u)\n",
			static_cast<unsigned>(kMaxModNameBytes), pszName, nSeen);
	}
	*reinterpret_cast<const char**>(a1) = s_emptyName;
}

// The stock routine reads the name from the block once, on entry, so an empty name here
// is what it sees; the empty name skips the table insert and stores the overflow index.
__int64 Hook_AddModName(__int64 a1, __int64 a2, const char* a3, __int64 a4, ...)
{
	va_list ap;
	va_start(ap, a4);
	const __int64 nExtra = va_arg(ap, __int64);
	va_end(ap);

	// Grown on the first add: the descriptor is only complete once weapon loading starts.
	if (s_pTable && !s_bGrowDone.exchange(true))
		GrowTable(s_pTable);

	const char* const pszName = *reinterpret_cast<const char* const*>(a1);
	if (pszName && !ModNameWithinCap(pszName))
		RefuseModName(a1, pszName);
	return v_AddModName(a1, a2, a3, a4, nExtra);
}
} // namespace

void S30WeaponModNames_Install(void)
{
	int nMatches = 0;
	uint8_t* const pAdd = S30Pattern_FindUnique(kAddModNamePattern, &nMatches);
	if (!pAdd)
	{
		S30Log("[MODNAMES] add routine pattern unresolved (%d match(es)); mod names are NOT capped\n", nMatches);
	}
	else
	{
		v_AddModName = reinterpret_cast<AddModName_t>(pAdd);
		DetourTransactionBegin();
		DetourUpdateThread(GetCurrentThread());
		DetourAttach(&reinterpret_cast<PVOID&>(v_AddModName), reinterpret_cast<PVOID>(&Hook_AddModName));
		const LONG nError = DetourTransactionCommit();
		S30Log("[MODNAMES] mod names of %u or more bytes are refused at the add routine: %s\n",
			static_cast<unsigned>(kMaxModNameBytes), nError == NO_ERROR ? "armed" : "-- hook FAILED");
	}

	if (strstr(GetCommandLineA(), "-s30_stock_mod_names"))
	{
		S30Log("[MODNAMES] -s30_stock_mod_names: weapon mod-name table left at stock\n");
		return;
	}

	nMatches = 0;
	uint8_t* const pCheck = S30Pattern_FindUnique(kCapacityCheck, &nMatches);
	if (!pCheck)
	{
		S30Log("[MODNAMES] capacity check pattern unresolved (%d match(es)); table left at stock\n", nMatches);
		return;
	}
	ModNameTable_t* const pTable = TableFromCheck(pCheck);
	if (v_AddModName)
		s_pTable = pTable;
	else
		GrowTable(pTable);
}
