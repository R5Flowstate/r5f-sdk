//=============================================================================//
//
// Purpose: loose UI layout files over the packed ones.
//
// Every .res/.menu/.lst the client loads (menus, panels, HUD layouts, schemes)
// is read through the filesystem ReadFile, which serves the paks first; handed
// the absolute path of a file no pak holds, it reads that file from disk
// (scripts_disk_s30 owns the hook). platform/<path> wins; a path the base lacks
// may come from an enabled mod that owns it (its namespace or a declared map).
//
//=============================================================================//
#include <windows.h>
#include <cstring>
#include <string>
#include <unordered_map>
#include "mods_playlists.h"
#include "mods.h"
#include "res_disk.h"
#include "s30_log.h"
#include "sdk_commands.h"

static const size_t kMaxLayoutBytes = 16 * 1024 * 1024;
static const size_t kMaxCacheEntries = 8192;
static const size_t kMaxGamePath = 200;

static bool s_bEnabled = false;
static std::string s_platformRoot; // <game>/platform/ (backslashes, trailing one)
static SRWLOCK s_cacheLock = SRWLOCK_INIT;
static std::unordered_map<std::string, std::string> s_cache; // lowercase game path -> file ("" = packed)
static volatile LONG s_nHits = 0;

static bool ResDisk_IsLayout(const std::string& lower)
{
	// vgui_screens.txt is the PanelMetaClass registry CreateClientsideVGuiScreen
	// looks up; the pak copy has no custom entries, so the disk copy must win.
	if (lower == "scripts/vgui_screens.txt")
		return true;
	for (const char* pszExt : { ".res", ".menu", ".lst" })
	{
		const size_t n = strlen(pszExt);
		if (lower.size() > n && !lower.compare(lower.size() - n, n, pszExt))
			return true;
	}
	return false;
}

static bool ResDisk_IsPlainFile(const std::string& abs)
{
	WIN32_FILE_ATTRIBUTE_DATA data;
	if (!GetFileAttributesExA(abs.c_str(), GetFileExInfoStandard, &data))
		return false;
	if (data.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT))
		return false;
	return !data.nFileSizeHigh && data.nFileSizeLow && data.nFileSizeLow <= kMaxLayoutBytes;
}

static std::string ResDisk_Resolve(const std::string& rel, std::string& origin)
{
	std::string abs = s_platformRoot + rel;
	for (char& c : abs)
		if (c == '/')
			c = '\\';
	if (ResDisk_IsPlainFile(abs))
	{
		origin = "platform";
		return abs;
	}
	std::string modFile;
	if (const S30Mod_t* pMod = S30Mods_FindOwnedFile(rel.c_str(), modFile))
	{
		if (ResDisk_IsPlainFile(modFile))
		{
			origin = pMod->id;
			return modFile;
		}
	}
	return std::string();
}

std::string S30ResDisk_Map(const char* pszPath)
{
	std::string merged = S30ModPlaylists_Map(pszPath);
	if (!merged.empty())
		return merged;
	if (!s_bEnabled || !pszPath)
		return std::string();
	const size_t nLen = strnlen(pszPath, kMaxGamePath + 1);
	if (!nLen || nLen > kMaxGamePath)
		return std::string();
	std::string rel(pszPath, nLen);
	for (char& c : rel)
		c = c == '\\' ? '/' : static_cast<char>(tolower(static_cast<unsigned char>(c)));
	if (!ResDisk_IsLayout(rel) || !S30Mods_IsSafeRelativePath(rel.c_str()))
		return std::string();

	AcquireSRWLockShared(&s_cacheLock);
	const auto it = s_cache.find(rel);
	if (it != s_cache.end())
	{
		const std::string hit = it->second;
		ReleaseSRWLockShared(&s_cacheLock);
		return hit;
	}
	ReleaseSRWLockShared(&s_cacheLock);

	std::string origin;
	std::string file = ResDisk_Resolve(rel, origin);
	for (char& c : file)
		if (c == '\\')
			c = '/';
	AcquireSRWLockExclusive(&s_cacheLock);
	if (s_cache.size() < kMaxCacheEntries)
		s_cache.emplace(rel, file);
	ReleaseSRWLockExclusive(&s_cacheLock);
	if (!file.empty() && InterlockedIncrement(&s_nHits) <= 400)
		S30Log("[RES-DISK] %s from %s\n", rel.c_str(), origin.c_str());
	return file;
}

static void Cmd_ResDiskStatus(int, const char* const*)
{
	AcquireSRWLockShared(&s_cacheLock);
	size_t nLoose = 0;
	for (const auto& entry : s_cache)
		nLoose += entry.second.empty() ? 0 : 1;
	const size_t nSeen = s_cache.size();
	ReleaseSRWLockShared(&s_cacheLock);
	S30Log("[RES-DISK] %s; %zu layout paths seen, %zu served from disk\n", s_bEnabled ? "on" : "off (-s30_nores)", nSeen, nLoose);
}

void S30ResDisk_Install(void)
{
	S30Commands_Register("res_disk_status", "res_disk_status -- loose .res/.menu/.lst overrides", Cmd_ResDiskStatus);
	if (strstr(GetCommandLineA(), "-s30_nores"))
	{
		S30Log("[RES-DISK] -s30_nores: UI layouts come from the paks\n");
		return;
	}
	if (S30Mods_InstallRoot().empty())
		return;
	s_platformRoot = S30Mods_InstallRoot() + "platform\\";
	s_bEnabled = true;
	S30Log("[RES-DISK] loose .res/.menu/.lst from platform\\ and mods over the paks\n");
}
