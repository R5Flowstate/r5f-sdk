//=============================================================================//
//
// Purpose: Player-facing mode catalog for the lobby: families, maps, settings.
//          Same rules as the launcher's playlist catalog, read from the
//          client's overlay playlist file (mod playlists already spliced in).
//
//=============================================================================//
#include "core/stdafx.h"
#include "tier0/dbg.h"
#include "tier1/keyvalues.h"
#include "tier1/strtools.h"
#include "rtech/playlists/playlists.h"
#include "engine/client/lobby_modes.h"
#include "vscript/vsquirrel_s21.h"
#include "vscript/languages/squirrel_re/include/sqobject.h"
#include "vscript/languages/squirrel_re/include/sqstring.h"

#include <algorithm>
#include <string>
#include <vector>

static ConVar cl_lobby_mode("cl_lobby_mode", "", FCVAR_ARCHIVE | FCVAR_RELEASE,
	"Mode family last picked in the lobby.");

static ConVar cl_lobby_mode_maps("cl_lobby_mode_maps", "", FCVAR_ARCHIVE | FCVAR_RELEASE,
	"Map last picked per mode family in the lobby (family=map;...).");

static ConVar cl_lobby_host_settings("cl_lobby_host_settings", "", FCVAR_ARCHIVE | FCVAR_RELEASE,
	"Match settings last picked per playlist in the lobby (playlist/var=value;...).");

static constexpr int kMaxModPlaylistIdLen = 31;
static constexpr int kMaxFamilies = 96;
static constexpr int kMaxVariants = 64;
static constexpr int kMaxWeapons = 160;

enum eGroup_t
{
	GROUP_APEX = 0,
	GROUP_FLOWSTATE,
	GROUP_CUSTOM,
};

static const char* const kGroupNames[] = { "apex", "flowstate", "custom" };

struct Entry_s
{
	std::string id;
	std::string inherit;
	std::string nameKey;
	std::string mapNameKey;
	std::vector<std::string> maps;
	std::vector<std::pair<std::string, std::string>> ownVars;
	bool isMode = false;
	bool fromMod = false;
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

struct Variant_s
{
	std::string playlist;
	std::string map;
	std::string mapTitle;
};

struct Family_s
{
	std::string id;
	int group = GROUP_FLOWSTATE;
	std::string title;
	std::string blurb;
	std::string icon;
	int order = 0;
	std::vector<Variant_s> variants;
};

static std::vector<Entry_s> s_entries;
static std::vector<Family_s> s_families;
static std::vector<std::string> s_allMaps;
static std::vector<std::string> s_mapsOnDisk;
static std::vector<std::string> s_mapOrder;
static std::vector<std::string> s_wipOrder;
static std::vector<std::pair<std::string, std::string>> s_mapNames;
static bool s_bBuilt = false;
static unsigned long long s_ullBuiltAt = 0;

static bool IEq(const std::string& a, const std::string& b)
{
	return V_stricmp(a.c_str(), b.c_str()) == 0;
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
	std::sort(v.begin(), v.end(), [](const std::string& a, const std::string& b)
		{
			return V_stricmp(a.c_str(), b.c_str()) < 0;
		});
}

static std::string Trim(const char* psz)
{
	if (!psz)
		return std::string();
	std::string s(psz);
	size_t b = 0;
	while (b < s.size() && (s[b] == ' ' || s[b] == '\t'))
		b++;
	size_t e = s.size();
	while (e > b && (s[e - 1] == ' ' || s[e - 1] == '\t' || s[e - 1] == '\r' || s[e - 1] == '\n'))
		e--;
	s = s.substr(b, e - b);
	if (s.size() >= 2 && s.front() == '"' && s.back() == '"')
		s = s.substr(1, s.size() - 2);
	return s;
}

// Level stems only: mp_rr_* and mp_lobby, never mp_ability_* / mp_weapon_* / mp_common.
static bool IsMapStem(const char* psz)
{
	if (!psz || !psz[0])
		return false;
	if (!V_strnicmp(psz, "mp_lobby", 8))
		return psz[8] == '\0';
	if (V_strnicmp(psz, "mp_rr_", 6) || !psz[6])
		return false;
	for (const char* p = psz; *p; ++p)
	{
		const char c = *p;
		if (!isalnum(static_cast<unsigned char>(c)) && c != '_')
			return false;
	}
	return strlen(psz) < 64;
}

static bool ExeDir(char* pszOut, size_t nOut)
{
	if (!GetModuleFileNameA(nullptr, pszOut, static_cast<DWORD>(nOut)))
		return false;
	char* const slash = strrchr(pszOut, '\\');
	if (!slash)
		return false;
	slash[0] = '\0';
	return true;
}

static void LoadStemNameFile(const char* pszFile, std::vector<std::string>& order)
{
	char szDir[MAX_PATH];
	char szPath[MAX_PATH];
	if (!ExeDir(szDir, sizeof(szDir)))
		return;
	V_snprintf(szPath, sizeof(szPath), "%s\\platform\\%s", szDir, pszFile);

	FILE* fp = nullptr;
	if (fopen_s(&fp, szPath, "r") != 0 || !fp)
		return;

	char line[256];
	for (int n = 0; fgets(line, sizeof(line), fp) && n < 256; ++n)
	{
		const std::string s = Trim(line);
		if (s.empty() || s[0] == '#' || (s.size() > 1 && s[0] == '/' && s[1] == '/'))
			continue;
		const size_t eq = s.find('=');
		if (eq == std::string::npos || eq == 0)
			continue;
		const std::string stem = Trim(s.substr(0, eq).c_str());
		const std::string name = Trim(s.substr(eq + 1).c_str());
		if (stem.empty())
			continue;
		AddUnique(order, stem);
		if (!name.empty())
		{
			bool bHave = false;
			for (const auto& kv : s_mapNames)
				bHave = bHave || IEq(kv.first, stem);
			if (!bHave)
				s_mapNames.emplace_back(stem, name);
		}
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

	size_t idx = lower.find("mp_rr_");
	if (idx == std::string::npos)
		idx = lower.find("mp_lobby");
	if (idx == std::string::npos)
		return false;

	std::string rest(pszName + idx);
	const size_t dot = rest.find('.');
	if (dot != std::string::npos)
		rest = rest.substr(0, dot);
	if (!IsMapStem(rest.c_str()))
		return false;
	out = rest;
	return true;
}

static void ScanDir(const char* pszDir, int nDepth)
{
	char szPattern[MAX_PATH];
	V_snprintf(szPattern, sizeof(szPattern), "%s\\*", pszDir);

	WIN32_FIND_DATAA fd;
	HANDLE h = FindFirstFileA(szPattern, &fd);
	if (h == INVALID_HANDLE_VALUE)
		return;

	int nGuard = 0;
	do
	{
		if (++nGuard > 20000)
			break;
		if (!V_strcmp(fd.cFileName, ".") || !V_strcmp(fd.cFileName, ".."))
			continue;
		if (fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)
			continue;
		if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
		{
			if (nDepth > 0 && V_stricmp(fd.cFileName, "navmesh"))
			{
				char szSub[MAX_PATH];
				V_snprintf(szSub, sizeof(szSub), "%s\\%s", pszDir, fd.cFileName);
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

static void DiscoverMapsOnDisk(void)
{
	char szDir[MAX_PATH];
	if (!ExeDir(szDir, sizeof(szDir)))
		return;

	static const char* const kPacked[] = { "vpk", "paks\\Win64_server", "paks\\Win64" };
	static const char* const kLoose[] = { "maps", "platform\\maps", "r2\\maps" };
	char szPath[MAX_PATH];
	for (const char* p : kPacked)
	{
		V_snprintf(szPath, sizeof(szPath), "%s\\%s", szDir, p);
		ScanDir(szPath, 0);
	}
	for (const char* p : kLoose)
	{
		V_snprintf(szPath, sizeof(szPath), "%s\\%s", szDir, p);
		ScanDir(szPath, 3);
	}
}

static void CollectMaps(KeyValues* pKey, bool bInMaps, std::vector<std::string>& out, int nDepth)
{
	if (!pKey || nDepth > 8)
		return;
	for (KeyValues* pSub = pKey->GetFirstSubKey(); pSub; pSub = pSub->GetNextKey())
	{
		const char* const pszName = pSub->GetName();
		if (!pszName)
			continue;
		if (bInMaps && IsMapStem(pszName))
			AddUnique(out, pszName);
		if (!V_stricmp(pszName, "vars"))
			continue;
		const bool bMaps = bInMaps || !V_stricmp(pszName, "maps");
		if (pSub->GetFirstSubKey())
			CollectMaps(pSub, bMaps, out, nDepth + 1);
	}
}

static int GroupOf(const std::string& raw)
{
	if (!V_stricmp(raw.c_str(), "apex"))
		return GROUP_APEX;
	if (!V_stricmp(raw.c_str(), "custom"))
		return GROUP_CUSTOM;
	return GROUP_FLOWSTATE;
}

static const Entry_s* FindEntry(const std::string& id)
{
	for (const Entry_s& e : s_entries)
	{
		if (IEq(e.id, id))
			return &e;
	}
	return nullptr;
}

static const char* OwnVar(const Entry_s& e, const char* pszVar)
{
	for (const auto& kv : e.ownVars)
	{
		if (!V_stricmp(kv.first.c_str(), pszVar))
			return kv.second.c_str();
	}
	return nullptr;
}

static bool UsableNameKey(const std::string& s)
{
	std::string raw = s;
	if (!raw.empty() && raw[0] == '#')
		raw = raw.substr(1);
	return !raw.empty() && V_stricmp(raw.c_str(), "EMPTY_STRING") != 0;
}

static std::string InheritedNameKey(const Entry_s& start, bool bMapName)
{
	const Entry_s* cur = &start;
	for (int depth = 0; cur && depth < 16; ++depth)
	{
		const std::string& v = bMapName ? cur->mapNameKey : cur->nameKey;
		if (UsableNameKey(v))
			return v;
		if (cur->inherit.empty())
			break;
		cur = FindEntry(cur->inherit);
	}
	return std::string();
}

static void ParseCatalog(void)
{
	s_entries.clear();
	KeyValues* const pRoot = Playlists_GetRootKV();
	KeyValues* const pPlaylists = pRoot ? pRoot->FindKey("Playlists") : nullptr;
	if (!pPlaylists)
		return;

	for (KeyValues* pPl = pPlaylists->GetFirstTrueSubKey(); pPl; pPl = pPl->GetNextTrueSubKey())
	{
		const char* const pszId = pPl->GetName();
		if (!pszId || !pszId[0] || strlen(pszId) >= 64)
			continue;
		if (!V_strnicmp(pszId, "PlaylistRotation", 16) || !V_strnicmp(pszId, "PlaylistSchedule", 16))
			continue;

		Entry_s e;
		e.id = pszId;
		e.inherit = Trim(pPl->GetString("inherit", ""));

		if (KeyValues* const pVars = pPl->FindKey("vars"))
		{
			int nGuard = 0;
			for (KeyValues* pVal = pVars->GetFirstValue(); pVal && nGuard < 512; pVal = pVal->GetNextValue(), ++nGuard)
			{
				const char* const pszKey = pVal->GetName();
				if (!pszKey)
					continue;
				e.ownVars.emplace_back(pszKey, Trim(pVal->GetString()));
			}
		}

		CollectMaps(pPl, false, e.maps, 0);
		SortCi(e.maps);

		const char* psz = nullptr;
		if ((psz = OwnVar(e, "name")) != nullptr)
			e.nameKey = psz;
		if ((psz = OwnVar(e, "map_name")) != nullptr)
			e.mapNameKey = psz;
		// Mode markers are own-block only: a child inheriting r5f_mode 1 is not a mode.
		if ((psz = OwnVar(e, "r5f_mode")) != nullptr)
			e.isMode = !V_strcmp(psz, "1");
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

		const char* pszForMod = OwnVar(e, "for_mod");
		if (!pszForMod || !pszForMod[0])
			pszForMod = pPl->GetString("for_mod", "");
		if (pszForMod && pszForMod[0])
		{
			// A mod playlist is always its own custom mode, namespaced so it can never join a base family.
			if (e.id.size() > static_cast<size_t>(kMaxModPlaylistIdLen) || e.maps.empty())
				continue;
			e.fromMod = true;
			e.isMode = true;
			e.group = GROUP_CUSTOM;
			e.family = std::string(pszForMod) + "/" + (e.family.empty() ? e.id : e.family);
			if (e.familyTitle.empty())
				e.familyTitle = !e.title.empty() ? e.title : e.nameKey;
			if (e.maps.size() == 1 && e.pinned.empty())
				e.pinned = e.maps[0];
			const std::string mapName = Trim(e.mapNameKey.c_str());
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

	for (Entry_s& e : s_entries)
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

static std::string FamilyKey(const Entry_s& e)
{
	return e.family.empty() ? e.id : e.family;
}

static std::vector<std::string> s_soloPinned;

static std::vector<std::string> ExcludeOwnButtonMaps(const std::vector<std::string>& stems, const std::string& playlist)
{
	std::vector<std::string> reserved;
	for (const Entry_s& m : s_entries)
	{
		if (!m.isMode || m.pinned.empty() || !Contains(s_soloPinned, m.pinned))
			continue;
		if (IEq(m.id, playlist))
			continue;
		AddUnique(reserved, m.pinned);
	}
	if (V_stricmp(playlist.c_str(), "lobby"))
		AddUnique(reserved, "mp_lobby");

	std::vector<std::string> kept;
	for (const std::string& s : stems)
	{
		if (!Contains(reserved, s))
			kept.push_back(s);
	}
	return kept.empty() ? stems : kept;
}

static std::vector<std::string> MapChoicesForMode(const Entry_s& e)
{
	if (!e.pinned.empty())
		return { e.pinned };
	if (e.maps.size() >= 2)
		return ExcludeOwnButtonMaps(Curate(e.maps), e.id);
	return ExcludeOwnButtonMaps(Curate(s_allMaps), e.id);
}

static void BuildFamilies(void)
{
	s_families.clear();
	s_soloPinned.clear();

	std::vector<const Entry_s*> modes;
	for (const Entry_s& e : s_entries)
	{
		if (e.isMode)
			modes.push_back(&e);
	}
	std::stable_sort(modes.begin(), modes.end(), [](const Entry_s* a, const Entry_s* b)
		{
			if (a->order != b->order)
				return a->order < b->order;
			const int t = V_stricmp(a->title.c_str(), b->title.c_str());
			if (t != 0)
				return t < 0;
			return V_stricmp(a->id.c_str(), b->id.c_str()) < 0;
		});

	std::vector<std::string> keys;
	for (const Entry_s* m : modes)
		AddUnique(keys, FamilyKey(*m));

	for (const std::string& key : keys)
	{
		std::vector<const Entry_s*> members;
		for (const Entry_s* m : modes)
		{
			if (IEq(FamilyKey(*m), key))
				members.push_back(m);
		}
		if (members.size() == 1 && !members[0]->pinned.empty())
			AddUnique(s_soloPinned, members[0]->pinned);
	}

	for (const std::string& key : keys)
	{
		std::vector<const Entry_s*> members;
		for (const Entry_s* m : modes)
		{
			if (IEq(FamilyKey(*m), key))
				members.push_back(m);
		}
		std::stable_sort(members.begin(), members.end(), [](const Entry_s* a, const Entry_s* b)
			{
				const int oa = a->familyOrder != 0 ? a->familyOrder : a->order;
				const int ob = b->familyOrder != 0 ? b->familyOrder : b->order;
				if (oa != ob)
					return oa < ob;
				if (a->order != b->order)
					return a->order < b->order;
				return V_stricmp(a->title.c_str(), b->title.c_str()) < 0;
			});

		Family_s f;
		f.id = key;
		f.group = members[0]->group;
		std::vector<std::string> claimed;
		for (const Entry_s* m : members)
		{
			for (const std::string& stem : MapChoicesForMode(*m))
			{
				if (Contains(claimed, stem) || f.variants.size() >= static_cast<size_t>(kMaxVariants))
					continue;
				claimed.push_back(stem);
				Variant_s v;
				v.playlist = m->id;
				v.map = stem;
				if (members.size() > 1)
					v.mapTitle = m->mapTitle;
				f.variants.push_back(v);
			}
		}
		if (f.variants.empty())
			continue;

		for (const Entry_s* m : members)
		{
			if (f.title.empty() && !m->familyTitle.empty())
				f.title = m->familyTitle;
			if (f.blurb.empty() && !m->familyBlurb.empty())
				f.blurb = m->familyBlurb;
			if (f.icon.empty() && !m->icon.empty())
				f.icon = m->icon;
		}
		for (const Entry_s* m : members)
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
		for (const Entry_s* m : members)
			f.order = (std::min)(f.order, m->familyOrder != 0 ? m->familyOrder : m->order);

		s_families.push_back(std::move(f));
		if (s_families.size() >= static_cast<size_t>(kMaxFamilies))
			break;
	}

	std::stable_sort(s_families.begin(), s_families.end(), [](const Family_s& a, const Family_s& b)
		{
			if (a.group != b.group)
				return a.group < b.group;
			if (a.order != b.order)
				return a.order < b.order;
			return V_stricmp(a.title.c_str(), b.title.c_str()) < 0;
		});
}

static void Build(void)
{
	s_allMaps.clear();
	s_mapsOnDisk.clear();
	s_mapOrder.clear();
	s_wipOrder.clear();
	s_mapNames.clear();

	Playlists_LoadOverlayCatalog();
	LoadStemNameFile("r5f_map_names.txt", s_mapOrder);
	LoadStemNameFile("r5f_wip_maps.txt", s_wipOrder);
	DiscoverMapsOnDisk();
	ParseCatalog();
	for (const std::string& m : s_mapsOnDisk)
		AddUnique(s_allMaps, m);
	SortCi(s_allMaps);
	BuildFamilies();
	s_bBuilt = true;
	s_ullBuiltAt = GetTickCount64();

	DevMsg(eDLL_T::CLIENT, "[LOBBY-MODES] %d playlist(s), %d famil%s, %d map(s) on disk\n",
		static_cast<int>(s_entries.size()), static_cast<int>(s_families.size()),
		s_families.size() == 1 ? "y" : "ies", static_cast<int>(s_mapsOnDisk.size()));
}

static void EnsureBuilt(void)
{
	if (!s_bBuilt)
		Build();
}

bool LobbyModes_IsHostable(const char* pszPlaylist, const char* pszMap, char* pszReason, size_t nReasonSize)
{
	char szScratch[4];
	if (!pszReason || !nReasonSize)
	{
		pszReason = szScratch;
		nReasonSize = sizeof(szScratch);
	}
	pszReason[0] = '\0';

	if (!pszPlaylist || !pszPlaylist[0] || !pszMap || !pszMap[0])
	{
		V_snprintf(pszReason, nReasonSize, "empty mode");
		return false;
	}

	EnsureBuilt();
	for (const Family_s& f : s_families)
	{
		for (const Variant_s& v : f.variants)
		{
			if (!V_stricmp(v.playlist.c_str(), pszPlaylist) && !V_stricmp(v.map.c_str(), pszMap))
				return true;
		}
	}
	V_snprintf(pszReason, nReasonSize, "not a hostable mode and map");
	return false;
}

int LobbyModes_MaxPlayers(const char* pszPlaylist, int nFallback)
{
	EnsureBuilt();
	const char* const psz = Playlists_FindVar(pszPlaylist, "max_players");
	if (!psz || !psz[0])
		return nFallback;
	char* pEnd = nullptr;
	const long n = strtol(psz, &pEnd, 10);
	if (!pEnd || *pEnd != '\0' || n < 1)
		return nFallback;
	// Player slot array. A firing-range playlist is already 120.
	return n > 128 ? 128 : static_cast<int>(n);
}

//-----------------------------------------------------------------------------
// Settings: r5f_setting_<var> "<type> [args]|<label>", own block first, then
// up the inherit chain; the value is the nearest block's <var>.
// Players and teams are pinned at the front even when the mode declares none.
//-----------------------------------------------------------------------------
static bool LookupVar(const Entry_s& start, const char* pszVar, std::string& out)
{
	const Entry_s* cur = &start;
	for (int depth = 0; cur && depth < 16; ++depth)
	{
		if (const char* const psz = OwnVar(*cur, pszVar))
		{
			out = psz;
			return true;
		}
		if (cur->inherit.empty())
			break;
		cur = FindEntry(cur->inherit);
	}
	return false;
}

struct Setting_s
{
	std::string var;
	std::string kind;
	std::string label;
	std::string min;
	std::string max;
	std::string def;
	std::string choices;
};

static int ClampSlot(const std::string& text, int nFallback, int nMin, int nMax)
{
	char* pEnd = nullptr;
	const long n = strtol(text.c_str(), &pEnd, 10);
	if (!pEnd || *pEnd != '\0' || n < nMin || n > nMax)
		return nFallback < nMin ? nMin : (nFallback > nMax ? nMax : nFallback);
	return static_cast<int>(n);
}

static Setting_s CapacitySetting(const Entry_s& start, const char* pszVar, const char* pszLabel, int nMin, int nMax, int nFallback)
{
	Setting_s s;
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

// A playlist declaration keeps its own range. Modes that declare neither still get both.
static void PinCapacity(const Entry_s& start, std::vector<Setting_s>& settings)
{
	const Setting_s want[2] = {
		CapacitySetting(start, "max_players", "Player count", 1, 128, 12),
		CapacitySetting(start, "max_teams", "Team count", 1, 126, 2),
	};
	std::vector<Setting_s> front;
	front.reserve(2);
	for (const Setting_s& w : want)
	{
		auto it = std::find_if(settings.begin(), settings.end(), [&](const Setting_s& s)
		{
			return V_stricmp(s.var.c_str(), w.var.c_str()) == 0;
		});
		if (it == settings.end())
		{
			front.push_back(w);
			continue;
		}
		Setting_s kept = *it;
		settings.erase(it);
		if (kept.def.empty())
			kept.def = w.def;
		front.push_back(kept);
	}
	settings.insert(settings.begin(), front.begin(), front.end());
}

static void Settings(const Entry_s& start, std::vector<Setting_s>& out)
{
	static const size_t kPrefix = sizeof(PLAYLIST_SETTING_PREFIX) - 1;
	std::vector<std::string> declared;
	const Entry_s* cur = &start;
	for (int depth = 0; cur && depth < 16; ++depth)
	{
		for (const auto& kv : cur->ownVars)
		{
			if (kv.first.size() <= kPrefix || V_strnicmp(kv.first.c_str(), PLAYLIST_SETTING_PREFIX, kPrefix))
				continue;
			const std::string var = kv.first.substr(kPrefix);
			if (Contains(declared, var) || var.size() > 127)
				continue;
			declared.push_back(var);

			const std::string& decl = kv.second;
			if (decl.empty())
				continue;
			const size_t bar = decl.find('|');
			const std::string spec = bar == std::string::npos ? decl : decl.substr(0, bar);
			std::string label = bar == std::string::npos ? var : Trim(decl.substr(bar + 1).c_str());
			if (label.empty())
				label = var;

			std::vector<std::string> tok;
			{
				char sz[256];
				V_strncpy(sz, spec.c_str(), sizeof(sz));
				char* ctx = nullptr;
				for (char* p = strtok_s(sz, " \t", &ctx); p && tok.size() < 32; p = strtok_s(nullptr, " \t", &ctx))
					tok.emplace_back(p);
			}
			if (tok.empty())
				continue;

			Setting_s s;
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
		if (cur->inherit.empty())
			break;
		cur = FindEntry(cur->inherit);
	}
	PinCapacity(start, out);
}

//-----------------------------------------------------------------------------
// Script natives (UI VM only)
//-----------------------------------------------------------------------------
static bool UiVm(HSQUIRRELVM v)
{
	if (SQVM_GetVMType_S21(v) != eDLL_T::SCRIPT_UI)
	{
		Warning(eDLL_T::CLIENT, "[LOBBY-MODES] refused native on a non-UI VM\n");
		return false;
	}
	return true;
}

static bool ArgStr(HSQUIRRELVM v, SQInteger idx, char* dst, size_t cap)
{
	dst[0] = '\0';
	SQObject obj;
	if (SQ_FAILED(sq_getstackobj(v, idx, &obj)))
		return false;
	if (sq_type(obj) != OT_STRING || !_string(obj))
		return false;
	const SQChar* const s = _stringval(obj);
	if (!s || strlen(s) >= cap)
		return false;
	V_strncpy(dst, s, cap);
	return true;
}

// Record fields are '|' separated; a field never carries one, a newline or a tab.
static std::string Field(const std::string& s)
{
	std::string out;
	out.reserve(s.size());
	for (const char c : s)
	{
		if (c == '|' || c == '\r' || c == '\n' || c == '\t')
			out += ' ';
		else if (static_cast<unsigned char>(c) >= 0x20)
			out += c;
	}
	if (out.size() > 300)
		out.resize(300);
	return out;
}

static void PushRecord(HSQUIRRELVM v, const std::string& rec)
{
	sq_pushstring(v, rec.c_str(), -1);
	sq_arrayappend(v, -2);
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
static SQRESULT Script_LobbyModes_Get(HSQUIRRELVM v)
{
	sq_newarray(v, 0);
	if (!UiVm(v))
		return SQ_OK;

	// Mods enable or disable between sessions; a few seconds of reuse spares the disk scan.
	if (!s_bBuilt || GetTickCount64() - s_ullBuiltAt > 3000)
		Build();
	for (const Family_s& f : s_families)
	{
		PushRecord(v, "fam|" + Field(f.id) + "|" + kGroupNames[f.group] + "|" + Field(f.title) + "|" + Field(f.blurb)
			+ "|" + Field(f.icon) + "|" + std::to_string(f.variants.size()));
		for (const Variant_s& var : f.variants)
			PushRecord(v, "var|" + Field(var.playlist) + "|" + Field(var.map) + "|" + Field(var.mapTitle) + "|" + Field(MapName(var.map)));
	}
	return SQ_OK;
}

// "<var>|<kind>|<label>|<min>|<max>|<default>|<choices space separated>"
static SQRESULT Script_LobbyModes_GetSettings(HSQUIRRELVM v)
{
	char szPlaylist[64];
	const bool bArg = ArgStr(v, 2, szPlaylist, sizeof(szPlaylist));
	sq_newarray(v, 0);
	if (!UiVm(v) || !bArg)
		return SQ_OK;

	EnsureBuilt();
	const Entry_s* const e = FindEntry(szPlaylist);
	if (!e)
		return SQ_OK;

	std::vector<Setting_s> settings;
	Settings(*e, settings);
	for (const Setting_s& s : settings)
	{
		PushRecord(v, Field(s.var) + "|" + s.kind + "|" + Field(s.label) + "|" + Field(s.min) + "|" + Field(s.max)
			+ "|" + Field(s.def) + "|" + Field(s.choices));
	}
	return SQ_OK;
}

static std::vector<std::pair<std::string, std::string>> s_weapons;
static bool s_bWeaponsRead = false;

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
				i++;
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
	V_snprintf(szPath, sizeof(szPath), "%s\\platform\\scripts\\weapons\\%s.txt", pszDir, ref.c_str());
	FILE* fp = nullptr;
	if (fopen_s(&fp, szPath, "r") != 0 || !fp)
		return std::string();

	std::string token;
	char line[512];
	for (int n = 0; n < 64 && fgets(line, sizeof(line), fp); ++n)
	{
		const char* p = V_stristr(line, "\"printname\"");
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

	char szDir[MAX_PATH];
	char szPath[MAX_PATH];
	if (!ExeDir(szDir, sizeof(szDir)))
		return;
	V_snprintf(szPath, sizeof(szPath), "%s\\platform\\datatable\\survival_loot.csv", szDir);

	FILE* fp = nullptr;
	if (fopen_s(&fp, szPath, "r") != 0 || !fp)
		return;

	static char line[8192];
	std::vector<std::string> cols;
	std::vector<std::string> f;
	if (!fgets(line, sizeof(line), fp))
	{
		fclose(fp);
		return;
	}
	SplitCsv(line, cols);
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
	for (int n = 0; n < 8192 && fgets(line, sizeof(line), fp); ++n)
	{
		SplitCsv(line, f);
		const int need = (std::max)(iRef, (std::max)(iType, iBase));
		if (static_cast<int>(f.size()) <= need)
			continue;
		const std::string& ref = f[iRef];
		if (f[iType] != "main_weapon" || !f[iBase].empty())
			continue;
		if (iDisabled >= 0 && iDisabled < static_cast<int>(f.size()) && !V_stricmp(f[iDisabled].c_str(), "true"))
			continue;
		if (ref.compare(0, 10, "mp_weapon_") != 0 || ref.size() > 63)
			continue;
		if (ref.size() > 6 && ref.compare(ref.size() - 6, 6, "_crate") == 0)
			continue;
		bool bOk = true;
		for (const char c : ref)
			bOk = bOk && (isalnum(static_cast<unsigned char>(c)) || c == '_');
		if (!bOk || Contains(refs, ref) || refs.size() >= static_cast<size_t>(kMaxWeapons))
			continue;
		refs.push_back(ref);
	}
	fclose(fp);

	for (const std::string& r : refs)
		s_weapons.emplace_back(r, PrintNameToken(szDir, r));
}

// "<mp_weapon_ class>|<printname token>"
static SQRESULT Script_LobbyModes_GetWeapons(HSQUIRRELVM v)
{
	sq_newarray(v, 0);
	if (!UiVm(v))
		return SQ_OK;

	ReadWeapons();
	for (const auto& w : s_weapons)
		PushRecord(v, Field(w.first) + "|" + Field(w.second));
	return SQ_OK;
}

// "" when valid, else why the native host would refuse it.
static SQRESULT Script_LobbyModes_Validate(HSQUIRRELVM v)
{
	char szPlaylist[64];
	char szVar[128];
	char szValue[64];
	if (!UiVm(v) || !ArgStr(v, 2, szPlaylist, sizeof(szPlaylist)) || !ArgStr(v, 3, szVar, sizeof(szVar))
		|| !ArgStr(v, 4, szValue, sizeof(szValue)))
	{
		sq_pushstring(v, "bad arguments", -1);
		return SQ_OK;
	}

	EnsureBuilt();
	const char* const pszDecl = Playlists_FindSettingDecl(szPlaylist, szVar);
	if (!pszDecl)
	{
		sq_pushstring(v, "not a setting of this mode", -1);
		return SQ_OK;
	}
	char szReason[128];
	if (!Playlists_ValidateSetting(pszDecl, szValue, szReason, sizeof(szReason)))
	{
		sq_pushstring(v, szReason, -1);
		return SQ_OK;
	}
	sq_pushstring(v, "", -1);
	return SQ_OK;
}

static SQRESULT Script_LobbyModes_GetMaxPlayers(HSQUIRRELVM v)
{
	char szPlaylist[64];
	if (!UiVm(v) || !ArgStr(v, 2, szPlaylist, sizeof(szPlaylist)))
	{
		sq_pushinteger(v, 0);
		return SQ_OK;
	}
	sq_pushinteger(v, LobbyModes_MaxPlayers(szPlaylist, 0));
	return SQ_OK;
}

void LobbyModes_RegisterUIFunctions(CSquirrelVM* s)
{
	if (!s)
	{
		Warning(eDLL_T::CLIENT, "[LOBBY-MODES] UI VM null; natives not registered\n");
		return;
	}

	struct Reg_s
	{
		const char* name;
		void* func;
		const char* ret;
		const char* params;
	};

	static const Reg_s kReg[] =
	{
		{ "LobbyModes_Get", (void*)Script_LobbyModes_Get, "array< string >", "" },
		{ "LobbyModes_GetSettings", (void*)Script_LobbyModes_GetSettings, "array< string >", "string playlist" },
		{ "LobbyModes_GetWeapons", (void*)Script_LobbyModes_GetWeapons, "array< string >", "" },
		{ "LobbyModes_Validate", (void*)Script_LobbyModes_Validate, "string", "string playlist, string var, string value" },
		{ "LobbyModes_GetMaxPlayers", (void*)Script_LobbyModes_GetMaxPlayers, "int", "string playlist" },
	};

	for (const Reg_s& n : kReg)
	{
		if (Script_RegisterFuncTC_S21(s, n.name, n.func, n.ret, n.params) == SQ_ERROR)
			Warning(eDLL_T::CLIENT, "[S21-REG] %s registration FAILED\n", n.name);
	}
}
