//=============================================================================//
//
// Purpose: maps, paks and starpaks shipped by enabled mods (mods/<folder>/paks/Win64/).
//
// Every pak and starpak opens through the async file open. When the base install
// has no such file, the open is retried under each enabled mod that owns the name:
// the file carries the mod's namespace, or belongs to a map the mod declares.
// The base install always wins. Miles bank files ("audio\ship\<file>") open
// through the same call and fall back to mods/<folder>/audio/ship/ for
// "<namespace>__*" names. A map's colour grade ("materials/correction/<map>.raw_hdr")
// opens the same way; the engine ends the game when one is missing or has the wrong
// size, so the neutral grade stands in for it. The engine also asks whether a map exists before
// loading it; a map an enabled mod declares and ships counts as present.
//
//=============================================================================//
#include <windows.h>
#include <cctype>
#include <cstdint>
#include <cstring>
#include <string>
#include <unordered_map>
#include "thirdparty/detours/include/detours.h"
#include "mods.h"
#include "pak_mods.h"
#include "s30_log.h"
#include "s30_pattern.h"

static const char* const s_pszPatternOpenAsync = "48 89 7C 24 ?? 41 56 48 81 EC ?? ?? ?? ?? 45 8B D1";
static const char* const s_pszPatternMapExists =
	"40 53 48 81 EC 40 01 00 00 48 8B DA 48 85 D2 0F 84 ?? ?? ?? ?? 80 3A 00 0F 84 ?? ?? ?? ?? 48 8B CA E8 ?? ?? ?? ?? 84 C0 48 8D 15 ?? ?? ?? ?? 48 8D 0D ?? ?? ?? ?? 4C 8B CB 48 0F 44 CA";
static const char kPakDir[] = "paks/win64/";
static const char kAudioDir[] = "audio/ship/";
static const char kGradeDir[] = "materials/correction/";
static const char kGradeExt[] = ".raw_hdr";
static const char kNeutralGrade[] = "materials/correction/blank.raw_hdr";
static const LONGLONG kGradeSize = 143752;
static const int kInvalidFile = -1;
static const size_t kMaxMapName = 96;

typedef int (__fastcall* OpenAsyncFile_t)(const char* pszPath, int nLogChannel, LARGE_INTEGER* pFileSize, unsigned char nFlags);
static OpenAsyncFile_t v_OpenAsyncFile = nullptr;

typedef bool (__fastcall* MapExists_t)(void* pThis, const char* pszMap);
static MapExists_t v_MapExists = nullptr;

static bool Pak_ComponentLeadsWith(const char* pszFile, const std::string& prefix, const char* pszSeparators)
{
	if (prefix.empty() || _strnicmp(pszFile, prefix.c_str(), prefix.size()) != 0)
		return false;
	return strchr(pszSeparators, pszFile[prefix.size()]) != nullptr && pszFile[prefix.size()] != '\0';
}

static bool Pak_ModOwnsFile(const S30Mod_t& mod, const char* pszFile)
{
	if (Pak_ComponentLeadsWith(pszFile, mod.nameSpace + "__", "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_"))
		return true;
	for (const std::string& map : mod.maps)
	{
		if (Pak_ComponentLeadsWith(pszFile, map, "._"))
			return true;
	}
	return false;
}

static bool Pak_IsGradeFile(const std::string& path)
{
	WIN32_FILE_ATTRIBUTE_DATA info;
	if (!GetFileAttributesExA((S30Mods_InstallRoot() + path).c_str(), GetFileExInfoStandard, &info) || (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY))
		return false;
	return !info.nFileSizeHigh && info.nFileSizeLow == kGradeSize;
}

static int Pak_OpenGrade(const char* pszFile, int nLogChannel, LARGE_INTEGER* pFileSize, unsigned char nFlags)
{
	for (const S30Mod_t* const pMod : S30Mods_Resolved())
	{
		if (!pMod->enabled || !Pak_ModOwnsFile(*pMod, pszFile))
			continue;
		const std::string modPath = pMod->basePath + kGradeDir + pszFile;
		if (!Pak_IsGradeFile(modPath))
			continue;
		const int nMod = v_OpenAsyncFile(modPath.c_str(), nLogChannel, pFileSize, nFlags);
		if (nMod != kInvalidFile)
		{
			S30Log("[MOD-PAK] colour grade '%s' served from mod '%s'\n", pszFile, pMod->id.c_str());
			return nMod;
		}
	}
	S30Log("[MOD-PAK] colour grade '%s' is missing or damaged -- using the neutral grade\n", pszFile);
	return v_OpenAsyncFile(kNeutralGrade, nLogChannel, pFileSize, nFlags);
}

static int __fastcall h_OpenAsyncFile(const char* pszPath, int nLogChannel, LARGE_INTEGER* pFileSize, unsigned char nFlags)
{
	const int nNative = v_OpenAsyncFile(pszPath, nLogChannel, pFileSize, nFlags);
	if (nNative != kInvalidFile || !pszPath || (nFlags & 3) != 1)
		return nNative;

	char rel[MAX_PATH];
	const size_t nPath = strnlen(pszPath, sizeof(rel));
	if (nPath == 0 || nPath >= sizeof(rel))
		return nNative;
	for (size_t i = 0; i <= nPath; ++i)
		rel[i] = pszPath[i] == '\\' ? '/' : pszPath[i];

	if (!S30Mods_IsSafeRelativePath(rel))
		return nNative;
	const size_t nGradeDir = sizeof(kGradeDir) - 1;
	const size_t nGradeExt = sizeof(kGradeExt) - 1;
	if (_strnicmp(rel, kGradeDir, nGradeDir) == 0)
	{
		if (nPath <= nGradeDir + nGradeExt || _stricmp(rel + nPath - nGradeExt, kGradeExt) != 0)
			return nNative;
		return Pak_OpenGrade(rel + nGradeDir, nLogChannel, pFileSize, nFlags);
	}
	// Miles opens its bank files through the same call as "audio\ship\<file>"; a mod
	// serves only "<namespace>__*" bank files there.
	const bool bAudio = _strnicmp(rel, kAudioDir, sizeof(kAudioDir) - 1) == 0;
	if (!bAudio && _strnicmp(rel, kPakDir, sizeof(kPakDir) - 1) != 0)
		return nNative;
	const char* const pszFile = rel + (bAudio ? sizeof(kAudioDir) : sizeof(kPakDir)) - 1;
	if (!*pszFile || strchr(pszFile, '/'))
		return nNative;

	for (const S30Mod_t* const pMod : S30Mods_Resolved())
	{
		if (!pMod->enabled)
			continue;
		if (bAudio ? !Pak_ComponentLeadsWith(pszFile, pMod->nameSpace + "__", "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_")
			: !Pak_ModOwnsFile(*pMod, pszFile))
			continue;
		const std::string modPath = pMod->basePath + (bAudio ? "audio/ship/" : "paks/Win64/") + pszFile;
		const int nMod = v_OpenAsyncFile(modPath.c_str(), nLogChannel, pFileSize, nFlags);
		if (nMod != kInvalidFile)
		{
			S30Log("[MOD-PAK] '%s' served from mod '%s'\n", pszFile, pMod->id.c_str());
			return nMod;
		}
	}
	return nNative;
}

static bool __fastcall h_MapExists(void* pThis, const char* pszMap)
{
	if (v_MapExists(pThis, pszMap))
		return true;
	if (!pszMap || !*pszMap || strnlen(pszMap, kMaxMapName + 1) > kMaxMapName || strpbrk(pszMap, "/\\:."))
		return false;

	for (const S30Mod_t* const pMod : S30Mods_Resolved())
	{
		if (!pMod->enabled)
			continue;
		for (const std::string& map : pMod->maps)
		{
			if (_stricmp(map.c_str(), pszMap) != 0)
				continue;
			const std::string pak = S30Mods_InstallRoot() + pMod->basePath + "paks/Win64/" + map + ".rpak";
			const DWORD nAttr = GetFileAttributesA(pak.c_str());
			if (nAttr != INVALID_FILE_ATTRIBUTES && !(nAttr & FILE_ATTRIBUTE_DIRECTORY))
			{
				S30Log("[MOD-PAK] map '%s' provided by mod '%s'\n", pszMap, pMod->id.c_str());
				return true;
			}
		}
	}
	return false;
}

static bool PakMods_Attach(const char* pszWhat, const char* pszPattern, void** ppTarget, void* pHook)
{
	int nMatches = 0;
	uint8_t* const pFunc = S30Pattern_FindUnique(pszPattern, &nMatches);
	if (!pFunc)
	{
		S30Log("[MOD-PAK] %s unresolved (%d matches) -- mod maps will not load\n", pszWhat, nMatches);
		return false;
	}
	*ppTarget = pFunc;
	DetourTransactionBegin();
	DetourUpdateThread(GetCurrentThread());
	DetourAttach(ppTarget, pHook);
	const LONG nError = DetourTransactionCommit();
	S30Log("[MOD-PAK] %s 0x%llX %s\n", pszWhat, static_cast<unsigned long long>(S30Pattern_Rva(pFunc)),
		nError == NO_ERROR ? "hooked" : "FAILED");
	return nError == NO_ERROR;
}

bool S30PakMods_Install(void)
{
	const bool bOpen = PakMods_Attach("async file open", s_pszPatternOpenAsync,
		reinterpret_cast<void**>(&v_OpenAsyncFile), reinterpret_cast<void*>(h_OpenAsyncFile));
	const bool bMap = PakMods_Attach("map exists check", s_pszPatternMapExists,
		reinterpret_cast<void**>(&v_MapExists), reinterpret_cast<void*>(h_MapExists));
	return bOpen && bMap;
}

// Whether "<name>" or "<name>.rpak" is on disk in paks/Win64 or in an enabled mod that owns it.
// Scripts ask before requesting a pak by name so a pak this install leaves out never reaches the
// loader's fatal "Couldn't read package file" path. Answers are cached per name.
bool S30PakMods_PakInstalled(const char* pszName)
{
	static const size_t kMaxName = 96;
	static SRWLOCK s_lock = SRWLOCK_INIT;
	static std::unordered_map<std::string, bool> s_cache;

	if (!pszName)
		return false;
	std::string file(pszName);
	if (file.empty() || file.size() > kMaxName)
		return false;
	for (const char c : file)
	{
		if (!isalnum(static_cast<unsigned char>(c)) && c != '_' && c != '(' && c != ')' && c != '.' && c != '-')
			return false;
	}
	if (file.find("..") != std::string::npos)
		return false;
	if (file.size() < 5 || _stricmp(file.c_str() + file.size() - 5, ".rpak") != 0)
		file += ".rpak";

	AcquireSRWLockShared(&s_lock);
	const auto it = s_cache.find(file);
	const bool bCached = it != s_cache.end();
	const bool bCachedValue = bCached && it->second;
	ReleaseSRWLockShared(&s_lock);
	if (bCached)
		return bCachedValue;

	bool bFound = GetFileAttributesA((S30Mods_InstallRoot() + kPakDir + file).c_str()) != INVALID_FILE_ATTRIBUTES;
	for (const S30Mod_t* const pMod : S30Mods_Resolved())
	{
		if (bFound)
			break;
		if (pMod->enabled && Pak_ModOwnsFile(*pMod, file.c_str()))
			bFound = GetFileAttributesA((S30Mods_InstallRoot() + pMod->basePath + "paks/Win64/" + file).c_str()) != INVALID_FILE_ATTRIBUTES;
	}
	if (!bFound)
		S30Log("[PAK-INSTALLED] '%s' is not installed\n", file.c_str());

	AcquireSRWLockExclusive(&s_lock);
	s_cache[file] = bFound;
	ReleaseSRWLockExclusive(&s_lock);
	return bFound;
}
