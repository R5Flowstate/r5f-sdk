//=============================================================================//
//
// Purpose: bound a packed BSP lump to the map file.
//
// CMapLoadHelper::CMapLoadHelper takes the lump's fileofs/filelen from the BSP
// header table and seeks/reads that range without comparing it to the map file
// size. A mod-supplied BSP can point a lump past EOF; the read returns short and
// the lump buffer keeps uninitialized bytes that the lump parser then walks.
// The S21 client refuses the same case in its CMapLoadHelper (modelloader.cpp).
//
// =============================================================================//
#include <windows.h>
#include <cstdint>
#include <cstdlib>
#include "thirdparty/detours/include/detours.h"
#include "concommand.h"
#include "map_lump_guard.h"
#include "s30_image.h"
#include "s30_log.h"
#include "s30_pattern.h"

// CMapLoadHelper::CMapLoadHelper(int lump): stores the lump id at +0, size at +4
// and offset at +8, then seeks/reads the map handle when the size is nonzero.
static const char* const s_pszPatternMapLoadHelper =
	"48 89 5C 24 ? 48 89 6C 24 ? 48 89 74 24 ? 57 48 81 EC ? ? ? ? 48 8D B9";

// Globals the ctor reads (S30.1; all filled by CMapLoadHelper::Init).
static const uintptr_t kRvaLumpTable = 0x7BA5EE0;   // unk_147BA5EE0, 16 bytes per lump
static const uintptr_t kRvaLumpCount = 0x7BA5EDC;   // int, lumps the header declares
static const uintptr_t kRvaSpecialLump = 0x7BA6E30; // lump 35 entry (16 bytes)
static const uintptr_t kRvaMapHandle = 0x7BA68C0;   // FileHandle_t of the open BSP
static const uintptr_t kRvaSidecarMode = 0x4C9B55D; // nonzero: lump data in .bsp_lump.client
static const uintptr_t kRvaFileSystem = 0x1B4B680;  // engine filesystem singleton pointer

static const int kSpecialLump = 35;
static const int kLumpStride = 16;
static const int kSizeSlot = 7; // IBaseFileSystem::Size (Read,Write,Open,Close,Seek,Tell,FSize,Size)
static const ptrdiff_t kOffLumpSize = 4;
static const ptrdiff_t kOffLumpOffset = 8;

struct MapLumpEntry_t
{
	int32_t nFileOffset;
	int32_t nFileLength;
};

typedef void* (__fastcall* MapLoadHelperCtor_t)(void* pThis, int nLump);
typedef int64_t (__fastcall* FsSize_t)(void* pFs, int64_t hFile);

static MapLoadHelperCtor_t v_MapLoadHelperCtor = nullptr;

static bool Image_Contains(const void* pAddress)
{
	if (!pAddress)
		return false;
	const uintptr_t base = S30Image_Base();
	const auto* pDos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
	const auto* pNt = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + pDos->e_lfanew);
	const uintptr_t p = reinterpret_cast<uintptr_t>(pAddress);
	return p >= base && p < base + pNt->OptionalHeader.SizeOfImage;
}

static bool Image_IsExecutable(const void* pAddress)
{
	if (!Image_Contains(pAddress))
		return false;
	const uintptr_t base = S30Image_Base();
	const auto* pDos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
	const auto* pNt = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + pDos->e_lfanew);
	const uintptr_t p = reinterpret_cast<uintptr_t>(pAddress);
	const IMAGE_SECTION_HEADER* pSec = IMAGE_FIRST_SECTION(pNt);
	for (WORD i = 0; i < pNt->FileHeader.NumberOfSections; ++i, ++pSec)
	{
		if (!(pSec->Characteristics & IMAGE_SCN_MEM_EXECUTE))
			continue;
		const uintptr_t nStart = base + pSec->VirtualAddress;
		if (p >= nStart && p < nStart + pSec->Misc.VirtualSize)
			return true;
	}
	return false;
}

// IBaseFileSystem::Size through the same vtable the ctor seeks with. The slot is
// shared by every engine file read; validate both pointers are image code before
// calling, so an interface change fails open instead of jumping at random.
static void MapLump_LogSizeUnresolved(void)
{
	static volatile LONG s_nLogged = 0;
	if (InterlockedIncrement(&s_nLogged) == 1)
		S30Log("[MAP-LUMP] filesystem Size slot unresolved -- lump ranges not checked\n");
}

static int64_t MapLump_FileSize(int64_t hMap)
{
	if (hMap == 0 || hMap == -1)
		return -1;
	void* const pFs = *reinterpret_cast<void* const*>(S30Image_Base() + kRvaFileSystem);
	if (!pFs)
	{
		MapLump_LogSizeUnresolved();
		return -1;
	}
	void** const pVt = *reinterpret_cast<void***>(static_cast<uint8_t*>(pFs) + 8);
	if (!Image_Contains(pVt) || !Image_IsExecutable(pVt[kSizeSlot]))
	{
		MapLump_LogSizeUnresolved();
		return -1;
	}
	const FsSize_t pSize = reinterpret_cast<FsSize_t>(pVt[kSizeSlot]);
	return pSize(static_cast<uint8_t*>(pFs) + 8, hMap);
}

static MapLumpEntry_t* MapLump_Entry(const int nLump)
{
	const uintptr_t base = S30Image_Base();
	if (nLump == kSpecialLump)
		return reinterpret_cast<MapLumpEntry_t*>(base + kRvaSpecialLump);
	const int nCount = *reinterpret_cast<const int*>(base + kRvaLumpCount);
	if (nLump < 0 || nLump >= nCount)
		return nullptr;
	return reinterpret_cast<MapLumpEntry_t*>(base + kRvaLumpTable + static_cast<uintptr_t>(nLump) * kLumpStride);
}

static bool MapLump_RangeFits(const MapLumpEntry_t& entry, const int64_t nFileSize)
{
	if (!entry.nFileLength || nFileSize <= 0)
		return true;
	const int64_t nOffset = entry.nFileOffset;
	const int64_t nLength = entry.nFileLength;
	return nOffset >= 0 && nOffset <= nFileSize && nLength <= nFileSize - nOffset;
}

static void* __fastcall h_MapLoadHelperCtor(void* pThis, const int nLump)
{
	if (!pThis || !v_MapLoadHelperCtor)
		return v_MapLoadHelperCtor(pThis, nLump);

	const uintptr_t base = S30Image_Base();
	if (*reinterpret_cast<const uint8_t*>(base + kRvaSidecarMode))
		return v_MapLoadHelperCtor(pThis, nLump);

	MapLumpEntry_t* const pEntry = MapLump_Entry(nLump);
	if (!pEntry || MapLump_RangeFits(*pEntry, MapLump_FileSize(*reinterpret_cast<const int64_t*>(base + kRvaMapHandle))))
		return v_MapLoadHelperCtor(pThis, nLump);

	static volatile LONG s_nRefused = 0;
	const LONG n = InterlockedIncrement(&s_nRefused);
	if (n <= 8 || (n % 64) == 0)
	{
		S30Log("[MAP-LUMP] lump %d offset %d length %d is outside the BSP -- refused (total %ld)\n",
			nLump, pEntry->nFileOffset, pEntry->nFileLength, n);
	}

	// Take the ctor's own no-data path, then leave the S21 refusal state.
	const int32_t nSavedLength = pEntry->nFileLength;
	pEntry->nFileLength = 0;
	void* const pResult = v_MapLoadHelperCtor(pThis, nLump);
	pEntry->nFileLength = nSavedLength;
	*reinterpret_cast<int32_t*>(static_cast<uint8_t*>(pThis) + kOffLumpSize) = 0;
	*reinterpret_cast<int32_t*>(static_cast<uint8_t*>(pThis) + kOffLumpOffset) = 0;
	return pResult;
}

bool S30MapLumpGuard_Install(void)
{
	S30ConCommand_RegisterConVar("sdk_map_lump_bounds", "1",
		"1 = refuse a packed BSP lump whose offset/length falls outside the map file.");
	const char* const pszOn = S30ConCommand_GetString("sdk_map_lump_bounds");
	if (pszOn && atoi(pszOn) == 0)
	{
		S30Log("[MAP-LUMP] sdk_map_lump_bounds=0 -- lump ranges unchecked\n");
		return true;
	}

	int nMatches = 0;
	v_MapLoadHelperCtor = reinterpret_cast<MapLoadHelperCtor_t>(
		S30Pattern_FindUnique(s_pszPatternMapLoadHelper, &nMatches));
	if (!v_MapLoadHelperCtor)
	{
		S30Log("[MAP-LUMP] CMapLoadHelper ctor unresolved (matches=%d) -- lump ranges unchecked\n", nMatches);
		return false;
	}

	DetourTransactionBegin();
	DetourUpdateThread(GetCurrentThread());
	DetourAttach(&reinterpret_cast<PVOID&>(v_MapLoadHelperCtor), &h_MapLoadHelperCtor);
	const LONG nError = DetourTransactionCommit();
	if (nError != NO_ERROR)
	{
		S30Log("[MAP-LUMP] attach failed (%ld) -- lump ranges unchecked\n", nError);
		v_MapLoadHelperCtor = nullptr;
		return false;
	}

	S30Log("[MAP-LUMP] packed lump ranges checked against the BSP size (r5apex+0x%llX)\n",
		static_cast<unsigned long long>(S30Pattern_Rva(reinterpret_cast<void*>(v_MapLoadHelperCtor))));
	return true;
}
