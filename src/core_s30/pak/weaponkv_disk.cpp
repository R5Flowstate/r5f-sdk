//=============================================================================//
//
// Purpose: weapon settings from loose platform and mod .txt files, parsed into fresh settings groups.
//
//=============================================================================//
#include <windows.h>
#include <algorithm>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include "thirdparty/detours/include/detours.h"
#include "mods.h"
#include "pluginsystem/mod_overrides_util.h"
#include "s30_log.h"
#include "s30_pattern.h"
#include "sdk_commands.h"
#include "weaponkv_disk.h"

static const size_t kMaxWeaponFile = 2 * 1024 * 1024;
static const size_t kMaxWeaponName = 63;
static const size_t kMaxCached = 1024;
static const size_t kMaxPatchFile = 4 * 1024 * 1024;
static const size_t kMaxPatchFiles = 16;

// The loader: "weapon/%s.rpak" name format, then the asset lookup.
static const char* const s_pszPatternLoader =
	"48 89 5C 24 08 48 89 74 24 18 55 57 41 56 48 8D AC 24 70 FE FF FF 48 81 EC 90 02 00 00 48 8B F9 48 8D 15 ?? ?? ?? ?? 4C 8B C1";
// Sites inside the loader (offset, expected opcode bytes) the helpers are read from.
struct LoaderSite_t { int nOffset; const char* pszBytes; size_t nBytes; };
static const LoaderSite_t s_siteKvSystem = { 0x107, "\x48\x8B\x05", 3 };   // mov rax, [KeyValues system]
static const LoaderSite_t s_siteKvInit = { 0x12F, "\xE8", 1 };            // KeyValues init(name)
static const LoaderSite_t s_siteGetFn = { 0x14C, "\x48\x8D\x05", 3 };      // CUtlBuffer get-overflow fn
static const LoaderSite_t s_sitePutFn = { 0x161, "\x48\x8D\x05", 3 };      // CUtlBuffer put-overflow fn
static const LoaderSite_t s_siteSetExternal = { 0x1A2, "\xE8", 1 };       // CUtlBuffer::SetExternalBuffer
static const LoaderSite_t s_siteFileSystem = { 0x1A7, "\x4C\x8B\x0D", 3 };  // mov r9, [filesystem]
static const LoaderSite_t s_siteLoadBuffer = { 0x1DE, "\xE8", 1 };        // KeyValues::LoadFromBuffer
static const LoaderSite_t s_siteClone = { 0x206, "\xE8", 1 };             // group copy (allocator inside)
static const LoaderSite_t s_siteMerge = { 0x215, "\xE8", 1 };             // KeyValues -> group merge
static const int kCloneAllocatorLea = 0x10;                               // lea rcx, [group allocator]
static const size_t kGroupSize = 0x30;
static const size_t kKeyValuesSize = 0x40;
static const size_t kUtlBufferSize = 0x50;
static const int kUtlBufferGetFn = 0x40;
static const int kUtlBufferPutFn = 0x48;
static const int kUtlBufferFlagsReadOnlyText = 9;

typedef void* (*Loader_t)(const char* pszWeapon);
typedef void* (*KvInit_t)(void* pKv, const char* pszName);
typedef void (*SetExternal_t)(void* pBuf, const void* pData, int64_t nSize, int64_t nInitialPut, int nFlags);
typedef bool (*LoadBuffer_t)(void* pKv, const char* pszResource, void* pBuf, void* pFileSystem, const char* pszPathId, void* pUnused, int nFlags);
typedef void (*Merge_t)(void* pGroup, void* pKv);
typedef void* (*KvAlloc_t)(void* pSystem, size_t nSize);
typedef void* (*GroupAlloc_t)(void* pAllocator, size_t nSize, size_t nAlign, int nFlags);

static Loader_t v_Loader = nullptr;
static uint8_t* s_pKvSystem = nullptr;
static KvInit_t v_KvInit = nullptr;
static void* s_pGetFn = nullptr;
static void* s_pPutFn = nullptr;
static SetExternal_t v_SetExternal = nullptr;
static uint8_t** s_ppFileSystem = nullptr;
static LoadBuffer_t v_LoadBuffer = nullptr;
static Merge_t v_Merge = nullptr;
static uint8_t* s_pGroupAllocator = nullptr;

static SRWLOCK s_lock = SRWLOCK_INIT;
static std::unordered_map<std::string, void*> s_groups; // lowercase weapon -> group (null = no disk file)
static std::string s_platformDir; // <game>/platform/scripts/weapons/ (backslashes)

static uint8_t* Wkv_Site(uint8_t* pFunc, const LoaderSite_t& site)
{
	return memcmp(pFunc + site.nOffset, site.pszBytes, site.nBytes) == 0 ? pFunc + site.nOffset : nullptr;
}

static uint8_t* Wkv_Rel(uint8_t* pInsn, int nDispOffset, int nLength)
{
	int32_t nDisp = 0;
	memcpy(&nDisp, pInsn + nDispOffset, sizeof(nDisp));
	return pInsn + nLength + nDisp;
}

static bool Wkv_IsPlainFile(const std::string& path)
{
	WIN32_FILE_ATTRIBUTE_DATA data;
	return GetFileAttributesExA(path.c_str(), GetFileExInfoStandard, &data)
		&& !(data.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT))
		&& !data.nFileSizeHigh && data.nFileSizeLow && data.nFileSizeLow <= kMaxWeaponFile;
}

static bool Wkv_IsWeaponName(const std::string& weapon)
{
	if (weapon.empty() || weapon.size() > 96)
		return false;
	for (const char c : weapon)
	{
		if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_'))
			return false;
	}
	return true;
}

// A mod owns every weapon named <namespace>__*; it ships those without declaring them.
static bool Wkv_ModOwnsWeapon(const S30Mod_t& mod, const std::string& weapon)
{
	return !mod.nameSpace.empty() && weapon.size() > mod.nameSpace.size() + 2
		&& weapon.compare(0, mod.nameSpace.size(), mod.nameSpace) == 0
		&& weapon.compare(mod.nameSpace.size(), 2, "__") == 0;
}

// platform/scripts/weapons/<name>.txt, the folder the server reads too, else the enabled mod
// that declares or owns the weapon.
static std::string Wkv_FindFile(const std::string& weapon, std::string& origin)
{
	if (!Wkv_IsWeaponName(weapon))
		return std::string();
	std::string path = s_platformDir + weapon + ".txt";
	if (Wkv_IsPlainFile(path))
	{
		origin = "platform";
		return path;
	}
	for (const S30Mod_t* pMod : S30Mods_Resolved())
	{
		if (!pMod->enabled)
			continue;
		const bool bOwned = Wkv_ModOwnsWeapon(*pMod, weapon);
		for (size_t i = 0; i < pMod->weapons.size() + (bOwned ? 1 : 0); ++i)
		{
			if (i < pMod->weapons.size() && pMod->weapons[i] != weapon)
				continue;
			path = S30Mods_InstallRoot() + pMod->basePath + "scripts\\weapons\\" + weapon + ".txt";
			for (char& c : path)
				if (c == '/')
					c = '\\';
			if (Wkv_IsPlainFile(path))
			{
				origin = pMod->id;
				return path;
			}
		}
	}
	return std::string();
}

static bool Wkv_ReadText(const std::string& path, std::string& out)
{
	const HANDLE h = CreateFileA(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
	if (h == INVALID_HANDLE_VALUE)
		return false;
	LARGE_INTEGER size;
	bool bOk = GetFileSizeEx(h, &size) && size.QuadPart > 0 && size.QuadPart <= static_cast<LONGLONG>(kMaxWeaponFile);
	if (bOk)
	{
		out.resize(static_cast<size_t>(size.QuadPart));
		DWORD nRead = 0;
		bOk = ReadFile(h, &out[0], static_cast<DWORD>(out.size()), &nRead, nullptr) && nRead == out.size();
	}
	CloseHandle(h);
	return bOk;
}

// A line marked "// server" holds a setting only the server reads.
static void Wkv_BlankServerLines(std::string& text)
{
	static const char s_szMarker[] = "// server";
	size_t nPos = 0;
	while ((nPos = text.find(s_szMarker, nPos)) != std::string::npos)
	{
		const size_t nPrev = text.rfind('\n', nPos);
		size_t nEnd = text.find('\n', nPos);
		if (nEnd == std::string::npos)
			nEnd = text.size();
		for (size_t i = nPrev == std::string::npos ? 0 : nPrev + 1; i < nEnd; ++i)
		{
			if (text[i] != '\r')
				text[i] = ' ';
		}
		nPos = nEnd;
	}
}

bool S30WeaponKv_ParseModPatches(S30Mod_t& mod)
{
	if (mod.nameSpace.empty())
		return true;

	std::string dir = S30Mods_InstallRoot() + mod.basePath + "weapon_patches";
	for (char& c : dir)
		if (c == '/')
			c = '\\';
	const std::string prefix = mod.nameSpace + "__";

	std::vector<std::string> files;
	WIN32_FIND_DATAA fd;
	const HANDLE hFind = FindFirstFileA((dir + "\\" + prefix + "*.vdf").c_str(), &fd);
	if (hFind != INVALID_HANDLE_VALUE)
	{
		do
		{
			if (fd.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT))
				continue;
			const std::string name = fd.cFileName;
			const size_t nLen = name.size();
			if (nLen <= prefix.size() + 4 || _strnicmp(name.c_str(), prefix.c_str(), prefix.size()) != 0
				|| _stricmp(name.c_str() + nLen - 4, ".vdf") != 0)
				continue;
			if (files.size() >= kMaxPatchFiles)
			{
				S30Log("[MOD-OWN] Mod '%s' ships more than %zu weapon patch files. Refusing the mod\n",
					mod.id.c_str(), kMaxPatchFiles);
				FindClose(hFind);
				return false;
			}
			files.push_back(name);
		} while (FindNextFileA(hFind, &fd));
		FindClose(hFind);
	}
	if (files.empty())
		return true;

	std::sort(files.begin(), files.end());

	int nWeapons = 0;
	for (const std::string& file : files)
	{
		const std::string path = dir + "\\" + file;
		const HANDLE hFile = CreateFileA(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
			FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
		bool bOk = hFile != INVALID_HANDLE_VALUE;
		LARGE_INTEGER nSize = {};
		if (bOk)
			bOk = GetFileSizeEx(hFile, &nSize) && nSize.QuadPart > 0 && nSize.QuadPart <= static_cast<LONGLONG>(kMaxPatchFile);
		std::string text;
		if (bOk)
		{
			text.resize(static_cast<size_t>(nSize.QuadPart));
			DWORD nRead = 0;
			bOk = ReadFile(hFile, &text[0], static_cast<DWORD>(text.size()), &nRead, nullptr) && nRead == text.size();
		}
		if (hFile != INVALID_HANDLE_VALUE)
			CloseHandle(hFile);
		if (!bOk)
		{
			S30Log("[MOD-OWN] Mod '%s' has an unreadable weapon patch file '%s'. Refusing the mod\n",
				mod.id.c_str(), file.c_str());
			return false;
		}

		const char* pszWhy = "";
		if (!ModOverrides_ParseWeaponPatchText(text, mod.weaponPatches, nWeapons, pszWhy))
		{
			S30Log("[MOD-OWN] Mod '%s' has an invalid weapon patch file '%s' (%s). Refusing the mod\n",
				mod.id.c_str(), file.c_str(), pszWhy);
			return false;
		}
	}
	return true;
}

static void Wkv_ApplyWeaponPatches(const std::string& weapon, std::string& text)
{
	if (weapon.empty() || text.empty())
		return;

	static std::mutex s_patchLogMutex;
	static std::unordered_set<std::string> s_missingLogged;

	for (const S30Mod_t* pMod : S30Mods_Resolved())
	{
		if (!pMod || !pMod->enabled)
			continue;
		for (const ModOverridesWeaponPatch_t& patch : pMod->weaponPatches)
		{
			if (_stricmp(patch.weapon.c_str(), weapon.c_str()) != 0)
				continue;

			double result = 0.0;
			if (!ModOverrides_PatchWeaponField(text, patch.field.c_str(), patch.op.c_str(), patch.value, result))
			{
				const std::string key = pMod->id + " " + weapon + " " + patch.field;
				std::lock_guard<std::mutex> lk(s_patchLogMutex);
				if (s_missingLogged.find(key) == s_missingLogged.end() && s_missingLogged.size() < 16384)
				{
					s_missingLogged.insert(key);
					S30Log("[MOD-WEAPON] %s: %s has no numeric field %s\n",
						pMod->id.c_str(), weapon.c_str(), patch.field.c_str());
				}
				continue;
			}
		}
	}
}

static void* Wkv_BuildGroup(const std::string& weapon, const std::string& path)
{
	std::string text;
	if (!Wkv_ReadText(path, text))
		return nullptr;
	Wkv_BlankServerLines(text);
	Wkv_ApplyWeaponPatches(weapon, text);
	text.push_back('\0');

	void** const pKvVtable = *reinterpret_cast<void***>(s_pKvSystem);
	void* const pKv = reinterpret_cast<KvAlloc_t>(pKvVtable[1])(s_pKvSystem, kKeyValuesSize);
	if (!pKv)
		return nullptr;
	v_KvInit(pKv, "WeaponDatafile");

	alignas(16) uint8_t buffer[kUtlBufferSize] = {};
	*reinterpret_cast<void**>(buffer + kUtlBufferGetFn) = s_pGetFn;
	*reinterpret_cast<void**>(buffer + kUtlBufferPutFn) = s_pPutFn;
	const int64_t nLen = static_cast<int64_t>(text.size() - 1);
	v_SetExternal(buffer, text.data(), nLen, nLen, kUtlBufferFlagsReadOnlyText);

	const std::string resource = "scripts/weapons/" + weapon + ".txt";
	uint8_t* const pFileSystem = *s_ppFileSystem ? *s_ppFileSystem + 8 : nullptr;
	if (!v_LoadBuffer(pKv, resource.c_str(), buffer, pFileSystem, "GAME", nullptr, 3))
	{
		S30Log("[WEAPON-KV] %s does not parse; the packed settings stay\n", path.c_str());
		return nullptr;
	}
	void* const pGroup = reinterpret_cast<GroupAlloc_t>(*reinterpret_cast<void**>(s_pGroupAllocator))(s_pGroupAllocator, kGroupSize, 8, 0);
	if (!pGroup)
		return nullptr;
	memset(pGroup, 0, kGroupSize);
	// The merge only names child groups. The weapon-info copy strlen()s the root name at +0.
	static const char s_szRootName[] = "WeaponData";
	void* const pRootName = reinterpret_cast<GroupAlloc_t>(*reinterpret_cast<void**>(s_pGroupAllocator))(s_pGroupAllocator, sizeof(s_szRootName), 8, 0);
	if (!pRootName)
		return nullptr;
	memcpy(pRootName, s_szRootName, sizeof(s_szRootName));
	*reinterpret_cast<void**>(pGroup) = pRootName;
	v_Merge(pGroup, pKv);
	return pGroup;
}

// -moddev: the engine reads all weapons in one burst per level load, before the CLIENT
// VM starts. A lookup after a quiet gap opens a new burst, which reads disk again.
void S30WeaponKv_DevReload(void)
{
	if (!S30Mods_DevMode())
		return;
	AcquireSRWLockExclusive(&s_lock);
	s_groups.clear();
	S30Mods_DevReloadWeaponPatches();
	ReleaseSRWLockExclusive(&s_lock);
	S30Log("[MODDEV] weapon files and patches are read again\n");
}

static void Wkv_DevNewBurst(void)
{
	static const ULONGLONG kBurstGapMs = 2000;
	static ULONGLONG s_nLastLookup = 0;
	if (!S30Mods_DevMode())
		return;
	AcquireSRWLockExclusive(&s_lock);
	const ULONGLONG nNow = GetTickCount64();
	if (!s_groups.empty() && nNow - s_nLastLookup > kBurstGapMs)
	{
		s_groups.clear();
		S30Mods_DevReloadWeaponPatches();
		S30Log("[MODDEV] weapon files and patches are read again\n");
	}
	s_nLastLookup = nNow;
	ReleaseSRWLockExclusive(&s_lock);
}

static void* h_Loader(const char* pszWeapon)
{
	const size_t nLen = pszWeapon ? strnlen(pszWeapon, kMaxWeaponName + 1) : 0;
	if (!nLen || nLen > kMaxWeaponName)
		return v_Loader(pszWeapon);
	std::string weapon(pszWeapon, nLen);
	for (char& c : weapon)
		c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
	if (weapon.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789_") != std::string::npos)
		return v_Loader(pszWeapon);

	Wkv_DevNewBurst();
	AcquireSRWLockShared(&s_lock);
	const auto it = s_groups.find(weapon);
	const bool bKnown = it != s_groups.end();
	void* const pCached = bKnown ? it->second : nullptr;
	ReleaseSRWLockShared(&s_lock);
	if (bKnown)
		return pCached ? pCached : v_Loader(pszWeapon);

	// The server indexes a weapon's mods by this file, so it replaces the packed settings.
	std::string origin;
	const std::string path = Wkv_FindFile(weapon, origin);

	AcquireSRWLockExclusive(&s_lock);
	void* pGroup = nullptr;
	const auto again = s_groups.find(weapon);
	if (again != s_groups.end())
		pGroup = again->second;
	else
	{
		if (!path.empty())
		{
			pGroup = Wkv_BuildGroup(weapon, path);
			if (pGroup)
				S30Log("[WEAPON-KV] %s from %s (replaces the packed settings)\n", weapon.c_str(), origin.c_str());
		}
		if (s_groups.size() < kMaxCached)
			s_groups.emplace(weapon, pGroup);
	}
	ReleaseSRWLockExclusive(&s_lock);
	return pGroup ? pGroup : v_Loader(pszWeapon);
}

static void Cmd_WeaponKvList(int, const char* const*)
{
	AcquireSRWLockShared(&s_lock);
	int nDisk = 0;
	for (const auto& pair : s_groups)
	{
		if (!pair.second)
			continue;
		S30Log("[WEAPON-KV] %s from disk\n", pair.first.c_str());
		++nDisk;
	}
	const size_t nSeen = s_groups.size();
	ReleaseSRWLockShared(&s_lock);
	S30Log("[WEAPON-KV] %zu weapon(s) looked up, %d from disk\n", nSeen, nDisk);
}

bool S30WeaponKvDisk_Install(void)
{
	S30Commands_Register("weapon_kv_list", "weapon_kv_list -- weapons whose settings came from disk", Cmd_WeaponKvList);
	if (strstr(GetCommandLineA(), "-s30_noweaponkv"))
	{
		S30Log("[WEAPON-KV] -s30_noweaponkv: weapon settings come from the paks\n");
		return false;
	}
	int nMatches = 0;
	uint8_t* const pLoader = S30Pattern_FindUnique(s_pszPatternLoader, &nMatches);
	if (!pLoader)
	{
		S30Log("[WEAPON-KV] weapon settings loader unresolved (%d) -- weapon settings come from the paks\n", nMatches);
		return false;
	}
	uint8_t* const pKvSys = Wkv_Site(pLoader, s_siteKvSystem);
	uint8_t* const pKvInit = Wkv_Site(pLoader, s_siteKvInit);
	uint8_t* const pGet = Wkv_Site(pLoader, s_siteGetFn);
	uint8_t* const pPut = Wkv_Site(pLoader, s_sitePutFn);
	uint8_t* const pSetExt = Wkv_Site(pLoader, s_siteSetExternal);
	uint8_t* const pFs = Wkv_Site(pLoader, s_siteFileSystem);
	uint8_t* const pLoad = Wkv_Site(pLoader, s_siteLoadBuffer);
	uint8_t* const pClone = Wkv_Site(pLoader, s_siteClone);
	uint8_t* const pMerge = Wkv_Site(pLoader, s_siteMerge);
	if (!pKvSys || !pKvInit || !pGet || !pPut || !pSetExt || !pFs || !pLoad || !pClone || !pMerge)
	{
		S30Log("[WEAPON-KV] the weapon settings loader changed shape -- weapon settings come from the paks\n");
		return false;
	}
	s_pKvSystem = Wkv_Rel(pKvSys, 3, 7);
	v_KvInit = reinterpret_cast<KvInit_t>(Wkv_Rel(pKvInit, 1, 5));
	s_pGetFn = Wkv_Rel(pGet, 3, 7);
	s_pPutFn = Wkv_Rel(pPut, 3, 7);
	v_SetExternal = reinterpret_cast<SetExternal_t>(Wkv_Rel(pSetExt, 1, 5));
	s_ppFileSystem = reinterpret_cast<uint8_t**>(Wkv_Rel(pFs, 3, 7));
	v_LoadBuffer = reinterpret_cast<LoadBuffer_t>(Wkv_Rel(pLoad, 1, 5));
	v_Merge = reinterpret_cast<Merge_t>(Wkv_Rel(pMerge, 1, 5));
	uint8_t* const pCloneFn = Wkv_Rel(pClone, 1, 5);
	if (memcmp(pCloneFn + kCloneAllocatorLea, "\x48\x8D\x0D", 3) != 0)
	{
		S30Log("[WEAPON-KV] the group copy changed shape -- weapon settings come from the paks\n");
		return false;
	}
	s_pGroupAllocator = Wkv_Rel(pCloneFn + kCloneAllocatorLea, 3, 7);
	s_platformDir = S30Mods_InstallRoot() + "platform\\scripts\\weapons\\";

	v_Loader = reinterpret_cast<Loader_t>(pLoader);
	DetourTransactionBegin();
	DetourUpdateThread(GetCurrentThread());
	DetourAttach(&reinterpret_cast<PVOID&>(v_Loader), h_Loader);
	const LONG nError = DetourTransactionCommit();
	S30Log("[WEAPON-KV] loose weapon .txt replace the packed settings %s\n", nError == NO_ERROR ? "armed" : "-- hook FAILED");
	return nError == NO_ERROR;
}
