//=============================================================================//
//
// Purpose: Manage loading mods
//
//-----------------------------------------------------------------------------
//
//=============================================================================//

#include "core/stdafx.h"
#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include "tier0/commandline.h"
#include "tier1/cvar.h"
#include "tier2/fileutils.h"
#include "engine/host.h"
#include "engine/cmodel_bsp.h"
#if !defined(CLIENT_DLL)
#include "engine/host_state.h"
#include "engine/server/server.h"
#include "common/callback.h"
#include "game/server/gameinterface.h"
#include "game/shared/r1/weapon_parse.h"
#include "vscript/weapon_kv_disk.h"
#endif // !CLIENT_DLL
#include "rtech/rson.h"
#include "localize/localize.h"
#include "vscript/script_convar_guard.h"
#include "public/sdk_features.h"
#include "public/mod_itemflavor.h"
#include "modsystem.h"
#include "pluginsystem/mod_overrides_util.h"
#include "pluginsystem/mod_settings.h"
#include "pluginsystem/pluginhost.h"
#include "pluginsystem/plugin_verify.h"
#include "pluginsystem/mod_script_consts.h"
#include "pluginsystem/engine_mod_manifest.h"
#include "pluginsystem/engine_mod_host.h"

static volatile LONG s_nModListEpoch = 0;

//-----------------------------------------------------------------------------
// Mod discovery file access.
//
// The S21 client's filesystem vtable diverges from the dedi layout these headers
// describe past the basic Open/Read/Size/Close block, so IsDirectory,
// FindFirstEx, LoadKeyValues and WriteFile land on unrelated slots there. On
// that product the mod tree is read from the install root directly; the dedi
// keeps using the engine filesystem.
//-----------------------------------------------------------------------------
static bool ModSys_AbsPath(const char* const pszRel, char* const pszOut, const size_t nSize)
{
	char exePath[MAX_PATH];
	if (!GetModuleFileNameA(NULL, exePath, MAX_PATH))
		return false;

	char* pSlash = strrchr(exePath, '\\');
	if (!pSlash)
		pSlash = strrchr(exePath, '/');
	if (!pSlash)
		return false;

	*pSlash = '\0';
	return _snprintf_s(pszOut, nSize, _TRUNCATE, "%s\\%s", exePath, pszRel) > 0;
}

// Reads through the basic Open/Size/Read block and parses without a filesystem, so
// #include / #base are not followed and a file can neither recurse nor grow unbounded.
KeyValues* ModSystem_LoadKeyValuesCapped(const char* const pszPath, const char* const pszPathID,
	const char* const pszRootName, const ssize_t nMaxBytes)
{
	FileHandle_t hFile = FileSystem()->Open(pszPath, "rb", pszPathID);
	if (!hFile)
		return NULL;

	const ssize_t nSize = FileSystem()->Size(hFile);
	if (nSize <= 0 || nSize > nMaxBytes)
	{
		FileSystem()->Close(hFile);
		if (nSize > nMaxBytes)
			Warning(eDLL_T::MODSYSTEM, "'%s' is %zd bytes (limit %zd); not loaded\n", pszPath, nSize, nMaxBytes);
		return NULL;
	}

	std::vector<char> text(static_cast<size_t>(nSize) + 1);
	const ssize_t nRead = FileSystem()->Read(text.data(), nSize, hFile);
	FileSystem()->Close(hFile);

	if (nRead <= 0)
		return NULL;
	text[static_cast<size_t>(nRead)] = '\0';

	KeyValues* const pKV = new KeyValues(pszRootName);
	if (!pKV->LoadFromBuffer(pszPath, text.data(), NULL, NULL))
	{
		pKV->DeleteThis();
		return NULL;
	}

	return pKV;
}

#if defined(CLIENT_DLL)
static bool ModSys_FileExists(const char* const pszRel)
{
	char abs[MAX_PATH * 2];
	if (!ModSys_AbsPath(pszRel, abs, sizeof(abs)))
		return false;

	const DWORD attr = GetFileAttributesA(abs);
	return attr != INVALID_FILE_ATTRIBUTES && !(attr & FILE_ATTRIBUTE_DIRECTORY);
}

static bool ModSys_IsDirectory(const char* const pszRel)
{
	char abs[MAX_PATH * 2];
	if (!ModSys_AbsPath(pszRel, abs, sizeof(abs)))
		return false;

	const DWORD attr = GetFileAttributesA(abs);
	return attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY);
}

static bool ModSys_ReadFile(const char* const pszRel, CUtlVector<char>& outBuf)
{
	outBuf.RemoveAll();

	char abs[MAX_PATH * 2];
	if (!ModSys_AbsPath(pszRel, abs, sizeof(abs)))
		return false;

	FILE* pFile = NULL;
	if (fopen_s(&pFile, abs, "rb") != 0 || !pFile)
		return false;

	if (fseek(pFile, 0, SEEK_END) != 0)
	{
		fclose(pFile);
		return false;
	}

	const long nSize = ftell(pFile);
	if (nSize <= 0 || nSize > MOD_MAX_MANIFEST_BYTES)
	{
		fclose(pFile);
		return false;
	}

	fseek(pFile, 0, SEEK_SET);
	outBuf.SetCount(static_cast<int>(nSize) + 1);

	const size_t nRead = fread(outBuf.Base(), 1, static_cast<size_t>(nSize), pFile);
	fclose(pFile);

	if (nRead == 0)
		return false;

	outBuf[static_cast<int>(nRead)] = '\0';
	outBuf.SetCountNonDestructively(static_cast<int>(nRead) + 1);
	return true;
}

static bool ModSys_WriteFile(const char* const pszRel, CUtlBuffer& buf)
{
	char abs[MAX_PATH * 2];
	if (!ModSys_AbsPath(pszRel, abs, sizeof(abs)))
		return false;

	FILE* pFile = NULL;
	if (fopen_s(&pFile, abs, "wb") != 0 || !pFile)
		return false;

	const size_t nWant = static_cast<size_t>(buf.TellPut());
	const size_t nWrote = nWant ? fwrite(buf.Base(), 1, nWant, pFile) : 0;
	fclose(pFile);
	return nWrote == nWant;
}

static KeyValues* ModSys_LoadKeyValues(const char* const pszRel)
{
	CUtlVector<char> text;
	if (!ModSys_ReadFile(pszRel, text))
		return NULL;

	KeyValues* const pKV = new KeyValues("ModSystem");
	if (!pKV->LoadFromBuffer(pszRel, text.Base(), NULL, NULL))
	{
		delete pKV;
		return NULL;
	}

	return pKV;
}

static void ModSys_FindManifestsRecursive(CUtlVector<CUtlString>& outList,
	const char* const pszRelDir, const int nDepth)
{
	// Only mods/<folder>/mod.vdf can load (depth 1); deeper folders are never worth a walk.
	if (nDepth > 1 || outList.Count() >= MAX_MODS_TO_LOAD)
		return;

	char absGlob[MAX_PATH * 2];
	char relGlob[MAX_PATH];
	if (_snprintf_s(relGlob, sizeof(relGlob), _TRUNCATE, "%s\\*", pszRelDir) <= 0)
		return;
	if (!ModSys_AbsPath(relGlob, absGlob, sizeof(absGlob)))
		return;

	WIN32_FIND_DATAA findData;
	const HANDLE hFind = FindFirstFileA(absGlob, &findData);
	if (hFind == INVALID_HANDLE_VALUE)
		return;

	do
	{
		if (findData.cFileName[0] == '.')
			continue;

		// A reparse point can point anywhere; the mod tree is not a place to
		// follow one.
		if (findData.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)
			continue;

		char relChild[MAX_PATH];
		if (_snprintf_s(relChild, sizeof(relChild), _TRUNCATE, "%s/%s",
			pszRelDir, findData.cFileName) <= 0)
		{
			continue;
		}

		if (findData.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
		{
			ModSys_FindManifestsRecursive(outList, relChild, nDepth + 1);
		}
		else if (V_stricmp(findData.cFileName, MOD_SETTINGS_FILE) == 0)
		{
			outList.AddToTail(relChild);
		}

	} while (FindNextFileA(hFind, &findData) && outList.Count() < MAX_MODS_TO_LOAD);

	FindClose(hFind);
}

static void ModSys_FindManifests(CUtlVector<CUtlString>& outList)
{
	ModSys_FindManifestsRecursive(outList, MOD_BASE_DIRECTORY, 0);
}
#else // CLIENT_DLL
static bool ModSys_FileExists(const char* const pszRel)
{
	return FileSystem()->FileExists(pszRel, "GAME");
}

static bool ModSys_IsDirectory(const char* const pszRel)
{
	return FileSystem()->IsDirectory(pszRel, "GAME");
}

static bool ModSys_WriteFile(const char* const pszRel, CUtlBuffer& buf)
{
	return FileSystem()->WriteFile(pszRel, "GAME", buf);
}

static KeyValues* ModSys_LoadKeyValues(const char* const pszRel)
{
	return ModSystem_LoadKeyValuesCapped(pszRel, "GAME", "ModSystem", MOD_MAX_MANIFEST_BYTES);
}

// Only mods/<folder>/mod.vdf can load, so one level is scanned; a deep tree costs nothing.
static void ModSys_FindManifests(CUtlVector<CUtlString>& outList)
{
	FileFindHandle_t hFind;
	for (const char* pszFolder = FileSystem()->FindFirstEx(MOD_BASE_DIRECTORY "/*", "GAME", &hFind);
		pszFolder && outList.Count() < MAX_MODS_TO_LOAD; pszFolder = FileSystem()->FindNext(hFind))
	{
		if (pszFolder[0] == '.' || !FileSystem()->FindIsDirectory(hFind))
			continue;

		CUtlString manifest;
		manifest.Format("%s/%s/%s", MOD_BASE_DIRECTORY, pszFolder, MOD_SETTINGS_FILE);
		if (FileSystem()->FileExists(manifest.String(), "GAME"))
			outList.AddToTail(manifest);
	}
	FileSystem()->FindClose(hFind);
}
#endif // !CLIENT_DLL

// Raw text of a mod file that is parsed by a product-independent reader.
static bool ModSys_ReadManifestText(const char* const pszPath, std::string& out)
{
	out.clear();
#if defined(CLIENT_DLL)
	CUtlVector<char> buf;
	if (!ModSys_ReadFile(pszPath, buf) || buf.Count() <= 1)
		return false;
	out.assign(buf.Base(), static_cast<size_t>(buf.Count() - 1));
	return true;
#else
	if (!FileSystem())
		return false;
	const FileHandle_t hFile = FileSystem()->Open(pszPath, "rb", "GAME");
	if (!hFile)
		return false;
	const ssize_t nSize = FileSystem()->Size(hFile);
	bool bOk = false;
	if (nSize > 0 && nSize <= MOD_MAX_MANIFEST_BYTES)
	{
		out.resize(static_cast<size_t>(nSize));
		bOk = FileSystem()->Read(&out[0], nSize, hFile) == nSize;
	}
	FileSystem()->Close(hFile);
	return bOk;
#endif
}

// NOTE: code using this should be development only; if the convars are used by
// VGUI (i.e. attached to a slider or button), and we free them, but no longer
// add them back in, the VGUI system will crash. This is therefore considered
// an advanced function -- Possible fix: shutdown VGUI, reload mods, init VGUI?
// Currently we shutdown the mod system, init it again and then shutdown VGUI
// and all other systems.
static void ModSystem_Reload_f()
{
	ModSystem()->Shutdown();
	ModSystem()->Init();

	Mod_InitiateUserLevelModPaksReprocess(); // Make sure our level mod rpaks reload.
	Host_ReparseAllScripts(); // Reparse every script of the game.
}

static void ModSystem_EnableChanged_f(IConVar* var, const char* pOldValue, float flOldValue, ChangeUserData_t pUserData)
{
	NOTE_UNUSED(var);
	NOTE_UNUSED(pOldValue);
	NOTE_UNUSED(flOldValue);
	NOTE_UNUSED(pUserData);
	ModSystem_Reload_f();
}

//-----------------------------------------------------------------------------
// Console variables
//-----------------------------------------------------------------------------
static ConVar modsystem_enable("modsystem_enable", "1", FCVAR_DEVELOPMENTONLY, "Enable the modsystem", ModSystem_EnableChanged_f);
static ConVar modsystem_debug("modsystem_debug", "0", FCVAR_RELEASE, "Debug the modsystem");

static bool ModSystem_ModIDHasValidShape(const char* const pModId);
static CUtlString ModSys_HashPlatformPlugins();

#if !defined(CLIENT_DLL)
static volatile LONG s_nModDevReload = 0;
static CUtlString s_platformPluginsSig;
#endif // !CLIENT_DLL

//-----------------------------------------------------------------------------
// Purpose: returns the mod state as string
//-----------------------------------------------------------------------------
const char* ModSystem_StateToString(const CModSystem::eModState state)
{
	switch (state)
	{
	case CModSystem::eModState::UNLOADED: return "unloaded";
	case CModSystem::eModState::LOADING: return "loading";
	case CModSystem::eModState::LOADED: return "loaded";
	case CModSystem::eModState::DISABLED: return "disabled";
	case CModSystem::eModState::ENABLED: return "enabled";
	default: Assert(0); return "unknown";
	}
}

const char* ModSystem_RealmToString(const CModSystem::ModInstance_t::eModRealm realm)
{
	switch (realm)
	{
	case CModSystem::ModInstance_t::MOD_REALM_BOTH: return "both";
	case CModSystem::ModInstance_t::MOD_REALM_CLIENT: return "client";
	case CModSystem::ModInstance_t::MOD_REALM_SERVER: return "server";
	default: Assert(0); return "both";
	}
}

bool ModSystem_DevMode()
{
	static const bool s_bDevMode = CommandLine() && CommandLine()->CheckParm("-moddev") != nullptr;
	return s_bDevMode;
}

unsigned ModSystem_ModListEpoch(void)
{
	return static_cast<unsigned>(InterlockedCompareExchange(&s_nModListEpoch, 0, 0));
}

bool ModSystem_ModIdForPath(const char* const pszPath, char* const pszOutId, const size_t nOutSize)
{
	if (pszOutId && nOutSize)
		pszOutId[0] = '\0';

	if (!pszPath || !pszPath[0] || !pszOutId || !nOutSize)
		return false;

	const size_t nLen = V_strlen(pszPath);
	if (nLen >= MAX_PATH)
		return false;

	char rel[MAX_PATH];
	memcpy(rel, pszPath, nLen + 1);
	V_FixSlashes(rel, '/');

	if (!ModSystem()->IsEnabled())
		return false;

	bool bFound = false;
	ModSystem()->LockModList();
	int nSafety = 0;
	FOR_EACH_VEC(ModSystem()->GetResolvedModList(), i)
	{
		if (++nSafety > MAX_MODS_TO_LOAD)
			break;

		const CModSystem::ModInstance_t* const mod = ModSystem()->GetResolvedModList()[i];
		if (!mod || !mod->IsEnabled())
			continue;

		const int nSpace = mod->nameSpace.Length();
		if (nSpace <= 0)
			continue;

		for (const char* p = rel; *p; ++p)
		{
			if (p != rel && p[-1] != '/')
				continue;
			if (V_strnicmp(p, mod->nameSpace.String(), nSpace) != 0)
				continue;
			if (p[nSpace] == '/')
			{
				V_strncpy(pszOutId, mod->id.String(), nOutSize);
				bFound = true;
				break;
			}
		}

		if (bFound)
			break;
	}
	ModSystem()->UnlockModList();
	return bFound;
}

static void ModSystem_List_f()
{
	if (!ModSystem()->IsEnabled())
	{
		Msg(eDLL_T::ENGINE, "*** modsystem is disabled ***\n");
		return;
	}

	Msg(eDLL_T::ENGINE, "*** loaded mods ***\n");
	Msg(eDLL_T::ENGINE, "-------------------------------------------------------------------------------\n");
	ModSystem()->LockModList();

	int nSafety = 0;
	FOR_EACH_VEC(ModSystem()->GetModList(), i)
	{
		if (++nSafety > MAX_MODS_TO_LOAD)
			break;

		const CModSystem::ModInstance_t* const mod = ModSystem()->GetModList()[i];

		Msg(eDLL_T::ENGINE, "order: %d realm: %s hasScripts: %s\n",
			mod->loadOrder, ModSystem_RealmToString(mod->realm),
			mod->hasScripts ? "true" : "false");
		Msg(eDLL_T::ENGINE, "author: %s\n", mod->author.String());
		Msg(eDLL_T::ENGINE, "name: %s\n", mod->name.String());
		Msg(eDLL_T::ENGINE, "id: %s\n", mod->id.String());
		Msg(eDLL_T::ENGINE, "description: %s\n", mod->description.String());
		Msg(eDLL_T::ENGINE, "version: %s\n", mod->version.String());
		Msg(eDLL_T::ENGINE, "path: %s\n", mod->basePath.String());
		Msg(eDLL_T::ENGINE, "state: %s\n", ModSystem_StateToString(mod->state));
		Msg(eDLL_T::ENGINE, "-------------------------------------------------------------------------------\n");
	}

	ModSystem()->UnlockModList();
}

struct ModOverrideTable_t
{
	std::vector<ModOverrideEntry_t> entries;
	std::unordered_map<std::string, size_t> active;
};

static std::mutex s_overrideConflictLogMutex;
static std::unordered_set<std::string> s_overrideConflictLogged;

static void ModSys_LogOverrideConflictOnce(const char* const pszSection, const char* const pszKey,
	const char* const pszModA, const char* const pszModB)
{
	std::string conflictKey = pszSection;
	conflictKey += ' ';
	const std::string lowerKey = ModOverrides_LowerCopy(pszKey);
	conflictKey += lowerKey;
	conflictKey += ' ';
	conflictKey += pszModA;
	conflictKey += ' ';
	conflictKey += pszModB;
	{
		std::lock_guard<std::mutex> lk(s_overrideConflictLogMutex);
		if (s_overrideConflictLogged.find(conflictKey) != s_overrideConflictLogged.end()
			|| s_overrideConflictLogged.size() >= 4096)
			return;
		s_overrideConflictLogged.insert(conflictKey);
	}
	Warning(eDLL_T::MODSYSTEM, "[MOD-OVERRIDE] conflict %s %s %s %s\n",
		pszSection, pszKey, pszModA, pszModB);
}

static SRWLOCK s_overrideTableLock = SRWLOCK_INIT;
static std::shared_ptr<const ModOverrideTable_t> s_pOverrideTable;
// Refusals found while running, by section + key + mod; they survive a table rebuild.
static std::unordered_map<std::string, std::string> s_overrideRefusals;

static int ModSys_OverrideSectionIndex(const char* const pszSection)
{
	if (!pszSection)
		return -1;
	if (!V_stricmp(pszSection, "models"))
		return 0;
	if (!V_stricmp(pszSection, "sounds"))
		return 1;
	if (!V_stricmp(pszSection, "settings"))
		return 2;
	return -1;
}

static const char* ModSys_OverrideSectionName(const int nSection)
{
	if (nSection == 0)
		return "models";
	if (nSection == 1)
		return "sounds";
	return "settings";
}

static std::string ModSys_OverrideLookupKey(const char* const pszSection, const std::string& key)
{
	std::string out = pszSection;
	out += '\x1f';
	out += ModOverrides_LowerCopy(key.c_str());
	return out;
}

static std::string ModSys_OverrideRefusalKey(const ModOverrideEntry_t& e)
{
	return ModSys_OverrideLookupKey(e.section.c_str(), e.key) + '\x1f' + e.modId;
}

static std::shared_ptr<const ModOverrideTable_t> ModSys_SnapshotOverrideTable()
{
	AcquireSRWLockShared(&s_overrideTableLock);
	std::shared_ptr<const ModOverrideTable_t> p = s_pOverrideTable;
	ReleaseSRWLockShared(&s_overrideTableLock);
	return p;
}

static void ModSystem_DumpOverrides_f()
{
	if (!ModSystem()->IsEnabled())
	{
		Msg(eDLL_T::ENGINE, "*** modsystem is disabled ***\n");
		return;
	}

	Msg(eDLL_T::ENGINE, "*** mod overrides ***\n");
	ModSystem()->LockModList();

	std::shared_ptr<const ModOverrideTable_t> pTable = ModSys_SnapshotOverrideTable();
	int nConflicts = 0;
	if (pTable)
	{
		for (const ModOverrideEntry_t& e : pTable->entries)
		{
			char szState[320];
			if (e.state == MOD_OVERRIDE_ACTIVE)
				_snprintf_s(szState, sizeof(szState), _TRUNCATE, "active");
			else if (e.state == MOD_OVERRIDE_CONFLICT)
			{
				_snprintf_s(szState, sizeof(szState), _TRUNCATE, "conflict");
				++nConflicts;
			}
			else
				_snprintf_s(szState, sizeof(szState), _TRUNCATE, "refused: %s", e.reason.c_str());
			Msg(eDLL_T::ENGINE, "[MOD-OVERRIDE] %s: %s %s -> %s [%s]\n", e.modId.c_str(), e.section.c_str(),
				e.key.c_str(), e.value.c_str(), szState);
		}
	}

	FOR_EACH_VEC(ModSystem()->GetModList(), i)
	{
		const CModSystem::ModInstance_t* const mod = ModSystem()->GetModList()[i];
		if (!mod)
			continue;

		FOR_EACH_VEC(mod->weaponPatches, j)
		{
			const CModSystem::ModInstance_t::WeaponPatch_t& patch = mod->weaponPatches[j];
			char szValue[64];
			ModOverrides_FormatNumber(patch.value, szValue, sizeof(szValue));
			Msg(eDLL_T::ENGINE, "[MOD-WEAPON] %s: %s %s %s %s\n", mod->id.String(),
				patch.weapon.String(), patch.field.String(), patch.op.String(), szValue);
		}
	}

	ModSystem()->UnlockModList();
	Msg(eDLL_T::ENGINE, "*** %d conflict(s) ***\n", nConflicts);
}

static void ModDev_Dump_f()
{
	if (!ModSystem_DevMode())
	{
		Msg(eDLL_T::MODSYSTEM, "[MODDEV] -moddev is not set; moddev_dump is a -moddev command\n");
		return;
	}

	if (!ModSystem()->IsEnabled())
	{
		Msg(eDLL_T::MODSYSTEM, "[MODDEV] modsystem is disabled\n");
	}
	else
	{
		Msg(eDLL_T::MODSYSTEM, "[MODDEV] resolved mod list:\n");
		ModSystem()->LockModList();
		const CUtlVector<CModSystem::ModInstance_t*>& resolved = ModSystem()->GetResolvedModList();
		int nSafety = 0;
		FOR_EACH_VEC(resolved, i)
		{
			if (++nSafety > MAX_MODS_TO_LOAD)
				break;

			const CModSystem::ModInstance_t* const mod = resolved[i];
			if (!mod)
				continue;

			Msg(eDLL_T::MODSYSTEM, "[MODDEV] order %d: %s state=%s realm=%s\n", i, mod->id.String(),
				ModSystem_StateToString(mod->state), ModSystem_RealmToString(mod->realm));
		}
		Msg(eDLL_T::MODSYSTEM, "[MODDEV] %d mod(s) resolved\n", resolved.Count());
		ModSystem()->UnlockModList();
	}

	Msg(eDLL_T::MODSYSTEM, "[MODDEV] plugin report:\n");
	PluginHost_PrintReport();
}

//-----------------------------------------------------------------------------
// Console commands
//-----------------------------------------------------------------------------
static ConCommand modsystem_reload("modsystem_reload", ModSystem_Reload_f, "Reload the modsystem", FCVAR_DEVELOPMENTONLY);
static ConCommand modsystem_list("modsystem_list", ModSystem_List_f, "Show list of mods", FCVAR_RELEASE);
static ConCommand modsystem_dump_overrides("modsystem_dump_overrides", ModSystem_DumpOverrides_f, "List parsed mod overrides, weapon patches and conflicts", FCVAR_RELEASE);
static ConCommand moddev_dump("moddev_dump", ModDev_Dump_f, "Print the resolved mod list and plugin report (-moddev)", FCVAR_RELEASE);

#if !defined(CLIENT_DLL)
static void ModDev_Reload_f()
{
	if (!ModSystem_DevMode())
	{
		Msg(eDLL_T::MODSYSTEM, "[MODDEV] -moddev is not set; moddev_reload is a -moddev command\n");
		return;
	}
	if (g_nCommandClientIndex && *g_nCommandClientIndex >= 0)
	{
		Warning(eDLL_T::MODSYSTEM, "[MODDEV] moddev_reload refused: not from the server console or RCON\n");
		return;
	}
	if (!g_pServer || !g_pServer->IsActive() || !g_pHostState || !g_pHostState->m_bActiveGame
		|| g_pHostState->m_iCurrentState != HostStates_t::HS_RUN
		|| !g_pHostState->m_levelName[0] || !V_stricmp(g_pHostState->m_levelName, "no_map"))
	{
		Warning(eDLL_T::MODSYSTEM, "[MODDEV] moddev_reload refused: no map is running\n");
		return;
	}
	if (InterlockedExchange(&s_nModDevReload, 1) != 0)
	{
		Msg(eDLL_T::MODSYSTEM, "[MODDEV] moddev_reload already queued\n");
		return;
	}
	Msg(eDLL_T::MODSYSTEM, "[MODDEV] moddev_reload queued for the next host frame\n");
}

static ConCommand moddev_reload("moddev_reload", ModDev_Reload_f, "Reload mod scripts, script lists, wraps, weapon files and patches, then restart the map (-moddev)", FCVAR_RELEASE);
#endif // !CLIENT_DLL

static unsigned int ModSystem_HashModId(const CUtlString& s)
{
	return HashStringCaseless(s.String());
}

//-----------------------------------------------------------------------------
// Purpose: 
//-----------------------------------------------------------------------------
CModSystem::CModSystem()
	: m_ModIdHashMap(MAX_MODS_TO_LOAD, 0, 0, UtlStringCompareFunc, ModSystem_HashModId)
{
}

//-----------------------------------------------------------------------------
// Purpose: 
//-----------------------------------------------------------------------------
CModSystem::~CModSystem()
{
	Shutdown();
}

//-----------------------------------------------------------------------------
// Purpose: initialize the mod system
// Input  :
//-----------------------------------------------------------------------------
void CModSystem::Init()
{
	if (CommandLine()->CheckParm("-modsystem_disable"))
		return;

	if (!modsystem_enable.GetBool())
		return;

	// no mods installed, no point in initializing.
	if (!ModSys_IsDirectory(MOD_BASE_DIRECTORY))
		return;

	// mod system initializes before the first Cbuf_Execute call, which
	// executes commands/convars over the command line. we check for an
	// explicit modsystem debug flag, and set the convar from here.
	if (CommandLine()->CheckParm("-modsystem_debug"))
		modsystem_debug.SetValue(true);

	CUtlVector<CUtlString> modFileList;
	ModSys_FindManifests(modFileList);

	LockModList();

	CUtlVector<CUtlString> duplicateIds;
	FOR_EACH_VEC(modFileList, i)
	{
		if (i == MAX_MODS_TO_LOAD)
		{
			Error(eDLL_T::ENGINE, NO_ERROR, "Exceeded MAX_MODS_TO_LOAD; only %d out of %d mods are loaded.\n",
				MAX_MODS_TO_LOAD, modFileList.Count());
			break;
		}

		// allocate dynamically, so less memory/resources are required when
		// the vector has to grow and reallocate everything. we also got
		// a vector member in the modinstance struct, which would ultimately
		// lead into each item getting copy constructed into the mod list
		// by the 'move' constructor (CUtlVector also doesn't support being
		// nested unless its a pointer).
		CModSystem::ModInstance_t* mod = 
			new CModSystem::ModInstance_t(this, modFileList.Element(i).DirName());

		if (!mod->IsLoaded())
		{
			delete mod;
			continue;
		}

		// The mod ID gets normalized here ('SDK.BaseMod' gets turned into
		// 'SDK_BaseMod'. This ensures that we can generate unique script code
		// callbacks and anything else that might be of interest in the future.
		bool didInsert; // Mod ID's must be unique!
		const UtlHashHandle_t idHandle = m_ModIdHashMap.Insert(mod->id.Replace('.', '_'), &didInsert);

		if (!didInsert)
		{
			// Neither copy is trusted: the first one found is not necessarily the real one.
			Warning(eDLL_T::ENGINE,
				"Mod \"%s\" has ID \"%s\" that was already used by another mod; refusing both...\n",
				mod->name.String(), mod->id.String());

			duplicateIds.AddToTail(mod->id.Replace('.', '_'));
			delete mod;
			continue;
		}

		mod->idHashHandle = idHandle;
		m_ModList.AddToTail(mod);
	}

	FOR_EACH_VEC_BACK(m_ModList, i)
	{
		ModInstance_t* const mod = m_ModList[i];
		const CUtlString normalizedId = mod->id.Replace('.', '_');

		// Same comparison the id map uses: ids that differ only in case are duplicates too.
		bool bDuplicate = false;
		FOR_EACH_VEC(duplicateIds, nDup)
		{
			if (!V_stricmp(duplicateIds[nDup].String(), normalizedId.String()))
			{
				bDuplicate = true;
				break;
			}
		}

		if (!bDuplicate)
			continue;

		m_ModList.Remove(i);
		delete mod;
	}

	// CUtlHash::Remove moves another entry into the freed slot, so removing the
	// refused duplicates one by one would leave a survivor's handle stale.
	RebuildIdHashMap();
	ResolveModList();

	FOR_EACH_VEC(m_ModList, i)
	{
		if (m_ModList[i]->IsEnabled())
			m_ModList[i]->Activate();
	}

	UnlockModList(); // Unlock after to make sure nothing uses it during init.
	InterlockedIncrement(&s_nModListEpoch);
#if !defined(CLIENT_DLL)
	if (ModSystem_DevMode())
		s_platformPluginsSig = ModSys_HashPlatformPlugins();
#endif // !CLIENT_DLL
}

void CModSystem::RebuildIdHashMap(void)
{
	m_ModIdHashMap.Purge();
	FOR_EACH_VEC(m_ModList, i)
	{
		bool didInsert = false;
		m_ModList[i]->idHashHandle = m_ModIdHashMap.Insert(m_ModList[i]->id.Replace('.', '_'), &didInsert);
		Assert(didInsert);
	}
}

//-----------------------------------------------------------------------------
// Dev loop (-moddev): resolved-list summary helpers
//-----------------------------------------------------------------------------
static int ModSys_CountCompileListScripts(const CModSystem::ModInstance_t* const mod)
{
	std::string text;
	if (!mod || !ModSys_ReadManifestText(mod->GetScriptCompileListPath().String(), text))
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

static int ModSys_CountModPaks(const CModSystem::ModInstance_t* const mod)
{
	static const char* const s_pszPakDirs[] = { "paks/win64", "paks/win64_server" };
	int nTotal = 0;
	for (const char* const pszDir : s_pszPakDirs)
	{
		CUtlVector<CUtlString> files;
		if (!ModSystem_ListModFiles(mod, pszDir, ".rpak", files))
			continue;
		nTotal += files.Count();
	}
	return nTotal;
}

static void ModSystem_PrintDevResolvedList()
{
	if (!ModSystem_DevMode())
		return;

	const CUtlVector<CModSystem::ModInstance_t*>& resolved = ModSystem()->GetResolvedModList();
	Msg(eDLL_T::MODSYSTEM, "[MODDEV] resolved load order (%d):\n", resolved.Count());

	int nSafety = 0;
	FOR_EACH_VEC(resolved, i)
	{
		if (++nSafety > MAX_MODS_TO_LOAD)
			break;
		const CModSystem::ModInstance_t* const mod = resolved[i];
		if (!mod)
			continue;
		Msg(eDLL_T::MODSYSTEM, "[MODDEV] order %d: %s\n", i, mod->id.String());
	}

	nSafety = 0;
	FOR_EACH_VEC(resolved, i)
	{
		if (++nSafety > MAX_MODS_TO_LOAD)
			break;
		const CModSystem::ModInstance_t* const mod = resolved[i];
		if (!mod || !mod->IsEnabled())
			continue;

		Msg(eDLL_T::MODSYSTEM,
			"[MODDEV] mod %s realm=%s version=%s scripts=%d wraps=%d dtOverrides=%d dtAppends=%d "
			"locOverrides=%d overrides=%d/%d/%d weaponPatches=%d paks=%d maps=%d\n",
			mod->id.String(), ModSystem_RealmToString(mod->realm), mod->version.String(),
			ModSys_CountCompileListScripts(mod), mod->scriptWraps.Count(),
			mod->datatableOverrides.Count(), mod->datatableAppends.Count(),
			mod->localizationOverrides.Count(), mod->modelOverrides.Count(),
			mod->soundOverrides.Count(), mod->settingOverrides.Count(),
			mod->weaponPatches.Count(), ModSys_CountModPaks(mod), mod->maps.Count());
	}
}

static void ModSys_BuildOverrideTable();

void CModSystem::ResolveModList(void)
{
	CUtlMap<CUtlString, bool> statusEnabled(UtlStringLessFunc);
	CUtlVector<CUtlString> statusOrder;
	LoadModStatusList(statusEnabled, &statusOrder);
	AssignLoadOrder(statusOrder);
	StableSortByLoadOrder();
	ApplyStatusEnabled(statusEnabled);
	if (IsStatusListDirty(statusOrder))
		WriteModStatusList();

	LoadRequiredMods();
	LoadAllowedMods();
	ApplyRealmFilter();
	ResolveHardDependencies();
	SortByDependencies();
	ModSys_BuildOverrideTable();
	ModSystem_PrintDevResolvedList();
}

static bool ModSys_ListedFolder(const CUtlVector<CUtlString>& folders, const char* const pszBase)
{
	FOR_EACH_VEC(folders, i)
	{
		if (!V_stricmp(folders[i].String(), pszBase))
			return true;
	}

	return false;
}

void CModSystem::Rescan(const CUtlVector<CUtlString>& touchedFolders)
{
	if (CommandLine()->CheckParm("-modsystem_disable") || !modsystem_enable.GetBool())
		return;

	CUtlVector<CUtlString> modFileList;
	if (ModSys_IsDirectory(MOD_BASE_DIRECTORY))
		ModSys_FindManifests(modFileList);

	CUtlVector<CUtlString> onDisk;
	FOR_EACH_VEC(modFileList, i)
	{
		CUtlString dir = modFileList[i].DirName();
		dir.AppendSlash('/');
		onDisk.AddToTail(dir);
	}

	LockModList();

	int nRetired = 0;
	FOR_EACH_VEC_BACK(m_ModList, i)
	{
		ModInstance_t* const mod = m_ModList[i];
		if (!ModSys_ListedFolder(touchedFolders, mod->basePath.String())
			&& ModSys_ListedFolder(onDisk, mod->basePath.String()))
		{
			mod->SetState(eModState::LOADED);
			continue;
		}

		m_ModList.Remove(i);
		m_RetiredMods.AddToTail(mod);
		++nRetired;
	}

	int nAdded = 0;
	FOR_EACH_VEC(modFileList, i)
	{
		bool bHave = false;
		FOR_EACH_VEC(m_ModList, j)
		{
			if (!V_stricmp(m_ModList[j]->basePath.String(), onDisk[i].String()))
			{
				bHave = true;
				break;
			}
		}
		if (bHave)
			continue;

		if (m_ModList.Count() >= MAX_MODS_TO_LOAD)
			break;

		ModInstance_t* const mod = new ModInstance_t(this, modFileList[i].DirName());
		if (!mod->IsLoaded())
		{
			delete mod;
			continue;
		}

		const CUtlString normalizedId = mod->id.Replace('.', '_');
		bool bClash = false;
		FOR_EACH_VEC(m_ModList, j)
		{
			if (!V_stricmp(m_ModList[j]->id.Replace('.', '_').String(), normalizedId.String()))
			{
				bClash = true;
				break;
			}
		}

		if (bClash)
		{
			Warning(eDLL_T::MODSYSTEM, "[MOD-RESCAN] '%s' at '%s' reuses an id already loaded; refused\n",
				mod->id.String(), mod->basePath.String());
			delete mod;
			continue;
		}

		m_ModList.AddToTail(mod);
		++nAdded;
	}

	RebuildIdHashMap();
	ResolveModList();

	FOR_EACH_VEC(m_ModList, i)
	{
		ModInstance_t* const mod = m_ModList[i];
		if (!mod->IsEnabled() || mod->activated)
			continue;

		char why[64];
		if (mod->NeedsRestart(why, sizeof(why)))
		{
			mod->SetState(eModState::DISABLED);
			Warning(eDLL_T::MODSYSTEM, "[MOD-RESCAN] '%s' needs a restart (%s); left off for this session\n",
				mod->id.String(), why);
			continue;
		}

		mod->Activate();
	}

	Msg(eDLL_T::MODSYSTEM, "[MOD-RESCAN] %d mods, %d added, %d retired\n", m_ModList.Count(), nAdded, nRetired);
	InterlockedIncrement(&s_nModListEpoch);
	UnlockModList();
}

//-----------------------------------------------------------------------------
// Purpose: -moddev reload of one running map: reparse each existing mod's
//          manifest for scripts, script lists, wraps, weapon files and patches.
//          Surfaces that only boot can change are reported and left as they are.
//-----------------------------------------------------------------------------
void CModSystem::ModDevReload()
{
	if (!ModSystem()->IsEnabled())
	{
		Warning(eDLL_T::MODSYSTEM, "[MODDEV] modsystem is disabled; nothing to reload\n");
		return;
	}

	CUtlVector<CUtlString> modFileList;
	if (ModSys_IsDirectory(MOD_BASE_DIRECTORY))
		ModSys_FindManifests(modFileList);
	CUtlVector<CUtlString> onDisk;
	FOR_EACH_VEC(modFileList, i)
	{
		CUtlString dir = modFileList[i].DirName();
		dir.AppendSlash('/');
		onDisk.AddToTail(dir);
	}

	LockModList();
	int nAdded = 0;
	int nRemoved = 0;
	FOR_EACH_VEC(onDisk, i)
	{
		bool bHave = false;
		FOR_EACH_VEC(m_ModList, j)
		{
			if (!V_stricmp(m_ModList[j]->basePath.String(), onDisk[i].String()))
			{
				bHave = true;
				break;
			}
		}
		if (!bHave)
			++nAdded;
	}
	FOR_EACH_VEC(m_ModList, i)
	{
		bool bHave = false;
		FOR_EACH_VEC(onDisk, j)
		{
			if (!V_stricmp(m_ModList[i]->basePath.String(), onDisk[j].String()))
			{
				bHave = true;
				break;
			}
		}
		if (!bHave)
			++nRemoved;
	}
	if (nAdded || nRemoved)
	{
		Warning(eDLL_T::MODSYSTEM, "[MODDEV] mod list changed on disk (added %d, removed %d); adding or removing a mod needs a restart\n",
			nAdded, nRemoved);
	}

#if !defined(CLIENT_DLL)
	const CUtlString nowPlugins = ModSys_HashPlatformPlugins();
	if (!s_platformPluginsSig.IsEmpty() && nowPlugins != s_platformPluginsSig)
		Warning(eDLL_T::MODSYSTEM, "[MODDEV] platform/plugins changed; plugins need a restart\n");
#endif // !CLIENT_DLL

	int nReloaded = 0;
	int nSafety = 0;
	FOR_EACH_VEC(m_ModList, i)
	{
		if (++nSafety > MAX_MODS_TO_LOAD)
			break;
		ModInstance_t* const mod = m_ModList[i];
		if (!mod || !mod->IsEnabled())
			continue;

		char baseBuf[MAX_PATH];
		V_strncpy(baseBuf, mod->basePath.String(), sizeof(baseBuf));
		V_StripTrailingSlash(baseBuf);
		ModInstance_t* const tmp = new ModInstance_t(this, CUtlString(baseBuf));
		if (!tmp->IsLoaded())
		{
			Warning(eDLL_T::MODSYSTEM, "[MODDEV] '%s' could not be re-read; keeping the running mod\n", mod->id.String());
			delete tmp;
			continue;
		}
		if (V_strcmp(tmp->id.String(), mod->id.String()) != 0 || V_strcmp(tmp->nameSpace.String(), mod->nameSpace.String()) != 0)
		{
			Warning(eDLL_T::MODSYSTEM, "[MODDEV] '%s' changed its id; a restart is needed\n", mod->id.String());
			delete tmp;
			continue;
		}

		std::string restart;
		auto addRestart = [&restart](const char* what)
		{
			if (!restart.empty())
				restart += ", ";
			restart += what;
		};
		if (tmp->sigConVars != mod->sigConVars)
			addRestart("Convars");
		if (tmp->sigSettingsOverrides != mod->sigSettingsOverrides)
			addRestart("settings overrides");
		if (tmp->sigHttpHosts != mod->sigHttpHosts)
			addRestart("HttpHosts");
		if (tmp->sigPaks != mod->sigPaks)
			addRestart("paks");
		if (tmp->sigPlugins != mod->sigPlugins)
			addRestart("plugins");
		if (!restart.empty())
		{
			Warning(eDLL_T::MODSYSTEM, "[MODDEV] '%s' changed %s; a restart is needed to apply it\n",
				mod->id.String(), restart.c_str());
		}

		mod->hasScripts = tmp->hasScripts;
		mod->hasPrecompiledScripts = false;
		mod->scriptWraps.RemoveAll();
		FOR_EACH_VEC(tmp->scriptWraps, w)
		{
			ModInstance_t::ScriptWrap_t& dst = mod->scriptWraps[mod->scriptWraps.AddToTail()];
			dst = tmp->scriptWraps[w];
		}
		mod->weaponPatches.RemoveAll();
		FOR_EACH_VEC(tmp->weaponPatches, w)
		{
			ModInstance_t::WeaponPatch_t& dst = mod->weaponPatches[mod->weaponPatches.AddToTail()];
			dst = tmp->weaponPatches[w];
		}
		mod->weapons.RemoveAll();
		FOR_EACH_VEC(tmp->weapons, w)
			mod->weapons.AddToTail(tmp->weapons[w]);

		if (tmp->sigSettingsOverrides == mod->sigSettingsOverrides)
			mod->settingOverrides = tmp->settingOverrides;
		if (tmp->sigHttpHosts == mod->sigHttpHosts)
			mod->httpHosts = tmp->httpHosts;

		delete tmp;
		++nReloaded;
	}

	ModSys_BuildOverrideTable();
	UnlockModList();
	Msg(eDLL_T::MODSYSTEM, "[MODDEV] reloaded %d mod(s)\n", nReloaded);
}

#if !defined(CLIENT_DLL)
void ModSystem_ModDevReloadFrame()
{
	if (InterlockedExchange(&s_nModDevReload, 0) == 0)
		return;
	if (!ModSystem_DevMode())
		return;
	if (!g_pServer || !g_pServer->IsActive() || !g_pHostState || !g_pHostState->m_bActiveGame
		|| g_pHostState->m_iCurrentState != HostStates_t::HS_RUN
		|| !g_pHostState->m_levelName[0] || !V_stricmp(g_pHostState->m_levelName, "no_map"))
	{
		Warning(eDLL_T::MODSYSTEM, "[MODDEV] moddev_reload refused: no map is running\n");
		return;
	}
	if (!v_HostState_ChangeLevelMP)
	{
		Warning(eDLL_T::MODSYSTEM, "[MODDEV] changelevel path unresolved; map not restarted\n");
		return;
	}
	char szMap[MAX_MAP_NAME_HOST];
	V_strncpy(szMap, g_pHostState->m_levelName, sizeof(szMap));
	ModSystem()->ModDevReload();
	WeaponKVDisk_DropCache();
	if (WeaponParse_LoadServerData && g_serverFrameMutex)
	{
		g_serverFrameMutex->Lock();
		WeaponParse_LoadServerData(true);
		g_serverFrameMutex->Unlock();
	}
	else
		Warning(eDLL_T::MODSYSTEM, "[MODDEV] weapon parse unresolved; weapon edits need a restart\n");
	Msg(eDLL_T::MODSYSTEM, "[MODDEV] restarting map '%s'\n", szMap);
	v_HostState_ChangeLevelMP(szMap, "");
}
#else
void ModSystem_ModDevReloadFrame()
{
}
#endif // !CLIENT_DLL

//-----------------------------------------------------------------------------
// Purpose: shutdown the mod system
// Input  :
//-----------------------------------------------------------------------------
void CModSystem::Shutdown()
{
	AUTO_LOCK(m_ModListMutex);
	m_ResolvedModList.RemoveAll();
	m_ModList.PurgeAndDeleteElements(); // clear all allocated mod instances.
	m_RetiredMods.PurgeAndDeleteElements();
	m_ModIdHashMap.Purge();
}

//-----------------------------------------------------------------------------
// Purpose: returns whether the mod system is enabled
//-----------------------------------------------------------------------------
bool CModSystem::IsEnabled() const
{
	return modsystem_enable.GetBool();
}

void CModSystem::ApplyStatusEnabled(const CUtlMap<CUtlString, bool>& enabledList)
{
	int nSafety = 0;
	FOR_EACH_VEC(m_ModList, i)
	{
		if (++nSafety > MAX_MODS_TO_LOAD)
			break;

		ModInstance_t* const mod = m_ModList[i];
		Assert(mod->IsLoaded());

		const bool bListed = enabledList.HasElement(mod->id) ||
			enabledList.HasElement(GetNormalizedModID(mod));

		if (!bListed)
		{
			if (modsystem_debug.GetBool())
			{
				Msg(eDLL_T::ENGINE, "Mod '%s'(\"%s\") does not exist in '%s'; enabling...\n",
					mod->name.String(), mod->id.String(), MOD_STATUS_LIST_FILE);
			}

			mod->userEnabled = true;
			mod->SetState(eModState::ENABLED);
		}
		else
		{
			bool bEnabled = false;
			if (enabledList.HasElement(mod->id))
				bEnabled = enabledList.FindElement(mod->id, false);
			else
				bEnabled = enabledList.FindElement(GetNormalizedModID(mod), false);

			mod->userEnabled = bEnabled;
			mod->SetState(mod->userEnabled ? eModState::ENABLED : eModState::DISABLED);

			if (modsystem_debug.GetBool())
			{
				Msg(eDLL_T::ENGINE, "Mod '%s'(\"%s\") exists in '%s' and is %s.\n",
					mod->name.String(), mod->id.String(), MOD_STATUS_LIST_FILE, ModSystem_StateToString(mod->state));
			}
		}
	}
}

bool CModSystem::IsStatusListDirty(const CUtlVector<CUtlString>& statusOrder) const
{
	if (m_ModList.Count() != statusOrder.Count())
		return true;

	int nSafety = 0;
	FOR_EACH_VEC(m_ModList, i)
	{
		if (++nSafety > MAX_MODS_TO_LOAD)
			return true;

		const ModInstance_t* const pMod = m_ModList[i];
		const char* const pszFileId = statusOrder[i].String();
		if (V_stricmp(pMod->id.String(), pszFileId) != 0 &&
			V_stricmp(GetNormalizedModID(pMod).String(), pszFileId) != 0)
		{
			return true;
		}
	}

	return false;
}

//-----------------------------------------------------------------------------
// Purpose: loads the mod status file from the disk
// Input  : &enabledList - 
//-----------------------------------------------------------------------------
void CModSystem::LoadModStatusList(CUtlMap<CUtlString, bool>& enabledList, CUtlVector<CUtlString>* pOrderOut)
{
	if (pOrderOut)
		pOrderOut->RemoveAll();

	if (!ModSys_FileExists(MOD_STATUS_LIST_FILE))
		return;

	KeyValues* const pModList = ModSys_LoadKeyValues(MOD_STATUS_LIST_FILE);

	if (!pModList)
		return;

	int nSafety = 0;
	for (KeyValues* pSubKey = pModList->GetFirstSubKey();
		pSubKey != nullptr; pSubKey = pSubKey->GetNextKey())
	{
		if (++nSafety > MAX_MODS_TO_LOAD)
			break;

		const char* const pszName = pSubKey->GetName();
		if (!pszName || !pszName[0])
			continue;

		enabledList.Insert(pszName, pSubKey->GetBool());
		if (pOrderOut)
			pOrderOut->AddToTail(pszName);
	}

	pModList->DeleteThis();
}

//-----------------------------------------------------------------------------
// Purpose: loads required mods from a separate file
//-----------------------------------------------------------------------------
void CModSystem::LoadRequiredMods()
{
	m_RequiredMods.RemoveAll();
	if (!ModSys_FileExists(MOD_REQUIRED_LIST_FILE))
		return;

	KeyValues* const pReqList = ModSys_LoadKeyValues(MOD_REQUIRED_LIST_FILE);
	if (!pReqList)
		return;

	for (KeyValues* pSubKey = pReqList->GetFirstSubKey(); pSubKey != nullptr; pSubKey = pSubKey->GetNextKey())
	{
		if (m_RequiredMods.Count() >= MAX_MODS_TO_LOAD)
			break;
		const char* id = pSubKey->GetName();
		if (ModSystem_ModIDHasValidShape(id))
			m_RequiredMods.AddToTail(id);
	}

	pReqList->DeleteThis();
}

//-----------------------------------------------------------------------------
// Purpose: loads allowed mods from a separate file
//-----------------------------------------------------------------------------
void CModSystem::LoadAllowedMods()
{
	m_AllowedMods.RemoveAll();
	if (!ModSys_FileExists(MOD_ALLOWED_LIST_FILE))
		return;

	KeyValues* const pAllowList = ModSys_LoadKeyValues(MOD_ALLOWED_LIST_FILE);

	if (!pAllowList)
		return;

	for (KeyValues* pSubKey = pAllowList->GetFirstSubKey(); pSubKey != nullptr; pSubKey = pSubKey->GetNextKey())
	{
		if (m_AllowedMods.Count() >= MAX_MODS_TO_LOAD)
			break;
		const char* id = pSubKey->GetName();
		if (ModSystem_ModIDHasValidShape(id))
			m_AllowedMods.AddToTail(id);
	}

	pAllowList->DeleteThis();
}

//-----------------------------------------------------------------------------
// Purpose: writes the mod status file to the disk
//-----------------------------------------------------------------------------
void CModSystem::WriteModStatusList()
{
	KeyValues kv("ModList");
	LockModList();

	int nSafety = 0;
	FOR_EACH_VEC(m_ModList, i)
	{
		if (++nSafety > MAX_MODS_TO_LOAD)
			break;

		const ModInstance_t* mod = m_ModList[i];
		bool enabled = false;

		if (mod->userEnabled)
			enabled = true;

		kv.SetBool(mod->id.String(), enabled);
	}

	UnlockModList();

	CUtlBuffer buf = CUtlBuffer(ssize_t(0), 0, CUtlBuffer::TEXT_BUFFER);
	kv.RecursiveSaveToFile(buf, 0);

	if (!ModSys_WriteFile(MOD_STATUS_LIST_FILE, buf))
	{
		Error(eDLL_T::ENGINE, NO_ERROR, "Failed to write mod status list '%s'.\n", MOD_STATUS_LIST_FILE);
		return;
	}
}

bool CModSystem::StageUserList(const char* const* pIds, const bool* pEnabled, const int nCount)
{
	if (!pIds || !pEnabled || nCount <= 0 || nCount > MAX_MODS_TO_LOAD)
		return false;

	LockModList();

	CUtlVector<ModInstance_t*> picked;
	for (int i = 0; i < nCount; ++i)
	{
		if (!pIds[i] || !ModSystem_ModIDHasValidShape(pIds[i]))
		{
			UnlockModList();
			return false;
		}

		ModInstance_t* const pMod = FindModById(pIds[i]);
		if (!pMod)
		{
			UnlockModList();
			return false;
		}

		int nDup = 0;
		FOR_EACH_VEC(picked, j)
		{
			if (++nDup > MAX_MODS_TO_LOAD)
				break;
			if (picked[j] == pMod)
			{
				UnlockModList();
				return false;
			}
		}

		picked.AddToTail(pMod);
	}

	for (int i = 0; i < nCount; ++i)
		picked[i]->userEnabled = pEnabled[i];

	CUtlVector<ModInstance_t*> next;
	for (int i = 0; i < nCount; ++i)
		next.AddToTail(picked[i]);

	int nSafety = 0;
	FOR_EACH_VEC(m_ModList, i)
	{
		if (++nSafety > MAX_MODS_TO_LOAD)
			break;

		ModInstance_t* const pMod = m_ModList[i];
		bool bHave = false;
		int nInner = 0;
		FOR_EACH_VEC(picked, j)
		{
			if (++nInner > MAX_MODS_TO_LOAD)
				break;
			if (picked[j] == pMod)
			{
				bHave = true;
				break;
			}
		}

		if (!bHave)
			next.AddToTail(pMod);
	}

	m_ModList.RemoveAll();
	nSafety = 0;
	FOR_EACH_VEC(next, i)
	{
		if (++nSafety > MAX_MODS_TO_LOAD)
			break;
		m_ModList.AddToTail(next[i]);
	}

	UnlockModList();
	WriteModStatusList();
	return true;
}

bool CModSystem::WriteStatusListRaw(const char* const* pIds, const bool* pEnabled, const int nCount)
{
	if (!pIds || !pEnabled || nCount <= 0 || nCount > MAX_MODS_TO_LOAD)
		return false;

	KeyValues kv("ModList");
	for (int i = 0; i < nCount; ++i)
	{
		if (!pIds[i] || !ModSystem_ModIDHasValidShape(pIds[i]))
			return false;

		kv.SetBool(pIds[i], pEnabled[i]);
	}

	CUtlBuffer buf = CUtlBuffer(ssize_t(0), 0, CUtlBuffer::TEXT_BUFFER);
	kv.RecursiveSaveToFile(buf, 0);
	return ModSys_WriteFile(MOD_STATUS_LIST_FILE, buf);
}

//-----------------------------------------------------------------------------
// Purpose: returns the normalized mod ID for the given mod instance
// Input  : *mod - 
// Output : normalized mod ID (i.e. SDK.BaseMod gets returned as SDK_BaseMod)
//-----------------------------------------------------------------------------
const CUtlString& CModSystem::GetNormalizedModID(const ModInstance_t* const mod) const
{
	return m_ModIdHashMap[mod->idHashHandle];
}

//-----------------------------------------------------------------------------
// Purpose: 
// Input  : *_parentClass - 
//          &_basePath    - 
//-----------------------------------------------------------------------------
static uint64_t ModSys_FnvUpdate(uint64_t h, const void* data, const size_t n)
{
	const uint8_t* p = static_cast<const uint8_t*>(data);
	for (size_t i = 0; i < n; ++i)
	{
		h ^= p[i];
		h *= 1099511628211ULL;
	}
	return h;
}

static uint64_t ModSys_FnvString(uint64_t h, const char* s)
{
	if (s)
		h = ModSys_FnvUpdate(h, s, strlen(s));
	const char sep = '\n';
	return ModSys_FnvUpdate(h, &sep, 1);
}

static uint64_t ModSys_HashKeyValues(uint64_t h, KeyValues* kv)
{
	if (!kv)
		return ModSys_FnvString(h, "(none)");
	for (KeyValues* pSub = kv->GetFirstSubKey(); pSub; pSub = pSub->GetNextKey())
	{
		h = ModSys_FnvString(h, pSub->GetName());
		h = ModSys_FnvString(h, pSub->GetString());
		h = ModSys_HashKeyValues(h, pSub);
	}
	return h;
}

static CUtlString ModSys_HashString(uint64_t h)
{
	char sz[32];
	_snprintf_s(sz, sizeof(sz), _TRUNCATE, "%016llx", static_cast<unsigned long long>(h));
	return CUtlString(sz);
}

static uint64_t ModSys_HashDir(uint64_t h, const char* const pszRelDir, const int nDepth, int& nFiles)
{
	if (!pszRelDir || nDepth > MOD_MAX_SCAN_DEPTH || nFiles > MOD_MAX_OWNED_FILES)
		return h;
	char relGlob[MAX_PATH * 2];
	if (_snprintf_s(relGlob, sizeof(relGlob), _TRUNCATE, "%s/*", pszRelDir) <= 0)
		return h;
	char absGlob[MAX_PATH * 2];
	if (!ModSys_AbsPath(relGlob, absGlob, sizeof(absGlob)))
		return h;
	WIN32_FIND_DATAA fd;
	const HANDLE hFind = FindFirstFileA(absGlob, &fd);
	if (hFind == INVALID_HANDLE_VALUE)
		return h;
	do
	{
		if (fd.cFileName[0] == '.' || (fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT))
			continue;
		if (++nFiles > MOD_MAX_OWNED_FILES)
			break;
		char relChild[MAX_PATH * 2];
		if (_snprintf_s(relChild, sizeof(relChild), _TRUNCATE, "%s/%s", pszRelDir, fd.cFileName) <= 0)
			continue;
		h = ModSys_FnvString(h, fd.cFileName);
		if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
		{
			h = ModSys_HashDir(h, relChild, nDepth + 1, nFiles);
			continue;
		}
		h = ModSys_FnvUpdate(h, &fd.nFileSizeLow, sizeof(fd.nFileSizeLow));
		h = ModSys_FnvUpdate(h, &fd.nFileSizeHigh, sizeof(fd.nFileSizeHigh));
		h = ModSys_FnvUpdate(h, &fd.ftLastWriteTime, sizeof(fd.ftLastWriteTime));
	} while (FindNextFileA(hFind, &fd));
	FindClose(hFind);
	return h;
}

static CUtlString ModSys_HashDirRel(const CUtlString& basePath, const char* const pszSub)
{
	char rel[MAX_PATH * 2];
	if (_snprintf_s(rel, sizeof(rel), _TRUNCATE, "%s%s", basePath.String(), pszSub) <= 0)
		return CUtlString();
	int nFiles = 0;
	return ModSys_HashString(ModSys_HashDir(1469598103934665603ULL, rel, 0, nFiles));
}

static uint64_t ModSys_HashOverrideList(uint64_t h, const CUtlVector<CModSystem::ModInstance_t::Override_t>& list)
{
	for (int i = 0; i < list.Count(); ++i)
	{
		h = ModSys_FnvString(h, list[i].stock.String());
		h = ModSys_FnvString(h, list[i].mod.String());
	}
	return h;
}

static CUtlString ModSys_HashStrings(const CUtlVector<CUtlString>& list)
{
	uint64_t h = 1469598103934665603ULL;
	for (int i = 0; i < list.Count(); ++i)
		h = ModSys_FnvString(h, list[i].String());
	return ModSys_HashString(h);
}

static CUtlString ModSys_HashSettingOverrides(const CModSystem::ModInstance_t& mod)
{
	uint64_t h = 1469598103934665603ULL;
	h = ModSys_HashOverrideList(h, mod.settingOverrides);
	h = ModSys_FnvString(h, ModSys_HashDirRel(mod.basePath, "settings").String());
	return ModSys_HashString(h);
}

static CUtlString ModSys_HashConVars(KeyValues* settingsKV)
{
	uint64_t h = 1469598103934665603ULL;
	KeyValues* const pConVars = settingsKV ? settingsKV->FindKey("ConVars") : nullptr;
	h = ModSys_HashKeyValues(h, pConVars);
	return ModSys_HashString(h);
}

static void ModSys_ComputeReloadSignatures(CModSystem::ModInstance_t& mod)
{
	mod.sigConVars = ModSys_HashConVars(mod.settingsKV);
	mod.sigSettingsOverrides = ModSys_HashSettingOverrides(mod);
	mod.sigHttpHosts = ModSys_HashStrings(mod.httpHosts);
	uint64_t h = 1469598103934665603ULL;
	int nFiles = 0;
	char rel[MAX_PATH * 2];
	if (_snprintf_s(rel, sizeof(rel), _TRUNCATE, "%spaks/win64", mod.basePath.String()) > 0)
		h = ModSys_HashDir(h, rel, 0, nFiles);
	if (_snprintf_s(rel, sizeof(rel), _TRUNCATE, "%spaks/win64_server", mod.basePath.String()) > 0)
		h = ModSys_HashDir(h, rel, 0, nFiles);
	mod.sigPaks = ModSys_HashString(h);
	mod.sigPlugins = ModSys_HashDirRel(mod.basePath, "plugins");
}

static CUtlString ModSys_HashPlatformPlugins()
{
	int nFiles = 0;
	return ModSys_HashString(ModSys_HashDir(1469598103934665603ULL, "platform/plugins", 0, nFiles));
}

CModSystem::ModInstance_t::ModInstance_t(CModSystem* const _parentClass, const CUtlString& _basePath, const bool bProbe)
{
	parentClass = _parentClass;
	settingsKV = nullptr;

	hasSearchPath = false;
	hasPrecompiledScripts = false;
	hasScripts = false;
	userEnabled = false;
	activated = false;
	probe = bProbe;
	loadOrder = INT_MAX;
	realm = MOD_REALM_BOTH;

	basePath = _basePath;
	basePath.AppendSlash('/');

	SetState(eModState::LOADING);

	if (!ParseSettings())
	{
		SetState(eModState::UNLOADED);
		return;
	}

	if (!ParseRequiredFeatures() || !ParseMaps() || !ParseWeapons() || !ParseItemFlavors() || !ParseOverrides() || !ParseWeaponPatches() || !ParseAISettings() || !ParseRigExtend() || !ParseScriptWraps()
		|| !ParseHttpHosts() || !ParseConstants() || !VerifyOwnedFiles() || !VerifyScriptWraps())
	{
		SetState(eModState::UNLOADED);
		return;
	}

	// parse any additional info from mod.vdf
	ParseLocalizationFiles();

	if (ModSystem_DevMode())
		ModSys_ComputeReloadSignatures(*this);

	SetState(eModState::LOADED);
}

//-----------------------------------------------------------------------------
// Purpose: registers what an enabled mod contributes to the engine; runs only
//          once the mod has survived dedup and enable/dependency resolution
//-----------------------------------------------------------------------------
void CModSystem::ModInstance_t::Activate()
{
	if (probe || activated)
		return;

	activated = true;
	ParseConVars();

	// add mod folder to search paths so files can be easily loaded from here
	// [rexx]: maybe this isn't ideal as the only way of finding the mod's files,
	//         as there may be name clashes in files where the engine
	//         won't really care about the input file name. it may be better to,
	//         where possible, request files by file path relative to root
	//         (i.e. including platform/mods/{mod}/)
	// [amos]: it might be better to pack core files into the VPK, and disable
	//         the filesystem cache to disk reroute to avoid the file name
	//         clashing problems, research required.
#if !defined(CLIENT_DLL)
	FileSystem()->AddSearchPath(basePath.String(), "GAME", SearchPathAdd_t::PATH_ADD_TO_TAIL);
	hasSearchPath = true;
#endif // !CLIENT_DLL
}

//-----------------------------------------------------------------------------
// Purpose:
//-----------------------------------------------------------------------------
CModSystem::ModInstance_t::~ModInstance_t()
{
#if !defined(CLIENT_DLL)
	if (hasSearchPath)
		FileSystem()->RemoveSearchPath(basePath.String(), "GAME");
#endif // !CLIENT_DLL

	// ConVars point into settingsKV strings; unlink them before it goes.
	FOR_EACH_VEC(conVars, i)
	{
		ConVar* const cvar = conVars.Element(i);
		cvar->Shutdown(); // Removes it from the linked list.

		delete cvar;
	}

	if (settingsKV)
		delete settingsKV;
}

//-----------------------------------------------------------------------------
// Purpose: returns whether pak loading should happen for current playlist
// Input  : *targetPlaylist - 
// Output : true if we should load, false otherwise
//-----------------------------------------------------------------------------
bool CModSystem::ModInstance_t::ShouldLoadPaks(const char* const targetPlaylist) const
{
	Assert(settingsKV);
	const KeyValues* const pPlaylistsKV = settingsKV->FindKey("PakLoadOnPlaylists");

	// If the pak load filter is empty or absent, return true as that means no
	// filter should be applied here.
	if (!pPlaylistsKV || !pPlaylistsKV->GetFirstSubKey())
		return true;

	for (KeyValues* pSubKey = pPlaylistsKV->GetFirstSubKey();
		pSubKey != nullptr; pSubKey = pSubKey->GetNextKey())
	{
		if (!pSubKey->GetBool())
			continue; // Pak load is disabled on this mode.

		if (V_strcmp(pSubKey->GetName(), targetPlaylist) == 0)
			return true;
	}

	// Current playlist not found in filter, paks shouldn't be loaded.
	return false;
}

//-----------------------------------------------------------------------------
// Purpose: gets a keyvalue from settings KV, and logs an error on failure
// Input  : *settingsPath - 
//          *key          - 
// Output : pointer to KeyValues object
//-----------------------------------------------------------------------------
KeyValues* CModSystem::ModInstance_t::GetSettingsKeyRequired(
	const char* settingsPath, const char* key) const
{
	KeyValues* const pKeyValue = settingsKV->FindKey(key);

	if (!pKeyValue)
	{
		Error(eDLL_T::ENGINE, NO_ERROR,
			"Mod settings \"%s\" is missing key \"%s\" which is required; skipping...\n",
			settingsPath, key);

		return nullptr;
	}

	return pKeyValue;
}

//-----------------------------------------------------------------------------
// Purpose: gets a string value from settings KV, and logs an error on failure
// Input  : *mod          - 
//          *settingsPath - 
//          *key          - 
//          &out          - 
// Output : true on success, false otherwise
//-----------------------------------------------------------------------------
static bool ModSystem_GetSettingsKeyValueString(CModSystem::ModInstance_t* const mod, const char* settingsPath, const char* const key, CUtlString& out)
{
	KeyValues* const pKeyValue = mod->GetSettingsKeyRequired(settingsPath, key);

	if (!pKeyValue)
		return false;

	const char* const value = pKeyValue->GetString();

	if (!value[0])
	{
		Error(eDLL_T::ENGINE, NO_ERROR,
			"Mod settings \"%s\" contains key \"%s\" with no value; skipping...\n",
			settingsPath, key);

		return false;
	}

	out = value;
	return true;
}

#define MIN_MOD_ID_LENGTH 4
#define MAX_MOD_ID_LENGTH 32
#define MOD_ATTESTATION_PAYLOAD_MAX 224

static bool ModSystem_ModIDHasValidShape(const char* const pModId)
{
	if (!pModId || !pModId[0])
		return false;

	const size_t nLen = V_strlen(pModId);
	if (nLen < MIN_MOD_ID_LENGTH || nLen > MAX_MOD_ID_LENGTH)
		return false;

	const char chFirst = pModId[0];
	if (!((chFirst >= 'A' && chFirst <= 'Z') || (chFirst >= 'a' && chFirst <= 'z')))
		return false;

	const size_t nPos = strspn(pModId, "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789._");
	return pModId[nPos] == '\0';
}

//-----------------------------------------------------------------------------
// Purpose: make sure mod ID's are valid (version numbers for example shouldn't
//          be used inside mod ID's since we have a dedicated "version" field
//          for this. Mod ID's are also used to generate the script entry point
//          callback names, and in the future they can be used for even more
//          automation to significantly reduce the surface area for user error.
//-----------------------------------------------------------------------------
static bool ModSystem_ValidateModID(const CUtlString& modId, const char* const settingsPath)
{
	const ssize_t modIdLength = modId.Length();
	const char* const pModId = modId.String();

	if (modIdLength < MIN_MOD_ID_LENGTH)
	{
		Error(eDLL_T::ENGINE, NO_ERROR, "Mod settings \"%s\" has ID \"%s\" with length %zd, however the minimum length is %zd; skipping...\n",
			settingsPath, pModId, modIdLength, (ssize_t)MIN_MOD_ID_LENGTH);

		return false;
	}

	if (modIdLength > MAX_MOD_ID_LENGTH)
	{
		Error(eDLL_T::ENGINE, NO_ERROR, "Mod settings \"%s\" has ID \"%s\" with length %zd, however the maximum length is %zd; skipping...\n",
			settingsPath, pModId, modIdLength, (ssize_t)MAX_MOD_ID_LENGTH);

		return false;
	}

	const char chFirst = pModId[0];
	if (!((chFirst >= 'A' && chFirst <= 'Z') || (chFirst >= 'a' && chFirst <= 'z')))
	{
		Error(eDLL_T::ENGINE, NO_ERROR, "Mod settings \"%s\" has ID \"%s\" that does not start with a letter; skipping...\n",
			settingsPath, pModId);

		return false;
	}

	const size_t pos = strspn(pModId, "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789._");
	const bool hasInvalidChars = pModId[pos] != '\0';

	if (hasInvalidChars)
	{
		Error(eDLL_T::ENGINE, NO_ERROR, "Mod settings \"%s\" has ID \"%s\" containing disallowed characters. ID's can only contain letters, digits, periods (.) and underscores (_), and must start with a letter; skipping...\n",
			settingsPath, pModId);

		return false;
	}

	return true;
}

//-----------------------------------------------------------------------------
// Purpose: loads the settings KV and parses the main values
// Output : true on success, false otherwise
//-----------------------------------------------------------------------------
bool CModSystem::ModInstance_t::ParseSettings()
{
	const CUtlString settingsPath = basePath + MOD_SETTINGS_FILE;
	const char* const pSettingsPath = settingsPath.String();

	settingsKV = ModSys_LoadKeyValues(pSettingsPath);

	if (!settingsKV)
	{
		Error(eDLL_T::ENGINE, NO_ERROR,
			"Failed to parse mod settings \"%s\"; skipping...\n", pSettingsPath);
		return false;
	}

	// "author" "MyName"
	if (!ModSystem_GetSettingsKeyValueString(this, pSettingsPath, "author", author))
		return false;

	// "name" "An R5Flowstate Mod"
	if (!ModSystem_GetSettingsKeyValueString(this, pSettingsPath, "name", name))
		return false;

	// "id" "r5flowstate.TestMod"
	if (!ModSystem_GetSettingsKeyValueString(this, pSettingsPath, "id", id))
		return false;

	if (!ModSystem_ValidateModID(id, pSettingsPath))
		return false;

	nameSpace = id.Replace('.', '_');
	nameSpace.ToLower();

	if (V_strstr(nameSpace.String(), MOD_NAMESPACE_SEPARATOR))
	{
		Error(eDLL_T::ENGINE, NO_ERROR,
			"Mod settings \"%s\" has ID \"%s\", which reads as '%s' in file names and would be ambiguous; skipping...\n",
			pSettingsPath, id.String(), MOD_NAMESPACE_SEPARATOR);
		return false;
	}

	// "description" "This mod does X and Y using Z"
	if (!ModSystem_GetSettingsKeyValueString(this, pSettingsPath, "description", description))
		return false;

	// "version" "1.0.0"
	if (!ModSystem_GetSettingsKeyValueString(this, pSettingsPath, "version", version))
		return false;

	const char* const pszRealm = settingsKV->GetString("realm", "both");
	if (!V_stricmp(pszRealm, "client"))
		realm = MOD_REALM_CLIENT;
	else if (!V_stricmp(pszRealm, "server"))
		realm = MOD_REALM_SERVER;
	else if (!V_stricmp(pszRealm, "both"))
		realm = MOD_REALM_BOTH;
	else
	{
		Warning(eDLL_T::MODSYSTEM, "[MOD-LOAD] '%s' has unrecognized realm '%s'; defaulting to both\n",
			id.String(), pszRealm);
		realm = MOD_REALM_BOTH;
	}

	hasScripts = ModSys_FileExists(GetScriptCompileListPath().String());

	ParseDependencies();

	return true;
}

//-----------------------------------------------------------------------------
// Purpose: parses and registers convars listed in settings KV
//-----------------------------------------------------------------------------
void CModSystem::ModInstance_t::ParseConVars()
{
	Assert(settingsKV);
	const KeyValues* pConVars = settingsKV->FindKey("ConVars");

	if (!pConVars)
		return;

	int nDeclared = 0;
	int nSettings = 0;
	for (KeyValues* pSubKey = pConVars->GetFirstSubKey();
		pSubKey != nullptr; pSubKey = pSubKey->GetNextKey())
	{
		// Each one is a global registration that every later convar lookup walks.
		if (++nDeclared > MOD_MAX_CONVARS)
		{
			Warning(eDLL_T::MODSYSTEM, "[MOD-LOAD] '%s' declares more than %d ConVars; rest ignored\n",
				id.String(), MOD_MAX_CONVARS);
			break;
		}

		const char* pszName = pSubKey->GetName();
		const char* pszFlagsString = pSubKey->GetString("flags", "NONE");
		const char* pszHelpString = pSubKey->GetString("helpText");
		const char* pszUsageString = pSubKey->GetString("usageText");

		KeyValues* pValues = pSubKey->FindKey("Values");

		const char* pszDefaultValue = "0";
		bool bMin = false;
		bool bMax = false;
		float fMin = 0.f;
		float fMax = 0.f;

		if (pValues)
		{
			pszDefaultValue = pValues->GetString("default", "0");

			// minimum cvar value
			if (pValues->FindKey("min"))
			{
				bMin = true; // has min value
				fMin = pValues->GetFloat("min", 0.f);
			}

			// maximum cvar value
			if (pValues->FindKey("max"))
			{
				bMax = true; // has max value
				fMax = pValues->GetFloat("max", 1.f);
			}
		}

		// Archived values are written back into cfg files as "name \"value\"" lines.
		if (strpbrk(pszDefaultValue, "\"\r\n") || strpbrk(pszName, "\"\r\n \t;"))
		{
			Warning(eDLL_T::MODSYSTEM, "[MOD-LOAD] '%s' convar '%s' has a quote, separator or line break in its name or default; skipped\n",
				id.String(), pszName);
			continue;
		}

		int flags;
		if (ConVar_ParseFlagString(pszFlagsString, flags, pszName))
		{
			// Mods may not declare convars the server or network can drive.
			flags &= (FCVAR_ARCHIVE | FCVAR_ARCHIVE_PLAYERPROFILE | FCVAR_RELEASE | FCVAR_CHEAT
				| FCVAR_HIDDEN | FCVAR_DEVELOPMENTONLY | FCVAR_CLIENTDLL);

			// ConVar::Create treats both archive kinds together as fatal; a mod gets a refusal instead.
			if ((flags & (FCVAR_ARCHIVE | FCVAR_ARCHIVE_PLAYERPROFILE)) == (FCVAR_ARCHIVE | FCVAR_ARCHIVE_PLAYERPROFILE))
			{
				Warning(eDLL_T::MODSYSTEM, "[MOD-LOAD] '%s' convar '%s' sets both ARCHIVE and ARCHIVE_PLAYERPROFILE; skipped\n",
					id.String(), pszName);
				continue;
			}

			{
				ModSettingRaw_t raw;
				raw.flags = flags;
				raw.helpText = pszHelpString ? pszHelpString : "";
				raw.defaultValue = pszDefaultValue ? pszDefaultValue : "";
				raw.hasMin = bMin;
				raw.hasMax = bMax;
				raw.min = fMin;
				raw.max = fMax;
				raw.label = pszName;
				bool bBadBlock = false;
				if (KeyValues* const pSetting = pSubKey->FindKey("Setting"))
				{
					if (pSetting->GetFirstSubKey() == nullptr)
					{
						if (strcmp(pSetting->GetString(), "0") != 0)
						{
							bBadBlock = true;
							Warning(eDLL_T::MODSYSTEM, "[MOD-LOAD] '%s' convar '%s' setting dropped: Setting must be a block or 0\n",
								id.String(), pszName);
						}
					}
					else
					{
						raw.hasBlock = true;
						raw.label = pSetting->GetString("label", "");
						raw.category = pSetting->GetString("category", "");
						raw.type = pSetting->GetString("type", "");
						raw.step = pSetting->GetString("step", "");
						raw.options = pSetting->GetString("options", "");
						raw.order = pSetting->GetString("order", "");
					}
				}
				if (!bBadBlock)
				{
					ModSetting_t setting;
					std::string reason;
					const ModSettingStatus_e status = ModSetting_Validate(raw, setting, reason);
					if (status == MOD_SETTING_OK)
					{
						if (nSettings >= static_cast<int>(MOD_SETTING_PER_MOD_MAX))
						{
							Warning(eDLL_T::MODSYSTEM, "[MOD-LOAD] '%s' convar '%s' setting dropped: more than %zu settings\n",
								id.String(), pszName, MOD_SETTING_PER_MOD_MAX);
						}
						else
							++nSettings;
					}
					else if (status == MOD_SETTING_BAD)
					{
						Warning(eDLL_T::MODSYSTEM, "[MOD-LOAD] '%s' convar '%s' setting dropped: %s\n",
							id.String(), pszName, reason.c_str());
					}
				}
			}

			// Engine, stub, or another mod already owns this name. The
			// listing is a create-if-absent fallback, not a second owner.
			if (g_pCVar->FindCommandBase(pszName) != nullptr)
				continue;

			ConVar* cvar = new ConVar(pszName, pszDefaultValue, flags, pszHelpString, bMin, fMin, bMax, fMax, nullptr, pszUsageString);

			if (!cvar)
			{
				// Quit as we ran out of memory.
				Error(eDLL_T::ENGINE, EXIT_FAILURE, "Failed to register ConVar \"%s\" for mod '%s'(\"%s\"); allocation failure.\n",
					pszName, name.String(), id.String());

				return;
			}

			conVars.AddToTail(cvar);
		}
	}
}

//-----------------------------------------------------------------------------
// Purpose: parses hard dependencies and soft LoadAfter ids from settings KV
//-----------------------------------------------------------------------------
void CModSystem::ModInstance_t::ParseDependencies()
{
	Assert(settingsKV);

	const char* const pszKeys[2] = { "Dependencies", "LoadAfter" };
	CUtlVector<CUtlString>* const pOut[2] = { &dependencies, &loadAfter };

	for (int nKey = 0; nKey < 2; ++nKey)
	{
		const KeyValues* const pKey = settingsKV->FindKey(pszKeys[nKey]);
		if (!pKey)
			continue;

		for (KeyValues* pSubKey = pKey->GetFirstSubKey();
			pSubKey != nullptr; pSubKey = pSubKey->GetNextKey())
		{
			const char* const pszEntry = pSubKey->GetName();
			if (!ModSystem_ModIDHasValidShape(pszEntry))
			{
				Warning(eDLL_T::MODSYSTEM, "[MOD-LOAD] '%s' dropped malformed %s id '%s'\n",
					id.String(), pszKeys[nKey], pszEntry ? pszEntry : "");
				continue;
			}

			if (!pSubKey->GetBool())
				continue;

			bool bDup = false;
			FOR_EACH_VEC(*pOut[nKey], nExist)
			{
				if (!V_stricmp((*pOut[nKey])[nExist].String(), pszEntry))
				{
					bDup = true;
					break;
				}
			}

			if (bDup)
				continue;

			if (pOut[nKey]->Count() >= MOD_MAX_DEPENDENCIES)
			{
				Warning(eDLL_T::MODSYSTEM, "[MOD-LOAD] '%s' declares more than %d %s; rest dropped\n",
					id.String(), MOD_MAX_DEPENDENCIES, pszKeys[nKey]);
				break;
			}

			pOut[nKey]->AddToTail(pszEntry);
		}
	}
}

//-----------------------------------------------------------------------------
// Purpose: refuses the mod when its "RequiresFeatures" block names a feature
//          this build does not provide. Only truthy entries count, so
//          `"portal" "0"` does not require anything.
//-----------------------------------------------------------------------------
bool CModSystem::ModInstance_t::ParseRequiredFeatures()
{
	Assert(settingsKV);

	const KeyValues* const pFeatures = settingsKV->FindKey("RequiresFeatures");
	if (!pFeatures)
		return true;

	// -devfeatures: set by a dev-mode client on the server it starts.
	const bool bDevMode = CommandLine()->CheckParm("-dev") || CommandLine()->CheckParm("-developer")
		|| CommandLine()->CheckParm("-devfeatures");

	int nDeclared = 0;
	for (KeyValues* pSubKey = pFeatures->GetFirstSubKey();
		pSubKey != nullptr; pSubKey = pSubKey->GetNextKey())
	{
		const char* const pszFeature = pSubKey->GetName();
		if (!pszFeature || !pszFeature[0] || V_strlen(pszFeature) > 64)
		{
			Error(eDLL_T::ENGINE, NO_ERROR,
				"[MOD-POLICY] Mod '%s' declares a malformed required feature; refusing the mod\n",
				id.String());
			return false;
		}

		if (!pSubKey->GetBool())
			continue;

		if (++nDeclared > MOD_MAX_FEATURES)
		{
			Warning(eDLL_T::MODSYSTEM, "[MOD-LOAD] '%s' declares more than %d RequiresFeatures; rest dropped\n",
				id.String(), MOD_MAX_FEATURES);
			break;
		}

		if (!SDK_HasFeature(pszFeature, bDevMode))
		{
			Error(eDLL_T::ENGINE, NO_ERROR,
				"[MOD-POLICY] Mod '%s' requires feature '%s', which this build does not provide; update the game. Refusing the mod\n",
				id.String(), pszFeature);
			return false;
		}
	}

	return true;
}

//-----------------------------------------------------------------------------
// Purpose: applies one "<convar> <value>" line from a mod's cfg/autoload.
//          Only convars the mod declared, or player-archived settings, are
//          accepted; commands, chains and protected/cheat/dev vars are refused.
//-----------------------------------------------------------------------------
bool ModSystem_ApplyAutoloadLine(const CModSystem::ModInstance_t* const mod, const char* const pszLine)
{
	if (!mod || !pszLine)
		return false;

	if (strpbrk(pszLine, ";\n\r"))
		return false;

	const char* pName = pszLine;
	while (*pName == ' ' || *pName == '\t')
		++pName;

	if (!*pName || (pName[0] == '/' && pName[1] == '/'))
		return false;

	const char* pNameEnd = pName;
	while (*pNameEnd && *pNameEnd != ' ' && *pNameEnd != '\t')
		++pNameEnd;

	char szName[128];
	const size_t nNameLen = size_t(pNameEnd - pName);
	if (nNameLen >= sizeof(szName))
		return false;

	memcpy(szName, pName, nNameLen);
	szName[nNameLen] = '\0';

	const char* pValue = pNameEnd;
	while (*pValue == ' ' || *pValue == '\t')
		++pValue;

	char szValue[512];
	V_strncpy(szValue, pValue, sizeof(szValue));

	size_t nValueLen = strlen(szValue);
	while (nValueLen && (szValue[nValueLen - 1] == ' ' || szValue[nValueLen - 1] == '\t'))
		szValue[--nValueLen] = '\0';

	const char* pFinal = szValue;
	if (nValueLen >= 2 && szValue[0] == '"' && szValue[nValueLen - 1] == '"')
	{
		szValue[nValueLen - 1] = '\0';
		pFinal = szValue + 1;
	}

	if (strchr(pFinal, '"'))
		return false;

	ConCommandBase* const pBase = g_pCVar->FindCommandBase(szName);
	if (!pBase || pBase->IsCommand())
		return false;

	ConVar* const pVar = static_cast<ConVar*>(pBase);
	const bool bOwned = mod->conVars.Find(pVar) != mod->conVars.InvalidIndex();

	if (!bOwned)
	{
		const int nFlags = pVar->GetFlags();

		if (!(nFlags & (FCVAR_ARCHIVE | FCVAR_ARCHIVE_PLAYERPROFILE)))
			return false;

		if (ScriptConVarGuard_IsWriteLocked(szName))
			return false;

		if (nFlags & (FCVAR_DEVELOPMENTONLY | FCVAR_CHEAT | FCVAR_PROTECTED | FCVAR_HIDDEN
			| FCVAR_REPLICATED | FCVAR_SERVER_CAN_EXECUTE))
			return false;
	}

	pVar->SetValue(pFinal);
	return true;
}

//-----------------------------------------------------------------------------
// Purpose: true if a mod-provided relative path can be safely joined onto a mod
//          basePath: no absolute form, no parent walk, no separator or drive
//          smuggling. Reject, never strip.
//-----------------------------------------------------------------------------
bool ModSystem_IsSafeRelativePath(const char* const pPath)
{
	if (!pPath)
		return false;

	bool bAny = false;
	for (const unsigned char* p = reinterpret_cast<const unsigned char*>(pPath); *p; ++p)
	{
		if (!V_isspace(*p))
		{
			bAny = true;
			break;
		}
	}

	if (!bAny)
		return false;

	if (pPath[0] == '/' || pPath[0] == '\\')
		return false;

	if (V_IsAbsolutePath(pPath))
		return false;

	if (Q_strstr(pPath, "..") || Q_strstr(pPath, "\\") ||
		Q_strstr(pPath, "//") || Q_strstr(pPath, ":"))
		return false;

	return true;
}

// A mod may only ship files it owns: the fixed manifest files, paths carrying its
// namespace, and the files of maps it declares. The engine falls back to mod
// folders for any file the base lacks, so anything else could stand in for one.
static const char* const s_ModFixedFiles[] =
{
	"mod.vdf",
	"manifest.json",
	"icon.png",
	"readme.md",
	"changelog.md",
	"license",
	"license.md",
	"license.txt",
	"scripts/vscripts/scripts.rson",
	"paks/win64/preload.rson",
	"paks/win64_server/preload.rson",
	"playlists_r5_patch.txt",
};

// A file carries the namespace as "<namespace>__..."; no shipped name contains
// the separator, so such a name can never be a game file.
static bool ModSys_ComponentHasNamespace(const char* const pComp, const size_t nComp,
	const char* const pNs, const size_t nNs)
{
	const size_t nSep = sizeof(MOD_NAMESPACE_SEPARATOR) - 1;
	return nNs && nComp > nNs + nSep && !memcmp(pComp, pNs, nNs)
		&& !memcmp(pComp + nNs, MOD_NAMESPACE_SEPARATOR, nSep);
}

// Component equals the map name, or continues it with '_' or '.'.
static bool ModSys_ComponentLeadsWithMap(const char* const pComp, const size_t nComp,
	const char* const pMap, const size_t nMap)
{
	if (!nMap || nComp < nMap || memcmp(pComp, pMap, nMap) != 0)
		return false;

	return nComp == nMap || pComp[nMap] == '_' || pComp[nMap] == '.';
}

// Map files lead with the map name, VPKs carry it after a prefix
// ("client_mp_foo.bsp.pak000_dir.vpk").
static bool ModSys_ComponentEmbedsMap(const char* const pComp, const size_t nComp,
	const char* const pMap, const size_t nMap)
{
	if (ModSys_ComponentLeadsWithMap(pComp, nComp, pMap, nMap))
		return true;

	for (size_t i = 1; i + nMap < nComp; ++i)
	{
		if (pComp[i - 1] != '_' || memcmp(pComp + i, pMap, nMap) != 0)
			continue;
		if (pComp[i + nMap] == '_' || pComp[i + nMap] == '.')
			return true;
	}

	return false;
}

// Paths are relative to the working directory, which is where every mod
// fallback serves files from.
static bool ModSys_PathExists(const char* const pszRel)
{
	return GetFileAttributesA(pszRel) != INVALID_FILE_ATTRIBUTES;
}

//-----------------------------------------------------------------------------
// Purpose: Win32 leaf-name enumeration of one mod subdirectory, for content
//          whose file name is freeform past the namespace (per-mod Miles
//          banks). Never touches the engine filesystem.
//-----------------------------------------------------------------------------
bool ModSystem_ListModFiles(const CModSystem::ModInstance_t* const mod, const char* const pszSubDir,
	const char* const pszExt, CUtlVector<CUtlString>& outFiles)
{
	if (!mod || !pszSubDir || !pszSubDir[0] || !pszExt || !pszExt[0])
		return false;

	if (!ModSystem_IsSafeRelativePath(pszSubDir))
		return false;

	if (strchr(pszExt, '/') || strchr(pszExt, '\\') || strchr(pszExt, '*') || strchr(pszExt, '?'))
		return false;

	char rel[MAX_PATH];
	if (_snprintf_s(rel, sizeof(rel), _TRUNCATE, "%s%s/*%s",
		mod->GetBasePath().String(), pszSubDir, pszExt) <= 0)
	{
		return false;
	}

	char abs[MAX_PATH * 2];
	if (!ModSys_AbsPath(rel, abs, sizeof(abs)))
		return false;

	WIN32_FIND_DATAA findData;
	const HANDLE hFind = FindFirstFileA(abs, &findData);
	if (hFind == INVALID_HANDLE_VALUE)
		return true;

	int nFound = 0;
	do
	{
		if (findData.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT))
			continue;

		if (nFound >= 256)
			break;

		outFiles.AddToTail(findData.cFileName);
		++nFound;
	} while (FindNextFileA(hFind, &findData));

	FindClose(hFind);
	return true;
}

// The game may already own a folder named like the namespace (id "weapons" vs
// scripts/weapons); files under it are then game paths, not the mod's.
static bool ModSys_BaseHasDirectory(const char* const pszRel, const size_t nPrefix)
{
	char szDir[MAX_PATH];
	if (nPrefix + 1 > sizeof(szDir))
		return true;

	memcpy(szDir, pszRel, nPrefix);
	szDir[nPrefix] = '\0';
	V_FixSlashes(szDir, '\\');

	char szPlatform[MAX_PATH];
	V_snprintf(szPlatform, sizeof(szPlatform), "platform\\%s", szDir);

	return ModSys_PathExists(szDir) || ModSys_PathExists(szPlatform);
}

bool CModSystem::ModInstance_t::OwnsPath(const char* const pszRel) const
{
	char rel[MAX_PATH];
	if (!pszRel || V_strlen(pszRel) >= static_cast<int>(sizeof(rel)))
		return false;

	V_strncpy(rel, pszRel, sizeof(rel));
	V_FixSlashes(rel, '/');
	V_strlower(rel);

	if (!ModSystem_IsSafeRelativePath(rel))
		return false;

	for (const char* const pFixed : s_ModFixedFiles)
	{
		if (!V_strcmp(rel, pFixed))
			return true;
	}

	FOR_EACH_VEC(weapons, i)
	{
		char szWeapon[MAX_PATH];
		V_snprintf(szWeapon, sizeof(szWeapon), "scripts/weapons/%s.txt", weapons[i].String());
		if (!V_strcmp(rel, szWeapon))
			return true;
	}

	FOR_EACH_VEC(datatableOverrides, i)
	{
		char szOverride[MAX_PATH];
		V_snprintf(szOverride, sizeof(szOverride), "datatable/%s.csv", datatableOverrides[i].String());
		if (!V_strcmp(rel, szOverride))
			return true;
	}

	FOR_EACH_VEC(datatableAppends, i)
	{
		char szAppend[MAX_PATH];
		V_snprintf(szAppend, sizeof(szAppend), "datatable_append/%s.csv", datatableAppends[i].String());
		if (!V_strcmp(rel, szAppend))
			return true;
	}

	const char* const pszNs = nameSpace.String();
	const size_t nNs = static_cast<size_t>(nameSpace.Length());

	const char* p = rel;
	while (*p)
	{
		const char* const pEnd = strchr(p, '/');
		const size_t nComp = pEnd ? static_cast<size_t>(pEnd - p) : strlen(p);

		if (ModSys_ComponentHasNamespace(p, nComp, pszNs, nNs))
			return true;

		if (pEnd && nComp == nNs && !memcmp(p, pszNs, nNs)
			&& !ModSys_BaseHasDirectory(rel, static_cast<size_t>(pEnd - rel)))
		{
			return true;
		}

		FOR_EACH_VEC(maps, i)
		{
			if (ModSys_ComponentEmbedsMap(p, nComp, maps[i].String(), maps[i].Length()))
				return true;
		}

		if (!pEnd)
			break;
		p = pEnd + 1;
	}

	return false;
}

//-----------------------------------------------------------------------------
// Purpose: disk path of a weapon's KeyValues file for SDK-side readers. The base
//          install wins; otherwise exactly one enabled mod that owns the name
//          (namespace or Weapons block) and ships the file serves it.
//-----------------------------------------------------------------------------
void ModSystem_CollectRigExtendFiles(std::vector<ModRigExtendFile_t>& out)
{
	out.clear();
	if (!ModSystem()->IsEnabled())
		return;

	std::vector<const CModSystem::ModInstance_t*> mods;
	ModSystem()->LockModList();
	FOR_EACH_VEC(ModSystem()->GetModList(), i)
	{
		const CModSystem::ModInstance_t* const mod = ModSystem()->GetModList()[i];
		if (mod && mod->IsEnabled() && mod->rigExtendFiles.Count())
			mods.push_back(mod);
	}

	std::stable_sort(mods.begin(), mods.end(),
		[](const CModSystem::ModInstance_t* a, const CModSystem::ModInstance_t* b) { return a->loadOrder < b->loadOrder; });

	for (const CModSystem::ModInstance_t* const mod : mods)
	{
		FOR_EACH_VEC(mod->rigExtendFiles, j)
			out.push_back({ mod->rigExtendFiles[j].String(), mod->nameSpace.String() });
	}
	ModSystem()->UnlockModList();
}

void ModSystem_CollectItemFlavors(std::vector<ModItemFlavorEntry_t>& out)
{
	out.clear();
	if (!ModSystem()->IsEnabled())
		return;

	std::vector<const CModSystem::ModInstance_t*> mods;
	ModSystem()->LockModList();
	FOR_EACH_VEC(ModSystem()->GetModList(), i)
	{
		const CModSystem::ModInstance_t* const mod = ModSystem()->GetModList()[i];
		if (mod && mod->IsEnabled() && mod->itemFlavors.Count())
			mods.push_back(mod);
	}

	std::stable_sort(mods.begin(), mods.end(),
		[](const CModSystem::ModInstance_t* a, const CModSystem::ModInstance_t* b) { return a->loadOrder < b->loadOrder; });

	for (const CModSystem::ModInstance_t* const mod : mods)
	{
		FOR_EACH_VEC(mod->itemFlavors, j)
		{
			const CModSystem::ModInstance_t::ItemFlavor_t& flavor = mod->itemFlavors[j];
			const auto it = std::find_if(out.begin(), out.end(),
				[&flavor](const ModItemFlavorEntry_t& e) { return e.id == flavor.id; });
			if (it != out.end())
			{
				Warning(eDLL_T::MODSYSTEM, "[MOD-FLAVOR] '%s' from '%s' has the same id as '%s' from '%s'; skipped\n",
					flavor.path.String(), mod->id.String(), it->path.c_str(), it->modId.c_str());
				continue;
			}
			out.push_back({ flavor.root.String(), flavor.path.String(), mod->id.String(), flavor.id });
		}
	}
	ModSystem()->UnlockModList();
}

//-----------------------------------------------------------------------------
bool ModSystem_ResolveWeaponFile(const char* const pszWeapon, char* const pszOut, const size_t nOutSize)
{
	if (!pszWeapon || !pszWeapon[0] || !pszOut || !nOutSize)
		return false;

	pszOut[0] = '\0';
	if (V_strlen(pszWeapon) > 64 || V_strstr(pszWeapon, "..")
		|| strchr(pszWeapon, '/') || strchr(pszWeapon, '\\') || strchr(pszWeapon, ':'))
	{
		return false;
	}

	if (_snprintf_s(pszOut, nOutSize, _TRUNCATE, "platform/scripts/weapons/%s.txt", pszWeapon) > 0
		&& ModSys_PathExists(pszOut))
	{
		return true;
	}
	pszOut[0] = '\0';

	if (!ModSystem()->IsEnabled())
		return false;

	char rel[MAX_PATH];
	if (_snprintf_s(rel, sizeof(rel), _TRUNCATE, "scripts/weapons/%s.txt", pszWeapon) <= 0)
		return false;

	char szFound[MAX_PATH] = {};
	const char* pszFoundId = nullptr;
	int nServing = 0;

	ModSystem()->LockModList();
	FOR_EACH_VEC(ModSystem()->GetResolvedModList(), i)
	{
		const CModSystem::ModInstance_t* const mod = ModSystem()->GetResolvedModList()[i];
		if (!mod || !mod->IsEnabled() || !mod->OwnsPath(rel))
			continue;

		char szPath[MAX_PATH];
		if (_snprintf_s(szPath, sizeof(szPath), _TRUNCATE, "%s%s", mod->GetBasePath().String(), rel) <= 0
			|| !ModSys_PathExists(szPath))
		{
			continue;
		}

		if (++nServing == 1)
		{
			V_strncpy(szFound, szPath, sizeof(szFound));
			pszFoundId = mod->id.String();
		}
	}

	if (nServing > 1)
		Warning(eDLL_T::FS, "[MOD-WEAPON] '%s' is served by %d enabled mods -- none used\n", pszWeapon, nServing);
	else if (nServing == 1)
	{
		V_strncpy(pszOut, szFound, nOutSize);
		DevMsg(eDLL_T::FS, "[MOD-WEAPON] '%s' -> '%s' (mod '%s')\n", pszWeapon, pszOut, pszFoundId);
	}
	ModSystem()->UnlockModList();

	return nServing == 1 && pszOut[0];
}

//-----------------------------------------------------------------------------
// Weapon .txt bytes. Gameplay code first asks for a weapon class on the frame
// thread, and a disk read there stalls the tick, so a background thread loads the
// base install's files at each level load. Anything else falls back to a disk read.
//-----------------------------------------------------------------------------
typedef std::unordered_map<std::string, std::string> WeaponFileMap_t;

static constexpr DWORD kWeaponFileMaxBytes = 4 * 1024 * 1024;
static constexpr size_t kWeaponFilesMaxTotal = 256 * 1024 * 1024;

static SRWLOCK s_weaponFilesLock = SRWLOCK_INIT;
static std::shared_ptr<const WeaponFileMap_t> s_pWeaponFiles;
static volatile LONG s_nWeaponFilesLoading = 0;

static bool ModSys_ReadWholeFile(const char* const pszPath, std::string& out)
{
	const HANDLE hFile = CreateFileA(pszPath, GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
	if (hFile == INVALID_HANDLE_VALUE)
		return false;

	bool bOk = false;
	LARGE_INTEGER nSize;
	if (GetFileSizeEx(hFile, &nSize) && nSize.QuadPart <= kWeaponFileMaxBytes)
	{
		out.resize(static_cast<size_t>(nSize.QuadPart));
		DWORD nRead = 0;
		bOk = out.empty() || (ReadFile(hFile, &out[0], static_cast<DWORD>(out.size()), &nRead, nullptr) && nRead == out.size());
	}
	CloseHandle(hFile);
	return bOk;
}

static DWORD WINAPI ModSys_WeaponFilesThread(LPVOID)
{
	SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
	const ULONGLONG nStartMs = GetTickCount64();

	auto pFiles = std::make_shared<WeaponFileMap_t>();
	size_t nTotal = 0;
	WIN32_FIND_DATAA fd;
	const HANDLE hFind = FindFirstFileA("platform/scripts/weapons/*.txt", &fd);
	if (hFind != INVALID_HANDLE_VALUE)
	{
		do
		{
			if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
				continue;
			char szPath[MAX_PATH];
			if (_snprintf_s(szPath, sizeof(szPath), _TRUNCATE, "platform/scripts/weapons/%s", fd.cFileName) <= 0)
				continue;
			std::string text;
			if (!ModSys_ReadWholeFile(szPath, text) || nTotal + text.size() > kWeaponFilesMaxTotal)
				continue;
			nTotal += text.size();
			std::string name(fd.cFileName);
			name.resize(name.size() - 4);
			pFiles->emplace(std::move(name), std::move(text));
		} while (FindNextFileA(hFind, &fd));
		FindClose(hFind);
	}

	const size_t nCount = pFiles->size();
	AcquireSRWLockExclusive(&s_weaponFilesLock);
	s_pWeaponFiles = std::move(pFiles);
	ReleaseSRWLockExclusive(&s_weaponFilesLock);
	InterlockedExchange(&s_nWeaponFilesLoading, 0);

	Msg(eDLL_T::FS, "[WEAPON-FILES] %zu files, %zu KB read in %llu ms\n", nCount, nTotal / 1024, GetTickCount64() - nStartMs);
	return 0;
}

void ModSystem_PrewarmWeaponFiles(void)
{
	if (InterlockedCompareExchange(&s_nWeaponFilesLoading, 1, 0) != 0)
		return;

	const HANDLE hThread = CreateThread(nullptr, 0, ModSys_WeaponFilesThread, nullptr, 0, nullptr);
	if (!hThread)
	{
		InterlockedExchange(&s_nWeaponFilesLoading, 0);
		Warning(eDLL_T::FS, "[WEAPON-FILES] thread creation failed (%lu) -- weapon files read on first use\n", GetLastError());
		return;
	}
	CloseHandle(hThread);
}

static std::mutex s_weaponPatchLogMutex;
static std::unordered_set<std::string> s_weaponPatchMissingLogged;
static std::unordered_set<std::string> s_weaponEnginePatchLogged;

static bool ModSys_LogOnce(std::unordered_set<std::string>& set, const std::string& key)
{
	std::lock_guard<std::mutex> lk(s_weaponPatchLogMutex);
	if (set.find(key) != set.end() || set.size() >= 16384)
		return false;
	set.insert(key);
	return true;
}

struct ModSysWeaponFieldResult_t
{
	std::string field;
	std::string value;
	std::string modId;
};

static void ModSys_ApplyWeaponPatchesText(const char* const weapon, std::string& text,
	std::vector<ModSysWeaponFieldResult_t>* results)
{
	ModSystem()->LockModList();
	FOR_EACH_VEC(ModSystem()->GetResolvedModList(), i)
	{
		const CModSystem::ModInstance_t* const mod = ModSystem()->GetResolvedModList()[i];
		if (!mod || !mod->IsEnabled())
			continue;

		FOR_EACH_VEC(mod->weaponPatches, j)
		{
			const CModSystem::ModInstance_t::WeaponPatch_t& patch = mod->weaponPatches[j];
			if (V_stricmp(patch.weapon.String(), weapon) != 0)
				continue;

			double result = 0.0;
			if (!ModOverrides_PatchWeaponField(text, patch.field.String(), patch.op.String(), patch.value, result))
			{
				std::string logKey = mod->id.String();
				logKey += ' ';
				logKey += weapon;
				logKey += ' ';
				logKey += patch.field.String();
				if (ModSys_LogOnce(s_weaponPatchMissingLogged, logKey))
				{
					Warning(eDLL_T::MODSYSTEM, "[MOD-WEAPON] %s: %s has no numeric field %s\n",
						mod->id.String(), weapon, patch.field.String());
				}
				continue;
			}

			if (!results)
				continue;

			char szResult[64];
			ModOverrides_FormatNumber(result, szResult, sizeof(szResult));
			ModSysWeaponFieldResult_t* pResult = nullptr;
			for (ModSysWeaponFieldResult_t& r : *results)
			{
				if (!_stricmp(r.field.c_str(), patch.field.String()))
				{
					pResult = &r;
					break;
				}
			}
			if (!pResult)
			{
				results->push_back({ patch.field.String(), szResult, mod->id.String() });
				continue;
			}
			pResult->value = szResult;
			pResult->modId = mod->id.String();
		}
	}
	ModSystem()->UnlockModList();
}

void ModSystem_ApplyWeaponPatches(const char* const weapon, std::string& text)
{
	if (!weapon || !weapon[0] || text.empty() || !ModSystem()->IsEnabled())
		return;
	ModSys_ApplyWeaponPatchesText(weapon, text, nullptr);
}

static bool ModSys_WeaponHasPatches(const char* const weapon)
{
	bool found = false;
	ModSystem()->LockModList();
	FOR_EACH_VEC(ModSystem()->GetResolvedModList(), i)
	{
		const CModSystem::ModInstance_t* const mod = ModSystem()->GetResolvedModList()[i];
		if (!mod || !mod->IsEnabled())
			continue;
		FOR_EACH_VEC(mod->weaponPatches, j)
		{
			if (V_stricmp(mod->weaponPatches[j].weapon.String(), weapon) == 0)
			{
				found = true;
				break;
			}
		}
		if (found)
			break;
	}
	ModSystem()->UnlockModList();
	return found;
}

static bool ModSys_ReadWeaponFileRaw(const char* const pszWeapon, std::string& out)
{
	if (!pszWeapon || !pszWeapon[0])
		return false;

	bool bRead = false;
	std::shared_ptr<const WeaponFileMap_t> pFiles;
	AcquireSRWLockShared(&s_weaponFilesLock);
	pFiles = s_pWeaponFiles;
	ReleaseSRWLockShared(&s_weaponFilesLock);
	if (pFiles)
	{
		const auto it = pFiles->find(pszWeapon);
		if (it != pFiles->end())
		{
			out = it->second;
			bRead = true;
		}
	}

	if (!bRead)
	{
		char szPath[MAX_PATH];
		bRead = ModSystem_ResolveWeaponFile(pszWeapon, szPath, sizeof(szPath)) && ModSys_ReadWholeFile(szPath, out);
	}
	return bRead;
}

bool ModSystem_ReadWeaponFile(const char* const pszWeapon, std::string& out)
{
	if (!ModSys_ReadWeaponFileRaw(pszWeapon, out))
		return false;
	ModSystem_ApplyWeaponPatches(pszWeapon, out);
	return true;
}

bool ModSystem_GetPatchedWeaponFields(const char* weapon, std::vector<std::pair<std::string, std::string>>& out)
{
	if (!weapon || !weapon[0] || !ModSystem()->IsEnabled())
		return false;

	char szWeapon[72];
	const size_t nLen = V_strlen(weapon);
	if (nLen < 1 || nLen >= sizeof(szWeapon))
		return false;
	for (size_t i = 0; i < nLen; ++i)
	{
		const unsigned char c = static_cast<unsigned char>(weapon[i]);
		if (c == '/' || c == '\\' || c == ':')
			return false;
		szWeapon[i] = static_cast<char>(tolower(c));
	}
	szWeapon[nLen] = '\0';
	if (strstr(szWeapon, "..") != nullptr)
		return false;

	if (!ModSys_WeaponHasPatches(szWeapon))
		return false;

	std::string text;
	if (!ModSys_ReadWeaponFileRaw(szWeapon, text) || text.empty())
		return false;

	std::vector<ModSysWeaponFieldResult_t> results;
	ModSys_ApplyWeaponPatchesText(szWeapon, text, &results);
	if (results.empty())
		return false;

	out.reserve(results.size());
	for (const ModSysWeaponFieldResult_t& r : results)
	{
		out.emplace_back(r.field, r.value);
		const std::string logKey = std::string("engine ") + szWeapon + " " + r.field;
		if (ModSys_LogOnce(s_weaponEnginePatchLogged, logKey))
		{
			Msg(eDLL_T::MODSYSTEM, "[MOD-WEAPON] engine %s: %s = %s (mod %s)\n",
				szWeapon, r.field.c_str(), r.value.c_str(), r.modId.c_str());
		}
	}
	return true;
}

// True when the base install already has any file of this map.
static bool ModSys_BaseShipsMap(const char* const pszMap)
{
	char rel[MAX_PATH];

	if (_snprintf_s(rel, sizeof(rel), _TRUNCATE, "maps\\%s.bsp", pszMap) > 0 && ModSys_PathExists(rel))
		return true;
	if (_snprintf_s(rel, sizeof(rel), _TRUNCATE, "paks\\Win64\\%s.rpak", pszMap) > 0 && ModSys_PathExists(rel))
		return true;
	if (_snprintf_s(rel, sizeof(rel), _TRUNCATE, "vpk\\*%s.bsp.pak000_dir.vpk", pszMap) <= 0)
		return true; // cannot prove it is new

	WIN32_FIND_DATAA findData;
	const HANDLE hFind = FindFirstFileA(rel, &findData);
	if (hFind == INVALID_HANDLE_VALUE)
		return false;

	FindClose(hFind);
	return true;
}

// Strings of our own trust UI (EULA, mod policy, launcher handoff, join auth)
// must read the same whatever mods are enabled.
static const char* const s_ProtectedLocPrefixes[] =
{
	"SDK_",
	"BRIDGE_",
	"EULA",
};

// Dialog buttons answer the prompts above; swapping them flips the answer.
static const char* const s_ProtectedLocTokens[] =
{
	"YES",
	"NO",
	"OK",
	"CANCEL",
};

bool ModSystem_IsProtectedLocKey(const char* const pszKey)
{
	if (!pszKey)
		return true;

	const char* const pszName = pszKey[0] == '#' ? pszKey + 1 : pszKey;
	for (const char* const pszToken : s_ProtectedLocTokens)
	{
		if (!V_stricmp(pszName, pszToken))
			return true;
	}

	for (const char* const pszPrefix : s_ProtectedLocPrefixes)
	{
		if (!V_strnicmp(pszName, pszPrefix, V_strlen(pszPrefix)))
			return true;
	}

	return false;
}

static bool ModSys_IsOverrideName(const char* const pszName, const char* const pszExtraChars, const int nMax)
{
	const int nLen = static_cast<int>(V_strlen(pszName));
	if (nLen < 1 || nLen > nMax)
		return false;

	for (const char* p = pszName; *p; ++p)
	{
		const char c = *p;
		if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_')
			continue;
		if (pszExtraChars && strchr(pszExtraChars, c))
			continue;
		return false;
	}

	return true;
}

//-----------------------------------------------------------------------------
// Purpose: parses the stock content a mod declares it replaces:
//          "DatatableOverrides" { "survival_loot" "1" }
//          "LocalizationOverrides" { "WPN_R99" "1" }
//          "Overrides" { "models" { "<stock>" "<owned>" } "sounds" { ... } "settings" { ... } }
//          Declared overrides are what the launcher shows the player.
//-----------------------------------------------------------------------------
bool CModSystem::ModInstance_t::ParseOverrides()
{
	Assert(settingsKV);

	if (const KeyValues* const pTables = settingsKV->FindKey("DatatableOverrides"))
	{
		for (KeyValues* pSubKey = pTables->GetFirstSubKey(); pSubKey; pSubKey = pSubKey->GetNextKey())
		{
			CUtlString table = pSubKey->GetName();
			table.ToLower();

			const char* const pszTable = table.String();
			const char* const pszSlash = strchr(pszTable, '/');
			const bool bShape = ModSys_IsOverrideName(pszTable, "/", 96)
				&& pszTable[0] != '/' && (!pszSlash || (pszSlash[1] && !strchr(pszSlash + 1, '/')));

			if (!bShape || datatableOverrides.Count() >= MOD_MAX_OVERRIDES)
			{
				Error(eDLL_T::ENGINE, NO_ERROR,
					"[MOD-OWN] Mod '%s' has an invalid or excess datatable override '%s'. Refusing the mod\n",
					id.String(), pSubKey->GetName());
				return false;
			}

			datatableOverrides.AddToTail(table);
		}
	}

	// "DatatableAppends" { "survival_weapon_mods" "1" }: rows added to a stock table.
	if (const KeyValues* const pTables = settingsKV->FindKey("DatatableAppends"))
	{
		for (KeyValues* pSubKey = pTables->GetFirstSubKey(); pSubKey; pSubKey = pSubKey->GetNextKey())
		{
			CUtlString table = pSubKey->GetName();
			table.ToLower();

			const char* const pszTable = table.String();
			const char* const pszSlash = strchr(pszTable, '/');
			const bool bShape = ModSys_IsOverrideName(pszTable, "/", 96)
				&& pszTable[0] != '/' && (!pszSlash || (pszSlash[1] && !strchr(pszSlash + 1, '/')));

			bool bReplaced = false;
			FOR_EACH_VEC(datatableOverrides, i)
			{
				if (!V_stricmp(datatableOverrides[i].String(), pszTable))
					bReplaced = true;
			}

			if (!bShape || bReplaced || datatableAppends.Count() >= MOD_MAX_OVERRIDES)
			{
				Error(eDLL_T::ENGINE, NO_ERROR,
					"[MOD-OWN] Mod '%s' has an invalid, duplicate or excess datatable append '%s'. Refusing the mod\n",
					id.String(), pSubKey->GetName());
				return false;
			}

			datatableAppends.AddToTail(table);
		}
	}

	if (const KeyValues* const pTokens = settingsKV->FindKey("LocalizationOverrides"))
	{
		for (KeyValues* pSubKey = pTokens->GetFirstSubKey(); pSubKey; pSubKey = pSubKey->GetNextKey())
		{
			const char* const pszRaw = pSubKey->GetName();
			const char* const pszToken = pszRaw[0] == '#' ? pszRaw + 1 : pszRaw;

			if (!ModSys_IsOverrideName(pszToken, nullptr, 96)
				|| ModSystem_IsProtectedLocKey(pszToken)
				|| localizationOverrides.Count() >= MOD_MAX_OVERRIDES)
			{
				Error(eDLL_T::ENGINE, NO_ERROR,
					"[MOD-OWN] Mod '%s' may not override localization token '%s'. Refusing the mod\n",
					id.String(), pszRaw);
				return false;
			}

			localizationOverrides.AddToTail(pszToken);
		}
	}

	if (const KeyValues* const pOverrides = settingsKV->FindKey("Overrides"))
	{
		int nTotal = modelOverrides.Count() + soundOverrides.Count() + settingOverrides.Count();

		for (KeyValues* pSection = pOverrides->GetFirstSubKey(); pSection; pSection = pSection->GetNextKey())
		{
			const char* const pszSection = pSection->GetName();
			CUtlVector<Override_t>* pList = nullptr;
			const char* pszCanonical = nullptr;

			if (!V_stricmp(pszSection, "models"))
			{
				pList = &modelOverrides;
				pszCanonical = "models";
			}
			else if (!V_stricmp(pszSection, "sounds"))
			{
				pList = &soundOverrides;
				pszCanonical = "sounds";
			}
			else if (!V_stricmp(pszSection, "settings"))
			{
				pList = &settingOverrides;
				pszCanonical = "settings";
			}
			else
			{
				Warning(eDLL_T::MODSYSTEM, "[MOD-OVERRIDE] %s: unknown section '%s' ignored\n",
					id.String(), pszSection);
				continue;
			}

			for (KeyValues* pEntry = pSection->GetFirstSubKey(); pEntry; pEntry = pEntry->GetNextKey())
			{
				const char* const pszKey = pEntry->GetName();
				const char* const pszValue = pEntry->GetString();

				bool bDuplicate = false;
				const CUtlVector<Override_t>& existing = *pList;
				FOR_EACH_VEC(existing, i)
					bDuplicate |= !V_stricmp(existing[i].stock.String(), pszKey);

				if (!ModOverrides_IsOverrideKey(pszKey) || !ModOverrides_IsOverrideValueSafe(pszValue)
					|| !ModOverrides_ValueOwnedByNamespace(pszValue, nameSpace.String())
					|| pEntry->GetFirstSubKey() != nullptr)
				{
					Error(eDLL_T::ENGINE, NO_ERROR,
						"[MOD-OWN] Mod '%s' has an invalid or unowned %s override '%s'. Refusing the mod\n",
						id.String(), pszCanonical, pszKey);
					return false;
				}

				if (bDuplicate)
				{
					Error(eDLL_T::ENGINE, NO_ERROR,
						"[MOD-OWN] Mod '%s' declares the %s override '%s' twice. Refusing the mod\n",
						id.String(), pszCanonical, pszKey);
					return false;
				}

				if (pList->Count() >= MOD_MAX_OVERRIDE_ENTRIES || nTotal >= MOD_MAX_OVERRIDE_TOTAL)
				{
					Error(eDLL_T::ENGINE, NO_ERROR,
						"[MOD-OWN] Mod '%s' declares too many overrides (max %d per section, %d total). Refusing the mod\n",
						id.String(), MOD_MAX_OVERRIDE_ENTRIES, MOD_MAX_OVERRIDE_TOTAL);
					return false;
				}

				Override_t& entry = (*pList)[pList->AddToTail()];
				entry.stock = pszKey;
				entry.mod = pszValue;
				++nTotal;

				DevMsg(eDLL_T::MODSYSTEM, "[MOD-OVERRIDE] %s: %s %s -> %s\n",
					id.String(), pszCanonical, pszKey, pszValue);
			}
		}
	}

	return true;
}

//-----------------------------------------------------------------------------
// Purpose: parses weapon_patches/<namespace>__*.vdf (sorted by path):
//          "Weapons" { "mp_weapon_x" { "field" "set:12" } }
//-----------------------------------------------------------------------------
bool CModSystem::ModInstance_t::ParseWeaponPatches()
{
	char szPrefix[80];
	if (_snprintf_s(szPrefix, sizeof(szPrefix), _TRUNCATE, "%s__", nameSpace.String()) <= 0)
		return true;
	const size_t nPrefix = strlen(szPrefix);

	CUtlVector<CUtlString> leaves;
	if (!ModSystem_ListModFiles(this, "weapon_patches", ".vdf", leaves))
		return true;

	std::vector<std::string> files;
	FOR_EACH_VEC(leaves, i)
	{
		const char* const pszName = leaves[i].String();
		const size_t nLen = pszName ? strlen(pszName) : 0;
		if (nLen <= nPrefix + 4 || _strnicmp(pszName, szPrefix, nPrefix) != 0
			|| _stricmp(pszName + nLen - 4, ".vdf") != 0)
		{
			continue;
		}
		files.push_back(pszName);
	}

	if (files.empty())
		return true;

	if (files.size() > MOD_MAX_WEAPON_PATCH_FILES)
	{
		Error(eDLL_T::ENGINE, NO_ERROR,
			"[MOD-OWN] Mod '%s' ships %zu weapon patch files (limit %d). Refusing the mod\n",
			id.String(), files.size(), MOD_MAX_WEAPON_PATCH_FILES);
		return false;
	}

	std::sort(files.begin(), files.end());

	int nWeapons = 0;
	for (const std::string& file : files)
	{
		const CUtlString fullPath = basePath + "weapon_patches/" + file.c_str();
		std::string text;
		if (!ModSys_ReadManifestText(fullPath.String(), text))
		{
			Error(eDLL_T::ENGINE, NO_ERROR,
				"[MOD-OWN] Mod '%s' has an unreadable weapon patch file '%s'. Refusing the mod\n",
				id.String(), file.c_str());
			return false;
		}

		std::vector<ModOverridesWeaponPatch_t> parsed;
		const char* pszWhy = "";
		if (!ModOverrides_ParseWeaponPatchText(text, parsed, nWeapons, pszWhy))
		{
			Error(eDLL_T::ENGINE, NO_ERROR,
				"[MOD-OWN] Mod '%s' has an invalid weapon patch file '%s' (%s). Refusing the mod\n",
				id.String(), file.c_str(), pszWhy);
			return false;
		}

		for (const ModOverridesWeaponPatch_t& src : parsed)
		{
			WeaponPatch_t& patch = weaponPatches[weaponPatches.AddToTail()];
			patch.weapon = src.weapon.c_str();
			patch.field = src.field.c_str();
			patch.op = src.op.c_str();
			patch.value = src.value;
		}
	}

	return true;
}

//-----------------------------------------------------------------------------
// Purpose: builds the read-only override table after the mod list resolves.
//-----------------------------------------------------------------------------
static bool ModSys_PlatformSettingsHas(const std::string& key)
{
	const char kPrefix[] = "settings/";
	const size_t nPrefix = sizeof(kPrefix) - 1;
	if (key.size() <= nPrefix + 5 || key.compare(0, nPrefix, kPrefix) != 0)
		return false;
	std::string rel = key.substr(nPrefix);
	if (rel.size() > 5 && rel.compare(rel.size() - 5, 5, ".rpak") == 0)
		rel.resize(rel.size() - 5);
	std::string path = "platform/settings/" + rel + ".json";
	return ModSys_PathExists(path.c_str());
}

static void ModSys_BuildOverrideTable()
{
	std::shared_ptr<ModOverrideTable_t> table = std::make_shared<ModOverrideTable_t>();
	const CUtlVector<CModSystem::ModInstance_t*>& resolved = ModSystem()->GetResolvedModList();

	for (int nMod = 0; nMod < resolved.Count(); ++nMod)
	{
		const CModSystem::ModInstance_t* const mod = resolved[nMod];
		if (!mod)
			continue;
		const bool bEnabled = mod->IsEnabled();

		for (int nSection = 0; nSection < 3; ++nSection)
		{
			const CUtlVector<CModSystem::ModInstance_t::Override_t>& list =
				nSection == 0 ? mod->modelOverrides : (nSection == 1 ? mod->soundOverrides : mod->settingOverrides);

			for (int j = 0; j < list.Count(); ++j)
			{
				ModOverrideEntry_t e;
				e.section = ModSys_OverrideSectionName(nSection);
				e.key = list[j].stock.String();
				e.value = list[j].mod.String();
				e.modId = mod->id.String();
				e.basePath = mod->GetBasePath().String();
				const char* pszWhy = "";

				if (!bEnabled)
				{
					e.state = MOD_OVERRIDE_REFUSED;
					e.reason = "mod disabled";
				}
				else if (nSection == 0)
				{
					if (!ModOverrides_ValidateModelEntry(e.key.c_str(), e.value.c_str(), mod->nameSpace.String(), pszWhy))
					{
						e.state = MOD_OVERRIDE_REFUSED;
						e.reason = pszWhy;
					}
					else
					{
						e.state = MOD_OVERRIDE_REFUSED;
						e.reason = "not supported on this build";
					}
				}
				else if (nSection == 1)
				{
					if (!ModOverrides_ValidateSoundEntry(e.key.c_str(), e.value.c_str(), mod->nameSpace.String(), pszWhy))
					{
						e.state = MOD_OVERRIDE_REFUSED;
						e.reason = pszWhy;
					}
					else
					{
						e.state = MOD_OVERRIDE_REFUSED;
						e.reason = "not supported on this build";
					}
				}
				else
				{
					std::string sourceRel;
					if (mod->realm != CModSystem::ModInstance_t::MOD_REALM_BOTH)
					{
						e.state = MOD_OVERRIDE_REFUSED;
						e.reason = "realm is not both";
					}
					else if (!ModOverrides_ValidateSettingsEntry(e.key.c_str(), e.value.c_str(),
						mod->nameSpace.String(), pszWhy))
					{
						e.state = MOD_OVERRIDE_REFUSED;
						e.reason = pszWhy;
					}
					else if (ModSys_PlatformSettingsHas(e.key))
					{
						e.state = MOD_OVERRIDE_REFUSED;
						e.reason = "platform/settings wins";
					}
					else if (!ModOverrides_SettingsSourceRel(e.value.c_str(), sourceRel)
						|| !ModSys_PathExists((std::string(mod->GetBasePath().String()) + sourceRel).c_str()))
					{
						e.state = MOD_OVERRIDE_REFUSED;
						e.reason = "missing source file";
					}
				}

				if (e.state == MOD_OVERRIDE_ACTIVE)
				{
					AcquireSRWLockShared(&s_overrideTableLock);
					const auto refused = s_overrideRefusals.find(ModSys_OverrideRefusalKey(e));
					if (refused != s_overrideRefusals.end())
					{
						e.state = MOD_OVERRIDE_REFUSED;
						e.reason = refused->second;
					}
					ReleaseSRWLockShared(&s_overrideTableLock);
				}
				table->entries.push_back(e);
			}
		}
	}

	// A target may not also be another entry's stock key.
	for (int nSection = 0; nSection < 2; ++nSection)
	{
		std::unordered_set<std::string> stocks;
		std::unordered_set<uint64_t> stockHashes;
		for (const ModOverrideEntry_t& e : table->entries)
		{
			if (ModSys_OverrideSectionIndex(e.section.c_str()) != nSection)
				continue;
			if (nSection == 0)
				stocks.insert(ModOverrides_LowerCopy(e.key.c_str()));
			else
				stockHashes.insert(ModOverrides_SoundEventHash(e.key.c_str()));
		}
		for (ModOverrideEntry_t& e : table->entries)
		{
			if (e.state != MOD_OVERRIDE_ACTIVE || ModSys_OverrideSectionIndex(e.section.c_str()) != nSection)
				continue;
			if (nSection == 0)
			{
				const std::string value = ModOverrides_LowerCopy(e.value.c_str());
				if (value != ModOverrides_LowerCopy(e.key.c_str()) && stocks.count(value))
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
		groups[ModSys_OverrideLookupKey(e.section.c_str(), e.key)].push_back(i);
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
		ModSys_LogOverrideConflictOnce(a.section.c_str(), a.key.c_str(), a.modId.c_str(), b.modId.c_str());
	}
	for (size_t i = 0; i < table->entries.size(); ++i)
	{
		const ModOverrideEntry_t& e = table->entries[i];
		if (e.state == MOD_OVERRIDE_ACTIVE)
			table->active[ModSys_OverrideLookupKey(e.section.c_str(), e.key)] = i;
	}

	AcquireSRWLockExclusive(&s_overrideTableLock);
	s_pOverrideTable = table;
	ReleaseSRWLockExclusive(&s_overrideTableLock);
}

bool ModSystem_ResolveOverrideEx(const char* section, const char* key, ModOverrideValue_t& out)
{
	out.value.clear();
	out.modId.clear();
	out.basePath.clear();
	if (!section || !key || !key[0])
		return false;
	const int nSection = ModSys_OverrideSectionIndex(section);
	if (nSection < 0 || !ModSystem()->IsEnabled())
		return false;

	const std::shared_ptr<const ModOverrideTable_t> pTable = ModSys_SnapshotOverrideTable();
	if (!pTable)
		return false;
	const auto it = pTable->active.find(ModSys_OverrideLookupKey(ModSys_OverrideSectionName(nSection), key));
	if (it == pTable->active.end())
		return false;
	const ModOverrideEntry_t& e = pTable->entries[it->second];
	out.value = e.value;
	out.modId = e.modId;
	out.basePath = e.basePath;
	return true;
}

bool ModSystem_ResolveOverride(const char* section, const char* key, char* out, size_t outSize)
{
	if (!out || !outSize)
		return false;
	out[0] = '\0';
	ModOverrideValue_t value;
	if (!ModSystem_ResolveOverrideEx(section, key, value))
		return false;
	V_strncpy(out, value.value.c_str(), outSize);
	return true;
}

void ModSystem_CollectOverrides(const char* section, std::vector<ModOverrideEntry_t>& out, bool bActiveOnly)
{
	out.clear();
	const int nSection = ModSys_OverrideSectionIndex(section);
	if (nSection < 0)
		return;
	const std::shared_ptr<const ModOverrideTable_t> pTable = ModSys_SnapshotOverrideTable();
	if (!pTable)
		return;
	for (const ModOverrideEntry_t& e : pTable->entries)
	{
		if (ModSys_OverrideSectionIndex(e.section.c_str()) != nSection)
			continue;
		if (bActiveOnly && e.state != MOD_OVERRIDE_ACTIVE)
			continue;
		out.push_back(e);
	}
}

void ModSystem_MarkOverrideRefused(const char* section, const char* key, const char* reason)
{
	const int nSection = ModSys_OverrideSectionIndex(section);
	if (nSection < 0 || !key || !key[0])
		return;
	const std::string lookup = ModSys_OverrideLookupKey(ModSys_OverrideSectionName(nSection), key);

	AcquireSRWLockExclusive(&s_overrideTableLock);
	if (s_pOverrideTable && s_pOverrideTable->active.count(lookup))
	{
		std::shared_ptr<ModOverrideTable_t> next = std::make_shared<ModOverrideTable_t>(*s_pOverrideTable);
		ModOverrideEntry_t& e = next->entries[next->active[lookup]];
		e.state = MOD_OVERRIDE_REFUSED;
		e.reason = reason ? reason : "";
		s_overrideRefusals[ModSys_OverrideRefusalKey(e)] = e.reason;
		next->active.erase(lookup);
		s_pOverrideTable = next;
	}
	ReleaseSRWLockExclusive(&s_overrideTableLock);
}

//-----------------------------------------------------------------------------
// Purpose: parses "AISettings" { "<namespace>__npc_x" "1" }: rows the mod appends
//          to the aisettings table after every stock row, in declared order. Each
//          names scripts/aisettings/<entry>.txt, whose root key is the entry.
//          Client and server append the same files in the same mod order.
//-----------------------------------------------------------------------------
bool CModSystem::ModInstance_t::ParseAISettings()
{
	Assert(settingsKV);

	const KeyValues* const pRows = settingsKV->FindKey("AISettings");
	if (!pRows)
		return true;

	char szPrefix[64];
	V_snprintf(szPrefix, sizeof(szPrefix), "%s__", nameSpace.String());
	const int nPrefix = static_cast<int>(V_strlen(szPrefix));

	for (KeyValues* pSubKey = pRows->GetFirstSubKey(); pSubKey; pSubKey = pSubKey->GetNextKey())
	{
		if (!pSubKey->GetBool())
			continue;

		CUtlString row = pSubKey->GetName();
		row.ToLower();

		const char* const pszRow = row.String();
		const bool bShape = ModSys_IsOverrideName(pszRow, nullptr, 96)
			&& !V_strncmp(pszRow, szPrefix, nPrefix) && pszRow[nPrefix] != '\0';

		bool bDuplicate = false;
		FOR_EACH_VEC(aiSettingsFiles, i)
			bDuplicate |= !V_strcmp(aiSettingsFiles[i].String(), pszRow);

		if (!bShape || bDuplicate || aiSettingsFiles.Count() >= MOD_MAX_OVERRIDES)
		{
			Error(eDLL_T::ENGINE, NO_ERROR,
				"[MOD-OWN] Mod '%s' declares an invalid, duplicate or excess aisettings row '%s' (rows are %s<name>). Refusing the mod\n",
				id.String(), pSubKey->GetName(), szPrefix);
			return false;
		}

		aiSettingsFiles.AddToTail(row);
	}

	return true;
}

//-----------------------------------------------------------------------------
// Purpose: parses "RigExtend" { "<owned row file>" "1" }: rig_extend rows the
//          mod appends to resident animrigs (public/rig_extend_core.h). Client
//          and server read the same files, so both append the same sequences.
//-----------------------------------------------------------------------------
bool CModSystem::ModInstance_t::ParseRigExtend()
{
	Assert(settingsKV);

	const KeyValues* const pFiles = settingsKV->FindKey("RigExtend");
	if (!pFiles)
		return true;

	for (KeyValues* pSubKey = pFiles->GetFirstSubKey(); pSubKey; pSubKey = pSubKey->GetNextKey())
	{
		if (!pSubKey->GetBool())
			continue;

		const char* const pszRel = pSubKey->GetName();
		const CUtlString fullPath = basePath + pszRel;

		bool bDuplicate = false;
		FOR_EACH_VEC(rigExtendFiles, i)
			bDuplicate |= !V_stricmp(rigExtendFiles[i].String(), fullPath.String());

		if (!OwnsPath(pszRel) || bDuplicate || rigExtendFiles.Count() >= MOD_MAX_OVERRIDES)
		{
			Error(eDLL_T::ENGINE, NO_ERROR,
				"[MOD-OWN] Mod '%s' declares an unowned, duplicate or excess RigExtend file '%s'. Refusing the mod\n",
				id.String(), pszRel);
			return false;
		}

		rigExtendFiles.AddToTail(fullPath);
	}

	return true;
}

// Script surfaces a mod may not wrap: the mod system itself and the SDK's own
// script API (trust, identity, agent link, launcher handoff).
static const char* const s_ProtectedWrapPrefixes[] =
{
	"ModSystem", "ModJson", "ModFile", "ModHttp", "SDK", "Bridge", "Agent", "Launcher", "ScriptConVar", "Eula",
};

static bool ModSys_IsScriptIdentifier(const char* const pszName)
{
	const char c0 = pszName[0];
	if (!((c0 >= 'a' && c0 <= 'z') || (c0 >= 'A' && c0 <= 'Z') || c0 == '_'))
		return false;
	return ModSys_IsOverrideName(pszName, nullptr, 63);
}

static int ModSys_ParseWrapContexts(const char* const pszList)
{
	int nMask = 0;
	char szList[64];
	V_strncpy(szList, pszList, sizeof(szList));

	char* pContext = nullptr;
	for (char* pTok = strtok_s(szList, " ,|", &pContext); pTok; pTok = strtok_s(nullptr, " ,|", &pContext))
	{
		if (!V_stricmp(pTok, "SERVER"))
			nMask |= MOD_WRAP_VM_SERVER;
		else if (!V_stricmp(pTok, "CLIENT"))
			nMask |= MOD_WRAP_VM_CLIENT;
		else if (!V_stricmp(pTok, "UI"))
			nMask |= MOD_WRAP_VM_UI;
		else
			return 0;
	}

	return nMask;
}

bool CModSystem::ModInstance_t::ParseHttpHosts()
{
	Assert(settingsKV);
	const KeyValues* const pHosts = settingsKV->FindKey("HttpHosts");
	if (!pHosts)
		return true;

	for (KeyValues* pSubKey = pHosts->GetFirstSubKey(); pSubKey; pSubKey = pSubKey->GetNextKey())
	{
		if (!pSubKey->GetBool())
			continue;
		const char* const pszHost = pSubKey->GetName();
		const uint32_t nLen = pszHost ? (uint32_t)V_strlen(pszHost) : 0;
		if (httpHosts.Count() >= CAFE_HOSTS_MAX || !PluginVerify_HostOk(pszHost, nLen))
		{
			Error(eDLL_T::ENGINE, NO_ERROR,
				"[MOD-LOAD] Mod '%s' has an invalid HttpHosts block (at most %d lowercase hosts); refusing the mod\n",
				id.String(), CAFE_HOSTS_MAX);
			return false;
		}
		httpHosts.AddToTail(pszHost);
	}

	return true;
}

bool CModSystem::ModInstance_t::ParseConstants()
{
	Assert(settingsKV);
	const KeyValues* const pConsts = settingsKV->FindKey("Constants");
	if (!pConsts)
		return true;

	for (KeyValues* pSubKey = pConsts->GetFirstSubKey(); pSubKey; pSubKey = pSubKey->GetNextKey())
	{
		const char* const pszName = pSubKey->GetName();
		const char* const pszTarget = pSubKey->GetString();
		const size_t nName = pszName ? V_strlen(pszName) : 0;
		const size_t nTarget = pszTarget ? V_strlen(pszTarget) : 0;
		bool bDup = false;
		FOR_EACH_VEC(constants, i)
			bDup |= !V_stricmp(constants[i].name.String(), pszName ? pszName : "");
		if (constants.Count() >= MOD_MAX_CONSTANTS || !ModConsts_NameOk(pszName, nName) || bDup
			|| !ModConsts_TargetOk(pszTarget, nTarget))
		{
			Error(eDLL_T::ENGINE, NO_ERROR,
				"[MOD-LOAD] Mod '%s' has an invalid Constants entry '%s' (name [A-Z][A-Z0-9_]{2,63}, at most %d constants, reserved names refused, target a mod id or plugin:<id>); refusing the mod\n",
				id.String(), pszName ? pszName : "(null)", MOD_MAX_CONSTANTS);
			return false;
		}
		Const_t& entry = constants[constants.AddToTail()];
		entry.name = pszName;
		entry.target = pszTarget;
	}
	return true;
}

//-----------------------------------------------------------------------------
// Purpose: parses the base script functions a mod wraps:
//          "ScriptWraps" { "GiveLoadout" { "Function" "<ns>__GiveLoadout" "VM" "SERVER" "Replace" "0" } }
//          A wrap receives the next function in the chain as its first
//          argument; a replace takes the target's own signature.
//-----------------------------------------------------------------------------
bool CModSystem::ModInstance_t::ParseScriptWraps()
{
	Assert(settingsKV);

	const KeyValues* const pWraps = settingsKV->FindKey("ScriptWraps");
	if (!pWraps)
		return true;

	for (KeyValues* pSubKey = pWraps->GetFirstSubKey(); pSubKey; pSubKey = pSubKey->GetNextKey())
	{
		const char* const pszTarget = pSubKey->GetName();
		const char* const pszFunction = pSubKey->GetString("Function", "");
		const int nContextMask = ModSys_ParseWrapContexts(pSubKey->GetString("VM", "SERVER"));

		bool bProtected = strstr(pszTarget, MOD_NAMESPACE_SEPARATOR) != nullptr;
		for (const char* const pszPrefix : s_ProtectedWrapPrefixes)
		{
			if (!V_strnicmp(pszTarget, pszPrefix, V_strlen(pszPrefix)))
				bProtected = true;
		}

		const int nSpace = static_cast<int>(nameSpace.Length());
		const int nSep = static_cast<int>(sizeof(MOD_NAMESPACE_SEPARATOR) - 1);
		const bool bOwnedFunction = nSpace > 0 && !V_strnicmp(pszFunction, nameSpace.String(), nSpace)
			&& !V_strncmp(pszFunction + nSpace, MOD_NAMESPACE_SEPARATOR, nSep)
			&& pszFunction[nSpace + nSep] != '\0';

		bool bDuplicate = false;
		FOR_EACH_VEC(scriptWraps, i)
		{
			if (!V_strcmp(scriptWraps[i].target.String(), pszTarget) && (scriptWraps[i].contextMask & nContextMask))
				bDuplicate = true;
		}

		if (!ModSys_IsScriptIdentifier(pszTarget) || !ModSys_IsScriptIdentifier(pszFunction)
			|| bProtected || !bOwnedFunction || !nContextMask || bDuplicate
			|| scriptWraps.Count() >= MOD_MAX_SCRIPT_WRAPS)
		{
			Error(eDLL_T::ENGINE, NO_ERROR,
				"[MOD-WRAP] Mod '%s' has an invalid script wrap '%s' -> '%s' (function must be '%s__*', VM SERVER/CLIENT/UI, target unprotected and wrapped once). Refusing the mod\n",
				id.String(), pszTarget, pszFunction, nameSpace.String());
			return false;
		}

		ScriptWrap_t& wrap = scriptWraps[scriptWraps.AddToTail()];
		wrap.target = pszTarget;
		wrap.function = pszFunction;
		wrap.contextMask = nContextMask;
		wrap.replace = pSubKey->GetBool("Replace", false);
	}

	return true;
}

// One pass over the file: each "function <name>(" definition is matched against
// the wraps still missing, so the cost is the file size, not wraps x file size.
static void ModSys_MarkDefinedWraps(const CModSystem::ModInstance_t* const mod, const char* const pszText,
	CUtlVector<bool>& found, int& nFound)
{
	for (const char* p = strstr(pszText, "function"); p && nFound < mod->scriptWraps.Count(); p = strstr(p + 8, "function"))
	{
		const char* q = p + 8;
		if (*q != ' ' && *q != '\t')
			continue;
		while (*q == ' ' || *q == '\t')
			++q;

		const char* const pszName = q;
		while ((*q >= 'a' && *q <= 'z') || (*q >= 'A' && *q <= 'Z') || (*q >= '0' && *q <= '9') || *q == '_')
			++q;
		const size_t nName = static_cast<size_t>(q - pszName);
		if (!nName)
			continue;

		while (*q == ' ' || *q == '\t')
			++q;
		if (*q != '(')
			continue;

		FOR_EACH_VEC(mod->scriptWraps, i)
		{
			const CUtlString& fn = mod->scriptWraps[i].function;
			if (!found[i] && static_cast<size_t>(fn.Length()) == nName && !strncmp(fn.String(), pszName, nName))
			{
				found[i] = true;
				nFound++;
			}
		}
	}
}

static void ModSys_FindWrapFunctions(const CModSystem::ModInstance_t* const mod, const char* const pszRelDir,
	const int nDepth, CUtlVector<bool>& found, int& nFound)
{
	if (nDepth > MOD_MAX_SCAN_DEPTH || nFound == mod->scriptWraps.Count())
		return;

	char relGlob[MAX_PATH];
	if (_snprintf_s(relGlob, sizeof(relGlob), _TRUNCATE, "%s\\*", pszRelDir) <= 0)
		return;

	WIN32_FIND_DATAA findData;
	const HANDLE hFind = FindFirstFileA(relGlob, &findData);
	if (hFind == INVALID_HANDLE_VALUE)
		return;

	do
	{
		if (!V_strcmp(findData.cFileName, ".") || !V_strcmp(findData.cFileName, ".."))
			continue;

		char relChild[MAX_PATH];
		if (_snprintf_s(relChild, sizeof(relChild), _TRUNCATE, "%s\\%s", pszRelDir, findData.cFileName) <= 0)
			continue;

		if (findData.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
		{
			ModSys_FindWrapFunctions(mod, relChild, nDepth + 1, found, nFound);
			continue;
		}

		const char* const pszExt = V_GetFileExtension(findData.cFileName);
		if (!pszExt || (V_stricmp(pszExt, "nut") && V_stricmp(pszExt, "gnut")))
			continue;

		FILE* pFile = NULL;
		if (fopen_s(&pFile, relChild, "rb") != 0 || !pFile)
			continue;

		fseek(pFile, 0, SEEK_END);
		const long nSize = ftell(pFile);
		fseek(pFile, 0, SEEK_SET);

		if (nSize > 0 && nSize <= MOD_MAX_SCRIPT_BYTES)
		{
			CUtlVector<char> text;
			text.SetCount(static_cast<int>(nSize) + 1);
			const size_t nRead = fread(text.Base(), 1, static_cast<size_t>(nSize), pFile);
			text[static_cast<int>(nRead)] = '\0';

			ModSys_MarkDefinedWraps(mod, text.Base(), found, nFound);
		}

		fclose(pFile);
	} while (nFound < mod->scriptWraps.Count() && FindNextFileA(hFind, &findData));

	FindClose(hFind);
}

//-----------------------------------------------------------------------------
// Purpose: every declared wrap names a function the mod's own scripts define;
//          a dangling name would fail the base script that calls it
//-----------------------------------------------------------------------------
bool CModSystem::ModInstance_t::VerifyScriptWraps()
{
	if (scriptWraps.IsEmpty())
		return true;

	char relDir[MAX_PATH];
	if (_snprintf_s(relDir, sizeof(relDir), _TRUNCATE, "%s%s", basePath.String(), GAME_SCRIPT_PATH) <= 0)
		return false;
	V_FixSlashes(relDir, '\\');
	V_StripTrailingSlash(relDir);

	CUtlVector<bool> found;
	found.SetCount(scriptWraps.Count());
	FOR_EACH_VEC(found, i)
		found[i] = false;

	int nFound = 0;
	ModSys_FindWrapFunctions(this, relDir, 0, found, nFound);

	FOR_EACH_VEC(scriptWraps, i)
	{
		if (!found[i])
		{
			Error(eDLL_T::ENGINE, NO_ERROR,
				"[MOD-WRAP] Mod '%s' wraps '%s' with '%s', which none of its scripts define. Refusing the mod\n",
				id.String(), scriptWraps[i].target.String(), scriptWraps[i].function.String());
			return false;
		}
	}

	return true;
}

// A mod defines its own keys (prefixed with its namespace) and the stock tokens
// it declared; never our own trust UI.
bool CModSystem::ModInstance_t::MayDefineLocKey(const char* const pszKey) const
{
	if (!pszKey || !pszKey[0])
		return false;

	const char* const pszName = pszKey[0] == '#' ? pszKey + 1 : pszKey;
	if (ModSystem_IsProtectedLocKey(pszName))
		return false;

	const int nSpace = static_cast<int>(nameSpace.Length());
	if (nSpace > 0 && !V_strnicmp(pszName, nameSpace.String(), nSpace)
		&& !V_strncmp(pszName + nSpace, MOD_NAMESPACE_SEPARATOR, sizeof(MOD_NAMESPACE_SEPARATOR) - 1))
	{
		return true;
	}

	FOR_EACH_VEC(localizationOverrides, i)
	{
		if (!V_stricmp(pszName, localizationOverrides[i].String()))
			return true;
	}

	return false;
}

//-----------------------------------------------------------------------------
// Purpose: parses "Maps" { "mp_name" "1" }; a mod may only add maps the base
//          install does not ship
//-----------------------------------------------------------------------------
bool CModSystem::ModInstance_t::ParseMaps()
{
	Assert(settingsKV);
	const KeyValues* const pMaps = settingsKV->FindKey("Maps");

	if (!pMaps)
		return true;

	for (KeyValues* pSubKey = pMaps->GetFirstSubKey();
		pSubKey != nullptr; pSubKey = pSubKey->GetNextKey())
	{
		CUtlString mapName = pSubKey->GetName();
		mapName.ToLower();

		char szPrefix[MAX_PATH];
		V_snprintf(szPrefix, sizeof(szPrefix), "mp_%s" MOD_NAMESPACE_SEPARATOR, nameSpace.String());
		const size_t nPrefix = strlen(szPrefix);

		const char* const pszMap = mapName.String();
		const size_t nLen = static_cast<size_t>(mapName.Length());
		const bool bShape = nLen > nPrefix && nLen <= 63 && !V_strncmp(pszMap, szPrefix, nPrefix)
			&& pszMap[strspn(pszMap, "abcdefghijklmnopqrstuvwxyz0123456789_")] == '\0';

		if (!bShape)
		{
			Error(eDLL_T::ENGINE, NO_ERROR,
				"[MOD-OWN] Mod '%s' declares map '%s'; its maps must be named %s<name> (letters, digits, '_', at most 63). Refusing the mod\n",
				id.String(), pSubKey->GetName(), szPrefix);
			return false;
		}

		if (maps.Count() >= MOD_MAX_MAPS)
		{
			Error(eDLL_T::ENGINE, NO_ERROR,
				"[MOD-OWN] Mod '%s' declares more than %d maps. Refusing the mod\n",
				id.String(), MOD_MAX_MAPS);
			return false;
		}

		if (ModSys_BaseShipsMap(pszMap))
		{
			Error(eDLL_T::ENGINE, NO_ERROR,
				"[MOD-OWN] Mod '%s' declares map '%s', which the game already ships. Refusing the mod\n",
				id.String(), pszMap);
			return false;
		}

		maps.AddToTail(mapName);
	}

	return true;
}

//-----------------------------------------------------------------------------
// Purpose: parses "Weapons" { "mp_weapon_name" "1" }; a mod may only add
//          weapons whose script file the base install does not ship. The packed
//          weapon data is checked where the client resolves the weapon.
//-----------------------------------------------------------------------------
bool CModSystem::ModInstance_t::ParseWeapons()
{
	Assert(settingsKV);
	const KeyValues* const pWeapons = settingsKV->FindKey("Weapons");

	if (!pWeapons)
		return true;

	static const char s_szPrefix[] = "mp_weapon_";
	const size_t nPrefix = sizeof(s_szPrefix) - 1;

	for (KeyValues* pSubKey = pWeapons->GetFirstSubKey();
		pSubKey != nullptr; pSubKey = pSubKey->GetNextKey())
	{
		CUtlString weaponName = pSubKey->GetName();
		weaponName.ToLower();

		const char* const pszWeapon = weaponName.String();
		const size_t nLen = static_cast<size_t>(weaponName.Length());
		const bool bShape = nLen > nPrefix && nLen <= 63 && !V_strncmp(pszWeapon, s_szPrefix, nPrefix)
			&& pszWeapon[strspn(pszWeapon, "abcdefghijklmnopqrstuvwxyz0123456789_")] == '\0';

		if (!bShape)
		{
			Error(eDLL_T::ENGINE, NO_ERROR,
				"[MOD-OWN] Mod '%s' declares weapon '%s'; weapons must be named %s<name> (letters, digits, '_', at most 63). Refusing the mod\n",
				id.String(), pSubKey->GetName(), s_szPrefix);
			return false;
		}

		if (weapons.Count() >= MOD_MAX_WEAPONS)
		{
			Error(eDLL_T::ENGINE, NO_ERROR,
				"[MOD-OWN] Mod '%s' declares more than %d weapons. Refusing the mod\n",
				id.String(), MOD_MAX_WEAPONS);
			return false;
		}

		char rel[MAX_PATH];
		if (_snprintf_s(rel, sizeof(rel), _TRUNCATE, "platform\\scripts\\weapons\\%s.txt", pszWeapon) <= 0
			|| ModSys_PathExists(rel))
		{
			Error(eDLL_T::ENGINE, NO_ERROR,
				"[MOD-OWN] Mod '%s' declares weapon '%s', which the game already ships. Refusing the mod\n",
				id.String(), pszWeapon);
			return false;
		}

		weapons.AddToTail(weaponName);
	}

	return true;
}

//-----------------------------------------------------------------------------
// Purpose: parses "ItemFlavors" { "settings/itemflav/.../<ns>__x.rpak" "<root>" };
//          each flavor joins a stock registry root and gets a path-derived id.
//-----------------------------------------------------------------------------
bool CModSystem::ModInstance_t::ParseItemFlavors()
{
	Assert(settingsKV);
	const KeyValues* const pFlavors = settingsKV->FindKey("ItemFlavors");

	if (!pFlavors)
		return true;

	if (realm != MOD_REALM_BOTH)
	{
		Error(eDLL_T::ENGINE, NO_ERROR,
			"[MOD-OWN] Mod '%s' declares item flavors but is not realm 'both'; the server must know every flavor. Refusing the mod\n",
			id.String());
		return false;
	}

	for (KeyValues* pSubKey = pFlavors->GetFirstSubKey();
		pSubKey != nullptr; pSubKey = pSubKey->GetNextKey())
	{
		const char* const pszPath = pSubKey->GetName();
		const char* const pszRoot = pSubKey->GetString();

		if (!ModItemFlavor_IsValidPath(pszPath, nameSpace.String()) || !ModItemFlavor_FindRoot(pszRoot))
		{
			Error(eDLL_T::ENGINE, NO_ERROR,
				"[MOD-OWN] Mod '%s' declares item flavor '%s' under '%s'; flavors are settings/itemflav/.../%s__<name>.rpak "
				"(lowercase) under 'characters' or 'weapons'. Refusing the mod\n",
				id.String(), pszPath, pszRoot, nameSpace.String());
			return false;
		}

		if (itemFlavors.Count() >= MOD_MAX_ITEMFLAVORS)
		{
			Error(eDLL_T::ENGINE, NO_ERROR,
				"[MOD-OWN] Mod '%s' declares more than %d item flavors. Refusing the mod\n",
				id.String(), MOD_MAX_ITEMFLAVORS);
			return false;
		}

		ItemFlavor_t& flavor = itemFlavors[itemFlavors.AddToTail()];
		flavor.root = pszRoot;
		flavor.path = pszPath;
		flavor.id = ModItemFlavor_IdForPath(pszPath);
	}

	return true;
}

static bool ModSys_VerifyOwnedTree(const CModSystem::ModInstance_t* const mod, const char* const pszAbsRoot,
	const char* const pszRelDir, const int nDepth, int& nFiles)
{
	if (nDepth > MOD_MAX_SCAN_DEPTH)
	{
		Error(eDLL_T::ENGINE, NO_ERROR,
			"[MOD-OWN] Mod '%s' nests folders deeper than %d at '%s'. Refusing the mod\n",
			mod->id.String(), MOD_MAX_SCAN_DEPTH, pszRelDir);
		return false;
	}

	char absGlob[MAX_PATH * 2];
	if (_snprintf_s(absGlob, sizeof(absGlob), _TRUNCATE, "%s\\%s%s*",
		pszAbsRoot, pszRelDir, pszRelDir[0] ? "\\" : "") <= 0)
	{
		return false;
	}

	WIN32_FIND_DATAA findData;
	const HANDLE hFind = FindFirstFileA(absGlob, &findData);
	if (hFind == INVALID_HANDLE_VALUE)
		return true;

	bool bOk = true;
	do
	{
		if (!V_strcmp(findData.cFileName, ".") || !V_strcmp(findData.cFileName, ".."))
			continue;

		char relChild[MAX_PATH];
		if (_snprintf_s(relChild, sizeof(relChild), _TRUNCATE, "%s%s%s",
			pszRelDir, pszRelDir[0] ? "\\" : "", findData.cFileName) <= 0)
		{
			bOk = false;
			break;
		}

		if (findData.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)
		{
			Error(eDLL_T::ENGINE, NO_ERROR,
				"[MOD-OWN] Mod '%s' contains a link '%s'. Refusing the mod\n",
				mod->id.String(), relChild);
			bOk = false;
			break;
		}

		if (findData.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
		{
			// Folders count against the cap too, or an empty tree is an unbounded walk.
			if (++nFiles > MOD_MAX_OWNED_FILES)
			{
				Error(eDLL_T::ENGINE, NO_ERROR,
					"[MOD-OWN] Mod '%s' has more than %d files and folders. Refusing the mod\n",
					mod->id.String(), MOD_MAX_OWNED_FILES);
				bOk = false;
				break;
			}

			if (!ModSys_VerifyOwnedTree(mod, pszAbsRoot, relChild, nDepth + 1, nFiles))
			{
				bOk = false;
				break;
			}
			continue;
		}

		if (++nFiles > MOD_MAX_OWNED_FILES)
		{
			Error(eDLL_T::ENGINE, NO_ERROR,
				"[MOD-OWN] Mod '%s' has more than %d files. Refusing the mod\n",
				mod->id.String(), MOD_MAX_OWNED_FILES);
			bOk = false;
			break;
		}

		if (!mod->OwnsPath(relChild))
		{
			Error(eDLL_T::ENGINE, NO_ERROR,
				"[MOD-OWN] Mod '%s' ships '%s', outside its namespace '%s' and its declared maps. Refusing the mod\n",
				mod->id.String(), relChild, mod->nameSpace.String());
			bOk = false;
			break;
		}

	} while (FindNextFileA(hFind, &findData));

	FindClose(hFind);
	return bOk;
}

//-----------------------------------------------------------------------------
// Purpose: a mod lives directly in mods/<folder>/ and ships only files it owns
//-----------------------------------------------------------------------------
bool CModSystem::ModInstance_t::VerifyOwnedFiles()
{
	const char* const pszBase = basePath.String();
	const char* const pszContainer = probe ? MOD_STAGED_DIRECTORY : MOD_BASE_DIRECTORY;
	const size_t nPrefix = strlen(pszContainer) + 1;

	const bool bDirectChild = !V_strnicmp(pszBase, pszContainer, nPrefix - 1)
		&& (pszBase[nPrefix - 1] == '/' || pszBase[nPrefix - 1] == '\\')
		&& pszBase[nPrefix] != '\0'
		&& strcspn(pszBase + nPrefix, "/\\") == strlen(pszBase + nPrefix) - 1;

	if (!bDirectChild)
	{
		Error(eDLL_T::ENGINE, NO_ERROR,
			"[MOD-OWN] Mod settings at '%s' are not directly inside %s/<folder>/. Refusing the mod\n",
			pszBase, pszContainer);
		return false;
	}

	char relRoot[MAX_PATH];
	V_strncpy(relRoot, pszBase, sizeof(relRoot));
	V_FixSlashes(relRoot, '\\');
	V_StripTrailingSlash(relRoot);

	const DWORD attr = GetFileAttributesA(relRoot);
	if (attr == INVALID_FILE_ATTRIBUTES || !(attr & FILE_ATTRIBUTE_DIRECTORY))
	{
		Error(eDLL_T::ENGINE, NO_ERROR,
			"[MOD-OWN] Mod folder '%s' is not under the working directory the game serves files from. Refusing the mod\n",
			relRoot);
		return false;
	}

	int nFiles = 0;
	return ModSys_VerifyOwnedTree(this, relRoot, "", 0, nFiles);
}

#if defined(CLIENT_DLL)
//-----------------------------------------------------------------------------
// Purpose: what a mod may ship and still take effect without a restart. Every
//          other path is read once at process start (or by the menus VM, which
//          lives as long as the process), so an unknown one counts as boot-only.
//-----------------------------------------------------------------------------
static const char* const s_ModLiveRootFiles[] =
{
	"mod.vdf",
	"manifest.json",
	"icon.png",
	"readme.md",
	"changelog.md",
	"license",
	"license.md",
	"license.txt",
};

static const char* const s_ModLivePrefixes[] =
{
	"scripts/vscripts/",
	"scripts/weapons/",
	"scripts/levels/",
	"paks/win64/",
	"paks/win64_server/",
};

static bool ModSys_IsLiveEntry(const char* const pszRel, const bool bDir)
{
	if (!V_strcmp(pszRel, "paks/win64/preload.rson"))
		return false;

	if (!strchr(pszRel, '/'))
	{
		if (bDir)
			return !V_strcmp(pszRel, "scripts") || !V_strcmp(pszRel, "paks");

		for (const char* const pszFile : s_ModLiveRootFiles)
		{
			if (!V_strcmp(pszRel, pszFile))
				return true;
		}
		return false;
	}

	for (const char* const pszPrefix : s_ModLivePrefixes)
	{
		const size_t nPrefix = strlen(pszPrefix);
		if (!V_strncmp(pszRel, pszPrefix, nPrefix))
			return true;
		if (bDir && strlen(pszRel) == nPrefix - 1 && !V_strncmp(pszRel, pszPrefix, nPrefix - 1))
			return true;
	}

	return false;
}

// True on the first boot-only entry, and on anything the walk cannot prove.
static bool ModSys_FindBootOnlyEntry(const char* const pszAbsRoot, const char* const pszRelDir,
	const int nDepth, int& nFiles, char* const pszWhy, const size_t nWhy)
{
	if (nDepth > MOD_MAX_SCAN_DEPTH)
	{
		V_strncpy(pszWhy, "deep folders", nWhy);
		return true;
	}

	char absGlob[MAX_PATH * 2];
	if (_snprintf_s(absGlob, sizeof(absGlob), _TRUNCATE, "%s\\%s%s*",
		pszAbsRoot, pszRelDir, pszRelDir[0] ? "\\" : "") <= 0)
	{
		V_strncpy(pszWhy, "long path", nWhy);
		return true;
	}

	WIN32_FIND_DATAA findData;
	const HANDLE hFind = FindFirstFileA(absGlob, &findData);
	if (hFind == INVALID_HANDLE_VALUE)
		return false;

	bool bFound = false;
	do
	{
		if (!V_strcmp(findData.cFileName, ".") || !V_strcmp(findData.cFileName, ".."))
			continue;

		char relChild[MAX_PATH];
		if (_snprintf_s(relChild, sizeof(relChild), _TRUNCATE, "%s%s%s",
			pszRelDir, pszRelDir[0] ? "/" : "", findData.cFileName) <= 0
			|| ++nFiles > MOD_MAX_OWNED_FILES
			|| (findData.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT))
		{
			V_strncpy(pszWhy, "unreadable files", nWhy);
			bFound = true;
			break;
		}

		V_strlower(relChild);
		const bool bDir = (findData.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
		if (!ModSys_IsLiveEntry(relChild, bDir))
		{
			const char* const pSlash = strchr(relChild, '/');
			const size_t nTop = pSlash ? static_cast<size_t>(pSlash - relChild) : strlen(relChild);
			const size_t nCopy = nTop < nWhy - 1 ? nTop : nWhy - 1;
			memcpy(pszWhy, relChild, nCopy);
			pszWhy[nCopy] = '\0';
			bFound = true;
			break;
		}

		if (bDir && ModSys_FindBootOnlyEntry(pszAbsRoot, relChild, nDepth + 1, nFiles, pszWhy, nWhy))
		{
			bFound = true;
			break;
		}
	} while (FindNextFileA(hFind, &findData));

	FindClose(hFind);
	return bFound;
}

// The menus VM compiles once per process; a compile list that can reach it needs a restart.
static bool ModSys_CompileListReachesUI(const CModSystem::ModInstance_t* const mod)
{
	CUtlVector<char> text;
	if (!ModSys_ReadFile(mod->GetScriptCompileListPath().String(), text))
		return mod->hasScripts;

	const char* const p = text.Base();
	const int n = text.Count();
	for (int i = 0; i < n && p[i]; ++i)
	{
		if (p[i] == '!')
			return true;

		if (p[i] != 'U' || i + 1 >= n || p[i + 1] != 'I')
			continue;

		const bool bLeft = i == 0 || !isalnum(static_cast<unsigned char>(p[i - 1]));
		const bool bRight = i + 2 >= n || !p[i + 2] || !isalnum(static_cast<unsigned char>(p[i + 2]));
		if (bLeft && bRight)
			return true;
	}

	return false;
}

bool CModSystem::ModInstance_t::NeedsRestart(char* const pszWhy, const size_t nWhy) const
{
	char why[64];
	why[0] = '\0';

	const KeyValues* const pConVars = settingsKV ? settingsKV->FindKey("ConVars") : nullptr;
	if (pConVars && pConVars->GetFirstSubKey())
		V_strncpy(why, "settings", sizeof(why));
	else if (localizationFiles.Count() || localizationOverrides.Count())
		V_strncpy(why, "text", sizeof(why));
	else if (datatableOverrides.Count() || datatableAppends.Count())
		V_strncpy(why, "data tables", sizeof(why));
	else if (maps.Count())
		V_strncpy(why, "maps", sizeof(why));

	if (!why[0])
	{
		FOR_EACH_VEC(scriptWraps, i)
		{
			if (scriptWraps[i].contextMask & MOD_WRAP_VM_UI)
			{
				V_strncpy(why, "menu scripts", sizeof(why));
				break;
			}
		}
	}

	if (!why[0] && hasScripts && ModSys_CompileListReachesUI(this))
		V_strncpy(why, "menu scripts", sizeof(why));

	if (!why[0])
	{
		char relRoot[MAX_PATH];
		V_strncpy(relRoot, basePath.String(), sizeof(relRoot));
		V_FixSlashes(relRoot, '\\');
		V_StripTrailingSlash(relRoot);

		char absRoot[MAX_PATH * 2];
		int nFiles = 0;
		if (!ModSys_AbsPath(relRoot, absRoot, sizeof(absRoot)))
			V_strncpy(why, "unreadable files", sizeof(why));
		else
			ModSys_FindBootOnlyEntry(absRoot, "", 0, nFiles, why, sizeof(why));
	}

	if (!why[0])
		return false;

	if (pszWhy && nWhy)
		V_strncpy(pszWhy, why, nWhy);
	return true;
}
#else // CLIENT_DLL
bool CModSystem::ModInstance_t::NeedsRestart(char* const pszWhy, const size_t nWhy) const
{
	if (pszWhy && nWhy)
		V_strncpy(pszWhy, "server", nWhy);
	return true;
}
#endif // !CLIENT_DLL

//-----------------------------------------------------------------------------
// Purpose: parses and stores localization file paths in a vector
//-----------------------------------------------------------------------------
void CModSystem::ModInstance_t::ParseLocalizationFiles()
{
	Assert(settingsKV);
	const KeyValues* pLocalizationFiles = settingsKV->FindKey("LocalizationFiles");

	if (!pLocalizationFiles)
		return;

	int nDeclared = 0;
	for (KeyValues* pSubKey = pLocalizationFiles->GetFirstSubKey();
		pSubKey != nullptr; pSubKey = pSubKey->GetNextKey())
	{
		// Refused entries cost an ownership check each, so the declared count is capped too.
		if (++nDeclared > MOD_MAX_OVERRIDES * 4)
		{
			Warning(eDLL_T::ENGINE, "Mod '%s' declares more than %d localization entries; rest skipped\n",
				name.String(), MOD_MAX_OVERRIDES * 4);
			break;
		}

		if (!ModSystem_IsSafeRelativePath(pSubKey->GetName()) || !OwnsPath(pSubKey->GetName()))
		{
			Warning(eDLL_T::ENGINE, "Skipped localization file with unsafe or unowned path from mod '%s': '%s'\n",
				name.String(), pSubKey->GetName());
			continue;
		}

		const CUtlString fullPath = basePath + pSubKey->GetName();

		bool bDup = false;
		FOR_EACH_VEC(localizationFiles, nExist)
		{
			if (!V_stricmp(localizationFiles[nExist].String(), fullPath.String()))
			{
				bDup = true;
				break;
			}
		}
		if (bDup)
			continue;

		if (localizationFiles.Count() >= MOD_MAX_OVERRIDES)
		{
			Warning(eDLL_T::ENGINE, "Mod '%s' declares more than %d localization files; rest skipped\n",
				name.String(), MOD_MAX_OVERRIDES);
			break;
		}

		localizationFiles.AddToTail(fullPath);
	}
}

void CModSystem::AssignLoadOrder(const CUtlVector<CUtlString>& statusOrder)
{
	int nSafety = 0;
	FOR_EACH_VEC(m_ModList, i)
	{
		if (++nSafety > MAX_MODS_TO_LOAD)
			break;

		ModInstance_t* const pMod = m_ModList[i];
		pMod->loadOrder = INT_MAX;

		FOR_EACH_VEC(statusOrder, j)
		{
			if (j >= MAX_MODS_TO_LOAD)
				break;

			if (!V_stricmp(statusOrder[j].String(), pMod->id.String()) ||
				!V_stricmp(statusOrder[j].String(), GetNormalizedModID(pMod).String()))
			{
				pMod->loadOrder = j;
				break;
			}
		}
	}
}

void CModSystem::StableSortByLoadOrder(void)
{
	const int nCount = m_ModList.Count();
	for (int i = 1; i < nCount; ++i)
	{
		ModInstance_t* const pKey = m_ModList[i];
		int j = i - 1;

		while (j >= 0)
		{
			ModInstance_t* const pCmp = m_ModList[j];
			bool bKeyGoesBefore = false;

			if (pKey->loadOrder != pCmp->loadOrder)
				bKeyGoesBefore = pKey->loadOrder < pCmp->loadOrder;
			else
				bKeyGoesBefore = V_stricmp(pKey->id.String(), pCmp->id.String()) < 0;

			if (!bKeyGoesBefore)
				break;

			m_ModList[j + 1] = pCmp;
			--j;
		}

		m_ModList[j + 1] = pKey;
	}
}

CModSystem::ModInstance_t* CModSystem::FindModById(const char* const pszId) const
{
	const int nIndex = IndexOfModId(pszId);
	if (nIndex < 0)
		return nullptr;

	return m_ModList[nIndex];
}

int CModSystem::IndexOfModId(const char* const pszId) const
{
	if (!pszId || !pszId[0])
		return -1;

	int nSafety = 0;
	FOR_EACH_VEC(m_ModList, i)
	{
		if (++nSafety > MAX_MODS_TO_LOAD)
			break;

		const ModInstance_t* const pMod = m_ModList[i];
		if (!V_stricmp(pMod->id.String(), pszId))
			return i;
		if (!V_stricmp(GetNormalizedModID(pMod).String(), pszId))
			return i;
	}

	return -1;
}

void CModSystem::ApplyRealmFilter(void)
{
	int nSafety = 0;
	FOR_EACH_VEC(m_ModList, i)
	{
		if (++nSafety > MAX_MODS_TO_LOAD)
			break;

		ModInstance_t* const pMod = m_ModList[i];

#if defined(CLIENT_DLL)
		if (pMod->realm != ModInstance_t::MOD_REALM_SERVER)
			continue;
#else
		if (pMod->realm != ModInstance_t::MOD_REALM_CLIENT)
			continue;
#endif // !CLIENT_DLL

		if (pMod->state == eModState::DISABLED)
			continue;

		pMod->SetState(eModState::DISABLED);
		Warning(eDLL_T::MODSYSTEM, "[MOD-ORDER] '%s' disabled: realm '%s' does not apply\n",
			pMod->id.String(), ModSystem_RealmToString(pMod->realm));
	}
}

void CModSystem::ResolveHardDependencies(void)
{
	const int nCount = m_ModList.Count();
	if (nCount <= 0)
		return;

	// The graph does not change between passes; resolve every edge once (-1 = not installed)
	// so a disable cascade costs passes x edges, not passes x edges x list scans.
	std::vector<std::vector<int>> depIndices(static_cast<size_t>(nCount));
	for (int i = 0; i < nCount && i < MAX_MODS_TO_LOAD; ++i)
	{
		FOR_EACH_VEC(m_ModList[i]->dependencies, d)
			depIndices[static_cast<size_t>(i)].push_back(IndexOfModId(m_ModList[i]->dependencies[d].String()));
	}

	for (int nPass = 0; nPass < nCount && nPass < MAX_MODS_TO_LOAD; ++nPass)
	{
		bool bChanged = false;

		for (int i = 0; i < nCount && i < MAX_MODS_TO_LOAD; ++i)
		{
			ModInstance_t* const pMod = m_ModList[i];
			if (!pMod->IsEnabled())
				continue;

			FOR_EACH_VEC(pMod->dependencies, d)
			{
				const char* const pszDep = pMod->dependencies[d].String();
				const int nDep = depIndices[static_cast<size_t>(i)][static_cast<size_t>(d)];
				if (nDep >= 0 && m_ModList[nDep]->IsEnabled())
					continue;

				Warning(eDLL_T::MODSYSTEM, "[MOD-ORDER] '%s' disabled: missing dependency '%s'\n",
					pMod->id.String(), pszDep);
				pMod->SetState(eModState::DISABLED);
				bChanged = true;
				break;
			}
		}

		if (!bChanged)
			break;
	}
}

static int ModSystem_CountListMatches(const CUtlVector<CUtlString>& list,
	const char* const pszId, const char* const pszNormalizedId)
{
	int nCount = 0;

	FOR_EACH_VEC(list, i)
	{
		const char* const pszEntry = list[i].String();
		if ((pszId && !V_stricmp(pszEntry, pszId)) ||
			(pszNormalizedId && pszNormalizedId[0] && !V_stricmp(pszEntry, pszNormalizedId)))
		{
			++nCount;
		}
	}

	return nCount;
}

void CModSystem::SortByDependencies(void)
{
	m_ResolvedModList.RemoveAll();

	const int nCount = m_ModList.Count();
	const int nCap = (nCount < MAX_MODS_TO_LOAD) ? nCount : MAX_MODS_TO_LOAD;
	if (nCap <= 0)
		return;

	for (int i = 0; i < nCap; ++i)
	{
		m_ResolvedModList.AddToTail(m_ModList[i]);
		m_ModList[i]->loadOrder = i;
	}

	if (nCap <= 1)
		return;

	CUtlVector<int> enabledIdx;
	for (int i = 0; i < nCap; ++i)
	{
		if (m_ModList[i]->IsEnabled())
			enabledIdx.AddToTail(i);
	}

	const int nEnabled = enabledIdx.Count();
	if (nEnabled <= 0)
		return;

	CUtlVector<int> listToEnabled;
	listToEnabled.SetCount(nCap);
	listToEnabled.FillWithValue(-1);
	for (int e = 0; e < nEnabled; ++e)
		listToEnabled[enabledIdx[e]] = e;

	CUtlVector<int> nInDegree;
	nInDegree.SetCount(nEnabled);
	nInDegree.FillWithValue(0);

	for (int e = 0; e < nEnabled; ++e)
	{
		const ModInstance_t* const pMod = m_ModList[enabledIdx[e]];

		FOR_EACH_VEC(pMod->dependencies, d)
		{
			const int nDepList = IndexOfModId(pMod->dependencies[d].String());
			if (nDepList >= 0 && nDepList < nCap && listToEnabled[nDepList] >= 0)
				nInDegree[e]++;
		}

		FOR_EACH_VEC(pMod->loadAfter, d)
		{
			const int nDepList = IndexOfModId(pMod->loadAfter[d].String());
			if (nDepList >= 0 && nDepList < nCap && listToEnabled[nDepList] >= 0)
				nInDegree[e]++;
		}
	}

	CUtlVector<int> nPlaced;
	nPlaced.SetCount(nEnabled);
	nPlaced.FillWithValue(0);

	CUtlVector<int> sortedEnabled;

	for (int nPass = 0; nPass < nEnabled; ++nPass)
	{
		int nFound = -1;

		for (int e = 0; e < nEnabled; ++e)
		{
			if (!nPlaced[e] && nInDegree[e] == 0)
			{
				nFound = e;
				break;
			}
		}

		if (nFound < 0)
			break;

		sortedEnabled.AddToTail(enabledIdx[nFound]);
		nPlaced[nFound] = 1;

		const char* const pszPlacedId = m_ModList[enabledIdx[nFound]]->id.String();
		const char* const pszPlacedNorm = GetNormalizedModID(m_ModList[enabledIdx[nFound]]).String();

		for (int e = 0; e < nEnabled; ++e)
		{
			if (nPlaced[e])
				continue;

			const ModInstance_t* const pMod = m_ModList[enabledIdx[e]];
			nInDegree[e] -= ModSystem_CountListMatches(pMod->dependencies, pszPlacedId, pszPlacedNorm);
			nInDegree[e] -= ModSystem_CountListMatches(pMod->loadAfter, pszPlacedId, pszPlacedNorm);
		}
	}

	if (sortedEnabled.Count() != nEnabled)
	{
		const char* pszCycle = "?";
		for (int e = 0; e < nEnabled; ++e)
		{
			if (!nPlaced[e])
			{
				pszCycle = m_ModList[enabledIdx[e]]->id.String();
				break;
			}
		}

		Error(eDLL_T::MODSYSTEM, NO_ERROR,
			"[MOD-ORDER] dependency cycle involving '%s'; keeping file order\n", pszCycle);
		return;
	}

	m_ResolvedModList.RemoveAll();

	for (int e = 0; e < sortedEnabled.Count(); ++e)
		m_ResolvedModList.AddToTail(m_ModList[sortedEnabled[e]]);

	for (int i = 0; i < nCap; ++i)
	{
		if (!m_ModList[i]->IsEnabled())
			m_ResolvedModList.AddToTail(m_ModList[i]);
	}

	FOR_EACH_VEC(m_ResolvedModList, i)
		m_ResolvedModList[i]->loadOrder = i;
}

static uint64_t ModSystem_HashFNV1a64(const char* const pData, const size_t nLen)
{
	uint64_t nHash = 0xCBF29CE484222325ULL;

	for (size_t i = 0; i < nLen; ++i)
	{
		nHash ^= static_cast<unsigned char>(pData[i]);
		nHash *= 0x100000001B3ULL;
	}

	return nHash;
}

static int __cdecl ModSystem_CompareCUtlStringCI(const CUtlString* pA, const CUtlString* pB)
{
	const int nCmp = V_stricmp(pA->String(), pB->String());
	if (nCmp != 0)
		return nCmp;

	return V_strcmp(pA->String(), pB->String());
}

static bool ModSystem_IsAttestationChar(const char ch)
{
	if ((ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z'))
		return true;
	if (ch >= '0' && ch <= '9')
		return true;

	return ch == '.' || ch == '_' || ch == ',' || ch == '+' || ch == '#' || ch == '-' || ch == ':' || ch == '@';
}

static bool ModSystem_IsHexChar(const char ch)
{
	if (ch >= '0' && ch <= '9')
		return true;
	if (ch >= 'a' && ch <= 'f')
		return true;
	if (ch >= 'A' && ch <= 'F')
		return true;

	return false;
}

static bool ModSystem_ParseHexU64(const char* const pHex, uint64_t& nOut)
{
	nOut = 0;

	for (int i = 0; i < 16; ++i)
	{
		const char ch = pHex[i];
		unsigned int nNibble;
		if (ch >= '0' && ch <= '9')
			nNibble = static_cast<unsigned int>(ch - '0');
		else if (ch >= 'a' && ch <= 'f')
			nNibble = static_cast<unsigned int>(ch - 'a') + 10;
		else if (ch >= 'A' && ch <= 'F')
			nNibble = static_cast<unsigned int>(ch - 'A') + 10;
		else
			return false;

		nOut = (nOut << 4) | nNibble;
	}

	return true;
}

bool ModSystem_BuildAttestation(char* const pBuf, const size_t bufSize)
{
	if (!pBuf || bufSize < 1)
		return false;

	CUtlVector<CUtlString> ids;

	if (ModSystem()->IsEnabled())
	{
		ModSystem()->LockModList();

		int nSafety = 0;
		FOR_EACH_VEC(ModSystem()->GetModList(), i)
		{
			if (++nSafety > MAX_MODS_TO_LOAD)
				break;

			const CModSystem::ModInstance_t* const pMod = ModSystem()->GetModList()[i];
			if (!pMod || !pMod->IsEnabled())
				continue;

			ids.AddToTail(ModSystem()->GetNormalizedModID(pMod));
		}

		ModSystem()->UnlockModList();
	}

	if (ids.Count() > 1)
	{
		const int nCount = ids.Count();
		for (int i = 1; i < nCount; ++i)
		{
			CUtlString key = ids[i];
			int j = i - 1;
			while (j >= 0 && ModSystem_CompareCUtlStringCI(&key, &ids[j]) < 0)
			{
				ids[j + 1] = ids[j];
				--j;
			}
			ids[j + 1] = key;
		}
	}

	if (PluginHost_HostRealm() == CAFE_REALM_CLIENT)
	{
		char tokens[CAFE_PLUGIN_MAX][48];
		const int nTok = PluginHost_CopyAttestTokens(tokens, CAFE_PLUGIN_MAX);
		for (int i = 0; i < nTok; ++i)
			ids.AddToTail(tokens[i]);
		char engineTokens[64][48];
		const int nEng = EngineMods_CopyAttestTokens(engineTokens, 64);
		for (int i = 0; i < nEng; ++i)
			ids.AddToTail(engineTokens[i]);
		if (PluginHost_AttestDev())
			ids.AddToTail("p:dev");
	}

	CUtlString fullJoin;
	FOR_EACH_VEC(ids, i)
	{
		if (i)
			fullJoin.Append(",");
		fullJoin.Append(ids[i].String());
	}

	char szPayload[MOD_ATTESTATION_MAX_LEN];
	szPayload[0] = '\0';

	if (fullJoin.IsEmpty())
	{
		szPayload[0] = '-';
		szPayload[1] = '\0';
	}
	else if (fullJoin.Length() <= MOD_ATTESTATION_PAYLOAD_MAX)
	{
		V_snprintf(szPayload, sizeof(szPayload), "%s", fullJoin.String());
	}
	else
	{
		const char* const pJoin = fullJoin.String();
		size_t nCut = 0;

		for (size_t i = 0; pJoin[i] && i <= MOD_ATTESTATION_PAYLOAD_MAX; ++i)
		{
			if (pJoin[i] == ',')
				nCut = i;
		}

		if (nCut == 0)
		{
			szPayload[0] = ',';
			szPayload[1] = '+';
			szPayload[2] = '\0';
		}
		else
		{
			memcpy(szPayload, pJoin, nCut);
			szPayload[nCut] = ',';
			szPayload[nCut + 1] = '+';
			szPayload[nCut + 2] = '\0';
		}
	}

	const size_t nPayloadLen = V_strlen(szPayload);
	const uint64_t nHash = ModSystem_HashFNV1a64(szPayload, nPayloadLen);

	const size_t nCap = (bufSize < MOD_ATTESTATION_MAX_LEN) ? bufSize : MOD_ATTESTATION_MAX_LEN;
	const int nWritten = V_snprintf(pBuf, nCap, "%s#%016llx", szPayload, static_cast<unsigned long long>(nHash));
	if (nWritten < 0 || static_cast<size_t>(nWritten) >= nCap)
		return false;

	return true;
}

static bool ModSystem_IsPluginAttestToken(const char* const tok, const size_t n)
{
	if (n == 5 && memcmp(tok, "p:dev", 5) == 0)
		return true;
	if (n < 2 + 3 + 1 + 8 || tok[0] != 'p' || tok[1] != ':')
		return false;

	size_t idLen = 0;
	const char* at = nullptr;
	for (size_t i = 2; i < n; ++i)
	{
		if (tok[i] == '@')
		{
			at = tok + i;
			break;
		}
		const char c = tok[i];
		if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_'))
			return false;
		++idLen;
	}
	if (!at || idLen < 3 || idLen > 32)
		return false;
	if (static_cast<size_t>(n - static_cast<size_t>(at - tok) - 1) != 8)
		return false;
	for (int i = 1; i <= 8; ++i)
	{
		const char c = at[i];
		if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F')))
			return false;
	}
	return true;
}

bool ModSystem_ParseAttestation(const char* const pAttestation, CUtlVector<CUtlString>& outIds,
	bool& bTruncated, CUtlVector<CUtlString>* pOutEngineMods)
{
	outIds.RemoveAll();
	if (pOutEngineMods)
		pOutEngineMods->RemoveAll();
	bTruncated = false;

	if (!pAttestation || !pAttestation[0])
		return false;

	const size_t nLen = V_strlen(pAttestation);
	if (nLen >= MOD_ATTESTATION_MAX_LEN)
		return false;

	for (size_t i = 0; i < nLen; ++i)
	{
		if (!ModSystem_IsAttestationChar(pAttestation[i]))
			return false;
	}

	const char* pHash = nullptr;
	for (size_t i = nLen; i > 0; --i)
	{
		if (pAttestation[i - 1] == '#')
		{
			pHash = pAttestation + (i - 1);
			break;
		}
	}

	if (!pHash || pHash == pAttestation)
		return false;

	const char* const pHex = pHash + 1;
	if (V_strlen(pHex) != 16)
		return false;

	for (int i = 0; i < 16; ++i)
	{
		if (!ModSystem_IsHexChar(pHex[i]))
			return false;
	}

	uint64_t nExpect = 0;
	if (!ModSystem_ParseHexU64(pHex, nExpect))
		return false;

	const size_t nPayloadLen = static_cast<size_t>(pHash - pAttestation);
	if (nPayloadLen == 0 || nPayloadLen >= MOD_ATTESTATION_MAX_LEN)
		return false;

	char szPayload[MOD_ATTESTATION_MAX_LEN];
	memcpy(szPayload, pAttestation, nPayloadLen);
	szPayload[nPayloadLen] = '\0';

	for (size_t i = 0; i < nPayloadLen; ++i)
	{
		if (szPayload[i] == '#')
			return false;
	}

	const uint64_t nGot = ModSystem_HashFNV1a64(szPayload, nPayloadLen);
	if (nGot != nExpect)
		return false;

	if (nPayloadLen == 1 && szPayload[0] == '-')
		return true;

	size_t nIdsLen = nPayloadLen;
	if (nIdsLen >= 2 && szPayload[nIdsLen - 2] == ',' && szPayload[nIdsLen - 1] == '+')
	{
		bTruncated = true;
		nIdsLen -= 2;
		szPayload[nIdsLen] = '\0';
	}

	if (nIdsLen == 0)
		return true;

	size_t nStart = 0;
	for (size_t i = 0; i <= nIdsLen; ++i)
	{
		if (i < nIdsLen && szPayload[i] != ',')
			continue;

		const size_t nTokLen = i - nStart;
		if (nTokLen == 0)
			return false;

		if (outIds.Count() >= MAX_MODS_TO_LOAD)
			return false;

		char szTok[MOD_ATTESTATION_MAX_LEN];
		if (nTokLen >= sizeof(szTok))
			return false;

		memcpy(szTok, szPayload + nStart, nTokLen);
		szTok[nTokLen] = '\0';

		if (nTokLen >= 2 && szTok[0] == 'p' && szTok[1] == ':')
		{
			if (!ModSystem_IsPluginAttestToken(szTok, nTokLen))
				return false;
			nStart = i + 1;
			continue;
		}

		if (nTokLen >= 2 && szTok[0] == 'e' && szTok[1] == ':')
		{
			if (!EngineMod_IsAttestToken(szTok, nTokLen))
				return false;
			if (pOutEngineMods)
			{
				if (pOutEngineMods->Count() >= 64)
					return false;
				pOutEngineMods->AddToTail(szTok);
			}
			nStart = i + 1;
			continue;
		}

		if (!ModSystem_ModIDHasValidShape(szTok))
			return false;

		outIds.AddToTail(szTok);
		nStart = i + 1;
	}

	return true;
}

void ModSystem_ComputeMissing(const CUtlVector<CUtlString>& required, CUtlVector<CUtlString>& outMissing)
{
	outMissing.RemoveAll();

	if (required.Count() == 0)
		return;

	if (!ModSystem()->IsEnabled())
	{
		int nSafety = 0;
		FOR_EACH_VEC(required, i)
		{
			if (++nSafety > MAX_MODS_TO_LOAD)
				break;

			outMissing.AddToTail(required[i]);
		}

		return;
	}

	CUtlVector<CUtlString> haveRaw;
	CUtlVector<CUtlString> haveNorm;

	ModSystem()->LockModList();

	int nSafety = 0;
	FOR_EACH_VEC(ModSystem()->GetModList(), i)
	{
		if (++nSafety > MAX_MODS_TO_LOAD)
			break;

		const CModSystem::ModInstance_t* const pMod = ModSystem()->GetModList()[i];
		if (!pMod || !pMod->IsEnabled())
			continue;

		haveRaw.AddToTail(pMod->id);
		haveNorm.AddToTail(ModSystem()->GetNormalizedModID(pMod));
	}

	ModSystem()->UnlockModList();

	int nReqSafety = 0;
	FOR_EACH_VEC(required, r)
	{
		if (++nReqSafety > MAX_MODS_TO_LOAD)
			break;

		const char* const pszReq = required[r].String();
		bool bFound = false;

		FOR_EACH_VEC(haveRaw, i)
		{
			if (!V_stricmp(haveRaw[i].String(), pszReq))
			{
				bFound = true;
				break;
			}
		}

		if (!bFound)
		{
			FOR_EACH_VEC(haveNorm, i)
			{
				if (!V_stricmp(haveNorm[i].String(), pszReq))
				{
					bFound = true;
					break;
				}
			}
		}

		if (!bFound)
			outMissing.AddToTail(required[r]);
	}
}

bool ModSystem_HasRequiredMods(const CUtlVector<CUtlString>& required)
{
	CUtlVector<CUtlString> missing;
	ModSystem_ComputeMissing(required, missing);
	return missing.Count() == 0;
}

CModSystem g_ModSystem;

