//=============================================================================//
//
// Purpose: lets the engine load the RUI module of our own ui_fs pak.
//
// A pak with the module header bit makes the pak loader Authenticode-check
// paks\Win64\<stem>.dll and refuse the pak when the check fails. ui_fs.dll is
// ours and unsigned, so the check passes for exactly that file in the install's
// pak directory; every other module keeps the stock check. A mod cannot use
// this: its files live under mods\, never in the install's paks\Win64.
//
//=============================================================================//
#include <windows.h>
#include <wintrust.h>
#include <cstddef>
#include <cstring>
#include <cwchar>
#include "s30_image.h"
#include "s30_log.h"
#include "pak_module.h"

typedef LONG (WINAPI* WinVerifyTrust_t)(HWND hwnd, GUID* pAction, LPVOID pData);

static WinVerifyTrust_t v_WinVerifyTrust = nullptr;
static wchar_t s_szOwnModule[MAX_PATH];

// WINTRUST_ACTION_GENERIC_VERIFY_V2, the action the pak loader passes.
static const GUID kGenericVerifyV2 = { 0x00AAC56Bu, 0xCD44, 0x11D0, { 0x8C, 0xC2, 0x00, 0xC0, 0x4F, 0xC2, 0x95, 0xEE } };
static const wchar_t* const kOwnModuleName = L"ui_fs.dll";

static bool PakModule_IsOwnModule(const GUID* pAction, const void* pData)
{
	if (!pAction || !pData || memcmp(pAction, &kGenericVerifyV2, sizeof(GUID)) != 0)
		return false;

	const WINTRUST_DATA* const pTrust = static_cast<const WINTRUST_DATA*>(pData);
	if (pTrust->cbStruct < offsetof(WINTRUST_DATA, pFile) + sizeof(pTrust->pFile) ||
		pTrust->dwUnionChoice != WTD_CHOICE_FILE || !pTrust->pFile)
		return false;

	const wchar_t* const pszPath = pTrust->pFile->pcwszFilePath;
	if (!pszPath || !*pszPath || wcsstr(pszPath, L".."))
		return false;

	const wchar_t* pszBase = pszPath;
	for (const wchar_t* p = pszPath; *p; ++p)
	{
		if (*p == L'\\' || *p == L'/')
			pszBase = p + 1;
	}
	if (_wcsicmp(pszBase, kOwnModuleName) != 0)
		return false;

	wchar_t szFull[MAX_PATH];
	const DWORD nFull = GetFullPathNameW(pszPath, MAX_PATH, szFull, nullptr);
	if (!nFull || nFull >= MAX_PATH || _wcsicmp(szFull, s_szOwnModule) != 0)
	{
		S30Log("[PAK-MODULE] %ls is not the install's %ls -- stock Authenticode applies\n", pszPath, s_szOwnModule);
		return false;
	}

	const DWORD nAttrs = GetFileAttributesW(szFull);
	if (nAttrs == INVALID_FILE_ATTRIBUTES || (nAttrs & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)))
		return false;
	return true;
}

static LONG WINAPI h_WinVerifyTrust(HWND hwnd, GUID* pAction, LPVOID pData)
{
	if (PakModule_IsOwnModule(pAction, pData))
	{
		static volatile LONG s_nAnnounced = 0;
		if (InterlockedIncrement(&s_nAnnounced) == 1)
			S30Log("[PAK-MODULE] Authenticode skipped for %ls\n", s_szOwnModule);
		return ERROR_SUCCESS;
	}
	return v_WinVerifyTrust(hwnd, pAction, pData);
}

static bool PakModule_PatchImport(const char* pszDll, const char* pszName, void* pHook, void** ppOriginal)
{
	const uintptr_t base = S30Image_Base();
	const auto* pNt = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + reinterpret_cast<const IMAGE_DOS_HEADER*>(base)->e_lfanew);
	const IMAGE_DATA_DIRECTORY& dir = pNt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
	if (!dir.VirtualAddress)
		return false;
	for (auto* pDesc = reinterpret_cast<const IMAGE_IMPORT_DESCRIPTOR*>(base + dir.VirtualAddress); pDesc->Name; ++pDesc)
	{
		if (_stricmp(reinterpret_cast<const char*>(base + pDesc->Name), pszDll) || !pDesc->OriginalFirstThunk)
			continue;
		const auto* pNames = reinterpret_cast<const IMAGE_THUNK_DATA*>(base + pDesc->OriginalFirstThunk);
		auto* pSlots = reinterpret_cast<IMAGE_THUNK_DATA*>(base + pDesc->FirstThunk);
		for (; pNames->u1.AddressOfData; ++pNames, ++pSlots)
		{
			if (IMAGE_SNAP_BY_ORDINAL(pNames->u1.Ordinal))
				continue;
			const auto* pByName = reinterpret_cast<const IMAGE_IMPORT_BY_NAME*>(base + pNames->u1.AddressOfData);
			if (strcmp(reinterpret_cast<const char*>(pByName->Name), pszName))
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

bool S30PakModule_Install(void)
{
	wchar_t szExe[MAX_PATH];
	const DWORD nLen = GetModuleFileNameW(nullptr, szExe, MAX_PATH);
	if (!nLen || nLen >= MAX_PATH)
		return false;
	wchar_t* const pSlash = wcsrchr(szExe, L'\\');
	if (!pSlash)
		return false;
	pSlash[1] = L'\0';
	if (wcscpy_s(s_szOwnModule, szExe) || wcscat_s(s_szOwnModule, L"paks\\Win64\\") || wcscat_s(s_szOwnModule, kOwnModuleName))
		return false;

	if (!PakModule_PatchImport("wintrust.dll", "WinVerifyTrust", reinterpret_cast<void*>(h_WinVerifyTrust),
		reinterpret_cast<void**>(&v_WinVerifyTrust)))
	{
		S30Log("[PAK-MODULE] wintrust!WinVerifyTrust import not found -- ui_fs.rpak will be refused\n");
		return false;
	}
	S30Log("[PAK-MODULE] trusting %ls only\n", s_szOwnModule);
	return true;
}
