//=============================================================================//
//
// Purpose: aisettings rows from enabled mods, appended after the stock rows.
//
// The settings loader reads scripts/aisettings/classes.txt and hands each
// imported file to a row callback that takes ownership of the KeyValues and
// names the row after its root key. Entities network their row as an index, so
// the rows must match the dedi's one for one: the stock rows from the dedi's
// disk classes.txt, then the same mods in the same order, each row file read
// the way the loader reads its own. Both sides log the row count and a hash of
// the row names.
//
//=============================================================================//
#include <windows.h>
#include <cstdint>
#include <cstring>
#include <string>
#include "thirdparty/detours/include/detours.h"
#include "aisettings_mods.h"
#include "mods.h"
#include "s30_log.h"
#include "s30_pattern.h"

// Client aisettings init, tail: the last default write (+0x1B88), then
// loader( "AI", "scripts/aisettings", _, row, false ).
static const char* const s_pszPatternInitTail =
	"C7 81 88 1B 00 00 00 00 34 43 E8 ?? ?? ?? ?? 4C 8D 0D ?? ?? ?? ?? 40 88 7C 24 20 "
	"48 8D 15 ?? ?? ?? ?? 48 8D 0D ?? ?? ?? ?? E8";
static const ptrdiff_t kTailRowLea = 0x0F;
static const ptrdiff_t kTailLoaderCall = 0x29;

// Inside the loader, each the start of the instruction that carries the operand.
static const ptrdiff_t kLoaderKvSystemLea = 0x4C;   // lea rcx, [rip+KeyValues system]
static const ptrdiff_t kLoaderFileSystemLoad = 0xE9; // mov rax, [rip+filesystem]
static const ptrdiff_t kLoaderLoadFromFile = 0x118;  // call KeyValues::LoadFromFile

static const size_t kKeyValuesSize = 0x40;

typedef void (*SettingsRow_t)(void* pKV, char* pszPath);
typedef void (*SettingsLoader_t)(const char* pszKind, const char* pszDir, int64_t a3, SettingsRow_t pfnRow, char bFreeKV);
typedef bool (*LoadFromFile_t)(void* pKV, void* pFileSystem, const char* pszPath, int64_t a4, const char* pszPathId, void* pfnInclude);

static SettingsLoader_t v_SettingsLoader = nullptr;
static SettingsRow_t v_AISettingsRow = nullptr;
static LoadFromFile_t v_LoadFromFile = nullptr;
static void** s_ppKvSystem = nullptr;   // the KeyValues system object; its first member is the vtable
static void* const* s_ppFileSystem = nullptr;

static int s_nRows = 0;
static uint32_t s_nNameHash = 0;
// The dedi builds its stock rows from platform/scripts/aisettings/classes.txt; the client's GAME path
// resolves a different, shorter list, so the stock pass reads the dedi's files or every row index is off.
static std::string s_diskDir;

static void** KvSystem_VTable(void)
{
	return *reinterpret_cast<void***>(s_ppKvSystem);
}

static const char* KeyValues_Name(const void* pKV)
{
	if (!pKV)
		return "";
	const uint8_t* const p = static_cast<const uint8_t*>(pKV);
	const int nSymbol = p[3] | (*reinterpret_cast<const uint16_t*>(p + 4) << 8);
	typedef const char* (*GetString_t)(void* pThis, int nSymbol);
	const char* const pszName = reinterpret_cast<GetString_t>(KvSystem_VTable()[4])(s_ppKvSystem, nSymbol);
	return pszName ? pszName : "";
}

static void* KeyValues_Create(const char* pszName)
{
	typedef void* (*Alloc_t)(void* pThis, int64_t nSize);
	typedef int (*GetSymbol_t)(void* pThis, int* pnCaseInsensitive, const char* pszName, bool bCreate);

	uint8_t* const p = static_cast<uint8_t*>(reinterpret_cast<Alloc_t>(KvSystem_VTable()[1])(s_ppKvSystem, kKeyValuesSize));
	if (!p)
		return nullptr;
	memset(p, 0, kKeyValuesSize);

	int nCaseInsensitive = -1;
	const int nSymbol = reinterpret_cast<GetSymbol_t>(KvSystem_VTable()[10])(s_ppKvSystem, &nCaseInsensitive, pszName, true);
	*reinterpret_cast<uint32_t*>(p) = static_cast<uint32_t>(nCaseInsensitive) & 0xFFFFFFu;
	p[3] = static_cast<uint8_t>(nSymbol);
	*reinterpret_cast<uint16_t*>(p + 4) = static_cast<uint16_t>(nSymbol >> 8);
	return p;
}

static void AISettingsMods_HashName(const char* pszName)
{
	for (const char* p = pszName; *p; ++p)
		s_nNameHash = (s_nNameHash ^ static_cast<uint8_t>(tolower(static_cast<uint8_t>(*p)))) * 16777619u;
	s_nNameHash = (s_nNameHash ^ '\n') * 16777619u;
	++s_nRows;
}

static void CountedRow(void* pKV, char* pszPath)
{
	AISettingsMods_HashName(KeyValues_Name(pKV));
	v_AISettingsRow(pKV, pszPath);
}

static int AISettingsMods_Append(void)
{
	void* const pFileSystem = *s_ppFileSystem ? static_cast<uint8_t*>(*s_ppFileSystem) + 8 : nullptr;
	int nAdded = 0;

	for (const S30Mod_t* const pMod : S30Mods_Resolved())
	{
		if (!pMod->enabled || pMod->aiSettingsFiles.empty())
			continue;
		if (!pMod->realmBoth)
		{
			S30Log("[AI-SETTINGS] mod '%s' declares aisettings rows but is not realm \"both\"; rows skipped\n", pMod->id.c_str());
			continue;
		}

		for (const std::string& row : pMod->aiSettingsFiles)
		{
			std::string path = S30Mods_InstallRoot() + pMod->basePath + "scripts/aisettings/" + row + ".txt";
			for (char& c : path)
				if (c == '\\')
					c = '/';
			if (path.size() >= MAX_PATH)
				continue;

			char szPath[MAX_PATH];
			memcpy(szPath, path.c_str(), path.size() + 1);

			// A failed or misnamed file is leaked rather than freed: it is rare, logged, and tiny.
			void* const pKV = KeyValues_Create(szPath);
			if (!pKV || !v_LoadFromFile(pKV, pFileSystem, szPath, 0, "GAME", nullptr))
			{
				S30Log("[AI-SETTINGS] mod '%s' row '%s': %s missing or unreadable; row skipped (server indices will differ)\n",
					pMod->id.c_str(), row.c_str(), szPath);
				continue;
			}
			const char* const pszRoot = KeyValues_Name(pKV);
			if (_stricmp(pszRoot, row.c_str()))
			{
				S30Log("[AI-SETTINGS] mod '%s' row '%s': root key is '%s'; row skipped (server indices will differ)\n",
					pMod->id.c_str(), row.c_str(), pszRoot);
				continue;
			}

			AISettingsMods_HashName(row.c_str());
			v_AISettingsRow(pKV, szPath);
			++nAdded;
		}
	}
	return nAdded;
}

static void h_SettingsLoader(const char* pszKind, const char* pszDir, int64_t a3, SettingsRow_t pfnRow, char bFreeKV)
{
	if (pfnRow != v_AISettingsRow || bFreeKV || !pszDir || _stricmp(pszDir, "scripts/aisettings"))
	{
		v_SettingsLoader(pszKind, pszDir, a3, pfnRow, bFreeKV);
		return;
	}

	const bool bDisk = !s_diskDir.empty();
	s_nRows = 0;
	s_nNameHash = 2166136261u;
	v_SettingsLoader(pszKind, bDisk ? s_diskDir.c_str() : pszDir, a3, CountedRow, bFreeKV);
	const int nStock = s_nRows;
	const int nMods = AISettingsMods_Append();
	S30Log("[AI-SETTINGS] client rows %d (stock %d from %s, mods %d), names %08x\n",
		s_nRows, nStock, bDisk ? "disk" : "game", nMods, s_nNameHash);
}

static bool AISettingsMods_Opcodes(const uint8_t* p, uint8_t b0, uint8_t b1, uint8_t b2)
{
	return p[0] == b0 && (!b1 || p[1] == b1) && (!b2 || p[2] == b2);
}

static const uint8_t* AISettingsMods_Rip(const uint8_t* pInsn, int nDispOffset, int nLength)
{
	return pInsn + nLength + *reinterpret_cast<const int32_t*>(pInsn + nDispOffset);
}

bool S30AISettingsMods_Install(void)
{
	int nMatches = 0;
	const uint8_t* const pTail = S30Pattern_FindUnique(s_pszPatternInitTail, &nMatches);
	if (!pTail)
	{
		S30Log("[AI-SETTINGS] init tail unresolved (%d matches) -- mod aisettings rows are not loaded\n", nMatches);
		return false;
	}

	const uint8_t* const pLoader = AISettingsMods_Rip(pTail + kTailLoaderCall, 1, 5);
	if (!AISettingsMods_Opcodes(pLoader + kLoaderKvSystemLea, 0x48, 0x8D, 0x0D)
		|| !AISettingsMods_Opcodes(pLoader + kLoaderFileSystemLoad, 0x48, 0x8B, 0x05)
		|| !AISettingsMods_Opcodes(pLoader + kLoaderLoadFromFile, 0xE8, 0, 0))
	{
		S30Log("[AI-SETTINGS] loader layout mismatch -- mod aisettings rows are not loaded\n");
		return false;
	}

	v_AISettingsRow = reinterpret_cast<SettingsRow_t>(const_cast<uint8_t*>(AISettingsMods_Rip(pTail + kTailRowLea, 3, 7)));
	v_SettingsLoader = reinterpret_cast<SettingsLoader_t>(const_cast<uint8_t*>(pLoader));
	s_ppKvSystem = reinterpret_cast<void**>(const_cast<uint8_t*>(AISettingsMods_Rip(pLoader + kLoaderKvSystemLea, 3, 7)));
	s_ppFileSystem = reinterpret_cast<void* const*>(AISettingsMods_Rip(pLoader + kLoaderFileSystemLoad, 3, 7));
	v_LoadFromFile = reinterpret_cast<LoadFromFile_t>(const_cast<uint8_t*>(AISettingsMods_Rip(pLoader + kLoaderLoadFromFile, 1, 5)));

	std::string diskDir = S30Mods_InstallRoot() + "platform/scripts/aisettings";
	for (char& c : diskDir)
		if (c == '\\')
			c = '/';
	const DWORD nAttr = GetFileAttributesA((diskDir + "/classes.txt").c_str());
	if (nAttr != INVALID_FILE_ATTRIBUTES && !(nAttr & FILE_ATTRIBUTE_DIRECTORY) && diskDir.size() < 200)
		s_diskDir = diskDir;
	else
		S30Log("[AI-SETTINGS] %s/classes.txt missing; stock rows come from the game files and will not match the dedi\n", diskDir.c_str());

	DetourTransactionBegin();
	DetourUpdateThread(GetCurrentThread());
	DetourAttach(&reinterpret_cast<PVOID&>(v_SettingsLoader), h_SettingsLoader);
	const LONG nError = DetourTransactionCommit();
	S30Log("[AI-SETTINGS] settings loader %s\n", nError == NO_ERROR ? "hooked" : "FAILED");
	return nError == NO_ERROR;
}
