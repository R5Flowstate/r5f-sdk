//=============================================================================//
//
// Purpose: player-facing mode catalog for the lobby (S30 UI VM): families,
// maps, settings. Same rules as the launcher's playlist catalog, read from
// platform\playlists_r5_patch.txt, r5f_map_names.txt / r5f_wip_maps.txt and
// the maps present on disk.
//
//=============================================================================//
#include <windows.h>
#include <shlwapi.h>
#include <cctype>
#include <algorithm>
#include <climits>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <utility>
#include <vector>
#include "kv.h"
#include "lobby_modes.h"
#include "mods_playlists.h"
#include "mods.h"
#include "natives.h"
#include "s30_log.h"
#include "script_natives.h"

static const char kSettingPrefix[] = "r5f_setting_";
static const size_t kMaxModPlaylistIdLen = 31;
static const size_t kMaxFamilies = 96;
static const size_t kMaxVariants = 64;
static const size_t kMaxWeapons = 160;
static const size_t kMaxPlaylistFile = 8u << 20;
static const ULONGLONG kRebuildMs = 3000;

enum Group_e
{
	GROUP_APEX = 0,
	GROUP_FLOWSTATE,
	GROUP_CUSTOM,
};
static const char* const s_pszGroupNames[] = { "apex", "flowstate", "custom" };

struct Entry_t
{
	std::string id;
	std::string inherit;
	std::string nameKey;
	std::string mapNameKey;
	std::vector<std::string> maps;
	std::vector<std::pair<std::string, std::string>> ownVars;
	bool isMode = false;
	int order = 0;
	int familyOrder = 0;
	int group = GROUP_FLOWSTATE;
	std::string title;
	std::string blurb;
	std::string pinned;
	std::string mapTitle;
	std::string family;
	std::string familyTitle;
	std::string familyBlurb;
	std::string icon;
};

struct Variant_t
{
	std::string playlist;
	std::string map;
	std::string mapTitle;
};

struct Family_t
{
	std::string id;
	int group = GROUP_FLOWSTATE;
	std::string title;
	std::string blurb;
	std::string icon;
	int order = 0;
	std::vector<Variant_t> variants;
};

struct Setting_t
{
	std::string var;
	std::string kind;
	std::string label;
	std::string min;
	std::string max;
	std::string def;
	std::string choices;
};

// VM thread only.
static std::vector<Entry_t> s_entries;
static std::vector<Family_t> s_families;
static std::vector<std::string> s_allMaps;
static std::vector<std::string> s_mapsOnDisk;
static std::vector<std::string> s_mapOrder;
static std::vector<std::string> s_wipOrder;
static std::vector<std::string> s_soloPinned;
static std::vector<std::pair<std::string, std::string>> s_mapNames;
static std::vector<std::pair<std::string, std::string>> s_weapons;
static bool s_bWeaponsRead = false;
static bool s_bBuilt = false;
static ULONGLONG s_nBuiltAt = 0;

static bool IEq(const std::string& a, const std::string& b)
{
	return _stricmp(a.c_str(), b.c_str()) == 0;
}

static bool Contains(const std::vector<std::string>& v, const std::string& s)
{
	for (const std::string& e : v)
	{
		if (IEq(e, s))
			return true;
	}
	return false;
}

static void AddUnique(std::vector<std::string>& v, const std::string& s)
{
	if (!Contains(v, s))
		v.push_back(s);
}

static void SortCi(std::vector<std::string>& v)
{
	std::sort(v.begin(), v.end(), [](const std::string& a, const std::string& b) { return _stricmp(a.c_str(), b.c_str()) < 0; });
}

static std::string Trim(const std::string& in)
{
	size_t b = 0, e = in.size();
	while (b < e && (in[b] == ' ' || in[b] == '\t'))
		++b;
	while (e > b && (in[e - 1] == ' ' || in[e - 1] == '\t' || in[e - 1] == '\r' || in[e - 1] == '\n'))
		--e;
	std::string s = in.substr(b, e - b);
	if (s.size() >= 2 && s.front() == '"' && s.back() == '"')
		s = s.substr(1, s.size() - 2);
	return s;
}

// Level stems only: mp_rr_* and mp_lobby, never mp_ability_* / mp_weapon_* / mp_common.
static bool IsMapStem(const char* psz)
{
	if (!psz || !psz[0])
		return false;
	if (!_strnicmp(psz, "mp_lobby", 8))
		return psz[8] == '\0';
	if (_strnicmp(psz, "mp_rr_", 6) || !psz[6])
		return false;
	for (const char* p = psz; *p; ++p)
	{
		if (!isalnum(static_cast<unsigned char>(*p)) && *p != '_')
			return false;
	}
	return strlen(psz) < 64;
}

// A map an enabled mod declares. The mod loader has already held it to mp_<namespace>__<name>,
// which is outside the base prefix.
static bool IsModMap(const char* psz)
{
	if (!psz || !psz[0])
		return false;
	for (const S30Mod_t* pMod : S30Mods_Resolved())
	{
		if (pMod->enabled && Contains(pMod->maps, psz))
			return true;
	}
	return false;
}

static bool ExeDir(char* pszOut, size_t nOut)
{
	const DWORD n = GetModuleFileNameA(nullptr, pszOut, static_cast<DWORD>(nOut));
	if (!n || n >= nOut)
		return false;
	char* const pSlash = strrchr(pszOut, '\\');
	if (!pSlash)
		return false;
	*pSlash = '\0';
	return true;
}

static void LoadStemNameFile(const char* pszFile, std::vector<std::string>& order)
{
	char szDir[MAX_PATH], szPath[MAX_PATH];
	if (!ExeDir(szDir, sizeof(szDir)))
		return;
	snprintf(szPath, sizeof(szPath), "%s\\platform\\%s", szDir, pszFile);
	FILE* fp = nullptr;
	if (fopen_s(&fp, szPath, "r") != 0 || !fp)
		return;
	char szLine[256];
	for (int n = 0; n < 256 && fgets(szLine, sizeof(szLine), fp); ++n)
	{
		const std::string s = Trim(szLine);
		if (s.empty() || s[0] == '#' || (s.size() > 1 && s[0] == '/' && s[1] == '/'))
			continue;
		const size_t nEq = s.find('=');
		if (nEq == std::string::npos || nEq == 0)
			continue;
		const std::string stem = Trim(s.substr(0, nEq));
		const std::string name = Trim(s.substr(nEq + 1));
		if (stem.empty())
			continue;
		AddUnique(order, stem);
		if (name.empty())
			continue;
		bool bHave = false;
		for (const auto& kv : s_mapNames)
			bHave = bHave || IEq(kv.first, stem);
		if (!bHave)
			s_mapNames.emplace_back(stem, name);
	}
	fclose(fp);
}

static bool StemFromFileName(const char* pszName, std::string& out)
{
	std::string lower(pszName);
	for (char& c : lower)
		c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
	if (lower.find(".bak") != std::string::npos || lower.find("prededi") != std::string::npos
		|| lower.find("loadscreen") != std::string::npos || lower.find("client_perm") != std::string::npos
		|| lower.find("client_temp") != std::string::npos)
		return false;
	const size_t n = lower.size();
	if ((n > 3 && lower.compare(n - 3, 3, ".nm") == 0) || (n > 8 && lower.compare(n - 8, 8, ".starpak") == 0))
		return false;
	size_t nAt = lower.find("mp_rr_");
	if (nAt == std::string::npos)
		nAt = lower.find("mp_lobby");
	if (nAt == std::string::npos)
		return false;
	std::string rest(pszName + nAt);
	const size_t nDot = rest.find('.');
	if (nDot != std::string::npos)
		rest = rest.substr(0, nDot);
	if (!IsMapStem(rest.c_str()))
		return false;
	out = rest;
	return true;
}

static void ScanDir(const char* pszDir, int nDepth)
{
	char szPattern[MAX_PATH];
	snprintf(szPattern, sizeof(szPattern), "%s\\*", pszDir);
	WIN32_FIND_DATAA fd;
	const HANDLE h = FindFirstFileA(szPattern, &fd);
	if (h == INVALID_HANDLE_VALUE)
		return;
	int nGuard = 0;
	do
	{
		if (++nGuard > 20000)
			break;
		if (!strcmp(fd.cFileName, ".") || !strcmp(fd.cFileName, ".."))
			continue;
		if (fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)
			continue;
		if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
		{
			if (nDepth > 0 && _stricmp(fd.cFileName, "navmesh"))
			{
				char szSub[MAX_PATH];
				snprintf(szSub, sizeof(szSub), "%s\\%s", pszDir, fd.cFileName);
				ScanDir(szSub, nDepth - 1);
			}
			continue;
		}
		std::string stem;
		if (StemFromFileName(fd.cFileName, stem))
			AddUnique(s_mapsOnDisk, stem);
	} while (FindNextFileA(h, &fd));
	FindClose(h);
}

// Enabled mods add only the maps they declare, each only when the mod ships its file.
static void AddModMaps(std::vector<std::string>& out, bool bServer)
{
	for (const S30Mod_t* pMod : S30Mods_Resolved())
	{
		if (!pMod->enabled)
			continue;
		const std::string dir = S30Mods_InstallRoot() + pMod->basePath;
		for (const std::string& map : pMod->maps)
		{
			const std::string file = bServer
				? dir + "vpk\\*server_" + map + ".bsp.pak000_dir.vpk"
				: dir + "paks\\Win64\\" + map + ".rpak";
			WIN32_FIND_DATAA fd;
			const HANDLE h = FindFirstFileA(file.c_str(), &fd);
			if (h == INVALID_HANDLE_VALUE)
				continue;
			FindClose(h);
			AddUnique(out, map);
		}
	}
}

// The server loads a level only from a map VPK (its own or an enabled mod's), the same rule as its installed-map list.
void S30LobbyModes_ServerMaps(std::vector<std::string>& out)
{
	out.clear();
	AddModMaps(out, true);
	char szDir[MAX_PATH], szPattern[MAX_PATH];
	if (!ExeDir(szDir, sizeof(szDir)))
		return;
	snprintf(szPattern, sizeof(szPattern), "%s\\vpk\\*server_*.bsp.pak000_dir.vpk", szDir);
	WIN32_FIND_DATAA fd;
	const HANDLE h = FindFirstFileA(szPattern, &fd);
	if (h == INVALID_HANDLE_VALUE)
		return;
	int nGuard = 0;
	do
	{
		if (++nGuard > 4096)
			break;
		if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
			continue;
		const char* const pszStem = strstr(fd.cFileName, "server_");
		const char* const pszEnd = pszStem ? strstr(pszStem, ".bsp.pak000_dir.vpk") : nullptr;
		if (!pszEnd)
			continue;
		std::string stem(pszStem + 7, pszEnd);
		if (IEq(stem, "mp_common"))
			stem = "mp_lobby";
		if (IsMapStem(stem.c_str()))
			AddUnique(out, stem);
	} while (FindNextFileA(h, &fd));
	FindClose(h);
}

static void DiscoverMapsOnDisk(void)
{
	char szDir[MAX_PATH], szPath[MAX_PATH];
	if (!ExeDir(szDir, sizeof(szDir)))
		return;
	static const char* const s_pszPacked[] = { "vpk", "paks\\Win64_server", "paks\\Win64" };
	static const char* const s_pszLoose[] = { "maps", "platform\\maps", "r2\\maps" };
	for (const char* p : s_pszPacked)
	{
		snprintf(szPath, sizeof(szPath), "%s\\%s", szDir, p);
		ScanDir(szPath, 0);
	}
	for (const char* p : s_pszLoose)
	{
		snprintf(szPath, sizeof(szPath), "%s\\%s", szDir, p);
		ScanDir(szPath, 3);
	}
	AddModMaps(s_mapsOnDisk, false);

	// Client files alone make a map visible, not hostable.
	std::vector<std::string> server;
	S30LobbyModes_ServerMaps(server);
	if (server.empty())
		return;
	std::vector<std::string> hostable;
	for (const std::string& m : s_mapsOnDisk)
	{
		if (Contains(server, m))
			hostable.push_back(m);
		else
			S30Log("[LOBBY-MODES] %s has client files but no server map VPK; not offered\n", m.c_str());
	}
	s_mapsOnDisk.swap(hostable);
}

static void CollectMaps(const KvNode_t& node, bool bInMaps, std::vector<std::string>& out, int nDepth)
{
	if (nDepth > 8)
		return;
	for (const KvNode_t& sub : node.children)
	{
		if (bInMaps && (IsMapStem(sub.key.c_str()) || IsModMap(sub.key.c_str())))
			AddUnique(out, sub.key);
		if (!_stricmp(sub.key.c_str(), "vars"))
			continue;
		if (!sub.children.empty())
			CollectMaps(sub, bInMaps || !_stricmp(sub.key.c_str(), "maps"), out, nDepth + 1);
	}
}

static int GroupOf(const std::string& raw)
{
	if (!_stricmp(raw.c_str(), "apex"))
		return GROUP_APEX;
	if (!_stricmp(raw.c_str(), "custom"))
		return GROUP_CUSTOM;
	return GROUP_FLOWSTATE;
}

static const Entry_t* FindEntry(const std::string& id)
{
	for (const Entry_t& e : s_entries)
	{
		if (IEq(e.id, id))
			return &e;
	}
	return nullptr;
}

static const char* OwnVar(const Entry_t& e, const char* pszVar)
{
	for (const auto& kv : e.ownVars)
	{
		if (!_stricmp(kv.first.c_str(), pszVar))
			return kv.second.c_str();
	}
	return nullptr;
}

static bool UsableNameKey(const std::string& s)
{
	const std::string raw = (!s.empty() && s[0] == '#') ? s.substr(1) : s;
	return !raw.empty() && _stricmp(raw.c_str(), "EMPTY_STRING") != 0;
}

static std::string InheritedNameKey(const Entry_t& start, bool bMapName)
{
	const Entry_t* pCur = &start;
	for (int nDepth = 0; pCur && nDepth < 16; ++nDepth)
	{
		const std::string& v = bMapName ? pCur->mapNameKey : pCur->nameKey;
		if (UsableNameKey(v))
			return v;
		if (pCur->inherit.empty())
			break;
		pCur = FindEntry(pCur->inherit);
	}
	return std::string();
}

static bool LookupVar(const Entry_t& start, const char* pszVar, std::string& out)
{
	const Entry_t* pCur = &start;
	for (int nDepth = 0; pCur && nDepth < 16; ++nDepth)
	{
		if (const char* const psz = OwnVar(*pCur, pszVar))
		{
			out = psz;
			return true;
		}
		if (pCur->inherit.empty())
			break;
		pCur = FindEntry(pCur->inherit);
	}
	return false;
}

static void ParseCatalog(void)
{
	s_entries.clear();
	char szDir[MAX_PATH], szPath[MAX_PATH];
	if (!ExeDir(szDir, sizeof(szDir)))
		return;
	// The merged patch carries the enabled mods' playlists, the same file the engine reads.
	const std::string& merged = S30ModPlaylists_MergedPath();
	if (!merged.empty())
		snprintf(szPath, sizeof(szPath), "%s", merged.c_str());
	else
		snprintf(szPath, sizeof(szPath), "%s\\platform\\playlists_r5_patch.txt", szDir);
	KvNode_t root;
	if (!Kv_ParseFile(szPath, root, kMaxPlaylistFile) || root.children.empty())
	{
		S30Log("[LOBBY-MODES] playlist catalog not readable or does not parse\n");
		return;
	}
	const KvNode_t* const pPlaylists = Kv_Find(root.children[0], "Playlists");
	if (!pPlaylists)
		return;

	for (const KvNode_t& pl : pPlaylists->children)
	{
		if (pl.children.empty() || pl.key.empty() || pl.key.size() >= 64)
			continue;
		if (!_strnicmp(pl.key.c_str(), "PlaylistRotation", 16) || !_strnicmp(pl.key.c_str(), "PlaylistSchedule", 16))
			continue;

		Entry_t e;
		e.id = pl.key;
		if (const KvNode_t* const pInherit = Kv_Find(pl, "inherit"))
			e.inherit = Trim(pInherit->value);
		if (const KvNode_t* const pVars = Kv_Find(pl, "vars"))
		{
			int nGuard = 0;
			for (const KvNode_t& val : pVars->children)
			{
				if (++nGuard > 512)
					break;
				if (val.children.empty())
					e.ownVars.emplace_back(val.key, Trim(val.value));
			}
		}
		CollectMaps(pl, false, e.maps, 0);
		SortCi(e.maps);

		const char* psz = nullptr;
		if ((psz = OwnVar(e, "name")) != nullptr)
			e.nameKey = psz;
		if ((psz = OwnVar(e, "map_name")) != nullptr)
			e.mapNameKey = psz;
		// Mode markers are own-block only: a child inheriting r5f_mode 1 is not a mode.
		if ((psz = OwnVar(e, "r5f_mode")) != nullptr)
			e.isMode = !strcmp(psz, "1");
		if ((psz = OwnVar(e, "r5f_mode_order")) != nullptr)
			e.order = atoi(psz);
		if ((psz = OwnVar(e, "r5f_mode_family_order")) != nullptr)
			e.familyOrder = atoi(psz);
		if ((psz = OwnVar(e, "r5f_mode_blurb")) != nullptr)
			e.blurb = psz;
		if ((psz = OwnVar(e, "r5f_mode_title")) != nullptr)
			e.title = psz;
		if ((psz = OwnVar(e, "r5f_mode_map")) != nullptr)
			e.pinned = psz;
		if ((psz = OwnVar(e, "r5f_mode_map_title")) != nullptr)
			e.mapTitle = psz;
		if ((psz = OwnVar(e, "r5f_mode_group")) != nullptr)
			e.group = GroupOf(psz);
		if ((psz = OwnVar(e, "r5f_mode_family")) != nullptr)
			e.family = psz;
		if ((psz = OwnVar(e, "r5f_mode_family_title")) != nullptr)
			e.familyTitle = psz;
		if ((psz = OwnVar(e, "r5f_mode_family_blurb")) != nullptr)
			e.familyBlurb = psz;
		if ((psz = OwnVar(e, "r5f_mode_icon")) != nullptr)
			e.icon = psz;

		std::string forMod;
		if (const char* const pszOwn = OwnVar(e, "for_mod"))
			forMod = pszOwn;
		if (forMod.empty())
		{
			if (const KvNode_t* const pForMod = Kv_Find(pl, "for_mod"))
				forMod = Trim(pForMod->value);
		}
		if (!forMod.empty())
		{
			// A mod playlist is always its own custom mode, namespaced so it can never join a base family.
			if (e.id.size() > kMaxModPlaylistIdLen || e.maps.empty())
				continue;
			e.isMode = true;
			e.group = GROUP_CUSTOM;
			e.family = forMod + "/" + (e.family.empty() ? e.id : e.family);
			if (e.familyTitle.empty())
				e.familyTitle = !e.title.empty() ? e.title : e.nameKey;
			if (e.maps.size() == 1 && e.pinned.empty())
				e.pinned = e.maps[0];
			const std::string mapName = Trim(e.mapNameKey);
			if (!mapName.empty() && mapName[0] != '#')
			{
				for (const std::string& stem : e.maps)
				{
					bool bHave = false;
					for (const auto& kv : s_mapNames)
						bHave = bHave || IEq(kv.first, stem);
					if (!bHave)
						s_mapNames.emplace_back(stem, mapName);
				}
			}
		}
		for (const std::string& m : e.maps)
			AddUnique(s_allMaps, m);
		s_entries.push_back(std::move(e));
	}

	for (Entry_t& e : s_entries)
	{
		if (e.title.empty())
			e.title = InheritedNameKey(e, false);
		if (e.title.empty())
			e.title = InheritedNameKey(e, true);
		if (e.title.empty())
			e.title = e.id;
	}
}

// Declared list reduced to the curated allowlist, then to what is on disk; a
// filter that would empty the list is wrong for this install, so it is skipped.
static std::vector<std::string> Curate(const std::vector<std::string>& stems)
{
	std::vector<std::string> kept = stems;
	if (!s_mapOrder.empty())
	{
		std::vector<std::string> byAllow;
		for (const std::string& m : s_mapOrder)
		{
			if (Contains(kept, m))
				byAllow.push_back(m);
		}
		if (!byAllow.empty())
			kept = byAllow;
	}
	const bool bDisk = !s_mapsOnDisk.empty();
	if (bDisk)
	{
		std::vector<std::string> onDisk;
		for (const std::string& m : kept)
		{
			if (Contains(s_mapsOnDisk, m))
				onDisk.push_back(m);
		}
		if (!onDisk.empty())
			kept = onDisk;
	}
	for (const std::string& m : s_wipOrder)
	{
		if (!Contains(stems, m) || (bDisk && !Contains(s_mapsOnDisk, m)) || Contains(kept, m))
			continue;
		kept.push_back(m);
	}
	return kept;
}

static std::string FamilyKey(const Entry_t& e)
{
	return e.family.empty() ? e.id : e.family;
}

// A map a mode declares itself is never reserved away from it.
static std::vector<std::string> ExcludeOwnButtonMaps(const std::vector<std::string>& stems, const Entry_t& e)
{
	std::vector<std::string> reserved;
	for (const Entry_t& m : s_entries)
	{
		if (!m.isMode || m.pinned.empty() || !Contains(s_soloPinned, m.pinned) || IEq(m.id, e.id) || Contains(e.maps, m.pinned))
			continue;
		AddUnique(reserved, m.pinned);
	}
	if (_stricmp(e.id.c_str(), "lobby"))
		AddUnique(reserved, "mp_lobby");
	std::vector<std::string> kept;
	for (const std::string& s : stems)
	{
		if (!Contains(reserved, s))
			kept.push_back(s);
	}
	return kept.empty() ? stems : kept;
}

static std::vector<std::string> MapChoicesForMode(const Entry_t& e)
{
	if (!e.pinned.empty())
		return { e.pinned };
	if (e.maps.size() >= 2)
		return ExcludeOwnButtonMaps(Curate(e.maps), e);
	return ExcludeOwnButtonMaps(Curate(s_allMaps), e);
}

// The picker shows each map once per family; hosting accepts any map the mode itself allows.
static bool ModeAllowsMap(const Entry_t& e, const std::string& map)
{
	if (!e.pinned.empty())
		return IEq(e.pinned, map);
	if (!s_mapsOnDisk.empty() && !Contains(s_mapsOnDisk, map))
		return false;
	return Contains(e.maps, map) || Contains(Curate(e.maps.size() >= 2 ? e.maps : s_allMaps), map);
}

static void BuildFamilies(void)
{
	s_families.clear();
	s_soloPinned.clear();

	std::vector<const Entry_t*> modes;
	for (const Entry_t& e : s_entries)
	{
		if (e.isMode)
			modes.push_back(&e);
	}
	std::stable_sort(modes.begin(), modes.end(), [](const Entry_t* a, const Entry_t* b)
	{
		if (a->order != b->order)
			return a->order < b->order;
		const int t = _stricmp(a->title.c_str(), b->title.c_str());
		if (t != 0)
			return t < 0;
		return _stricmp(a->id.c_str(), b->id.c_str()) < 0;
	});

	std::vector<std::string> keys;
	for (const Entry_t* m : modes)
		AddUnique(keys, FamilyKey(*m));

	auto membersOf = [&](const std::string& key)
	{
		std::vector<const Entry_t*> members;
		for (const Entry_t* m : modes)
		{
			if (IEq(FamilyKey(*m), key))
				members.push_back(m);
		}
		return members;
	};

	for (const std::string& key : keys)
	{
		const std::vector<const Entry_t*> members = membersOf(key);
		if (members.size() == 1 && !members[0]->pinned.empty())
			AddUnique(s_soloPinned, members[0]->pinned);
	}

	for (const std::string& key : keys)
	{
		std::vector<const Entry_t*> members = membersOf(key);
		std::stable_sort(members.begin(), members.end(), [](const Entry_t* a, const Entry_t* b)
		{
			const int oa = a->familyOrder != 0 ? a->familyOrder : a->order;
			const int ob = b->familyOrder != 0 ? b->familyOrder : b->order;
			if (oa != ob)
				return oa < ob;
			if (a->order != b->order)
				return a->order < b->order;
			return _stricmp(a->title.c_str(), b->title.c_str()) < 0;
		});

		Family_t f;
		f.id = key;
		f.group = members[0]->group;
		std::vector<std::string> claimed;
		for (const Entry_t* m : members)
		{
			for (const std::string& stem : MapChoicesForMode(*m))
			{
				if (Contains(claimed, stem) || f.variants.size() >= kMaxVariants)
					continue;
				claimed.push_back(stem);
				Variant_t v;
				v.playlist = m->id;
				v.map = stem;
				if (members.size() > 1)
					v.mapTitle = m->mapTitle;
				f.variants.push_back(v);
			}
		}
		if (f.variants.empty())
			continue;
		for (const Entry_t* m : members)
		{
			if (f.title.empty() && !m->familyTitle.empty())
				f.title = m->familyTitle;
			if (f.blurb.empty() && !m->familyBlurb.empty())
				f.blurb = m->familyBlurb;
			if (f.icon.empty() && !m->icon.empty())
				f.icon = m->icon;
		}
		for (const Entry_t* m : members)
		{
			if (f.title.empty() && !m->title.empty())
				f.title = m->title;
			if (f.blurb.empty() && !m->blurb.empty())
				f.blurb = m->blurb;
		}
		if (f.title.empty())
			f.title = key;
		if (f.icon.empty())
			f.icon = key;
		f.order = INT_MAX;
		for (const Entry_t* m : members)
			f.order = (std::min)(f.order, m->familyOrder != 0 ? m->familyOrder : m->order);
		s_families.push_back(std::move(f));
		if (s_families.size() >= kMaxFamilies)
			break;
	}

	std::stable_sort(s_families.begin(), s_families.end(), [](const Family_t& a, const Family_t& b)
	{
		if (a.group != b.group)
			return a.group < b.group;
		if (a.order != b.order)
			return a.order < b.order;
		return _stricmp(a.title.c_str(), b.title.c_str()) < 0;
	});
}

static void Build(void)
{
	s_allMaps.clear();
	s_mapsOnDisk.clear();
	s_mapOrder.clear();
	s_wipOrder.clear();
	s_mapNames.clear();
	LoadStemNameFile("r5f_map_names.txt", s_mapOrder);
	LoadStemNameFile("r5f_wip_maps.txt", s_wipOrder);
	DiscoverMapsOnDisk();
	ParseCatalog();
	for (const std::string& m : s_mapsOnDisk)
		AddUnique(s_allMaps, m);
	SortCi(s_allMaps);
	BuildFamilies();
	s_bBuilt = true;
	s_nBuiltAt = GetTickCount64();
	static bool s_bLogged = false;
	if (!s_bLogged)
	{
		s_bLogged = true;
		S30Log("[LOBBY-MODES] %d playlist(s), %d families, %d map(s) on disk\n", static_cast<int>(s_entries.size()),
			static_cast<int>(s_families.size()), static_cast<int>(s_mapsOnDisk.size()));
	}
}

static void EnsureBuilt(void)
{
	if (!s_bBuilt)
		Build();
}

//-----------------------------------------------------------------------------
// Settings: r5f_setting_<var> "<type> [args]|<label>", own block first, then
// up the inherit chain; the value is the nearest block's <var>. Players and
// teams are pinned at the front even when the mode declares none.
//-----------------------------------------------------------------------------
static int ClampSlot(const std::string& text, int nFallback, int nMin, int nMax)
{
	char* pEnd = nullptr;
	const long n = strtol(text.c_str(), &pEnd, 10);
	if (text.empty() || !pEnd || *pEnd != '\0' || n < nMin || n > nMax)
		return nFallback < nMin ? nMin : (nFallback > nMax ? nMax : nFallback);
	return static_cast<int>(n);
}

static Setting_t CapacitySetting(const Entry_t& start, const char* pszVar, const char* pszLabel, int nMin, int nMax, int nFallback)
{
	Setting_t s;
	s.var = pszVar;
	s.kind = "int";
	s.label = pszLabel;
	s.min = std::to_string(nMin);
	s.max = std::to_string(nMax);
	std::string looked;
	if (!LookupVar(start, pszVar, looked))
		looked.clear();
	s.def = std::to_string(ClampSlot(looked, nFallback, nMin, nMax));
	return s;
}

static void PinCapacity(const Entry_t& start, std::vector<Setting_t>& settings)
{
	const Setting_t want[2] = {
		CapacitySetting(start, "max_players", "Player count", 1, 128, 12),
		CapacitySetting(start, "max_teams", "Team count", 1, 126, 2),
	};
	std::vector<Setting_t> front;
	for (const Setting_t& w : want)
	{
		auto it = std::find_if(settings.begin(), settings.end(), [&](const Setting_t& s) { return IEq(s.var, w.var); });
		if (it == settings.end())
		{
			front.push_back(w);
			continue;
		}
		Setting_t kept = *it;
		settings.erase(it);
		if (kept.def.empty())
			kept.def = w.def;
		front.push_back(kept);
	}
	settings.insert(settings.begin(), front.begin(), front.end());
}

static std::vector<std::string> Tokens(const std::string& spec)
{
	std::vector<std::string> tok;
	size_t i = 0;
	while (i < spec.size() && tok.size() < 32)
	{
		while (i < spec.size() && (spec[i] == ' ' || spec[i] == '\t'))
			++i;
		const size_t b = i;
		while (i < spec.size() && spec[i] != ' ' && spec[i] != '\t')
			++i;
		if (i > b)
			tok.push_back(spec.substr(b, i - b));
	}
	return tok;
}

static void Settings(const Entry_t& start, std::vector<Setting_t>& out)
{
	const size_t nPrefix = sizeof(kSettingPrefix) - 1;
	std::vector<std::string> declared;
	const Entry_t* pCur = &start;
	for (int nDepth = 0; pCur && nDepth < 16; ++nDepth)
	{
		for (const auto& kv : pCur->ownVars)
		{
			if (kv.first.size() <= nPrefix || _strnicmp(kv.first.c_str(), kSettingPrefix, nPrefix))
				continue;
			const std::string var = kv.first.substr(nPrefix);
			if (Contains(declared, var) || var.size() > 127)
				continue;
			declared.push_back(var);
			const std::string& decl = kv.second;
			if (decl.empty())
				continue;
			const size_t nBar = decl.find('|');
			const std::string spec = (nBar == std::string::npos ? decl : decl.substr(0, nBar)).substr(0, 255);
			std::string label = nBar == std::string::npos ? var : Trim(decl.substr(nBar + 1));
			if (label.empty())
				label = var;
			std::vector<std::string> tok = Tokens(spec);
			if (tok.empty())
				continue;
			Setting_t s;
			s.var = var;
			s.label = label;
			for (char& c : tok[0])
				c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
			s.kind = tok[0];
			if (s.kind == "int" || s.kind == "float")
			{
				if (tok.size() < 3)
					continue;
				s.min = tok[1];
				s.max = tok[2];
			}
			else if (s.kind == "choice")
			{
				if (tok.size() < 2)
					continue;
				for (size_t i = 1; i < tok.size(); ++i)
					s.choices += (i > 1 ? " " : "") + tok[i];
			}
			else if (s.kind != "bool" && s.kind != "weapon")
				continue;
			LookupVar(start, var.c_str(), s.def);
			out.push_back(s);
		}
		if (pCur->inherit.empty())
			break;
		pCur = FindEntry(pCur->inherit);
	}
	PinCapacity(start, out);
}

// The declaration a host would check this var against; the slot counts every mode publishes have one built in.
static std::string FindSettingDecl(const char* pszPlaylist, const char* pszVar)
{
	if (!pszVar[0] || !_strnicmp(pszVar, kSettingPrefix, sizeof(kSettingPrefix) - 1))
		return std::string();
	const Entry_t* const e = FindEntry(pszPlaylist);
	std::string decl;
	if (e && LookupVar(*e, (std::string(kSettingPrefix) + pszVar).c_str(), decl) && !decl.empty())
		return decl;
	if (!_stricmp(pszVar, "max_players"))
		return "int 1 128|Player count";
	if (!_stricmp(pszVar, "max_teams"))
		return "int 1 126|Team count";
	if (!_stricmp(pszVar, "max_team_size"))
		return "int 1 128|Squad size";
	return std::string();
}

static bool ParseNumber(const std::string& s, bool bInteger, double& out)
{
	if (s.empty())
		return false;
	char* pEnd = nullptr;
	out = bInteger ? static_cast<double>(strtoll(s.c_str(), &pEnd, 10)) : strtod(s.c_str(), &pEnd);
	return pEnd && *pEnd == '\0' && std::isfinite(out);
}

// "" when valid, else the reason.
static std::string ValidateSetting(const std::string& decl, const std::string& value)
{
	if (value.empty())
		return "empty value";
	// Values are plain tokens; anything else could smuggle separators into the command buffer or the wire table.
	for (const char c : value)
	{
		if (!isalnum(static_cast<unsigned char>(c)) && c != '_' && c != '.' && c != '-' && c != '+')
			return "value has a character outside [A-Za-z0-9_.+-]";
	}
	const size_t nBar = decl.find('|');
	const std::vector<std::string> tok = Tokens((nBar == std::string::npos ? decl : decl.substr(0, nBar)).substr(0, 255));
	if (tok.empty())
		return "declaration has no type";
	const std::string& type = tok[0];
	if (!_stricmp(type.c_str(), "bool"))
		return (value == "0" || value == "1") ? "" : "expected 0 or 1";
	if (!_stricmp(type.c_str(), "weapon"))
		return (value == "none" || !value.compare(0, 10, "mp_weapon_")) ? "" : "expected none or an mp_weapon_ class";
	if (!_stricmp(type.c_str(), "choice"))
	{
		for (size_t i = 1; i < tok.size(); ++i)
		{
			if (tok[i] == value)
				return "";
		}
		return "not one of the declared choices";
	}
	const bool bInteger = !_stricmp(type.c_str(), "int");
	if (!bInteger && _stricmp(type.c_str(), "float"))
		return "unknown setting type '" + type.substr(0, 32) + "'";
	double flMin, flMax, flValue;
	if (tok.size() < 3 || !ParseNumber(tok[1], bInteger, flMin) || !ParseNumber(tok[2], bInteger, flMax))
		return "declaration needs '" + type + " <min> <max>'";
	if (!ParseNumber(value, bInteger, flValue))
		return bInteger ? "expected an integer" : "expected a number";
	if (flValue < flMin || flValue > flMax)
		return "outside " + tok[1].substr(0, 24) + ".." + tok[2].substr(0, 24);
	return "";
}

//-----------------------------------------------------------------------------
// Weapons: base main weapons from survival_loot.csv with their printname token.
//-----------------------------------------------------------------------------
static void SplitCsv(const std::string& line, std::vector<std::string>& out)
{
	out.clear();
	std::string cur;
	bool bQuoted = false;
	for (size_t i = 0; i < line.size(); ++i)
	{
		const char c = line[i];
		if (bQuoted)
		{
			if (c == '"' && i + 1 < line.size() && line[i + 1] == '"')
			{
				cur += '"';
				++i;
			}
			else if (c == '"')
				bQuoted = false;
			else
				cur += c;
		}
		else if (c == '"')
			bQuoted = true;
		else if (c == ',')
		{
			out.push_back(cur);
			cur.clear();
		}
		else if (c != '\r' && c != '\n')
			cur += c;
	}
	out.push_back(cur);
}

static int ColumnOf(const std::vector<std::string>& cols, const char* psz)
{
	for (size_t i = 0; i < cols.size(); ++i)
	{
		if (cols[i] == psz)
			return static_cast<int>(i);
	}
	return -1;
}

static std::string PrintNameToken(const char* pszDir, const std::string& ref)
{
	char szPath[MAX_PATH];
	snprintf(szPath, sizeof(szPath), "%s\\platform\\scripts\\weapons\\%s.txt", pszDir, ref.c_str());
	FILE* fp = nullptr;
	if (fopen_s(&fp, szPath, "r") != 0 || !fp)
		return std::string();
	std::string token;
	char szLine[512];
	for (int n = 0; n < 64 && fgets(szLine, sizeof(szLine), fp); ++n)
	{
		const char* p = StrStrIA(szLine, "\"printname\"");
		if (!p)
			continue;
		p += 11;
		const char* const q0 = strchr(p, '"');
		const char* const q1 = q0 ? strchr(q0 + 1, '"') : nullptr;
		if (q0 && q1 && q1 > q0 + 1 && q1 - q0 < 96)
			token.assign(q0 + 1, q1);
		break;
	}
	fclose(fp);
	return token;
}

static void ReadWeapons(void)
{
	if (s_bWeaponsRead)
		return;
	s_bWeaponsRead = true;
	char szDir[MAX_PATH], szPath[MAX_PATH];
	if (!ExeDir(szDir, sizeof(szDir)))
		return;
	snprintf(szPath, sizeof(szPath), "%s\\platform\\datatable\\survival_loot.csv", szDir);
	FILE* fp = nullptr;
	if (fopen_s(&fp, szPath, "r") != 0 || !fp)
		return;
	static char s_szLine[8192];
	std::vector<std::string> cols, f;
	if (!fgets(s_szLine, sizeof(s_szLine), fp))
	{
		fclose(fp);
		return;
	}
	SplitCsv(s_szLine, cols);
	const int iDisabled = ColumnOf(cols, "isDisabled");
	const int iRef = ColumnOf(cols, "ref");
	const int iType = ColumnOf(cols, "type");
	const int iBase = ColumnOf(cols, "baseWeapon");
	if (iRef < 0 || iType < 0 || iBase < 0)
	{
		fclose(fp);
		return;
	}
	std::vector<std::string> refs;
	for (int n = 0; n < 8192 && fgets(s_szLine, sizeof(s_szLine), fp); ++n)
	{
		SplitCsv(s_szLine, f);
		const int nNeed = (std::max)(iRef, (std::max)(iType, iBase));
		if (static_cast<int>(f.size()) <= nNeed)
			continue;
		const std::string& ref = f[iRef];
		if (f[iType] != "main_weapon" || !f[iBase].empty())
			continue;
		if (iDisabled >= 0 && iDisabled < static_cast<int>(f.size()) && !_stricmp(f[iDisabled].c_str(), "true"))
			continue;
		if (ref.compare(0, 10, "mp_weapon_") != 0 || ref.size() > 63)
			continue;
		if (ref.size() > 6 && ref.compare(ref.size() - 6, 6, "_crate") == 0)
			continue;
		bool bOk = true;
		for (const char c : ref)
			bOk = bOk && (isalnum(static_cast<unsigned char>(c)) || c == '_');
		if (!bOk || Contains(refs, ref) || refs.size() >= kMaxWeapons)
			continue;
		refs.push_back(ref);
	}
	fclose(fp);
	for (const std::string& r : refs)
		s_weapons.emplace_back(r, PrintNameToken(szDir, r));
}

//-----------------------------------------------------------------------------
// Natives
//-----------------------------------------------------------------------------
// Record fields are '|' separated; a field never carries one, a newline or a tab.
static std::string Field(const std::string& s)
{
	std::string out;
	for (const char c : s)
	{
		if (c == '|' || c == '\r' || c == '\n' || c == '\t')
			out += ' ';
		else if (static_cast<unsigned char>(c) >= 0x20)
			out += c;
		if (out.size() >= 300)
			break;
	}
	return out;
}

static const char* MapName(const std::string& stem)
{
	for (const auto& kv : s_mapNames)
	{
		if (IEq(kv.first, stem))
			return kv.second.c_str();
	}
	return "";
}

// "fam|<id>|<group>|<title>|<blurb>|<icon>|<variant count>" then one
// "var|<playlist>|<map>|<map title>|<map name>" per variant.
static int64_t UIScript_LobbyModes_Get(HSQUIRRELVM_S30 v)
{
	// Mods enable or disable between sessions; a few seconds of reuse spares the disk scan.
	if (!s_bBuilt || GetTickCount64() - s_nBuiltAt > kRebuildMs)
		Build();
	std::vector<std::string> records;
	for (const Family_t& f : s_families)
	{
		records.push_back("fam|" + Field(f.id) + "|" + s_pszGroupNames[f.group] + "|" + Field(f.title) + "|" + Field(f.blurb) + "|"
			+ Field(f.icon) + "|" + std::to_string(f.variants.size()));
		for (const Variant_t& var : f.variants)
			records.push_back("var|" + Field(var.playlist) + "|" + Field(var.map) + "|" + Field(var.mapTitle) + "|" + Field(MapName(var.map)));
	}
	return S30Sq_ReturnStringArray(v, records);
}

// "<var>|<kind>|<label>|<min>|<max>|<default>|<choices space separated>"
static int64_t UIScript_LobbyModes_GetSettings(HSQUIRRELVM_S30 v)
{
	std::string playlist;
	std::vector<std::string> records;
	if (S30Sq_GetStringBounded(v, 1, playlist, 63))
	{
		EnsureBuilt();
		if (const Entry_t* const e = FindEntry(playlist))
		{
			std::vector<Setting_t> settings;
			Settings(*e, settings);
			for (const Setting_t& s : settings)
			{
				records.push_back(Field(s.var) + "|" + s.kind + "|" + Field(s.label) + "|" + Field(s.min) + "|" + Field(s.max) + "|"
					+ Field(s.def) + "|" + Field(s.choices));
			}
		}
	}
	return S30Sq_ReturnStringArray(v, records);
}

// "<mp_weapon_ class>|<printname token>"
static int64_t UIScript_LobbyModes_GetWeapons(HSQUIRRELVM_S30 v)
{
	ReadWeapons();
	std::vector<std::string> records;
	for (const auto& w : s_weapons)
		records.push_back(Field(w.first) + "|" + Field(w.second));
	return S30Sq_ReturnStringArray(v, records);
}

// "" when valid, else why the host would refuse it.
static int64_t UIScript_LobbyModes_Validate(HSQUIRRELVM_S30 v)
{
	std::string playlist, var, value;
	if (!S30Sq_GetStringBounded(v, 1, playlist, 63) || !S30Sq_GetStringBounded(v, 2, var, 127) || !S30Sq_GetStringBounded(v, 3, value, 63))
		return S30Sq_ReturnString(v, "bad arguments");
	EnsureBuilt();
	const std::string decl = FindSettingDecl(playlist.c_str(), var.c_str());
	if (decl.empty())
		return S30Sq_ReturnString(v, "not a setting of this mode");
	return S30Sq_ReturnString(v, ValidateSetting(decl, value).c_str());
}

int S30LobbyModes_MaxPlayers(const char* pszPlaylist, int nFallback)
{
	EnsureBuilt();
	std::string text;
	const Entry_t* const e = pszPlaylist ? FindEntry(pszPlaylist) : nullptr;
	if (!e || !LookupVar(*e, "max_players", text) || text.empty())
		return nFallback;
	char* pEnd = nullptr;
	const long n = strtol(text.c_str(), &pEnd, 10);
	if (!pEnd || *pEnd != '\0' || n < 1)
		return nFallback;
	// Player slot array. A firing-range playlist is already 120.
	return n > 128 ? 128 : static_cast<int>(n);
}

int S30LobbyModes_MaxTeams(const char* pszPlaylist, int nFallback)
{
	EnsureBuilt();
	std::string text;
	const Entry_t* const e = pszPlaylist ? FindEntry(pszPlaylist) : nullptr;
	if (!e || !LookupVar(*e, "max_teams", text))
		return nFallback;
	return ClampSlot(text, nFallback, 1, 126);
}

bool S30LobbyModes_IsHostable(const char* pszPlaylist, const char* pszMap, std::string& why)
{
	why.clear();
	if (!pszPlaylist || !pszPlaylist[0] || !pszMap || !pszMap[0])
	{
		why = "empty mode";
		return false;
	}
	EnsureBuilt();
	const Entry_t* const e = FindEntry(pszPlaylist);
	if (e && e->isMode && ModeAllowsMap(*e, pszMap))
		return true;
	why = "not a hostable mode and map";
	return false;
}

std::string S30LobbyModes_CheckSetting(const char* pszPlaylist, const char* pszVar, const char* pszValue)
{
	EnsureBuilt();
	const std::string decl = FindSettingDecl(pszPlaylist, pszVar);
	if (decl.empty())
		return std::string(pszVar) + " is not a setting of this mode";
	const std::string why = ValidateSetting(decl, pszValue);
	return why.empty() ? why : std::string(pszVar) + ": " + why;
}

static int64_t UIScript_LobbyModes_GetMaxPlayers(HSQUIRRELVM_S30 v)
{
	std::string playlist;
	if (!S30Sq_GetStringBounded(v, 1, playlist, 63))
		return S30Sq_ReturnInt(v, 0);
	return S30Sq_ReturnInt(v, S30LobbyModes_MaxPlayers(playlist.c_str(), 0));
}

void S30LobbyModes_Register(void)
{
	S30Natives_Add(S30_VM_UI, "LobbyModes_Get", "array< string >", "", UIScript_LobbyModes_Get);
	S30Natives_Add(S30_VM_UI, "LobbyModes_GetSettings", "array< string >", "string playlist", UIScript_LobbyModes_GetSettings);
	S30Natives_Add(S30_VM_UI, "LobbyModes_GetWeapons", "array< string >", "", UIScript_LobbyModes_GetWeapons);
	S30Natives_Add(S30_VM_UI, "LobbyModes_Validate", "string", "string playlist, string var, string value", UIScript_LobbyModes_Validate);
	S30Natives_Add(S30_VM_UI, "LobbyModes_GetMaxPlayers", "int", "string playlist", UIScript_LobbyModes_GetMaxPlayers);
}
