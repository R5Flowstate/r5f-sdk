//=============================================================================//
//
// Purpose: SDK mods for the S30 client.
//
// Same files, same rules as the S21 client: mods/<folder>/mod.vdf (author, name,
// id, description, version, realm, Dependencies, LoadAfter, Maps, Weapons,
// overrides), mods/mods.vdf for the enabled list and its order, and every file a
// mod ships must carry its namespace or be one it declares. ConVars register once
// ICvar is up; script wraps apply as the scripts are read (mods_scriptwraps_s30);
// a required feature this client lacks refuses the mod.
//
//=============================================================================//
#include <windows.h>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <algorithm>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>
#include "kv.h"
#include "public/mod_itemflavor.h"
#include "mods.h"
#include "convar_policy.h"
#include "s30_log.h"
#include "plugins_s30_compat.h"
#include "pluginsystem/pluginhost.h"
#include "pluginsystem/plugin_verify.h"
#include "pluginsystem/mod_script_consts.h"
#include "net_guard.h"
#include "sdk_commands.h"
#include "script_natives.h"
#include "bridge_scriptremote.h"
#include "script_print.h"
#include "concommand.h"
#include "mod_sync.h"
#include "console.h"
#include "plugins.h"
#include "devmode.h"
#include "weaponkv_disk.h"
#include "sound_overrides.h"
#include "model_overrides.h"
#include "mod_script_natives.h"
#include "pluginsystem/engine_mod_host.h"

static const int kMaxMods = 1024;
static const size_t kMaxManifestBytes = 4 * 1024 * 1024;
static const int kMaxScanDepth = 8;
static const int kMaxOwnedFiles = 8192;
static const size_t kMaxMaps = 16;
static const size_t kMaxWeapons = 16;
static const size_t kMaxOverrides = 64;
static const size_t kMaxOverrideSection = 64;
static const size_t kMaxOverrideTotal = 128;
static const size_t kMaxDependencies = 64;
static const size_t kMinIdLength = 4;
static const size_t kMaxIdLength = 32;
static const size_t kAttestationMax = 256;
static const size_t kAttestationPayloadMax = 224;
static const size_t kMaxFeatures = 64;
static const size_t kMaxConVars = 128;
static const size_t kMaxScriptWraps = 64;
static const size_t kMaxScriptBytes = 4 * 1024 * 1024;
static const size_t kMaxAutoloadBytes = 64 * 1024;
static const int kMaxAutoloadFiles = 16;
static const char kSeparator[] = "__";
static void Mods_FindManifests(std::vector<std::string>& out);

static std::string s_installRoot;
static std::vector<S30Mod_t*> s_mods;
static std::vector<const S30Mod_t*> s_resolved;
static char s_szAttestation[kAttestationMax] = "-#af63a04c86018698";
static SRWLOCK s_modConVarOwnerLock = SRWLOCK_INIT;
static std::unordered_map<std::string, std::string> s_modConVarOwner;

struct S30OverrideTable_t
{
	std::vector<ModOverrideEntry_t> entries;
	std::unordered_map<std::string, size_t> active;
};

static SRWLOCK s_overrideTableLock = SRWLOCK_INIT;
static std::shared_ptr<const S30OverrideTable_t> s_pOverrideTable;
static volatile LONG s_nOverrideVersion = 0;
static std::mutex s_overrideConflictMutex;
static std::unordered_set<std::string> s_overrideConflictLogged;
// Refusals found while running, by section + key + mod; they survive a table rebuild.
static std::unordered_map<std::string, std::string> s_overrideRefusals;
static bool s_bSoundOverrideSupported = false;
static bool s_bModelOverrideSupported = false;

static std::string Mods_Lower(std::string s)
{
	for (char& c : s)
		c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
	return s;
}

static std::string Mods_Abs(const std::string& rel)
{
	std::string abs = s_installRoot + rel;
	for (char& c : abs)
		if (c == '/')
			c = '\\';
	return abs;
}

static bool Mods_PathExists(const std::string& rel)
{
	return GetFileAttributesA(Mods_Abs(rel).c_str()) != INVALID_FILE_ATTRIBUTES;
}

static bool Mods_IsFile(const std::string& rel)
{
	const DWORD nAttr = GetFileAttributesA(Mods_Abs(rel).c_str());
	return nAttr != INVALID_FILE_ATTRIBUTES && !(nAttr & FILE_ATTRIBUTE_DIRECTORY);
}

// KeyValues files hold one named block; its children are the settings.
static bool Mods_LoadBlock(const std::string& rel, KvNode_t& block)
{
	const std::string abs = Mods_Abs(rel);
	WIN32_FILE_ATTRIBUTE_DATA data;
	if (!GetFileAttributesExA(abs.c_str(), GetFileExInfoStandard, &data) || data.nFileSizeHigh
		|| data.nFileSizeLow == 0 || data.nFileSizeLow > kMaxManifestBytes)
		return false;
	KvNode_t root;
	if (!Kv_ParseFile(abs.c_str(), root, kMaxManifestBytes))
		return false;
	for (KvNode_t& child : root.children)
	{
		if (!child.children.empty() || child.value.empty())
		{
			block = std::move(child);
			return true;
		}
	}
	return false;
}

static bool Kv_Bool(const KvNode_t& node)
{
	return !node.value.empty() && atoi(node.value.c_str()) != 0;
}

static const char* Kv_String(const KvNode_t& block, const char* pszKey, const char* pszFallback)
{
	const KvNode_t* const pNode = Kv_Find(block, pszKey);
	return pNode && pNode->children.empty() ? pNode->value.c_str() : pszFallback;
}

bool S30Mods_IsSafeRelativePath(const char* pszPath)
{
	if (!pszPath)
		return false;
	bool bAny = false;
	for (const char* p = pszPath; *p; ++p)
		if (!isspace(static_cast<unsigned char>(*p)))
			bAny = true;
	if (!bAny || pszPath[0] == '/' || pszPath[0] == '\\' || (pszPath[0] && pszPath[1] == ':'))
		return false;
	return !strstr(pszPath, "..") && !strchr(pszPath, '\\') && !strstr(pszPath, "//") && !strchr(pszPath, ':');
}

static bool Mods_IdHasValidShape(const char* pszId)
{
	const size_t nLen = pszId ? strlen(pszId) : 0;
	if (nLen < kMinIdLength || nLen > kMaxIdLength || !isalpha(static_cast<unsigned char>(pszId[0])))
		return false;
	return pszId[strspn(pszId, "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789._")] == '\0';
}

static std::string Mods_NormalizedId(const S30Mod_t& mod)
{
	std::string id = mod.id;
	std::replace(id.begin(), id.end(), '.', '_');
	return id;
}

static bool Mods_IdMatches(const S30Mod_t& mod, const std::string& id)
{
	return !_stricmp(mod.id.c_str(), id.c_str()) || !_stricmp(Mods_NormalizedId(mod).c_str(), id.c_str());
}

static bool Mods_IsOverrideName(const char* pszName, const char* pszExtra, size_t nMax)
{
	const size_t nLen = strlen(pszName);
	if (nLen < 1 || nLen > nMax)
		return false;
	for (const char* p = pszName; *p; ++p)
		if (!isalnum(static_cast<unsigned char>(*p)) && *p != '_' && !(pszExtra && strchr(pszExtra, *p)))
			return false;
	return true;
}

static bool Mods_IsProtectedLocKey(const char* pszKey)
{
	const char* const pszName = pszKey[0] == '#' ? pszKey + 1 : pszKey;
	for (const char* pszToken : { "YES", "NO", "OK", "CANCEL" })
		if (!_stricmp(pszName, pszToken))
			return true;
	for (const char* pszPrefix : { "SDK_", "BRIDGE_", "EULA" })
		if (!_strnicmp(pszName, pszPrefix, strlen(pszPrefix)))
			return true;
	return false;
}

//-----------------------------------------------------------------------------
// Ownership: a mod may ship the fixed manifest files, paths carrying its
// namespace, its declared maps' files and the stock names it declares to replace.
//-----------------------------------------------------------------------------
static const char* const s_pszFixedFiles[] =
{
	"mod.vdf", "manifest.json", "icon.png", "readme.md", "changelog.md", "license", "license.md", "license.txt",
	"scripts/vscripts/scripts.rson", "paks/win64/preload.rson", "paks/win64_server/preload.rson", "playlists_r5_patch.txt",
};

static bool Mods_ComponentHasNamespace(const char* pComp, size_t nComp, const std::string& ns)
{
	const size_t nSep = sizeof(kSeparator) - 1;
	return !ns.empty() && nComp > ns.size() + nSep && !memcmp(pComp, ns.data(), ns.size())
		&& !memcmp(pComp + ns.size(), kSeparator, nSep);
}

static bool Mods_ComponentLeadsWithMap(const char* pComp, size_t nComp, const std::string& map)
{
	if (map.empty() || nComp < map.size() || memcmp(pComp, map.data(), map.size()))
		return false;
	return nComp == map.size() || pComp[map.size()] == '_' || pComp[map.size()] == '.';
}

static bool Mods_ComponentEmbedsMap(const char* pComp, size_t nComp, const std::string& map)
{
	if (Mods_ComponentLeadsWithMap(pComp, nComp, map))
		return true;
	for (size_t i = 1; i + map.size() < nComp; ++i)
	{
		if (pComp[i - 1] != '_' || memcmp(pComp + i, map.data(), map.size()))
			continue;
		if (pComp[i + map.size()] == '_' || pComp[i + map.size()] == '.')
			return true;
	}
	return false;
}

// The game may already own a folder named like the namespace (id "weapons" vs scripts/weapons).
static bool Mods_BaseHasDirectory(const std::string& relDir)
{
	return Mods_PathExists(relDir) || Mods_PathExists("platform/" + relDir);
}

static bool Mods_OwnsPath(const S30Mod_t& mod, const std::string& relIn)
{
	std::string rel = Mods_Lower(relIn);
	std::replace(rel.begin(), rel.end(), '\\', '/');
	if (rel.size() >= MAX_PATH || !S30Mods_IsSafeRelativePath(rel.c_str()))
		return false;
	for (const char* pszFixed : s_pszFixedFiles)
		if (rel == pszFixed)
			return true;
	for (const std::string& w : mod.weapons)
		if (rel == "scripts/weapons/" + w + ".txt")
			return true;
	for (const std::string& t : mod.datatableOverrides)
		if (rel == "datatable/" + t + ".csv")
			return true;
	for (const std::string& t : mod.datatableAppends)
		if (rel == "datatable_append/" + t + ".csv")
			return true;

	const std::string& ns = mod.nameSpace;
	const char* p = rel.c_str();
	while (*p)
	{
		const char* const pEnd = strchr(p, '/');
		const size_t nComp = pEnd ? static_cast<size_t>(pEnd - p) : strlen(p);
		if (Mods_ComponentHasNamespace(p, nComp, ns))
			return true;
		if (pEnd && nComp == ns.size() && !memcmp(p, ns.data(), ns.size())
			&& !Mods_BaseHasDirectory(rel.substr(0, static_cast<size_t>(pEnd - rel.c_str()))))
			return true;
		for (const std::string& map : mod.maps)
			if (Mods_ComponentEmbedsMap(p, nComp, map))
				return true;
		if (!pEnd)
			break;
		p = pEnd + 1;
	}
	return false;
}

static bool Mods_VerifyOwnedTree(const S30Mod_t& mod, const std::string& absRoot, const std::string& relDir,
	int nDepth, int& nFiles)
{
	if (nDepth > kMaxScanDepth)
	{
		S30Log("[MOD-OWN] Mod '%s' nests folders deeper than %d at '%s'. Refusing the mod\n", mod.id.c_str(), kMaxScanDepth, relDir.c_str());
		return false;
	}
	const std::string glob = absRoot + "\\" + relDir + (relDir.empty() ? "" : "\\") + "*";
	WIN32_FIND_DATAA fd;
	const HANDLE hFind = FindFirstFileA(glob.c_str(), &fd);
	if (hFind == INVALID_HANDLE_VALUE)
		return true;
	bool bOk = true;
	do
	{
		if (!strcmp(fd.cFileName, ".") || !strcmp(fd.cFileName, ".."))
			continue;
		const std::string relChild = relDir + (relDir.empty() ? "" : "\\") + fd.cFileName;
		if (fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)
		{
			S30Log("[MOD-OWN] Mod '%s' contains a link '%s'. Refusing the mod\n", mod.id.c_str(), relChild.c_str());
			bOk = false;
			break;
		}
		if (++nFiles > kMaxOwnedFiles)
		{
			S30Log("[MOD-OWN] Mod '%s' has more than %d files and folders. Refusing the mod\n", mod.id.c_str(), kMaxOwnedFiles);
			bOk = false;
			break;
		}
		if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
		{
			if (!Mods_VerifyOwnedTree(mod, absRoot, relChild, nDepth + 1, nFiles))
			{
				bOk = false;
				break;
			}
			continue;
		}
		if (!Mods_OwnsPath(mod, relChild))
		{
			S30Log("[MOD-OWN] Mod '%s' ships '%s', outside its namespace '%s' and its declared maps. Refusing the mod\n",
				mod.id.c_str(), relChild.c_str(), mod.nameSpace.c_str());
			bOk = false;
			break;
		}
	} while (FindNextFileA(hFind, &fd));
	FindClose(hFind);
	return bOk;
}

//-----------------------------------------------------------------------------
// mod.vdf
//-----------------------------------------------------------------------------
static bool Mods_RequiredString(const KvNode_t& block, const S30Mod_t& mod, const char* pszKey, std::string& out)
{
	const KvNode_t* const pNode = Kv_Find(block, pszKey);
	if (!pNode || !pNode->children.empty() || pNode->value.empty())
	{
		S30Log("[MOD-LOAD] '%smod.vdf' is missing \"%s\" or it is empty; skipping\n", mod.basePath.c_str(), pszKey);
		return false;
	}
	out = pNode->value;
	return true;
}

static void Mods_ParseIdList(const KvNode_t& block, const char* pszKey, S30Mod_t& mod, std::vector<std::string>& out)
{
	const KvNode_t* const pList = Kv_Find(block, pszKey);
	if (!pList)
		return;
	for (const KvNode_t& entry : pList->children)
	{
		if (!Mods_IdHasValidShape(entry.key.c_str()))
		{
			S30Log("[MOD-LOAD] '%s' dropped malformed %s id '%s'\n", mod.id.c_str(), pszKey, entry.key.c_str());
			continue;
		}
		if (!Kv_Bool(entry))
			continue;
		bool bDup = false;
		for (const std::string& e : out)
			bDup |= !_stricmp(e.c_str(), entry.key.c_str());
		if (bDup)
			continue;
		if (out.size() >= kMaxDependencies)
		{
			S30Log("[MOD-LOAD] '%s' declares more than %zu %s; rest dropped\n", mod.id.c_str(), kMaxDependencies, pszKey);
			break;
		}
		out.push_back(entry.key);
	}
}

static bool Mods_BaseShipsMap(const std::string& map)
{
	if (Mods_PathExists("maps/" + map + ".bsp") || Mods_PathExists("paks/Win64/" + map + ".rpak"))
		return true;
	WIN32_FIND_DATAA fd;
	const HANDLE hFind = FindFirstFileA(Mods_Abs("vpk/*" + map + ".bsp.pak000_dir.vpk").c_str(), &fd);
	if (hFind == INVALID_HANDLE_VALUE)
		return false;
	FindClose(hFind);
	return true;
}

static bool Mods_ParseNames(const KvNode_t& block, S30Mod_t& mod)
{
	if (const KvNode_t* const pMaps = Kv_Find(block, "Maps"))
	{
		const std::string prefix = "mp_" + mod.nameSpace + kSeparator;
		for (const KvNode_t& entry : pMaps->children)
		{
			const std::string map = Mods_Lower(entry.key);
			const bool bShape = map.size() > prefix.size() && map.size() <= 63 && !map.compare(0, prefix.size(), prefix)
				&& map.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789_") == std::string::npos;
			if (!bShape || mod.maps.size() >= kMaxMaps || Mods_BaseShipsMap(map))
			{
				S30Log("[MOD-OWN] Mod '%s' declares map '%s'; maps must be new and named %s<name> (at most %zu). Refusing the mod\n",
					mod.id.c_str(), entry.key.c_str(), prefix.c_str(), kMaxMaps);
				return false;
			}
			mod.maps.push_back(map);
		}
	}
	if (const KvNode_t* const pWeapons = Kv_Find(block, "Weapons"))
	{
		static const char s_szPrefix[] = "mp_weapon_";
		const size_t nPrefix = sizeof(s_szPrefix) - 1;
		for (const KvNode_t& entry : pWeapons->children)
		{
			const std::string weapon = Mods_Lower(entry.key);
			const bool bShape = weapon.size() > nPrefix && weapon.size() <= 63 && !weapon.compare(0, nPrefix, s_szPrefix)
				&& weapon.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789_") == std::string::npos;
			if (!bShape || mod.weapons.size() >= kMaxWeapons || Mods_PathExists("platform/scripts/weapons/" + weapon + ".txt"))
			{
				S30Log("[MOD-OWN] Mod '%s' declares weapon '%s'; weapons must be new and named %s<name> (at most %zu). Refusing the mod\n",
					mod.id.c_str(), entry.key.c_str(), s_szPrefix, kMaxWeapons);
				return false;
			}
			mod.weapons.push_back(weapon);
		}
	}
	for (int nKind = 0; nKind < 2; ++nKind)
	{
		const KvNode_t* const pTables = Kv_Find(block, nKind ? "DatatableAppends" : "DatatableOverrides");
		if (!pTables)
			continue;
		std::vector<std::string>& out = nKind ? mod.datatableAppends : mod.datatableOverrides;
		for (const KvNode_t& entry : pTables->children)
		{
			const std::string table = Mods_Lower(entry.key);
			const size_t nSlash = table.find('/');
			const bool bShape = Mods_IsOverrideName(table.c_str(), "/", 96) && table[0] != '/'
				&& (nSlash == std::string::npos || (nSlash + 1 < table.size() && table.find('/', nSlash + 1) == std::string::npos));
			const bool bReplaced = nKind && std::find(mod.datatableOverrides.begin(), mod.datatableOverrides.end(), table) != mod.datatableOverrides.end();
			if (!bShape || bReplaced || out.size() >= kMaxOverrides)
			{
				S30Log("[MOD-OWN] Mod '%s' has an invalid, duplicate or excess datatable entry '%s'. Refusing the mod\n",
					mod.id.c_str(), entry.key.c_str());
				return false;
			}
			out.push_back(table);
		}
	}
	if (const KvNode_t* const pTokens = Kv_Find(block, "LocalizationOverrides"))
	{
		for (const KvNode_t& entry : pTokens->children)
		{
			const char* const pszToken = entry.key[0] == '#' ? entry.key.c_str() + 1 : entry.key.c_str();
			if (!Mods_IsOverrideName(pszToken, nullptr, 96) || Mods_IsProtectedLocKey(pszToken)
				|| mod.localizationOverrides.size() >= kMaxOverrides)
			{
				S30Log("[MOD-OWN] Mod '%s' may not override localization token '%s'. Refusing the mod\n", mod.id.c_str(), entry.key.c_str());
				return false;
			}
			mod.localizationOverrides.push_back(pszToken);
		}
	}
	// "AISettings" { "<ns>__npc_x" "1" }: rows appended after the stock aisettings rows, as on the dedi.
	if (const KvNode_t* const pRows = Kv_Find(block, "AISettings"))
	{
		const std::string prefix = mod.nameSpace + kSeparator;
		for (const KvNode_t& entry : pRows->children)
		{
			if (!atoi(entry.value.c_str()))
				continue;
			const std::string row = Mods_Lower(entry.key);
			const bool bShape = Mods_IsOverrideName(row.c_str(), nullptr, 96) && row.size() > prefix.size()
				&& !row.compare(0, prefix.size(), prefix);
			const bool bDup = std::find(mod.aiSettingsFiles.begin(), mod.aiSettingsFiles.end(), row) != mod.aiSettingsFiles.end();
			if (!bShape || bDup || mod.aiSettingsFiles.size() >= kMaxOverrides)
			{
				S30Log("[MOD-OWN] Mod '%s' declares an invalid, duplicate or excess aisettings row '%s' (rows are %s<name>). Refusing the mod\n",
					mod.id.c_str(), entry.key.c_str(), prefix.c_str());
				return false;
			}
			mod.aiSettingsFiles.push_back(row);
		}
	}
	return true;
}

static bool Mods_ParseOverrides(const KvNode_t& block, S30Mod_t& mod)
{
	const KvNode_t* const pOverrides = Kv_Find(block, "Overrides");
	if (!pOverrides)
		return true;

	size_t nTotal = mod.modelOverrides.size() + mod.soundOverrides.size() + mod.settingOverrides.size();

	for (const KvNode_t& section : pOverrides->children)
	{
		const char* const pszSection = section.key.c_str();
		std::vector<S30ModOverride_t>* pList = nullptr;
		const char* pszCanonical = nullptr;

		if (!_stricmp(pszSection, "models"))
		{
			pList = &mod.modelOverrides;
			pszCanonical = "models";
		}
		else if (!_stricmp(pszSection, "sounds"))
		{
			pList = &mod.soundOverrides;
			pszCanonical = "sounds";
		}
		else if (!_stricmp(pszSection, "settings"))
		{
			pList = &mod.settingOverrides;
			pszCanonical = "settings";
		}
		else
		{
			S30Log("[MOD-OVERRIDE] %s: unknown section '%s' ignored\n", mod.id.c_str(), pszSection);
			continue;
		}

		for (const KvNode_t& entry : section.children)
		{
			const char* const pszKey = entry.key.c_str();
			const char* const pszValue = entry.value.c_str();

			bool bDuplicate = false;
			for (const S30ModOverride_t& existing : *pList)
				bDuplicate |= !_stricmp(existing.stock.c_str(), pszKey);

			if (!ModOverrides_IsOverrideKey(pszKey) || !ModOverrides_IsOverrideValueSafe(pszValue)
				|| !ModOverrides_ValueOwnedByNamespace(pszValue, mod.nameSpace.c_str())
				|| !entry.children.empty())
			{
				S30Log("[MOD-OWN] Mod '%s' has an invalid or unowned %s override '%s'. Refusing the mod\n",
					mod.id.c_str(), pszCanonical, pszKey);
				return false;
			}
			if (bDuplicate)
			{
				S30Log("[MOD-OWN] Mod '%s' declares the %s override '%s' twice. Refusing the mod\n",
					mod.id.c_str(), pszCanonical, pszKey);
				return false;
			}
			if (pList->size() >= kMaxOverrideSection || nTotal >= kMaxOverrideTotal)
			{
				S30Log("[MOD-OWN] Mod '%s' declares too many overrides (max %zu per section, %zu total). Refusing the mod\n",
					mod.id.c_str(), kMaxOverrideSection, kMaxOverrideTotal);
				return false;
			}

			S30ModOverride_t parsed;
			parsed.stock = entry.key;
			parsed.mod = entry.value;
			pList->push_back(parsed);
			++nTotal;

			S30Log("[MOD-OVERRIDE] %s: %s %s -> %s\n", mod.id.c_str(), pszCanonical, pszKey, pszValue);
		}
	}
	return true;
}

static bool Mods_ParseItemFlavors(const KvNode_t& block, S30Mod_t& mod, const char* pszRealm)
{
	const KvNode_t* const pFlavors = Kv_Find(block, "ItemFlavors");
	if (!pFlavors)
		return true;
	if (_stricmp(pszRealm, "both") != 0)
	{
		S30Log("[MOD-OWN] Mod '%s' declares item flavors but is not realm 'both'; the server must know every flavor. Refusing the mod\n",
			mod.id.c_str());
		return false;
	}
	for (const KvNode_t& entry : pFlavors->children)
	{
		if (!ModItemFlavor_IsValidPath(entry.key.c_str(), mod.nameSpace.c_str()) || !ModItemFlavor_FindRoot(entry.value.c_str()))
		{
			S30Log("[MOD-OWN] Mod '%s' declares item flavor '%s' under '%s'; flavors are settings/itemflav/.../%s__<name>.rpak "
				"(lowercase) under 'characters' or 'weapons'. Refusing the mod\n",
				mod.id.c_str(), entry.key.c_str(), entry.value.c_str(), mod.nameSpace.c_str());
			return false;
		}
		if (mod.itemFlavors.size() >= MOD_MAX_ITEMFLAVORS)
		{
			S30Log("[MOD-OWN] Mod '%s' declares more than %d item flavors. Refusing the mod\n", mod.id.c_str(), MOD_MAX_ITEMFLAVORS);
			return false;
		}
		mod.itemFlavors.push_back({ entry.value, entry.key, ModItemFlavor_IdForPath(entry.key.c_str()) });
	}
	return true;
}

// "RigExtend" { "<owned row file>" "1" }: rig_extend rows appended to resident animrigs (public/rig_extend_core.h).
static bool Mods_ParseRigExtend(const KvNode_t& block, S30Mod_t& mod)
{
	const KvNode_t* const pFiles = Kv_Find(block, "RigExtend");
	if (!pFiles)
		return true;
	for (const KvNode_t& entry : pFiles->children)
	{
		if (!atoi(entry.value.c_str()))
			continue;
		const std::string full = mod.basePath + entry.key;
		bool bDup = false;
		for (const std::string& f : mod.rigExtendFiles)
			bDup |= !_stricmp(f.c_str(), full.c_str());
		if (!S30Mods_IsSafeRelativePath(entry.key.c_str()) || !Mods_OwnsPath(mod, entry.key) || bDup
			|| mod.rigExtendFiles.size() >= kMaxOverrides)
		{
			S30Log("[MOD-OWN] Mod '%s' declares an unowned, duplicate or excess RigExtend file '%s'. Refusing the mod\n",
				mod.id.c_str(), entry.key.c_str());
			return false;
		}
		mod.rigExtendFiles.push_back(full);
	}
	return true;
}

std::vector<std::string> S30Mods_ItemFlavorRecords(const char* pszRoot)
{
	std::vector<std::string> records;
	std::vector<uint32_t> ids;
	for (const S30Mod_t* const pMod : S30Mods_Resolved())
	{
		if (!pMod || !pMod->enabled)
			continue;
		for (const S30ModItemFlavor_t& flavor : pMod->itemFlavors)
		{
			if (std::find(ids.begin(), ids.end(), flavor.id) != ids.end())
				continue;
			ids.push_back(flavor.id);
			if (pszRoot && flavor.root == pszRoot)
				records.push_back(flavor.path + "|" + std::to_string(flavor.id));
		}
	}
	return records;
}

static void Mods_ParseLocalizationFiles(const KvNode_t& block, S30Mod_t& mod)
{
	const KvNode_t* const pFiles = Kv_Find(block, "LocalizationFiles");
	if (!pFiles)
		return;
	size_t nDeclared = 0;
	for (const KvNode_t& entry : pFiles->children)
	{
		if (++nDeclared > kMaxOverrides * 4 || mod.localizationFiles.size() >= kMaxOverrides)
			break;
		if (!S30Mods_IsSafeRelativePath(entry.key.c_str()) || !Mods_OwnsPath(mod, entry.key))
		{
			S30Log("[MOD-LOAD] '%s' localization file '%s' is unsafe or not its own; skipped\n", mod.id.c_str(), entry.key.c_str());
			continue;
		}
		const std::string full = mod.basePath + entry.key;
		bool bDup = false;
		for (const std::string& f : mod.localizationFiles)
			bDup |= !_stricmp(f.c_str(), full.c_str());
		if (!bDup)
			mod.localizationFiles.push_back(full);
	}
}

//-----------------------------------------------------------------------------
// RequiresFeatures: every named feature must be one this client provides;
// `"portal" "0"` does not require anything. The unfinished features are offered
// only in dev mode.
//-----------------------------------------------------------------------------
static const char* const s_pszFeatures[] = { "titans", nullptr };
static const char* const s_pszDevFeatures[] = { "portal", "vehicle_pack", nullptr };

static bool Mods_ParseRequiredFeatures(const KvNode_t& block, const S30Mod_t& mod)
{
	const KvNode_t* const pFeatures = Kv_Find(block, "RequiresFeatures");
	if (!pFeatures)
		return true;
	size_t nDeclared = 0;
	for (const KvNode_t& entry : pFeatures->children)
	{
		if (entry.key.empty() || entry.key.size() > 64)
		{
			S30Log("[MOD-POLICY] Mod '%s' declares a malformed required feature. Refusing the mod\n", mod.id.c_str());
			return false;
		}
		if (++nDeclared > kMaxFeatures)
		{
			S30Log("[MOD-LOAD] '%s' declares more than %zu RequiresFeatures; rest dropped\n", mod.id.c_str(), kMaxFeatures);
			break;
		}
		if (entry.value == "0")
			continue;
		bool bHave = false;
		for (const char* const* ppsz = s_pszFeatures; *ppsz; ++ppsz)
			bHave |= !_stricmp(*ppsz, entry.key.c_str());
		if (S30DevMode_IsEnabled())
		{
			for (const char* const* ppsz = s_pszDevFeatures; *ppsz; ++ppsz)
				bHave |= !_stricmp(*ppsz, entry.key.c_str());
		}
		if (!bHave)
		{
			S30Log("[MOD-POLICY] Mod '%s' requires feature '%s', which this build does not provide; update the game. Refusing the mod\n",
				mod.id.c_str(), entry.key.c_str());
			return false;
		}
	}
	return true;
}

//-----------------------------------------------------------------------------
// ScriptWraps (applied at compile time by mods_scriptwraps_s30)
//-----------------------------------------------------------------------------
static const char* const s_pszProtectedWrapPrefixes[] =
{
	"ModSystem", "ModJson", "ModFile", "ModHttp", "SDK", "Bridge", "Agent", "Launcher", "ScriptConVar", "Eula",
};

static bool Mods_IsScriptIdentifier(const std::string& name)
{
	if (name.empty() || name.size() > 63 || !(isalpha(static_cast<unsigned char>(name[0])) || name[0] == '_'))
		return false;
	return name.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_") == std::string::npos;
}

static int Mods_ParseWrapVMs(const std::string& list)
{
	int nMask = 0;
	std::string word;
	for (size_t i = 0; i <= list.size(); ++i)
	{
		const char c = i < list.size() ? list[i] : ' ';
		if (c != ' ' && c != ',' && c != '|' && c != '\t')
		{
			word.push_back(c);
			continue;
		}
		if (word.empty())
			continue;
		if (!_stricmp(word.c_str(), "SERVER"))
			nMask |= S30_MODWRAP_SERVER;
		else if (!_stricmp(word.c_str(), "CLIENT"))
			nMask |= S30_MODWRAP_CLIENT;
		else if (!_stricmp(word.c_str(), "UI"))
			nMask |= S30_MODWRAP_UI;
		else
			return 0;
		word.clear();
	}
	return nMask;
}

static bool Mods_ParseScriptWraps(const KvNode_t& block, S30Mod_t& mod)
{
	const KvNode_t* const pWraps = Kv_Find(block, "ScriptWraps");
	if (!pWraps)
		return true;
	for (const KvNode_t& entry : pWraps->children)
	{
		S30ModWrap_t wrap;
		wrap.target = entry.key;
		wrap.function = Kv_String(entry, "Function", "");
		wrap.vmMask = Mods_ParseWrapVMs(Kv_String(entry, "VM", "SERVER"));
		const KvNode_t* const pReplace = Kv_Find(entry, "Replace");
		wrap.replace = pReplace && Kv_Bool(*pReplace);

		bool bProtected = wrap.target.find(kSeparator) != std::string::npos;
		for (const char* pszPrefix : s_pszProtectedWrapPrefixes)
			bProtected |= !_strnicmp(wrap.target.c_str(), pszPrefix, strlen(pszPrefix));
		const std::string ownPrefix = mod.nameSpace + kSeparator;
		const bool bOwnedFunction = wrap.function.size() > ownPrefix.size()
			&& !_strnicmp(wrap.function.c_str(), ownPrefix.c_str(), ownPrefix.size());
		bool bDuplicate = false;
		for (const S30ModWrap_t& other : mod.scriptWraps)
			bDuplicate |= other.target == wrap.target && (other.vmMask & wrap.vmMask);

		if (entry.children.empty() || !Mods_IsScriptIdentifier(wrap.target) || !Mods_IsScriptIdentifier(wrap.function)
			|| bProtected || !bOwnedFunction || !wrap.vmMask || bDuplicate || mod.scriptWraps.size() >= kMaxScriptWraps)
		{
			S30Log("[MOD-WRAP] Mod '%s' has an invalid script wrap '%s' -> '%s' (function must be '%s__*', VM SERVER/CLIENT/UI, target unprotected and wrapped once). Refusing the mod\n",
				mod.id.c_str(), wrap.target.c_str(), wrap.function.c_str(), mod.nameSpace.c_str());
			return false;
		}
		mod.scriptWraps.push_back(wrap);
	}
	return true;
}

static bool Mods_ParseHttpHosts(const KvNode_t& block, S30Mod_t& mod)
{
	const KvNode_t* const pHosts = Kv_Find(block, "HttpHosts");
	if (!pHosts)
		return true;
	for (const KvNode_t& entry : pHosts->children)
	{
		if (!Kv_Bool(entry))
			continue;
		if (mod.httpHosts.size() >= CAFE_HOSTS_MAX || !PluginVerify_HostOk(entry.key.c_str(), static_cast<uint32_t>(entry.key.size())))
		{
			S30Log("[MOD-LOAD] '%s' has an invalid HttpHosts block (at most %d lowercase hosts); refusing the mod\n",
				mod.id.c_str(), CAFE_HOSTS_MAX);
			return false;
		}
		mod.httpHosts.push_back(entry.key);
	}
	return true;
}

static const size_t kMaxConstants = 32;

static bool Mods_ParseConstants(const KvNode_t& block, S30Mod_t& mod)
{
	const KvNode_t* const pConsts = Kv_Find(block, "Constants");
	if (!pConsts)
		return true;
	for (const KvNode_t& entry : pConsts->children)
	{
		bool bDup = false;
		for (const S30ModConst_t& other : mod.constants)
			bDup |= !_stricmp(other.name.c_str(), entry.key.c_str());
		if (mod.constants.size() >= kMaxConstants || bDup
			|| !ModConsts_NameOk(entry.key.c_str(), entry.key.size())
			|| !ModConsts_TargetOk(entry.value.c_str(), entry.value.size()))
		{
			S30Log("[MOD-LOAD] '%s' has an invalid Constants entry '%s' (name [A-Z][A-Z0-9_]{2,63}, at most %zu constants, reserved names refused, target a mod id or plugin:<id>); refusing the mod\n",
				mod.id.c_str(), entry.key.c_str(), kMaxConstants);
			return false;
		}
		S30ModConst_t c;
		c.name = entry.key;
		c.target = entry.value;
		mod.constants.push_back(c);
	}
	return true;
}

// Every wrap function must be defined ("function <name>(") in one of the mod's own scripts.
static void Mods_FindWrapFunctions(const S30Mod_t& mod, const std::string& absDir, int nDepth, std::vector<char>& found, size_t& nFound)
{
	if (nDepth > kMaxScanDepth || nFound == mod.scriptWraps.size())
		return;
	WIN32_FIND_DATAA fd;
	const HANDLE hFind = FindFirstFileA((absDir + "\\*").c_str(), &fd);
	if (hFind == INVALID_HANDLE_VALUE)
		return;
	do
	{
		if (fd.cFileName[0] == '.' || (fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT))
			continue;
		const std::string child = absDir + "\\" + fd.cFileName;
		if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
		{
			Mods_FindWrapFunctions(mod, child, nDepth + 1, found, nFound);
			continue;
		}
		const size_t nName = strlen(fd.cFileName);
		const bool bScript = (nName > 4 && !_stricmp(fd.cFileName + nName - 4, ".nut")) || (nName > 5 && !_stricmp(fd.cFileName + nName - 5, ".gnut"));
		if (!bScript || fd.nFileSizeHigh || fd.nFileSizeLow > kMaxScriptBytes)
			continue;
		FILE* f = nullptr;
		if (fopen_s(&f, child.c_str(), "rb") != 0 || !f)
			continue;
		std::string text(fd.nFileSizeLow, '\0');
		const size_t nRead = text.empty() ? 0 : fread(&text[0], 1, text.size(), f);
		fclose(f);
		text.resize(nRead);
		for (size_t pos = text.find("function"); pos != std::string::npos && nFound < mod.scriptWraps.size(); pos = text.find("function", pos + 8))
		{
			size_t q = pos + 8;
			if (q >= text.size() || (text[q] != ' ' && text[q] != '\t'))
				continue;
			while (q < text.size() && (text[q] == ' ' || text[q] == '\t'))
				++q;
			const size_t nStart = q;
			while (q < text.size() && (isalnum(static_cast<unsigned char>(text[q])) || text[q] == '_'))
				++q;
			const std::string name = text.substr(nStart, q - nStart);
			while (q < text.size() && (text[q] == ' ' || text[q] == '\t'))
				++q;
			if (name.empty() || q >= text.size() || text[q] != '(')
				continue;
			for (size_t i = 0; i < mod.scriptWraps.size(); ++i)
			{
				if (!found[i] && mod.scriptWraps[i].function == name)
				{
					found[i] = 1;
					++nFound;
				}
			}
		}
	} while (FindNextFileA(hFind, &fd) && nFound < mod.scriptWraps.size());
	FindClose(hFind);
}

static bool Mods_VerifyScriptWraps(const S30Mod_t& mod)
{
	if (mod.scriptWraps.empty())
		return true;
	std::vector<char> found(mod.scriptWraps.size(), 0);
	size_t nFound = 0;
	Mods_FindWrapFunctions(mod, Mods_Abs(mod.basePath + "scripts/vscripts"), 0, found, nFound);
	for (size_t i = 0; i < mod.scriptWraps.size(); ++i)
	{
		if (found[i])
			continue;
		S30Log("[MOD-WRAP] Mod '%s' wraps '%s' with '%s', which none of its scripts defines. Refusing the mod\n",
			mod.id.c_str(), mod.scriptWraps[i].target.c_str(), mod.scriptWraps[i].function.c_str());
		return false;
	}
	return true;
}

//-----------------------------------------------------------------------------
// ConVars
//-----------------------------------------------------------------------------
static const int FCVAR_DEVELOPMENTONLY_S30 = 1 << 1;
static const int FCVAR_CLIENTDLL_S30 = 1 << 3;
static const int FCVAR_HIDDEN_S30 = 1 << 4;
static const int FCVAR_PROTECTED_S30 = 1 << 5;
static const int FCVAR_ARCHIVE_S30 = 1 << 7;
static const int FCVAR_REPLICATED_S30 = 1 << 13;
static const int FCVAR_CHEAT_S30 = 1 << 14;
static const int FCVAR_RELEASE_S30 = 1 << 19;
static const int FCVAR_ARCHIVE_PLAYERPROFILE_S30 = 1 << 24;
static const int FCVAR_SERVER_CAN_EXECUTE_S30 = 1 << 28;
static const int kModConVarFlagMask = FCVAR_ARCHIVE_S30 | FCVAR_ARCHIVE_PLAYERPROFILE_S30 | FCVAR_RELEASE_S30 | FCVAR_CHEAT_S30
	| FCVAR_HIDDEN_S30 | FCVAR_DEVELOPMENTONLY_S30 | FCVAR_CLIENTDLL_S30;

// The flag names the S21 mod format accepts; any other name skips the convar.
static const struct { const char* pszName; int nFlag; } s_modConVarFlags[] =
{
	{ "NONE", 0 }, { "UNREGISTERED", 0 }, { "DEVELOPMENTONLY", FCVAR_DEVELOPMENTONLY_S30 }, { "GAMEDLL", 0 },
	{ "CLIENTDLL", FCVAR_CLIENTDLL_S30 }, { "HIDDEN", FCVAR_HIDDEN_S30 }, { "PROTECTED", 0 }, { "SPONLY", 0 },
	{ "ARCHIVE", FCVAR_ARCHIVE_S30 }, { "NOTIFY", 0 }, { "USERINFO", 0 }, { "PRINTABLEONLY", 0 }, { "UNLOGGED", 0 },
	{ "NEVER_AS_STRING", 0 }, { "REPLICATED", 0 }, { "CHEAT", FCVAR_CHEAT_S30 }, { "SS", 0 }, { "DEMO", 0 },
	{ "DONTRECORD", 0 }, { "SS_ADDED", 0 }, { "RELEASE", FCVAR_RELEASE_S30 }, { "RELOAD_MATERIALS", 0 },
	{ "RELOAD_TEXTURES", 0 }, { "NOT_CONNECTED", 0 }, { "MATERIAL_SYSTEM_THREAD", 0 },
	{ "ARCHIVE_PLAYERPROFILE", FCVAR_ARCHIVE_PLAYERPROFILE_S30 }, { "ACCESSIBLE_FROM_THREADS", 0 }, { "STUDIO_SYSTEM", 0 },
	{ "SERVER_FRAME_THREAD", 0 }, { "SERVER_CAN_EXECUTE", 0 }, { "SERVER_CANNOT_QUERY", 0 },
	{ "CLIENTCMD_CAN_EXECUTE", 0 }, { "PLATFORM_SYSTEM", 0 },
};

static bool Mods_ParseFlagString(const std::string& text, int& nFlags)
{
	nFlags = 0;
	size_t nStart = 0;
	while (nStart <= text.size())
	{
		size_t nEnd = text.find('|', nStart);
		if (nEnd == std::string::npos)
			nEnd = text.size();
		std::string name = text.substr(nStart, nEnd - nStart);
		while (!name.empty() && isspace(static_cast<unsigned char>(name.back())))
			name.pop_back();
		while (!name.empty() && isspace(static_cast<unsigned char>(name.front())))
			name.erase(0, 1);
		bool bKnown = false;
		for (const auto& flag : s_modConVarFlags)
		{
			if (!_stricmp(flag.pszName, name.c_str()))
			{
				nFlags |= flag.nFlag;
				bKnown = true;
				break;
			}
		}
		if (!bKnown)
			return false;
		nStart = nEnd + 1;
	}
	return true;
}

static bool Mods_ParseFloat(const KvNode_t& values, const char* pszKey, float& out)
{
	const KvNode_t* const pNode = Kv_Find(values, pszKey);
	if (!pNode || !pNode->children.empty())
		return false;
	char* pEnd = nullptr;
	const double d = strtod(pNode->value.c_str(), &pEnd);
	if (pEnd == pNode->value.c_str() || !(d > -3.0e38 && d < 3.0e38))
		return false;
	out = static_cast<float>(d);
	return true;
}

static void Mods_ParseConVars(const KvNode_t& block, S30Mod_t& mod)
{
	const KvNode_t* const pConVars = Kv_Find(block, "ConVars");
	if (!pConVars)
		return;
	size_t nSettings = 0;
	for (const KvNode_t& entry : pConVars->children)
	{
		if (mod.conVars.size() >= kMaxConVars)
		{
			S30Log("[MOD-LOAD] '%s' declares more than %zu ConVars; rest ignored\n", mod.id.c_str(), kMaxConVars);
			break;
		}
		S30ModConVar_t cv;
		cv.name = entry.key;
		cv.help = Kv_String(entry, "helpText", "");
		cv.defaultValue = "0";
		if (const KvNode_t* const pValues = Kv_Find(entry, "Values"))
		{
			cv.defaultValue = Kv_String(*pValues, "default", "0");
			cv.hasMin = Mods_ParseFloat(*pValues, "min", cv.min);
			cv.hasMax = Mods_ParseFloat(*pValues, "max", cv.max);
		}
		if (cv.name.empty() || cv.name.size() > 63 || cv.defaultValue.size() > 512 || cv.help.size() > 1024
			|| cv.name.find_first_of("\"\r\n \t;") != std::string::npos || cv.defaultValue.find_first_of("\"\r\n") != std::string::npos)
		{
			S30Log("[MOD-LOAD] '%s' convar '%s' has a quote, separator, line break or oversized text; skipped\n", mod.id.c_str(), cv.name.c_str());
			continue;
		}
		if (!Mods_ParseFlagString(Kv_String(entry, "flags", "NONE"), cv.flags))
		{
			S30Log("[MOD-LOAD] '%s' convar '%s' has an unknown flag in \"%s\"; skipped\n", mod.id.c_str(), cv.name.c_str(), Kv_String(entry, "flags", ""));
			continue;
		}
		cv.flags &= kModConVarFlagMask;
		if ((cv.flags & (FCVAR_ARCHIVE_S30 | FCVAR_ARCHIVE_PLAYERPROFILE_S30)) == (FCVAR_ARCHIVE_S30 | FCVAR_ARCHIVE_PLAYERPROFILE_S30))
		{
			S30Log("[MOD-LOAD] '%s' convar '%s' sets both ARCHIVE and ARCHIVE_PLAYERPROFILE; skipped\n", mod.id.c_str(), cv.name.c_str());
			continue;
		}
		bool bDup = false;
		for (const S30ModConVar_t& other : mod.conVars)
			bDup |= !_stricmp(other.name.c_str(), cv.name.c_str());
		if (bDup)
			continue;

		ModSettingRaw_t raw;
		raw.flags = cv.flags;
		raw.helpText = cv.help;
		raw.defaultValue = cv.defaultValue;
		raw.hasMin = cv.hasMin;
		raw.hasMax = cv.hasMax;
		raw.min = cv.min;
		raw.max = cv.max;
		raw.label = cv.name;
		const KvNode_t* const pSetting = Kv_Find(entry, "Setting");
		bool bSettingInvalid = false;
		if (pSetting && pSetting->children.empty())
		{
			if (pSetting->value == "0")
			{
				mod.conVars.push_back(cv);
				continue;
			}
			bSettingInvalid = true;
			S30Log("[MOD-LOAD] '%s' convar '%s' setting dropped: Setting must be a block or 0\n",
				mod.id.c_str(), cv.name.c_str());
		}
		else if (pSetting)
		{
			raw.hasBlock = true;
			raw.label = Kv_String(*pSetting, "label", "");
			raw.category = Kv_String(*pSetting, "category", "");
			raw.type = Kv_String(*pSetting, "type", "");
			raw.step = Kv_String(*pSetting, "step", "");
			raw.options = Kv_String(*pSetting, "options", "");
			raw.order = Kv_String(*pSetting, "order", "");
		}
		if (!bSettingInvalid)
		{
			ModSetting_t setting;
			std::string reason;
			const ModSettingStatus_e status = ModSetting_Validate(raw, setting, reason);
			if (status == MOD_SETTING_OK)
			{
				if (nSettings >= MOD_SETTING_PER_MOD_MAX)
				{
					S30Log("[MOD-LOAD] '%s' convar '%s' setting dropped: more than %zu settings\n",
						mod.id.c_str(), cv.name.c_str(), MOD_SETTING_PER_MOD_MAX);
				}
				else
				{
					cv.hasSetting = true;
					cv.setting = setting;
					++nSettings;
				}
			}
			else if (status == MOD_SETTING_BAD)
			{
				S30Log("[MOD-LOAD] '%s' convar '%s' setting dropped: %s\n",
					mod.id.c_str(), cv.name.c_str(), reason.c_str());
			}
		}
		mod.conVars.push_back(cv);
	}
}

static uint64_t Mods_DevHashUpdate(uint64_t h, const void* data, size_t n)
{
	const uint8_t* p = static_cast<const uint8_t*>(data);
	for (size_t i = 0; i < n; ++i)
	{
		h ^= p[i];
		h *= 1099511628211ULL;
	}
	return h;
}

static uint64_t Mods_DevHashFile(uint64_t h, const std::string& abs)
{
	HANDLE f = CreateFileA(abs.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
		FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
	if (f == INVALID_HANDLE_VALUE)
		return Mods_DevHashUpdate(h, "(missing)", 9);
	LARGE_INTEGER size;
	if (!GetFileSizeEx(f, &size) || size.QuadPart < 0 || size.QuadPart > 4 * 1024 * 1024)
	{
		CloseHandle(f);
		return Mods_DevHashUpdate(h, "(unreadable)", 12);
	}
	std::string text(static_cast<size_t>(size.QuadPart), '\0');
	DWORD got = 0;
	const BOOL ok = text.empty() || ReadFile(f, &text[0], static_cast<DWORD>(text.size()), &got, nullptr);
	CloseHandle(f);
	if (!ok || static_cast<size_t>(got) != text.size())
		return Mods_DevHashUpdate(h, "(unreadable)", 12);
	return Mods_DevHashUpdate(h, text.data(), text.size());
}

static uint64_t Mods_DevHashDir(uint64_t h, const std::string& absDir, int nDepth, int& nFiles)
{
	if (nDepth > kMaxScanDepth || nFiles > kMaxOwnedFiles)
		return h;
	WIN32_FIND_DATAA fd;
	const HANDLE find = FindFirstFileA((absDir + "\\*").c_str(), &fd);
	if (find == INVALID_HANDLE_VALUE)
		return h;
	do
	{
		if (fd.cFileName[0] == '.' || (fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT))
			continue;
		if (++nFiles > kMaxOwnedFiles)
			break;
		h = Mods_DevHashUpdate(h, fd.cFileName, strlen(fd.cFileName));
		if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
		{
			h = Mods_DevHashDir(h, absDir + "\\" + fd.cFileName, nDepth + 1, nFiles);
			continue;
		}
		h = Mods_DevHashUpdate(h, &fd.nFileSizeLow, sizeof(fd.nFileSizeLow));
		h = Mods_DevHashUpdate(h, &fd.ftLastWriteTime, sizeof(fd.ftLastWriteTime));
	} while (FindNextFileA(find, &fd));
	FindClose(find);
	return h;
}

static std::string Mods_DevConfigSig(const std::string& basePath)
{
	uint64_t h = 1469598103934665603ULL;
	h = Mods_DevHashFile(h, Mods_Abs(basePath + "mod.vdf"));
	int nFiles = 0;
	h = Mods_DevHashDir(h, Mods_Abs(basePath + "settings"), 0, nFiles);
	h = Mods_DevHashDir(h, Mods_Abs(basePath + "plugins"), 0, nFiles);
	h = Mods_DevHashDir(h, Mods_Abs(basePath + "paks"), 0, nFiles);
	char sz[32];
	_snprintf_s(sz, sizeof(sz), _TRUNCATE, "%016llx", static_cast<unsigned long long>(h));
	return sz;
}

static S30Mod_t* Mods_Load(const std::string& basePath)
{
	S30Mod_t* const pMod = new S30Mod_t();
	S30Mod_t& mod = *pMod;
	mod.basePath = basePath;
	KvNode_t block;
	if (!Mods_LoadBlock(basePath + "mod.vdf", block))
	{
		S30Log("[MOD-LOAD] failed to parse '%smod.vdf'; skipping\n", basePath.c_str());
		delete pMod;
		return nullptr;
	}
	std::string description;
	if (!Mods_RequiredString(block, mod, "author", mod.author) || !Mods_RequiredString(block, mod, "name", mod.name)
		|| !Mods_RequiredString(block, mod, "id", mod.id) || !Mods_RequiredString(block, mod, "description", description)
		|| !Mods_RequiredString(block, mod, "version", mod.version))
	{
		delete pMod;
		return nullptr;
	}
	if (!Mods_IdHasValidShape(mod.id.c_str()))
	{
		S30Log("[MOD-LOAD] '%smod.vdf' has ID '%s'; IDs are %zu-%zu letters, digits, '.' or '_', starting with a letter; skipping\n",
			basePath.c_str(), mod.id.c_str(), kMinIdLength, kMaxIdLength);
		delete pMod;
		return nullptr;
	}
	mod.nameSpace = Mods_Lower(Mods_NormalizedId(mod));
	if (mod.nameSpace.find(kSeparator) != std::string::npos)
	{
		S30Log("[MOD-LOAD] '%s' reads as '%s' in file names and would be ambiguous; skipping\n", mod.id.c_str(), kSeparator);
		delete pMod;
		return nullptr;
	}
	const char* const pszRealm = Kv_String(block, "realm", "both");
	mod.realm = Mods_Lower(pszRealm);
	mod.hasScripts = Mods_IsFile(basePath + "scripts/vscripts/scripts.rson");
	Mods_ParseIdList(block, "Dependencies", mod, mod.dependencies);
	Mods_ParseIdList(block, "LoadAfter", mod, mod.loadAfter);

	if (!Mods_ParseRequiredFeatures(block, mod) || !Mods_ParseScriptWraps(block, mod) || !Mods_ParseHttpHosts(block, mod)
		|| !Mods_ParseConstants(block, mod))
	{
		delete pMod;
		return nullptr;
	}
	if (!Mods_ParseNames(block, mod) || !Mods_ParseOverrides(block, mod) || !Mods_ParseItemFlavors(block, mod, pszRealm)
		|| !Mods_ParseRigExtend(block, mod) || !S30WeaponKv_ParseModPatches(mod))
	{
		delete pMod;
		return nullptr;
	}
	std::string relRoot = basePath;
	while (!relRoot.empty() && (relRoot.back() == '/' || relRoot.back() == '\\'))
		relRoot.pop_back();
	int nFiles = 0;
	if (!Mods_VerifyOwnedTree(mod, Mods_Abs(relRoot), "", 0, nFiles))
	{
		delete pMod;
		return nullptr;
	}
	if (!Mods_VerifyScriptWraps(mod))
	{
		delete pMod;
		return nullptr;
	}
	Mods_ParseLocalizationFiles(block, mod);
	Mods_ParseConVars(block, mod);
	// A server-realm mod is the dedi's alone: the client never enables it.
	mod.enabled = _stricmp(pszRealm, "server") != 0;
	mod.realmBoth = _stricmp(pszRealm, "both") == 0;
	if (S30Mods_DevMode())
		mod.devConfigSig = Mods_DevConfigSig(mod.basePath);
	return pMod;
}

void S30Mods_DevReload(void)
{
	if (!S30Mods_DevMode())
		return;
	// The UI VM starts on a worker thread, the CLIENT VM on the main one.
	static std::mutex s_reloadMutex;
	const std::lock_guard<std::mutex> lock(s_reloadMutex);
	std::vector<std::string> manifests;
	Mods_FindManifests(manifests);
	std::vector<std::string> diskBases;
	for (const std::string& m : manifests)
		diskBases.push_back(Mods_Lower(m));
	bool bSetChanged = diskBases.size() != s_mods.size();
	for (size_t i = 0; i < diskBases.size() && !bSetChanged; ++i)
	{
		bool bFound = false;
		for (const S30Mod_t* pMod : s_mods)
			bFound |= Mods_Lower(pMod->basePath) == diskBases[i];
		if (!bFound)
			bSetChanged = true;
	}
	for (size_t i = 0; i < s_mods.size() && !bSetChanged; ++i)
	{
		const std::string base = Mods_Lower(s_mods[i]->basePath);
		bool bFound = false;
		for (const std::string& disk : diskBases)
			bFound |= disk == base;
		if (!bFound)
			bSetChanged = true;
	}
	if (bSetChanged)
		S30Log("[MODDEV] mod list changed; adding or removing a mod needs a restart\n");
	for (S30Mod_t* pMod : s_mods)
	{
		const std::string now = Mods_DevConfigSig(pMod->basePath);
		if (now == pMod->devConfigSig)
			continue;
		pMod->devConfigSig = now;
		S30Log("[MODDEV] '%s' changed its mod.vdf, settings, plugins or paks; restart the client to apply that\n",
			pMod->id.c_str());
	}
}

void S30Mods_DevReloadWeaponPatches(void)
{
	if (!S30Mods_DevMode())
		return;
	for (S30Mod_t* pMod : s_mods)
	{
		S30Mod_t fresh;
		fresh.id = pMod->id;
		fresh.nameSpace = pMod->nameSpace;
		fresh.basePath = pMod->basePath;
		if (S30WeaponKv_ParseModPatches(fresh))
			pMod->weaponPatches.swap(fresh.weaponPatches);
		else
			S30Log("[MODDEV] '%s': the weapon patches already loaded stay in use\n", pMod->id.c_str());
	}
}

//-----------------------------------------------------------------------------
// mods.vdf and load order
//-----------------------------------------------------------------------------
static void Mods_FindManifests(std::vector<std::string>& out)
{
	WIN32_FIND_DATAA fd;
	const HANDLE hFind = FindFirstFileA(Mods_Abs("mods/*").c_str(), &fd);
	if (hFind == INVALID_HANDLE_VALUE)
		return;
	do
	{
		if (fd.cFileName[0] == '.' || (fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) || !(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY))
			continue;
		const std::string base = std::string("mods/") + fd.cFileName + "/";
		if (Mods_IsFile(base + "mod.vdf"))
			out.push_back(base);
	} while (FindNextFileA(hFind, &fd) && out.size() < static_cast<size_t>(kMaxMods));
	FindClose(hFind);
}

static int Mods_IndexOf(const std::string& id)
{
	for (size_t i = 0; i < s_mods.size(); ++i)
		if (Mods_IdMatches(*s_mods[i], id))
			return static_cast<int>(i);
	return -1;
}

static void Mods_WriteStatusList(void)
{
	KvNode_t root, list;
	list.key = "ModList";
	for (const S30Mod_t* pMod : s_mods)
	{
		KvNode_t entry;
		entry.key = pMod->id;
		entry.value = pMod->userEnabled ? "1" : "0";
		list.children.push_back(entry);
	}
	root.children.push_back(list);
	std::string text;
	Kv_Write(root, text);
	FILE* f = nullptr;
	if (fopen_s(&f, Mods_Abs("mods/mods.vdf").c_str(), "wb") != 0 || !f)
	{
		S30Log("[MOD-LOAD] failed to write mods/mods.vdf\n");
		return;
	}
	fwrite(text.data(), 1, text.size(), f);
	fclose(f);
}

static int Mods_OverrideSectionIndex(const char* pszSection)
{
	if (!pszSection)
		return -1;
	if (!_stricmp(pszSection, "models"))
		return 0;
	if (!_stricmp(pszSection, "sounds"))
		return 1;
	if (!_stricmp(pszSection, "settings"))
		return 2;
	return -1;
}

static const char* Mods_OverrideSectionName(int nSection)
{
	if (nSection == 0)
		return "models";
	if (nSection == 1)
		return "sounds";
	return "settings";
}

static std::string Mods_OverrideLookupKey(const char* pszSection, const std::string& key)
{
	std::string out = pszSection;
	out += '\x1f';
	out += Mods_Lower(key);
	return out;
}

static std::string Mods_OverrideRefusalKey(const ModOverrideEntry_t& e)
{
	return Mods_OverrideLookupKey(e.section.c_str(), e.key) + '\x1f' + e.modId;
}

static void Mods_LogOverrideConflictOnce(const char* pszSection, const char* pszKey,
	const char* pszModA, const char* pszModB)
{
	std::string conflictKey = pszSection;
	conflictKey += ' ';
	conflictKey += Mods_Lower(pszKey);
	conflictKey += ' ';
	conflictKey += pszModA;
	conflictKey += ' ';
	conflictKey += pszModB;
	{
		std::lock_guard<std::mutex> lk(s_overrideConflictMutex);
		if (s_overrideConflictLogged.find(conflictKey) != s_overrideConflictLogged.end()
			|| s_overrideConflictLogged.size() >= 4096)
			return;
		s_overrideConflictLogged.insert(conflictKey);
	}
	S30Log("[MOD-OVERRIDE] conflict %s %s %s %s\n", pszSection, pszKey, pszModA, pszModB);
}

static bool Mods_PlatformSettingsHas(const std::string& key)
{
	const char kPrefix[] = "settings/";
	const size_t nPrefix = sizeof(kPrefix) - 1;
	if (key.size() <= nPrefix + 5 || key.compare(0, nPrefix, kPrefix) != 0)
		return false;
	std::string rel = key.substr(nPrefix);
	if (rel.size() > 5 && rel.compare(rel.size() - 5, 5, ".rpak") == 0)
		rel.resize(rel.size() - 5);
	return Mods_IsFile("platform/settings/" + rel + ".json");
}

static void Mods_BuildOverrideTable(void)
{
	std::shared_ptr<S30OverrideTable_t> table = std::make_shared<S30OverrideTable_t>();

	for (const S30Mod_t* pMod : s_resolved)
	{
		if (!pMod)
			continue;
		for (int nSection = 0; nSection < 3; ++nSection)
		{
			const std::vector<S30ModOverride_t>& list =
				nSection == 0 ? pMod->modelOverrides : (nSection == 1 ? pMod->soundOverrides : pMod->settingOverrides);
			for (const S30ModOverride_t& ov : list)
			{
				ModOverrideEntry_t e;
				e.section = Mods_OverrideSectionName(nSection);
				e.key = ov.stock;
				e.value = ov.mod;
				e.modId = pMod->id;
				e.basePath = pMod->basePath;
				const char* pszWhy = "";

				if (!pMod->enabled)
				{
					e.state = MOD_OVERRIDE_REFUSED;
					e.reason = "mod disabled";
				}
				else if (nSection == 0)
				{
					if (!ModOverrides_ValidateModelEntry(e.key.c_str(), e.value.c_str(), pMod->nameSpace.c_str(), pszWhy))
					{
						e.state = MOD_OVERRIDE_REFUSED;
						e.reason = pszWhy;
					}
					else if (!s_bModelOverrideSupported)
					{
						e.state = MOD_OVERRIDE_REFUSED;
						e.reason = "not supported on this build";
					}
				}
				else if (nSection == 1)
				{
					if (!ModOverrides_ValidateSoundEntry(e.key.c_str(), e.value.c_str(), pMod->nameSpace.c_str(), pszWhy))
					{
						e.state = MOD_OVERRIDE_REFUSED;
						e.reason = pszWhy;
					}
					else if (!s_bSoundOverrideSupported)
					{
						e.state = MOD_OVERRIDE_REFUSED;
						e.reason = "not supported on this build";
					}
				}
				else
				{
					std::string sourceRel;
					if (!pMod->realmBoth)
					{
						e.state = MOD_OVERRIDE_REFUSED;
						e.reason = "realm is not both";
					}
					else if (!ModOverrides_ValidateSettingsEntry(e.key.c_str(), e.value.c_str(),
						pMod->nameSpace.c_str(), pszWhy))
					{
						e.state = MOD_OVERRIDE_REFUSED;
						e.reason = pszWhy;
					}
					else if (Mods_PlatformSettingsHas(e.key))
					{
						e.state = MOD_OVERRIDE_REFUSED;
						e.reason = "platform/settings wins";
					}
					else if (!ModOverrides_SettingsSourceRel(e.value.c_str(), sourceRel)
						|| !Mods_IsFile(pMod->basePath + sourceRel))
					{
						e.state = MOD_OVERRIDE_REFUSED;
						e.reason = "missing source file";
					}
				}
				if (e.state == MOD_OVERRIDE_ACTIVE)
				{
					AcquireSRWLockShared(&s_overrideTableLock);
					const auto refused = s_overrideRefusals.find(Mods_OverrideRefusalKey(e));
					if (refused != s_overrideRefusals.end())
					{
						e.state = MOD_OVERRIDE_REFUSED;
						e.reason = refused->second;
					}
					ReleaseSRWLockShared(&s_overrideTableLock);
				}
				table->entries.push_back(std::move(e));
			}
		}
	}

	for (int nSection = 0; nSection < 2; ++nSection)
	{
		std::unordered_set<std::string> stocks;
		std::unordered_set<uint64_t> stockHashes;
		for (const ModOverrideEntry_t& e : table->entries)
		{
			if (Mods_OverrideSectionIndex(e.section.c_str()) != nSection)
				continue;
			if (nSection == 0)
				stocks.insert(Mods_Lower(e.key));
			else
				stockHashes.insert(ModOverrides_SoundEventHash(e.key.c_str()));
		}
		for (ModOverrideEntry_t& e : table->entries)
		{
			if (e.state != MOD_OVERRIDE_ACTIVE || Mods_OverrideSectionIndex(e.section.c_str()) != nSection)
				continue;
			if (nSection == 0)
			{
				const std::string value = Mods_Lower(e.value);
				if (value != Mods_Lower(e.key) && stocks.count(value))
				{
					e.state = MOD_OVERRIDE_REFUSED;
					e.reason = "chain";
				}
			}
			else
			{
				const uint64_t valueHash = ModOverrides_SoundEventHash(e.value.c_str());
				if (valueHash != ModOverrides_SoundEventHash(e.key.c_str()) && stockHashes.count(valueHash))
				{
					e.state = MOD_OVERRIDE_REFUSED;
					e.reason = "chain";
				}
			}
		}
	}

	std::unordered_map<std::string, std::vector<size_t>> groups;
	for (size_t i = 0; i < table->entries.size(); ++i)
	{
		const ModOverrideEntry_t& e = table->entries[i];
		if (e.state != MOD_OVERRIDE_ACTIVE)
			continue;
		groups[Mods_OverrideLookupKey(e.section.c_str(), e.key)].push_back(i);
	}
	for (const auto& kv : groups)
	{
		if (kv.second.size() < 2)
			continue;
		for (const size_t idx : kv.second)
		{
			ModOverrideEntry_t& e = table->entries[idx];
			e.state = MOD_OVERRIDE_CONFLICT;
			e.reason = "conflict";
		}
		const ModOverrideEntry_t& a = table->entries[kv.second[0]];
		const ModOverrideEntry_t& b = table->entries[kv.second[1]];
		Mods_LogOverrideConflictOnce(a.section.c_str(), a.key.c_str(), a.modId.c_str(), b.modId.c_str());
	}
	for (size_t i = 0; i < table->entries.size(); ++i)
	{
		const ModOverrideEntry_t& e = table->entries[i];
		if (e.state == MOD_OVERRIDE_ACTIVE)
			table->active[Mods_OverrideLookupKey(e.section.c_str(), e.key)] = i;
	}

	AcquireSRWLockExclusive(&s_overrideTableLock);
	s_pOverrideTable = table;
	ReleaseSRWLockExclusive(&s_overrideTableLock);
	InterlockedIncrement(&s_nOverrideVersion);
}

static void Mods_Resolve(void)
{
	std::vector<std::pair<std::string, bool>> status;
	KvNode_t list;
	if (Mods_IsFile("mods/mods.vdf") && Mods_LoadBlock("mods/mods.vdf", list))
		for (const KvNode_t& entry : list.children)
			if (!entry.key.empty() && status.size() < static_cast<size_t>(kMaxMods))
				status.emplace_back(entry.key, Kv_Bool(entry));

	for (S30Mod_t* pMod : s_mods)
	{
		pMod->loadOrder = INT_MAX;
		for (size_t j = 0; j < status.size(); ++j)
		{
			if (Mods_IdMatches(*pMod, status[j].first))
			{
				pMod->loadOrder = static_cast<int>(j);
				break;
			}
		}
	}
	std::stable_sort(s_mods.begin(), s_mods.end(), [](const S30Mod_t* a, const S30Mod_t* b)
	{
		if (a->loadOrder != b->loadOrder)
			return a->loadOrder < b->loadOrder;
		return _stricmp(a->id.c_str(), b->id.c_str()) < 0;
	});

	bool bDirty = s_mods.size() != status.size();
	for (size_t i = 0; i < s_mods.size(); ++i)
	{
		S30Mod_t& mod = *s_mods[i];
		const bool bRealmAllows = mod.enabled;
		auto it = std::find_if(status.begin(), status.end(), [&](const std::pair<std::string, bool>& e) { return Mods_IdMatches(mod, e.first); });
		mod.userEnabled = it == status.end() ? true : it->second;
		mod.enabled = mod.userEnabled && bRealmAllows;
		if (!bRealmAllows)
			S30Log("[MOD-ORDER] '%s' disabled: realm 'server' does not apply\n", mod.id.c_str());
		if (!bDirty && !Mods_IdMatches(mod, status[i].first))
			bDirty = true;
	}
	if (bDirty)
		Mods_WriteStatusList();

	for (size_t nPass = 0; nPass < s_mods.size(); ++nPass)
	{
		bool bChanged = false;
		for (S30Mod_t* pMod : s_mods)
		{
			if (!pMod->enabled)
				continue;
			for (const std::string& dep : pMod->dependencies)
			{
				const int nDep = Mods_IndexOf(dep);
				if (nDep >= 0 && s_mods[nDep]->enabled)
					continue;
				S30Log("[MOD-ORDER] '%s' disabled: missing dependency '%s'\n", pMod->id.c_str(), dep.c_str());
				pMod->enabled = false;
				bChanged = true;
				break;
			}
		}
		if (!bChanged)
			break;
	}

	// Enabled mods ordered so each follows its Dependencies and LoadAfter; a cycle keeps file order.
	std::vector<int> enabled;
	for (size_t i = 0; i < s_mods.size(); ++i)
		if (s_mods[i]->enabled)
			enabled.push_back(static_cast<int>(i));
	auto countMatches = [](const std::vector<std::string>& ids, const S30Mod_t& placed)
	{
		int n = 0;
		for (const std::string& id : ids)
			n += Mods_IdMatches(placed, id) ? 1 : 0;
		return n;
	};
	std::vector<int> inDegree(enabled.size(), 0);
	for (size_t e = 0; e < enabled.size(); ++e)
	{
		for (const std::vector<std::string>* pIds : { &s_mods[enabled[e]]->dependencies, &s_mods[enabled[e]]->loadAfter })
		{
			for (const std::string& id : *pIds)
			{
				const int nDep = Mods_IndexOf(id);
				if (nDep >= 0 && s_mods[nDep]->enabled)
					++inDegree[e];
			}
		}
	}
	std::vector<char> placed(enabled.size(), 0);
	std::vector<int> sorted;
	for (size_t nPass = 0; nPass < enabled.size(); ++nPass)
	{
		int nFound = -1;
		for (size_t e = 0; e < enabled.size() && nFound < 0; ++e)
			if (!placed[e] && inDegree[e] == 0)
				nFound = static_cast<int>(e);
		if (nFound < 0)
			break;
		placed[nFound] = 1;
		sorted.push_back(enabled[nFound]);
		const S30Mod_t& placedMod = *s_mods[enabled[nFound]];
		for (size_t e = 0; e < enabled.size(); ++e)
			if (!placed[e])
				inDegree[e] -= countMatches(s_mods[enabled[e]]->dependencies, placedMod) + countMatches(s_mods[enabled[e]]->loadAfter, placedMod);
	}
	if (sorted.size() != enabled.size())
	{
		S30Log("[MOD-ORDER] dependency cycle among the enabled mods; keeping file order\n");
		sorted = enabled;
	}
	s_resolved.clear();
	for (int i : sorted)
		s_resolved.push_back(s_mods[i]);
	for (const S30Mod_t* pMod : s_mods)
		if (!pMod->enabled)
			s_resolved.push_back(pMod);
	for (size_t i = 0; i < s_resolved.size(); ++i)
		const_cast<S30Mod_t*>(s_resolved[i])->loadOrder = static_cast<int>(i);
	Mods_BuildOverrideTable();
}

//-----------------------------------------------------------------------------
// sdk_mods: the dedi's mod policy reads it as "<ids>#<FNV-1a 64 of ids>"
//-----------------------------------------------------------------------------
static void Mods_BuildAttestation(void)
{
	std::vector<std::string> ids;
	for (const S30Mod_t* pMod : s_resolved)
		if (pMod->enabled)
			ids.push_back(Mods_NormalizedId(*pMod));
	char etok[64][48];
	const int nEng = EngineMods_CopyAttestTokens(etok, 64);
	for (int i = 0; i < nEng; ++i)
		ids.push_back(etok[i]);
	std::stable_sort(ids.begin(), ids.end(), [](const std::string& a, const std::string& b)
	{
		const int n = _stricmp(a.c_str(), b.c_str());
		return n ? n < 0 : strcmp(a.c_str(), b.c_str()) < 0;
	});
	std::string join;
	for (size_t i = 0; i < ids.size(); ++i)
		join += (i ? "," : "") + ids[i];

	std::string payload;
	if (join.empty())
		payload = "-";
	else if (join.size() <= kAttestationPayloadMax)
		payload = join;
	else
	{
		size_t nCut = 0;
		for (size_t i = 0; i < join.size() && i <= kAttestationPayloadMax; ++i)
			if (join[i] == ',')
				nCut = i;
		payload = join.substr(0, nCut) + ",+";
	}
	uint64_t nHash = 0xCBF29CE484222325ULL;
	for (const char c : payload)
	{
		nHash ^= static_cast<unsigned char>(c);
		nHash *= 0x100000001B3ULL;
	}
	_snprintf_s(s_szAttestation, sizeof(s_szAttestation), _TRUNCATE, "%s#%016llx", payload.c_str(), static_cast<unsigned long long>(nHash));
}

//-----------------------------------------------------------------------------
// Session mask: two-sided mods the joined server does not run are off for that
// connection. Every reader tests `enabled` when it serves a file, a script list
// or a registration, so what the level loads from here on leaves them out.
//-----------------------------------------------------------------------------
static std::vector<S30Mod_t*> s_sessionOff;
static volatile LONG s_nSessionEpoch = 0;
static SRWLOCK s_sessionLock = SRWLOCK_INIT;

// Replaces the masked set; false when it is the set already masked.
static bool Mods_SetMaskLocked(std::vector<S30Mod_t*>& want)
{
	if (want == s_sessionOff)
		return false;
	for (S30Mod_t* pMod : s_sessionOff)
		pMod->enabled = true;
	for (S30Mod_t* pMod : want)
		pMod->enabled = false;
	s_sessionOff.swap(want);
	InterlockedIncrement(&s_nSessionEpoch);
	Mods_BuildAttestation();
	Mods_BuildOverrideTable();
	return true;
}

unsigned S30Mods_SessionEpoch(void)
{
	return static_cast<unsigned>(InterlockedCompareExchange(&s_nSessionEpoch, 0, 0));
}

bool S30Mods_ClearSessionOff(void)
{
	std::vector<S30Mod_t*> none;
	AcquireSRWLockExclusive(&s_sessionLock);
	const bool bChanged = Mods_SetMaskLocked(none);
	ReleaseSRWLockExclusive(&s_sessionLock);
	return bChanged;
}

bool S30Mods_SetSessionKeep(const std::vector<std::string>& keep, std::vector<std::string>& off)
{
	AcquireSRWLockExclusive(&s_sessionLock);
	// In list order every time, so two masks of the same mods compare equal.
	std::vector<S30Mod_t*> want;
	for (S30Mod_t* pMod : s_mods)
	{
		const bool bMasked = std::find(s_sessionOff.begin(), s_sessionOff.end(), pMod) != s_sessionOff.end();
		if ((!pMod->enabled && !bMasked) || !pMod->realmBoth)
			continue;
		bool bKeep = false;
		for (const std::string& id : keep)
			bKeep |= Mods_IdMatches(*pMod, id);
		if (bKeep)
			continue;
		want.push_back(pMod);
		off.push_back(pMod->id);
	}
	const bool bChanged = Mods_SetMaskLocked(want);
	ReleaseSRWLockExclusive(&s_sessionLock);
	return bChanged;
}

bool S30Mods_DevMode(void)
{
	static const bool s_bDevMode = CommandLine() && CommandLine()->CheckParm("-moddev") != nullptr;
	return s_bDevMode;
}

const S30Mod_t* S30Mods_FindMod(const char* pszId)
{
	if (!pszId || !pszId[0])
		return nullptr;
	for (const S30Mod_t* pMod : s_resolved)
	{
		if (pMod && _stricmp(pMod->id.c_str(), pszId) == 0)
			return pMod;
	}
	return nullptr;
}

bool S30Mods_ModIdForPath(const char* pszPath, char* pszOutId, size_t nOutSize)
{
	if (pszOutId && nOutSize)
		pszOutId[0] = '\0';
	if (!pszPath || !pszPath[0] || !pszOutId || !nOutSize)
		return false;
	const size_t nLen = strlen(pszPath);
	if (nLen >= MAX_PATH)
		return false;
	std::string rel(pszPath, nLen);
	std::replace(rel.begin(), rel.end(), '\\', '/');

	bool bFound = false;
	AcquireSRWLockShared(&s_sessionLock);
	for (const S30Mod_t* pMod : s_resolved)
	{
		if (!pMod || !pMod->enabled || pMod->nameSpace.empty())
			continue;
		const std::string& ns = pMod->nameSpace;
		size_t nPos = 0;
		while ((nPos = rel.find(ns, nPos)) != std::string::npos)
		{
			const bool bStart = nPos == 0 || rel[nPos - 1] == '/';
			const size_t nAfter = nPos + ns.size();
			if (bStart && nAfter < rel.size() && rel[nAfter] == '/')
			{
				_snprintf_s(pszOutId, nOutSize, _TRUNCATE, "%s", pMod->id.c_str());
				bFound = true;
				break;
			}
			++nPos;
		}
		if (bFound)
			break;
	}
	ReleaseSRWLockShared(&s_sessionLock);
	return bFound;
}

//-----------------------------------------------------------------------------
// _sh_init runs each enabled mod's <Client|UI>CodeCallback_<id>_<entry>():
// ModInit as remote functions start registering, ModPostInit after the stock inits.
//-----------------------------------------------------------------------------
static int64_t Mods_RunEntryPoints(HSQUIRRELVM_S30 v, const char* const pszEntry, bool (&bRunningPerVM)[2], bool bStartPlugins)
{
	bool bUI = false;
	void* const pVM = S30ScriptRemote_VMForHandle(v, &bUI);
	if (!pVM)
	{
		S30Log("[MOD-CB] no S30 script VM for this call; mod %s entry points skipped\n", pszEntry);
		return S30Sq_ReturnVoid(v);
	}
	bool& bRunning = bRunningPerVM[bUI ? 1 : 0];
	if (bRunning)
	{
		S30Log("[MOD-CB] %s callbacks re-entered; ignored\n", pszEntry);
		return S30Sq_ReturnVoid(v);
	}
	bRunning = true;
	if (bStartPlugins && !bUI)
		S30Plugins_OnClientVmStart();
	for (const S30Mod_t* pMod : s_resolved)
	{
		if (!pMod->enabled)
			continue;
		if (!pMod->hasScripts)
			continue;
		const std::string name = std::string(bUI ? "UICodeCallback_" : "ClientCodeCallback_") + Mods_NormalizedId(*pMod) + "_" + pszEntry;
		const long nPrintlBefore = S30ScriptPrint_PrintlCalls();
		const int nResult = S30ScriptRemote_CallVoid(pVM, name.c_str());
		if (nResult == -10)
			continue;
		if (nResult < 0)
			S30Log("[MOD-CB] '%s' entry point %s() raised an error (%d)\n", pMod->id.c_str(), name.c_str(), nResult);
		else
			S30Log("[MOD-CB] '%s' %s() ran (status %d, printl calls +%ld)\n", pMod->id.c_str(), name.c_str(), nResult,
				S30ScriptPrint_PrintlCalls() - nPrintlBefore);
	}
	bRunning = false;
	return S30Sq_ReturnVoid(v);
}

static int64_t Script_ModSystem_RunCallbacks(HSQUIRRELVM_S30 v)
{
	static bool s_bRunning[2] = {};
	return Mods_RunEntryPoints(v, "ModInit", s_bRunning, true);
}

static int64_t Script_ModSystem_RunPostInitCallbacks(HSQUIRRELVM_S30 v)
{
	static bool s_bRunning[2] = {};
	return Mods_RunEntryPoints(v, "ModPostInit", s_bRunning, false);
}

static void Cmd_ModList(int, const char* const*)
{
	if (s_resolved.empty())
	{
		S30Log("[MODS] no mods\n");
		return;
	}
	for (const S30Mod_t* pMod : s_resolved)
		S30Log("[MODS] %-8s %s (%s) v%s by %s%s\n", pMod->enabled ? "enabled" : "disabled", pMod->name.c_str(),
			pMod->id.c_str(), pMod->version.c_str(), pMod->author.c_str(), pMod->hasScripts ? ", scripts" : "");
	S30Log("[MODS] sdk_mods %s\n", s_szAttestation);
}

bool S30Mods_ResolveOverrideEx(const char* pszSection, const char* pszKey, ModOverrideValue_t& out)
{
	out.value.clear();
	out.modId.clear();
	out.basePath.clear();
	if (!pszSection || !pszKey || !pszKey[0])
		return false;
	const int nSection = Mods_OverrideSectionIndex(pszSection);
	if (nSection < 0)
		return false;

	AcquireSRWLockShared(&s_overrideTableLock);
	std::shared_ptr<const S30OverrideTable_t> pTable = s_pOverrideTable;
	ReleaseSRWLockShared(&s_overrideTableLock);
	if (!pTable)
		return false;
	const auto it = pTable->active.find(Mods_OverrideLookupKey(Mods_OverrideSectionName(nSection), pszKey));
	if (it == pTable->active.end())
		return false;
	const ModOverrideEntry_t& e = pTable->entries[it->second];
	out.value = e.value;
	out.modId = e.modId;
	out.basePath = e.basePath;
	return true;
}

bool S30Mods_ResolveOverride(const char* pszSection, const char* pszKey, char* pszOut, size_t nOutSize)
{
	if (!pszOut || !nOutSize)
		return false;
	pszOut[0] = '\0';
	ModOverrideValue_t value;
	if (!S30Mods_ResolveOverrideEx(pszSection, pszKey, value))
		return false;
	strncpy_s(pszOut, nOutSize, value.value.c_str(), _TRUNCATE);
	return true;
}

void S30Mods_CollectOverrides(const char* pszSection, std::vector<ModOverrideEntry_t>& out, bool bActiveOnly)
{
	out.clear();
	const int nSection = Mods_OverrideSectionIndex(pszSection);
	if (nSection < 0)
		return;
	AcquireSRWLockShared(&s_overrideTableLock);
	std::shared_ptr<const S30OverrideTable_t> pTable = s_pOverrideTable;
	ReleaseSRWLockShared(&s_overrideTableLock);
	if (!pTable)
		return;
	for (const ModOverrideEntry_t& e : pTable->entries)
	{
		if (Mods_OverrideSectionIndex(e.section.c_str()) != nSection)
			continue;
		if (bActiveOnly && e.state != MOD_OVERRIDE_ACTIVE)
			continue;
		out.push_back(e);
	}
}

// Copies the table, changes one active entry and publishes the copy.
static void Mods_UpdateOverride(const char* pszSection, const char* pszKey, const char* pszText, bool bRefuse)
{
	const int nSection = Mods_OverrideSectionIndex(pszSection);
	if (nSection < 0 || !pszKey || !pszKey[0])
		return;
	const std::string lookup = Mods_OverrideLookupKey(Mods_OverrideSectionName(nSection), pszKey);

	AcquireSRWLockExclusive(&s_overrideTableLock);
	if (s_pOverrideTable && s_pOverrideTable->active.count(lookup))
	{
		std::shared_ptr<S30OverrideTable_t> next = std::make_shared<S30OverrideTable_t>(*s_pOverrideTable);
		ModOverrideEntry_t& e = next->entries[next->active[lookup]];
		if (bRefuse)
		{
			e.state = MOD_OVERRIDE_REFUSED;
			e.reason = pszText ? pszText : "";
			s_overrideRefusals[Mods_OverrideRefusalKey(e)] = e.reason;
			next->active.erase(lookup);
		}
		else
			e.note = pszText ? pszText : "";
		s_pOverrideTable = next;
		if (bRefuse)
			InterlockedIncrement(&s_nOverrideVersion);
	}
	ReleaseSRWLockExclusive(&s_overrideTableLock);
}

void S30Mods_MarkOverrideRefused(const char* pszSection, const char* pszKey, const char* pszReason)
{
	Mods_UpdateOverride(pszSection, pszKey, pszReason, true);
}

void S30Mods_NoteOverride(const char* pszSection, const char* pszKey, const char* pszNote)
{
	Mods_UpdateOverride(pszSection, pszKey, pszNote, false);
}

unsigned S30Mods_OverrideTableVersion(void)
{
	return static_cast<unsigned>(InterlockedCompareExchange(&s_nOverrideVersion, 0, 0));
}

static void Cmd_DumpOverrides(int, const char* const*)
{
	S30Log("*** mod overrides ***\n");
	AcquireSRWLockShared(&s_overrideTableLock);
	std::shared_ptr<const S30OverrideTable_t> pTable = s_pOverrideTable;
	ReleaseSRWLockShared(&s_overrideTableLock);
	int nConflicts = 0;
	if (pTable)
	{
		for (const ModOverrideEntry_t& e : pTable->entries)
		{
			char szState[320];
			if (e.state == MOD_OVERRIDE_ACTIVE && !e.note.empty())
				_snprintf_s(szState, sizeof(szState), _TRUNCATE, "stock in use: %s", e.note.c_str());
			else if (e.state == MOD_OVERRIDE_ACTIVE)
				_snprintf_s(szState, sizeof(szState), _TRUNCATE, "active");
			else if (e.state == MOD_OVERRIDE_CONFLICT)
			{
				_snprintf_s(szState, sizeof(szState), _TRUNCATE, "conflict");
				++nConflicts;
			}
			else
				_snprintf_s(szState, sizeof(szState), _TRUNCATE, "refused: %s", e.reason.c_str());
			S30Log("[MOD-OVERRIDE] %s: %s %s -> %s [%s]\n", e.modId.c_str(), e.section.c_str(),
				e.key.c_str(), e.value.c_str(), szState);
		}
	}
	for (const S30Mod_t* pMod : s_mods)
	{
		if (!pMod)
			continue;
		for (const ModOverridesWeaponPatch_t& patch : pMod->weaponPatches)
		{
			char szValue[64];
			ModOverrides_FormatNumber(patch.value, szValue, sizeof(szValue));
			S30Log("[MOD-WEAPON] %s: %s %s %s %s\n", pMod->id.c_str(), patch.weapon.c_str(),
				patch.field.c_str(), patch.op.c_str(), szValue);
		}
	}
	S30Log("*** %d conflict(s) ***\n", nConflicts);
}

//-----------------------------------------------------------------------------
// Content the S21 client loads from disk that the S30 client does not load yet.
// Each is named once at boot so a missing table, weapon or plugin is never silent.
//-----------------------------------------------------------------------------
static int Mods_CountFiles(const std::string& absDir, const char* pszPattern, int nDepth)
{
	if (nDepth > kMaxScanDepth)
		return 0;
	int nCount = 0;
	WIN32_FIND_DATAA fd;
	HANDLE hFind = FindFirstFileA((absDir + "\\" + pszPattern).c_str(), &fd);
	if (hFind != INVALID_HANDLE_VALUE)
	{
		do
			nCount += (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) ? 0 : 1;
		while (FindNextFileA(hFind, &fd) && nCount < kMaxOwnedFiles);
		FindClose(hFind);
	}
	hFind = FindFirstFileA((absDir + "\\*").c_str(), &fd);
	if (hFind == INVALID_HANDLE_VALUE)
		return nCount;
	do
	{
		if (fd.cFileName[0] != '.' && (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) && !(fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT))
			nCount += Mods_CountFiles(absDir + "\\" + fd.cFileName, pszPattern, nDepth + 1);
	} while (FindNextFileA(hFind, &fd) && nCount < kMaxOwnedFiles);
	FindClose(hFind);
	return nCount;
}

static bool Mods_ReadTextFile(const std::string& rel, std::string& out, const size_t nMax)
{
	out.clear();
	const std::string abs = Mods_Abs(rel);
	WIN32_FILE_ATTRIBUTE_DATA data;
	if (!GetFileAttributesExA(abs.c_str(), GetFileExInfoStandard, &data) || data.nFileSizeHigh
		|| data.nFileSizeLow == 0 || data.nFileSizeLow > nMax)
		return false;
	FILE* f = nullptr;
	if (fopen_s(&f, abs.c_str(), "rb") != 0 || !f)
		return false;
	out.resize(data.nFileSizeLow);
	const size_t nRead = fread(&out[0], 1, out.size(), f);
	fclose(f);
	out.resize(nRead);
	return nRead > 0;
}

// Counts listed scripts across every Scripts array in a mod's scripts.rson.
static int Mods_CountCompileListScripts(const S30Mod_t& mod)
{
	std::string text;
	if (!Mods_ReadTextFile(mod.basePath + "scripts/vscripts/scripts.rson", text, kMaxScriptBytes))
		return 0;

	int nCount = 0;
	const char* p = text.c_str();
	while ((p = strstr(p, "Scripts")) != nullptr)
	{
		const char* q = p + 7;
		if (isalnum(static_cast<unsigned char>(*q)) || *q == '_')
		{
			p = q;
			continue;
		}
		while (*q == ' ' || *q == '\t' || *q == '\r' || *q == '\n')
			++q;
		if (*q == ':')
			++q;
		while (*q == ' ' || *q == '\t' || *q == '\r' || *q == '\n')
			++q;

		if (*q == '[')
		{
			++q;
			bool bInToken = false;
			bool bInQuote = false;
			bool bComment = false;
			while (*q && *q != ']')
			{
				const unsigned char c = static_cast<unsigned char>(*q);
				if (bComment)
				{
					bComment = c != '\n';
					++q;
					continue;
				}
				if (c == '/' && q[1] == '/')
				{
					bComment = true;
					q += 2;
					continue;
				}
				if (c == '"')
				{
					if (!bInToken)
					{
						bInToken = true;
						++nCount;
					}
					bInQuote = !bInQuote;
					++q;
					continue;
				}
				if (bInQuote)
				{
					++q;
					continue;
				}
				if (c == ',' || c == ' ' || c == '\t' || c == '\r' || c == '\n')
				{
					bInToken = false;
					++q;
					continue;
				}
				if (!bInToken)
				{
					bInToken = true;
					++nCount;
				}
				++q;
			}
			if (*q == ']')
				++q;
			p = q;
			continue;
		}
		if (*q == '"')
		{
			++q;
			while (*q && *q != '"' && *q != '\n')
				++q;
			if (*q == '"')
				++q;
			++nCount;
			p = q;
			continue;
		}
		p = q;
	}
	return nCount;
}

static int Mods_CountModPaks(const S30Mod_t& mod)
{
	int nTotal = 0;
	for (const char* pszDir : { "paks/win64", "paks/win64_server" })
		nTotal += Mods_CountFiles(Mods_Abs(mod.basePath + pszDir), "*.rpak", 0);
	return nTotal;
}

static void Mods_PrintDevResolved(void)
{
	if (!S30Mods_DevMode())
		return;

	Msg(eDLL_T::MODSYSTEM, "[MODDEV] resolved load order (%d):\n", static_cast<int>(s_resolved.size()));
	for (size_t i = 0; i < s_resolved.size(); ++i)
	{
		const S30Mod_t* const pMod = s_resolved[i];
		if (!pMod)
			continue;
		Msg(eDLL_T::MODSYSTEM, "[MODDEV] order %d: %s\n", static_cast<int>(i), pMod->id.c_str());
	}
	for (const S30Mod_t* pMod : s_resolved)
	{
		if (!pMod || !pMod->enabled)
			continue;
		Msg(eDLL_T::MODSYSTEM,
			"[MODDEV] mod %s realm=%s version=%s scripts=%d wraps=%d dtOverrides=%d dtAppends=%d "
			"locOverrides=%d overrides=%d/%d/%d weaponPatches=%d paks=%d maps=%d\n",
			pMod->id.c_str(), pMod->realm.c_str(), pMod->version.c_str(),
			Mods_CountCompileListScripts(*pMod), static_cast<int>(pMod->scriptWraps.size()),
			static_cast<int>(pMod->datatableOverrides.size()), static_cast<int>(pMod->datatableAppends.size()),
			static_cast<int>(pMod->localizationOverrides.size()), static_cast<int>(pMod->modelOverrides.size()),
			static_cast<int>(pMod->soundOverrides.size()), static_cast<int>(pMod->settingOverrides.size()),
			static_cast<int>(pMod->weaponPatches.size()), Mods_CountModPaks(*pMod), static_cast<int>(pMod->maps.size()));
	}
}

static void Cmd_ModDevDump(int, const char* const*)
{
	if (!S30Mods_DevMode())
	{
		Msg(eDLL_T::MODSYSTEM, "[MODDEV] -moddev is not set; moddev_dump is a -moddev command\n");
		return;
	}
	Msg(eDLL_T::MODSYSTEM, "[MODDEV] resolved mod list:\n");
	int nOrder = 0;
	for (const S30Mod_t* pMod : s_resolved)
	{
		if (!pMod)
			continue;
		Msg(eDLL_T::MODSYSTEM, "[MODDEV] order %d: %s state=%s realm=%s\n", nOrder++, pMod->id.c_str(),
			pMod->enabled ? "enabled" : "disabled", pMod->realm.c_str());
	}
	Msg(eDLL_T::MODSYSTEM, "[MODDEV] %d mod(s) resolved\n", nOrder);
	Msg(eDLL_T::MODSYSTEM, "[MODDEV] plugin report:\n");
	PluginHost_PrintReport();
}

static void Cmd_ModDevReload(int, const char* const*)
{
	S30ModSync_DevReload();
}

static void Mods_ReportPendingSurfaces(void)
{
	const int nSettings = Mods_CountFiles(Mods_Abs("platform/settings"), "*.json", 0);
	if (nSettings)
		S30Log("[SETTINGS-DISK] STUB: %d settings .json under platform\\settings are not applied; the S30 client has no stgs disk loader\n", nSettings);
	for (const S30Mod_t* pMod : s_resolved)
	{
		if (!pMod->enabled)
			continue;
		// Mods ship plugin source; players run the signed builds under platform\plugins.
		if (Mods_CountFiles(Mods_Abs(pMod->basePath + "plugins"), "plugin.json", 1))
			S30Log("[MOD-PLUGIN] '%s' ships plugin source; its plugins load from the signed list (or -plugin_dev)\n", pMod->id.c_str());
	}
}

void S30Mods_Init(void)
{
	char szExe[MAX_PATH];
	const DWORD nLen = GetModuleFileNameA(nullptr, szExe, MAX_PATH);
	if (!nLen || nLen >= MAX_PATH || !strrchr(szExe, '\\'))
		return;
	strrchr(szExe, '\\')[1] = '\0';
	s_installRoot = szExe;
	S30Commands_Register("modsystem_list", "modsystem_list -- the SDK mods, their order and state", Cmd_ModList);
	S30Commands_Register("modsystem_dump_overrides", "modsystem_dump_overrides -- parsed mod overrides, weapon patches and conflicts", Cmd_DumpOverrides);
	S30Commands_Register("moddev_dump", "moddev_dump -- resolved mod list and plugin report (-moddev)", Cmd_ModDevDump);
	S30Commands_Register("moddev_reload", "moddev_reload -- -moddev: re-read mod scripts and rebuild the client VMs", Cmd_ModDevReload);
	// Registered even with no mods: the shared _sh_init calls it on every client.
	S30Natives_Add(S30_VM_CLIENT | S30_VM_UI, "ModSystem_RunCallbacks", "void", "", Script_ModSystem_RunCallbacks);
	S30Natives_Add(S30_VM_CLIENT | S30_VM_UI, "ModSystem_RunPostInitCallbacks", "void", "", Script_ModSystem_RunPostInitCallbacks);
	ModScriptNatives_Register();

	if (strstr(GetCommandLineA(), "-modsystem_disable"))
	{
		S30Log("[MODS] -modsystem_disable: no SDK mods\n");
		return;
	}
	const DWORD nAttr = GetFileAttributesA(Mods_Abs("mods").c_str());
	if (nAttr == INVALID_FILE_ATTRIBUTES || !(nAttr & FILE_ATTRIBUTE_DIRECTORY))
	{
		Mods_ReportPendingSurfaces();
		return;
	}

	std::vector<std::string> manifests;
	Mods_FindManifests(manifests);
	std::vector<std::string> duplicates;
	for (const std::string& base : manifests)
	{
		S30Mod_t* const pMod = Mods_Load(base);
		if (!pMod)
			continue;
		if (Mods_IndexOf(Mods_NormalizedId(*pMod)) >= 0)
		{
			S30Log("[MOD-LOAD] Mod ID '%s' is used by more than one mod; refusing both\n", pMod->id.c_str());
			duplicates.push_back(Mods_NormalizedId(*pMod));
			delete pMod;
			continue;
		}
		s_mods.push_back(pMod);
	}
	for (const std::string& dup : duplicates)
	{
		const int i = Mods_IndexOf(dup);
		if (i < 0)
			continue;
		delete s_mods[i];
		s_mods.erase(s_mods.begin() + i);
	}
	s_bSoundOverrideSupported = S30SoundOverrides_Install();
	s_bModelOverrideSupported = S30ModelOverrides_Install();
	Mods_Resolve();
	Mods_BuildAttestation();
	for (const S30Mod_t* pMod : s_resolved)
	{
		if (!pMod || !pMod->enabled)
			continue;
		for (const std::string& host : pMod->httpHosts)
			S30NetGuard_AllowModHost(host.c_str());
	}

	int nEnabled = 0;
	for (const S30Mod_t* pMod : s_resolved)
		nEnabled += pMod->enabled ? 1 : 0;
	S30Log("[MODS] %d mod(s) found, %d enabled; sdk_mods %s\n", static_cast<int>(s_mods.size()), nEnabled, s_szAttestation);
	Mods_PrintDevResolved();
	Mods_ReportPendingSurfaces();
}

const std::vector<const S30Mod_t*>& S30Mods_Resolved(void)
{
	return s_resolved;
}

void S30Mods_EngineDirs(std::vector<std::pair<std::string, std::string>>& out)
{
	out.clear();
	for (const S30Mod_t* pMod : s_resolved)
	{
		if (!pMod || !pMod->enabled)
			continue;
		std::string abs = Mods_Abs(pMod->basePath);
		if (abs.empty() || (abs.back() != '\\' && abs.back() != '/'))
			abs += '\\';
		out.emplace_back(pMod->id, abs);
	}
}

const std::string& S30Mods_InstallRoot(void)
{
	return s_installRoot;
}

const char* S30Mods_Attestation(void)
{
	return s_szAttestation;
}

void S30Mods_RebuildAttestation(void)
{
	Mods_BuildAttestation();
}

bool S30Mods_MayDefineLocKey(const S30Mod_t& mod, const char* pszKey)
{
	if (!pszKey || !pszKey[0])
		return false;
	const char* const pszName = pszKey[0] == '#' ? pszKey + 1 : pszKey;
	if (Mods_IsProtectedLocKey(pszName))
		return false;
	const std::string ownPrefix = mod.nameSpace + kSeparator;
	if (!_strnicmp(pszName, ownPrefix.c_str(), ownPrefix.size()) && pszName[ownPrefix.size()])
		return true;
	for (const std::string& token : mod.localizationOverrides)
		if (!_stricmp(pszName, token.c_str()))
			return true;
	return false;
}

const S30Mod_t* S30Mods_FindOwnedFile(const char* pszGamePath, std::string& outAbsolute)
{
	outAbsolute.clear();
	if (!pszGamePath)
		return nullptr;
	std::string rel = pszGamePath;
	std::replace(rel.begin(), rel.end(), '\\', '/');
	if (rel.empty() || rel.size() >= MAX_PATH || !S30Mods_IsSafeRelativePath(rel.c_str()))
		return nullptr;
	for (const S30Mod_t* pMod : s_resolved)
	{
		if (!pMod->enabled)
			continue;
		if (!Mods_OwnsPath(*pMod, rel))
			continue;
		const std::string abs = Mods_Abs(pMod->basePath + rel);
		const DWORD nAttr = GetFileAttributesA(abs.c_str());
		if (nAttr == INVALID_FILE_ATTRIBUTES || (nAttr & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)))
			continue;
		outAbsolute = abs;
		return pMod;
	}
	return nullptr;
}

//-----------------------------------------------------------------------------
// ConVar registration and cfg/autoload/<namespace>__*.cfg
//-----------------------------------------------------------------------------
// The text goes to the engine's command buffer, where a line break ends the command.
static bool Mods_HasControlByte(const std::string& text)
{
	for (const char c : text)
		if (static_cast<unsigned char>(c) < 0x20 || c == 0x7F)
			return true;
	return false;
}

static bool Mods_AutoloadLineAllowed(const S30Mod_t& mod, const std::string& name)
{
	if (!S30ConVarPolicy_ScriptMayWrite(name.c_str()))
		return false;
	for (const S30ModConVar_t& cv : mod.conVars)
		if (!_stricmp(cv.name.c_str(), name.c_str()))
			return true;
	S30ConCommandInfo_t info;
	if (!S30ConCommand_GetInfo(name.c_str(), info) || !info.bConVar)
		return false;
	if (!(info.nFlags & (FCVAR_ARCHIVE_S30 | FCVAR_ARCHIVE_PLAYERPROFILE_S30)))
		return false;
	return !(info.nFlags & (FCVAR_DEVELOPMENTONLY_S30 | FCVAR_CHEAT_S30 | FCVAR_PROTECTED_S30 | FCVAR_HIDDEN_S30
		| FCVAR_REPLICATED_S30 | FCVAR_SERVER_CAN_EXECUTE_S30));
}

static int Mods_RunAutoload(const S30Mod_t& mod)
{
	const std::string dir = Mods_Abs(mod.basePath + "cfg/autoload");
	WIN32_FIND_DATAA fd;
	const HANDLE hFind = FindFirstFileA((dir + "\\" + mod.nameSpace + "__*.cfg").c_str(), &fd);
	if (hFind == INVALID_HANDLE_VALUE)
		return 0;
	int nApplied = 0, nFiles = 0;
	do
	{
		if ((fd.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) || fd.nFileSizeHigh
			|| fd.nFileSizeLow > kMaxAutoloadBytes || ++nFiles > kMaxAutoloadFiles)
			continue;
		FILE* f = nullptr;
		if (fopen_s(&f, (dir + "\\" + fd.cFileName).c_str(), "rb") != 0 || !f)
			continue;
		std::string text(fd.nFileSizeLow, '\0');
		text.resize(text.empty() ? 0 : fread(&text[0], 1, text.size(), f));
		fclose(f);
		size_t nPos = 0;
		while (nPos < text.size())
		{
			size_t nEnd = text.find('\n', nPos);
			if (nEnd == std::string::npos)
				nEnd = text.size();
			std::string line = text.substr(nPos, nEnd - nPos);
			nPos = nEnd + 1;
			while (!line.empty() && (line.back() == '\r' || line.back() == ' ' || line.back() == '\t'))
				line.pop_back();
			const size_t nName = line.find_first_not_of(" \t");
			if (nName == std::string::npos || !line.compare(nName, 2, "//"))
				continue;
			const size_t nNameEnd = line.find_first_of(" \t", nName);
			const std::string name = line.substr(nName, nNameEnd == std::string::npos ? std::string::npos : nNameEnd - nName);
			std::string value = nNameEnd == std::string::npos ? std::string() : line.substr(line.find_first_not_of(" \t", nNameEnd) == std::string::npos ? line.size() : line.find_first_not_of(" \t", nNameEnd));
			if (value.size() >= 2 && value.front() == '"' && value.back() == '"')
				value = value.substr(1, value.size() - 2);
			if (name.size() > 63 || value.size() > 512 || line.find(';') != std::string::npos
				|| Mods_HasControlByte(line) || value.find('"') != std::string::npos || name.find_first_of("\"") != std::string::npos
				|| !Mods_AutoloadLineAllowed(mod, name))
			{
				S30Log("[MOD-CFG] '%s' %s: refused '%s'\n", mod.id.c_str(), fd.cFileName, name.c_str());
				continue;
			}
			S30Console_SendToEngine((name + " \"" + value + "\"\n").c_str());
			++nApplied;
		}
	} while (FindNextFileA(hFind, &fd));
	FindClose(hFind);
	return nApplied;
}

int S30Mods_RegisterConVars(void)
{
	const std::string sidePath = Mods_Abs("platform\\cfg\\mod_saved_settings.cfg");
	std::unordered_map<std::string, std::pair<std::string, std::string>> sideStore;
	{
		HANDLE h = CreateFileA(sidePath.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
			FILE_ATTRIBUTE_NORMAL, nullptr);
		if (h != INVALID_HANDLE_VALUE)
		{
			LARGE_INTEGER size;
			if (GetFileSizeEx(h, &size) && size.QuadPart > 0 && size.QuadPart <= 512 * 1024)
			{
				std::string text(static_cast<size_t>(size.QuadPart), '\0');
				DWORD got = 0;
				if (ReadFile(h, &text[0], static_cast<DWORD>(text.size()), &got, nullptr) && static_cast<size_t>(got) == text.size())
				{
					size_t nPos = 0;
					while (nPos < text.size())
					{
						size_t nEnd = text.find('\n', nPos);
						if (nEnd == std::string::npos)
							nEnd = text.size();
						const std::string line = text.substr(nPos, nEnd - nPos);
						nPos = nEnd + 1;
						std::string name;
						std::string value;
						if (!ModSetting_ParseConfigLine(line.c_str(), name, value))
							continue;
						const std::string lower = Mods_Lower(name);
						sideStore[lower] = std::make_pair(name, value);
					}
				}
			}
			CloseHandle(h);
		}
	}

	std::unordered_map<std::string, std::string> savedByName;
	std::unordered_map<std::string, std::pair<std::string, std::string>> mergedStore;
	for (const S30Mod_t* pMod : s_resolved)
	{
		for (const S30ModConVar_t& cv : pMod->conVars)
		{
			const bool bArchive = (cv.flags & (FCVAR_ARCHIVE_S30 | FCVAR_ARCHIVE_PLAYERPROFILE_S30)) != 0;
			if (!bArchive)
				continue;
			const bool bProfile = (cv.flags & FCVAR_ARCHIVE_PLAYERPROFILE_S30) != 0
				&& !(cv.flags & FCVAR_ARCHIVE_S30);
			std::string saved;
			if (S30ConCommand_GetSavedValue(cv.name.c_str(), bProfile, saved))
			{
				const std::string lower = Mods_Lower(cv.name);
				savedByName[lower] = saved;
				mergedStore[lower] = std::make_pair(cv.name, saved);
			}
			else
			{
				const std::string lower = Mods_Lower(cv.name);
				const auto it = sideStore.find(lower);
				if (it != sideStore.end())
				{
					savedByName[lower] = it->second.second;
					mergedStore[lower] = std::make_pair(cv.name, it->second.second);
				}
			}
		}
	}

	int nRegistered = 0;
	for (const S30Mod_t* pMod : s_resolved)
	{
		if (!pMod->enabled)
			continue;
		std::vector<std::string> registeredHere;
		for (const S30ModConVar_t& cv : pMod->conVars)
		{
			if (!S30ConVarPolicy_MayDefine(cv.name.c_str()))
			{
				S30Log("[MOD-LOAD] '%s' convar '%s' uses a protected name -- not registered\n", pMod->id.c_str(), cv.name.c_str());
				continue;
			}
			// Archived values are written back into cfg files inside quotes.
			if (Mods_HasControlByte(cv.name) || Mods_HasControlByte(cv.defaultValue) || cv.name.find('"') != std::string::npos
				|| cv.defaultValue.find('"') != std::string::npos)
			{
				S30Log("[MOD-LOAD] '%s' convar '%s' has a quote or control byte -- not registered\n", pMod->id.c_str(), cv.name.c_str());
				continue;
			}
			// Engine, SDK or another mod already owns the name: the listing is create-if-absent.
			if (S30ConCommand_FindCommandBase(cv.name.c_str()))
				continue;
			if (S30ConCommand_RegisterConVarEx(cv.name.c_str(), cv.defaultValue.c_str(), cv.help.c_str(),
				cv.flags | FCVAR_CLIENTDLL_S30, cv.hasMin, cv.min, cv.hasMax, cv.max))
			{
				++nRegistered;
				registeredHere.push_back(cv.name);
				AcquireSRWLockExclusive(&s_modConVarOwnerLock);
				s_modConVarOwner[Mods_Lower(cv.name)] = pMod->id;
				ReleaseSRWLockExclusive(&s_modConVarOwnerLock);
			}
			else
				S30Log("[MOD-LOAD] '%s' convar '%s' did not register\n", pMod->id.c_str(), cv.name.c_str());
		}
		const int nApplied = Mods_RunAutoload(*pMod);
		if (nApplied)
			S30Log("[MOD-CFG] '%s' autoload set %d convar(s)\n", pMod->id.c_str(), nApplied);
		int nRestored = 0;
		for (const std::string& name : registeredHere)
		{
			const auto it = savedByName.find(Mods_Lower(name));
			if (it == savedByName.end())
				continue;
			std::string line;
			if (ModSetting_FormatConfigLine(name, it->second, line) && S30Console_SendToEngine(line.c_str()))
				++nRestored;
		}
		if (nRestored)
			S30Log("[MOD-CFG] '%s' restored %d saved convar value(s)\n", pMod->id.c_str(), nRestored);
	}
	if (nRegistered)
		S30Log("[MODS] registered %d mod convar(s)\n", nRegistered);

	if (mergedStore.size() <= 4096)
	{
		std::vector<std::pair<std::string, std::string>> lines;
		lines.reserve(mergedStore.size());
		for (const auto& entry : mergedStore)
		{
			std::string line;
			if (ModSetting_FormatConfigLine(entry.second.first, entry.second.second, line))
				lines.push_back(std::make_pair(entry.first, line));
		}
		std::sort(lines.begin(), lines.end());
		std::string text;
		for (const auto& line : lines)
			text += line.second;
		CreateDirectoryA(Mods_Abs("platform\\cfg").c_str(), nullptr);
		HANDLE h = CreateFileA(sidePath.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
		if (h == INVALID_HANDLE_VALUE)
		{
			S30Log("[MOD-CFG] could not write %s; disabled mod saved values are not kept\n", sidePath.c_str());
		}
		else
		{
			DWORD written = 0;
			const BOOL ok = text.empty() || WriteFile(h, text.data(), static_cast<DWORD>(text.size()), &written, nullptr);
			CloseHandle(h);
			if (!ok || static_cast<size_t>(written) != text.size())
				S30Log("[MOD-CFG] short write to %s\n", sidePath.c_str());
		}
	}

	return nRegistered;
}

std::string S30Mods_ConVarOwner(const char* pszName)
{
	if (!pszName || !*pszName)
		return "";
	const std::string lower = Mods_Lower(pszName);
	AcquireSRWLockShared(&s_modConVarOwnerLock);
	const auto it = s_modConVarOwner.find(lower);
	const std::string out = it != s_modConVarOwner.end() ? it->second : std::string();
	ReleaseSRWLockShared(&s_modConVarOwnerLock);
	return out;
}

void S30Mods_SettingsRecords(std::vector<std::string>& out)
{
	out.clear();
	struct Entry_t
	{
		int order;
		int index;
		std::string record;
	};
	std::vector<Entry_t> entries;
	int nIndex = 0;
	AcquireSRWLockShared(&s_modConVarOwnerLock);
	for (const S30Mod_t* pMod : s_resolved)
	{
		if (!pMod || !pMod->enabled)
			continue;
		for (const S30ModConVar_t& cv : pMod->conVars)
		{
			if (!cv.hasSetting)
				continue;
			const auto it = s_modConVarOwner.find(Mods_Lower(cv.name));
			if (it == s_modConVarOwner.end() || _stricmp(it->second.c_str(), pMod->id.c_str()) != 0)
				continue;
			ModSettingRecord_t rec;
			rec.modId = pMod->id;
			rec.conVar = cv.name;
			rec.label = cv.setting.label;
			rec.category = cv.setting.category;
			rec.helpText = cv.setting.helpText;
			rec.defaultValue = cv.setting.defaultValue;
			rec.type = cv.setting.type;
			rec.hasMin = cv.setting.hasMin;
			rec.hasMax = cv.setting.hasMax;
			rec.min = cv.setting.min;
			rec.max = cv.setting.max;
			rec.step = cv.setting.step;
			rec.order = cv.setting.order;
			for (size_t i = 0; i < cv.setting.options.size(); ++i)
			{
				if (i)
					rec.options.push_back('|');
				rec.options += cv.setting.options[i];
			}
			entries.push_back({ rec.order, nIndex++, ModSetting_BuildRecord(rec) });
		}
	}
	ReleaseSRWLockShared(&s_modConVarOwnerLock);
	std::stable_sort(entries.begin(), entries.end(), [](const Entry_t& a, const Entry_t& b)
	{
		if (a.order != b.order)
			return a.order < b.order;
		return a.index < b.index;
	});
	out.reserve(entries.size());
	for (const Entry_t& entry : entries)
		out.push_back(entry.record);
}
