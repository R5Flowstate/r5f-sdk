//=============================================================================//
//
// Purpose: see pak_bounds_s30.h.
//
// The metadata arrives in two reads. Everything up to the asset table is checked
// when the load reaches its allocation step, the first code that indexes with it;
// the use and dependent tables are checked when the second read completes, before
// the asset pass consumes them. Pointer slots live in page data, which arrives
// later, so they are checked as they are applied. Signed paks pass through untouched.
//
// PakFile offsets: header +0x9498 (0x80 bytes), then the table pointers below.
// Asset (0x50): head page +0x10, data page +0x18 and offset +0x1C, page end +0x30,
// dependents index +0x34, uses index +0x38, dependents count u16 +0x3C, uses count
// u16 +0x40, unowned uses u16 +0x42, header size +0x44, type +0x4C.
// Asset type table: 80-byte slots, struct size +0x44, registered flag +0x4C.
//
//=============================================================================//
#include <windows.h>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include "thirdparty/detours/include/detours.h"
#include "pak_bounds.h"
#include "s30_log.h"
#include "s30_pattern.h"

static const char* const s_pszPatternStartLoad =
	"48 8B C4 55 41 56 48 8D A8 C8 F4 FF FF 48 81 EC 28 0C 00 00 4C 89 68 C8 4C 89 78 C0 4C 8B F9 B1 06 E8";
static const char* const s_pszPatternFillBuffer =
	"40 55 53 56 41 54 41 57 48 8D AC 24 40 FB FF FF 48 81 EC C0 05 00 00 48 8D 71 18 48 8B D9 8B 8E 40 02 00 00";
static const char* const s_pszPatternApplyPointers =
	"40 53 56 48 83 EC 38 44 8B 09 48 8B D9 44 3B 89 EC 94 00 00 73";
static const int kStartLoadTypeTableLea = 0xC0; // lea rbx, [rip+asset type table]

static const ptrdiff_t kInfo_Status = 4;
static const ptrdiff_t kInfo_Name = 24;
static const ptrdiff_t kInfo_Pak = 224;
static const int kStatusReadingUses = 5;
static const int kStatusError = 14;

static const ptrdiff_t kPak_NextPointer = 0;
static const ptrdiff_t kPak_PagesDone = 8;
static const ptrdiff_t kPak_FirstPage = 12;
static const ptrdiff_t kPak_PendingFill = 35656;
static const ptrdiff_t kPak_PageBases = 35768;
static const ptrdiff_t kPak_NamesMandatory = 35808;
static const ptrdiff_t kPak_NamesOptional = 35816;
static const ptrdiff_t kPak_Slabs = 35824;
static const ptrdiff_t kPak_Pages = 35832;
static const ptrdiff_t kPak_Pointers = 35840;
static const ptrdiff_t kPak_Assets = 35848;
static const ptrdiff_t kPak_Uses = 35856;
static const ptrdiff_t kPak_Dependents = 35864;
static const ptrdiff_t kPak_Header = 38040;

static const uint16_t kFlagSigned = 0x20;
static const uint32_t kMaxSlabs = 20;           // the loader's stack array of slab cursors
static const uint32_t kMaxAlignment = 1u << 16;
static const uint64_t kMaxSlabSize = 1ull << 32; // an allocation failure leaves base 0 plus this offset
static const int kMaxStreamFiles = 4;           // the load info's handle slots per set
static const size_t kMaxStreamName = MAX_PATH;
static const uint32_t kTypeSlots = 256;
static const int kMaxPendingUses = 64;

#pragma pack(push, 1)
struct Header_t
{
	uint32_t nMagic;
	uint16_t nVersion;
	uint16_t nFlags;
	uint8_t pad08[0x40];
	uint16_t nNamesMandatory;
	uint16_t nNamesOptional;
	uint16_t nSlabs;
	uint16_t nPages;
	uint16_t nPatches;
	uint16_t nAlignment;
	uint32_t nPointers;
	uint32_t nAssets;
	uint32_t nUses;
	uint32_t nDependents;
};
static_assert(offsetof(Header_t, nNamesMandatory) == 0x48 && offsetof(Header_t, nDependents) == 0x60, "pak header layout");

struct Slab_t
{
	uint32_t nType;
	uint32_t nAlignment;
	uint64_t nSize;
};
static_assert(sizeof(Slab_t) == 16, "slab header layout");

struct Page_t
{
	uint32_t nSlab;
	uint32_t nAlignment;
	uint32_t nSize;
};
static_assert(sizeof(Page_t) == 12, "page header layout");

struct PageRef_t
{
	uint32_t nPage;
	uint32_t nOffset;
};

struct Asset_t
{
	uint64_t nGuid;
	uint64_t nPadding;
	PageRef_t head;
	PageRef_t data;
	uint64_t nStreamOffsets[2];
	uint16_t nPageEnd;
	int16_t nRemainingDependencies;
	uint32_t nDependentsIndex;
	uint32_t nUsesIndex;
	uint16_t nDependents;
	uint16_t pad3E;
	uint16_t nUses;
	uint16_t nUnownedUses;
	uint32_t nHeaderSize;
	uint32_t nVersion;
	uint32_t nType;
};
static_assert(sizeof(Asset_t) == 0x50, "asset layout");
#pragma pack(pop)

typedef char (*StartLoad_t)(uint8_t* pInfo);
typedef char (*FillBuffer_t)(uint8_t* pPak);
typedef void (*ApplyPointers_t)(uint8_t* pPak);

static StartLoad_t v_StartLoad = nullptr;
static FillBuffer_t v_FillBuffer = nullptr;
static ApplyPointers_t v_ApplyPointers = nullptr;
static const uint8_t* s_pTypeTable = nullptr;

template <typename T>
static const T* Pak_Table(const uint8_t* pPak, ptrdiff_t nOffset)
{
	return *reinterpret_cast<T* const*>(pPak + nOffset);
}

static const Header_t* Pak_Header(const uint8_t* pPak)
{
	return reinterpret_cast<const Header_t*>(pPak + kPak_Header);
}

static bool Pak_IsPowerOfTwo(uint32_t n)
{
	return n && n <= kMaxAlignment && !(n & (n - 1));
}

static bool Pak_RefFits(const PageRef_t& ref, const Page_t* pPages, uint32_t nPages)
{
	if (ref.nPage >= nPages)
		return false;
	const uint32_t nSize = pPages[ref.nPage].nSize;
	return ref.nOffset <= nSize && nSize - ref.nOffset >= sizeof(void*);
}

static const char* Pak_CheckStreamNames(const char* pNames, size_t nBytes)
{
	int nFiles = 0;
	for (size_t nPos = 0; nPos < nBytes && pNames[nPos];)
	{
		const char* const pszName = pNames + nPos;
		const size_t nLen = strnlen(pszName, nBytes - nPos);
		if (nLen == nBytes - nPos)
			return "unterminated streaming file name";
		if (nLen >= kMaxStreamName || pszName[0] == '\\' || pszName[0] == '/' || strstr(pszName, "..") || strchr(pszName, ':'))
			return "streaming file name outside the game folder";
		if (++nFiles > kMaxStreamFiles)
			return "too many streaming files";
		nPos += nLen + 1;
	}
	return nullptr;
}

static const char* Pak_CheckTables(uint8_t* pPak)
{
	const Header_t& h = *Pak_Header(pPak);
	if (h.nSlabs > kMaxSlabs)
		return "too many slabs";
	if (h.nPatches)
		return "declares patches";

	const Slab_t* const pSlabs = Pak_Table<Slab_t>(pPak, kPak_Slabs);
	for (uint32_t i = 0; i < h.nSlabs; ++i)
	{
		if (!Pak_IsPowerOfTwo(pSlabs[i].nAlignment))
			return "bad slab alignment";
		if (pSlabs[i].nSize > kMaxSlabSize)
			return "slab too large";
	}

	const Page_t* const pPages = Pak_Table<Page_t>(pPak, kPak_Pages);
	uint64_t nCursors[kMaxSlabs] = {};
	for (uint32_t i = 0; i < h.nPages; ++i)
	{
		const Page_t& page = pPages[i];
		if (page.nSlab >= h.nSlabs)
			return "page in no slab";
		if (!Pak_IsPowerOfTwo(page.nAlignment))
			return "bad page alignment";
		// Type 0 is the header slab: its pages all map to the slab base.
		if (!(pSlabs[page.nSlab].nType & 3))
			continue;
		uint64_t& nCursor = nCursors[page.nSlab];
		nCursor = ((nCursor + page.nAlignment - 1) & ~static_cast<uint64_t>(page.nAlignment - 1)) + page.nSize;
		if (nCursor > pSlabs[page.nSlab].nSize)
			return "pages overrun their slab";
	}

	const PageRef_t* const pPointers = Pak_Table<PageRef_t>(pPak, kPak_Pointers);
	for (uint32_t i = 0; i < h.nPointers; ++i)
		if (!Pak_RefFits(pPointers[i], pPages, h.nPages))
			return "pointer slot outside its page";

	uint32_t nFirstHeader[kTypeSlots] = {};
	uint64_t nOwnedUses = 0;
	Asset_t* const pAssets = const_cast<Asset_t*>(Pak_Table<Asset_t>(pPak, kPak_Assets));
	for (uint32_t i = 0; i < h.nAssets; ++i)
	{
		Asset_t& asset = pAssets[i];
		if (asset.head.nPage >= h.nPages)
			return "asset header in no page";
		if (asset.data.nPage != UINT32_MAX
			&& (asset.data.nPage >= h.nPages || asset.data.nOffset > pPages[asset.data.nPage].nSize))
			return "asset data outside its page";
		if (asset.nDependentsIndex > h.nDependents || asset.nDependents > h.nDependents - asset.nDependentsIndex)
			return "asset dependents out of range";
		if (asset.nUsesIndex > h.nUses || asset.nUses > h.nUses - asset.nUsesIndex)
			return "asset uses out of range";
		if (asset.nUnownedUses > asset.nUses)
			return "asset use split out of range";
		// The loader writes each owned use into a table sized by the header's count.
		nOwnedUses += asset.nUses - asset.nUnownedUses;

		// Header slabs are sized by the type's struct, and an unregistered type takes the first size seen.
		const uint32_t nSlot = (269487107u * asset.nType) >> 24;
		const uint8_t* const pType = s_pTypeTable + 80ull * nSlot;
		uint32_t nLimit;
		if (pType[0x4C])
			nLimit = *reinterpret_cast<const uint32_t*>(pType + 0x44);
		else
		{
			if (!nFirstHeader[nSlot])
				nFirstHeader[nSlot] = asset.nHeaderSize;
			nLimit = nFirstHeader[nSlot];
		}
		if (asset.nHeaderSize > nLimit)
			return "asset header larger than its type";

		// A page end past the page count waits forever for pages that never arrive.
		if (asset.nPageEnd > h.nPages)
			asset.nPageEnd = h.nPages;
	}
	if (nOwnedUses > h.nUses)
		return "asset uses overlap";

	const char* pszProblem = Pak_CheckStreamNames(Pak_Table<char>(pPak, kPak_NamesMandatory), h.nNamesMandatory);
	if (!pszProblem)
		pszProblem = Pak_CheckStreamNames(Pak_Table<char>(pPak, kPak_NamesOptional), h.nNamesOptional);
	return pszProblem;
}

// The use and dependent tables arrive in the second metadata read, after the start step.
static const char* Pak_CheckUseTables(const uint8_t* pPak, char (&szDetail)[96])
{
	const Header_t& h = *Pak_Header(pPak);
	const Page_t* const pPages = Pak_Table<Page_t>(pPak, kPak_Pages);
	const PageRef_t* const pUses = Pak_Table<PageRef_t>(pPak, kPak_Uses);
	for (uint32_t i = 0; i < h.nUses; ++i)
	{
		if (Pak_RefFits(pUses[i], pPages, h.nPages))
			continue;
		snprintf(szDetail, sizeof(szDetail), " (use %u: page %u offset %u, %u pages)", i, pUses[i].nPage, pUses[i].nOffset, h.nPages);
		return "guid slot outside its page";
	}

	const uint32_t* const pDependents = Pak_Table<uint32_t>(pPak, kPak_Dependents);
	for (uint32_t i = 0; i < h.nDependents; ++i)
	{
		if (pDependents[i] < h.nAssets)
			continue;
		snprintf(szDetail, sizeof(szDetail), " (dependent %u: asset %u of %u)", i, pDependents[i], h.nAssets);
		return "dependent names no asset";
	}
	return nullptr;
}

static void Pak_Refuse(uint8_t* pInfo, const char* pszProblem, const char* pszDetail)
{
	S30Log("[PAK-BOUNDS] refused '%s': %s%s\n", *reinterpret_cast<const char* const*>(pInfo + kInfo_Name), pszProblem, pszDetail);
	*reinterpret_cast<int*>(pInfo + kInfo_Status) = kStatusError;
}

// Unsigned loads past the start step whose use tables are still being read.
struct PendingUses_t
{
	uint8_t* pPak;
	uint8_t* pInfo;
};
static PendingUses_t s_pendingUses[kMaxPendingUses];
static SRWLOCK s_pendingLock = SRWLOCK_INIT;
static volatile LONG s_nPendingUses = 0;

static bool Pending_Add(uint8_t* pPak, uint8_t* pInfo)
{
	AcquireSRWLockExclusive(&s_pendingLock);
	bool bAdded = false;
	for (PendingUses_t& entry : s_pendingUses)
	{
		if (entry.pPak && entry.pPak != pPak)
			continue;
		if (!entry.pPak)
			InterlockedIncrement(&s_nPendingUses);
		entry = { pPak, pInfo };
		bAdded = true;
		break;
	}
	ReleaseSRWLockExclusive(&s_pendingLock);
	return bAdded;
}

// The load info owning pPak if it is still waiting on its use tables, else null. Removes the entry either way.
static uint8_t* Pending_Take(const uint8_t* pPak)
{
	uint8_t* pInfo = nullptr;
	AcquireSRWLockExclusive(&s_pendingLock);
	for (PendingUses_t& entry : s_pendingUses)
	{
		if (entry.pPak != pPak)
			continue;
		if (*reinterpret_cast<const int*>(entry.pInfo + kInfo_Status) == kStatusReadingUses
			&& *reinterpret_cast<uint8_t* const*>(entry.pInfo + kInfo_Pak) == pPak)
			pInfo = entry.pInfo;
		entry = {};
		InterlockedDecrement(&s_nPendingUses);
		break;
	}
	ReleaseSRWLockExclusive(&s_pendingLock);
	return pInfo;
}

static char h_StartLoad(uint8_t* pInfo)
{
	uint8_t* const pPak = *reinterpret_cast<uint8_t**>(pInfo + kInfo_Pak);
	if (!pPak || (Pak_Header(pPak)->nFlags & kFlagSigned))
		return v_StartLoad(pInfo);
	// The step below begins by finishing the first metadata read; do that first so the tables are checked before use.
	if (*reinterpret_cast<const uint64_t*>(pPak + kPak_PendingFill) && !v_FillBuffer(pPak))
		return 0;
	const char* const pszProblem = Pak_CheckTables(pPak);
	if (pszProblem)
	{
		Pak_Refuse(pInfo, pszProblem, "");
		return 0;
	}
	const char nResult = v_StartLoad(pInfo);
	const Header_t& h = *Pak_Header(pPak);
	if (!nResult || (!h.nUses && !h.nDependents))
		return nResult;

	if (*reinterpret_cast<const uint64_t*>(pPak + kPak_PendingFill))
	{
		if (Pending_Add(pPak, pInfo))
			return nResult;
		Pak_Refuse(pInfo, "too many unsigned paks loading at once", "");
		return 0;
	}
	char szDetail[96] = "";
	if (const char* const pszUses = Pak_CheckUseTables(pPak, szDetail))
	{
		Pak_Refuse(pInfo, pszUses, szDetail);
		return 0;
	}
	return nResult;
}

// The asset pass reads the use tables as soon as this reports the second metadata read done.
static char h_FillBuffer(uint8_t* pPak)
{
	const char nDone = v_FillBuffer(pPak);
	if (!nDone || !s_nPendingUses)
		return nDone;
	uint8_t* const pInfo = Pending_Take(pPak);
	if (!pInfo)
		return nDone;
	char szDetail[96] = "";
	const char* const pszProblem = Pak_CheckUseTables(pPak, szDetail);
	if (!pszProblem)
		return nDone;
	// Not done: the state machine stops here and its next pass tears the load down.
	Pak_Refuse(pInfo, pszProblem, szDetail);
	return 0;
}

// Walks the slots the original is about to apply, with its own stop condition.
static void Pak_CheckPointerTargets(uint8_t* pPak)
{
	const Header_t& h = *Pak_Header(pPak);
	const PageRef_t* const pPointers = Pak_Table<PageRef_t>(pPak, kPak_Pointers);
	const Page_t* const pPages = Pak_Table<Page_t>(pPak, kPak_Pages);
	const Slab_t* const pSlabs = Pak_Table<Slab_t>(pPak, kPak_Slabs);
	uint8_t* const* const ppBases = *reinterpret_cast<uint8_t* const* const*>(pPak + kPak_PageBases);
	const uint32_t nFirstPage = *reinterpret_cast<const uint32_t*>(pPak + kPak_FirstPage);
	const uint32_t nPagesDone = *reinterpret_cast<const uint32_t*>(pPak + kPak_PagesDone);
	for (uint32_t i = *reinterpret_cast<const uint32_t*>(pPak + kPak_NextPointer); i < h.nPointers; ++i)
	{
		const PageRef_t& slot = pPointers[i];
		int nRelative = static_cast<int>(slot.nPage - nFirstPage);
		if (nRelative < 0)
			nRelative += h.nPages;
		if (static_cast<uint32_t>(nRelative) >= nPagesDone)
			break;
		PageRef_t* const pTarget = reinterpret_cast<PageRef_t*>(ppBases[slot.nPage] + slot.nOffset);
		const bool bBadPage = pTarget->nPage >= h.nPages;
		if (!bBadPage && pTarget->nOffset <= pSlabs[pPages[pTarget->nPage].nSlab].nSize)
			continue;
		static volatile LONG s_nReported = 0;
		if (InterlockedIncrement(&s_nReported) <= 8)
			S30Log("[PAK-BOUNDS] pointer %u targets page %u offset %u of %u pages -- pointed at page 0\n",
				i, pTarget->nPage, pTarget->nOffset, h.nPages);
		pTarget->nPage = 0;
		pTarget->nOffset = 0;
	}
}

static void h_ApplyPointers(uint8_t* pPak)
{
	if (!(Pak_Header(pPak)->nFlags & kFlagSigned))
		Pak_CheckPointerTargets(pPak);
	v_ApplyPointers(pPak);
}

uint8_t* S30PakBounds_TypeTable(void)
{
	return const_cast<uint8_t*>(s_pTypeTable);
}

bool S30PakBounds_Install(void)
{
	int nStart = 0, nFill = 0, nApply = 0;
	uint8_t* const pStart = S30Pattern_FindUnique(s_pszPatternStartLoad, &nStart);
	uint8_t* const pFill = S30Pattern_FindUnique(s_pszPatternFillBuffer, &nFill);
	uint8_t* const pApply = S30Pattern_FindUnique(s_pszPatternApplyPointers, &nApply);
	if (!pStart || !pFill || !pApply || pStart[kStartLoadTypeTableLea] != 0x48 || pStart[kStartLoadTypeTableLea + 1] != 0x8D
		|| pStart[kStartLoadTypeTableLea + 2] != 0x1D)
	{
		S30Log("[PAK-BOUNDS] unresolved (matches: start %d fill %d apply %d) -- unsigned paks load unchecked\n", nStart, nFill, nApply);
		return false;
	}
	int32_t nRel = 0;
	memcpy(&nRel, pStart + kStartLoadTypeTableLea + 3, sizeof(nRel));
	s_pTypeTable = pStart + kStartLoadTypeTableLea + 7 + nRel;
	v_StartLoad = reinterpret_cast<StartLoad_t>(pStart);
	v_FillBuffer = reinterpret_cast<FillBuffer_t>(pFill);
	v_ApplyPointers = reinterpret_cast<ApplyPointers_t>(pApply);

	DetourTransactionBegin();
	DetourUpdateThread(GetCurrentThread());
	DetourAttach(&reinterpret_cast<PVOID&>(v_StartLoad), h_StartLoad);
	DetourAttach(&reinterpret_cast<PVOID&>(v_FillBuffer), h_FillBuffer);
	DetourAttach(&reinterpret_cast<PVOID&>(v_ApplyPointers), h_ApplyPointers);
	const LONG nError = DetourTransactionCommit();
	S30Log("[PAK-BOUNDS] unsigned paks checked (start +0x%llX, fill +0x%llX, pointers +0x%llX, types +0x%llX, commit %ld)\n",
		static_cast<unsigned long long>(S30Pattern_Rva(pStart)),
		static_cast<unsigned long long>(S30Pattern_Rva(pFill)),
		static_cast<unsigned long long>(S30Pattern_Rva(pApply)),
		static_cast<unsigned long long>(S30Pattern_Rva(s_pTypeTable)), nError);
	return nError == NO_ERROR;
}
