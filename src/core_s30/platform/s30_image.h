#ifndef CORE_S30_IMAGE_H
#define CORE_S30_IMAGE_H
//=============================================================================//
//
// Purpose: identity of the S30 client images client_s30 supports.
//
// Every RVA here was verified by disassembly against the image it is listed
// for. A host that matches none of them gets no hooks.
//
//=============================================================================//
#include <windows.h>
#include <cstdint>
#include <cstring>

struct S30Image_t
{
	DWORD nTimeDateStamp;
	uintptr_t nLauncherMainRva; // WinMain -> LauncherMain call target
	const char* pszBuild;
};

inline const S30Image_t g_S30Images[] =
{
	{ 0x6AAB34CEu, 0x588C50, "R5pc_r5-301_J28_CL11570498_FSv30_1_2026_09_16_17_18" },
};

// The S30 image this process runs, or null.
inline const S30Image_t* S30Image_Get(void)
{
	const HMODULE hExe = GetModuleHandleW(NULL);
	if (!hExe)
		return nullptr;
	const auto* pDos = reinterpret_cast<const IMAGE_DOS_HEADER*>(hExe);
	const auto* pNt = reinterpret_cast<const IMAGE_NT_HEADERS*>(
		reinterpret_cast<const BYTE*>(hExe) + pDos->e_lfanew);
	for (const S30Image_t& image : g_S30Images)
	{
		if (pNt->FileHeader.TimeDateStamp == image.nTimeDateStamp)
			return &image;
	}
	return nullptr;
}

inline uintptr_t S30Image_Base(void)
{
	return reinterpret_cast<uintptr_t>(GetModuleHandleW(NULL));
}

// Export ordinal of pszName in a loaded module, or 0.
inline WORD S30Module_ExportOrdinal(const char* pszDll, const char* pszName)
{
	const uintptr_t base = reinterpret_cast<uintptr_t>(GetModuleHandleA(pszDll));
	if (!base)
		return 0;
	const auto* pNt = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + reinterpret_cast<const IMAGE_DOS_HEADER*>(base)->e_lfanew);
	const IMAGE_DATA_DIRECTORY& dir = pNt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT];
	if (!dir.VirtualAddress)
		return 0;
	const auto* pExp = reinterpret_cast<const IMAGE_EXPORT_DIRECTORY*>(base + dir.VirtualAddress);
	const auto* pNameRvas = reinterpret_cast<const DWORD*>(base + pExp->AddressOfNames);
	const auto* pNameOrds = reinterpret_cast<const WORD*>(base + pExp->AddressOfNameOrdinals);
	for (DWORD i = 0; i < pExp->NumberOfNames; ++i)
	{
		if (!strcmp(reinterpret_cast<const char*>(base + pNameRvas[i]), pszName))
			return static_cast<WORD>(pExp->Base + pNameOrds[i]);
	}
	return 0;
}

// Swaps the host image's import slot for pszDll!pszName, imported by name or by
// ordinal (the S30 exe takes d3d12.dll by ordinal). False if the host does not import it.
inline bool S30Image_PatchImport(const char* pszDll, const char* pszName, void* pHook, void** ppOriginal)
{
	const uintptr_t base = S30Image_Base();
	const auto* pNt = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + reinterpret_cast<const IMAGE_DOS_HEADER*>(base)->e_lfanew);
	const IMAGE_DATA_DIRECTORY& dir = pNt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
	if (!dir.VirtualAddress)
		return false;
	const WORD nOrdinal = S30Module_ExportOrdinal(pszDll, pszName);
	for (auto* pDesc = reinterpret_cast<const IMAGE_IMPORT_DESCRIPTOR*>(base + dir.VirtualAddress); pDesc->Name; ++pDesc)
	{
		if (_stricmp(reinterpret_cast<const char*>(base + pDesc->Name), pszDll) || !pDesc->OriginalFirstThunk)
			continue;
		const auto* pNames = reinterpret_cast<const IMAGE_THUNK_DATA*>(base + pDesc->OriginalFirstThunk);
		auto* pSlots = reinterpret_cast<IMAGE_THUNK_DATA*>(base + pDesc->FirstThunk);
		for (; pNames->u1.AddressOfData; ++pNames, ++pSlots)
		{
			if (IMAGE_SNAP_BY_ORDINAL(pNames->u1.Ordinal))
			{
				if (!nOrdinal || IMAGE_ORDINAL(pNames->u1.Ordinal) != nOrdinal)
					continue;
			}
			else if (strcmp(reinterpret_cast<const IMAGE_IMPORT_BY_NAME*>(base + pNames->u1.AddressOfData)->Name, pszName))
				continue;
			DWORD nOld = 0;
			if (!VirtualProtect(&pSlots->u1.Function, sizeof(pSlots->u1.Function), PAGE_READWRITE, &nOld))
				return false;
			*ppOriginal = reinterpret_cast<void*>(pSlots->u1.Function);
			pSlots->u1.Function = reinterpret_cast<ULONGLONG>(pHook);
			VirtualProtect(&pSlots->u1.Function, sizeof(pSlots->u1.Function), nOld, &nOld);
			return true;
		}
	}
	return false;
}

// Pages above the image and within 2 GB of its base: reachable by rel32 jumps and
// rip-relative operands from anywhere in the image, and by 32-bit image offsets.
inline uint8_t* S30Image_AllocNear(size_t nSize, DWORD nProtect)
{
	const uintptr_t nBase = S30Image_Base();
	const auto* pNt = reinterpret_cast<const IMAGE_NT_HEADERS*>(nBase + reinterpret_cast<const IMAGE_DOS_HEADER*>(nBase)->e_lfanew);
	const uintptr_t nGranularity = 0x10000;
	const uintptr_t nLimit = nBase + 0x7FFF0000ull;
	uintptr_t a = (nBase + pNt->OptionalHeader.SizeOfImage + nGranularity - 1) & ~(nGranularity - 1);
	MEMORY_BASIC_INFORMATION mbi;
	while (a + nSize <= nLimit && VirtualQuery(reinterpret_cast<void*>(a), &mbi, sizeof(mbi)))
	{
		const uintptr_t nRegionEnd = reinterpret_cast<uintptr_t>(mbi.BaseAddress) + mbi.RegionSize;
		if (mbi.State == MEM_FREE && nRegionEnd - a >= nSize)
		{
			if (void* const p = VirtualAlloc(reinterpret_cast<void*>(a), nSize, MEM_COMMIT | MEM_RESERVE, nProtect))
				return static_cast<uint8_t*>(p);
			a += nGranularity;
			continue;
		}
		a = (nRegionEnd + nGranularity - 1) & ~(nGranularity - 1);
	}
	return nullptr;
}

#endif // CORE_S30_IMAGE_H
