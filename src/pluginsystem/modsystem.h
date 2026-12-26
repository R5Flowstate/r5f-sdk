#pragma once

#include <atomic>
#include <string>
#include <utility>
#include <vector>
#include "tier1/utlhash.h"
#include "tier1/keyvalues.h"
#include "rtech/rson.h"
#include "filesystem/filesystem.h"
#include "vscript/ivscript.h"
#include "pluginsystem/mod_overrides_util.h"

#define MOD_BASE_DIRECTORY "mods"
#define MOD_STATUS_LIST_FILE MOD_BASE_DIRECTORY"/mods.vdf"
#define MOD_REQUIRED_LIST_FILE MOD_BASE_DIRECTORY"/required_mods.vdf"
#define MOD_ALLOWED_LIST_FILE MOD_BASE_DIRECTORY"/allowed_mods.vdf"
#define MOD_SETTINGS_FILE "mod.vdf"
// Downloaded, checked mods wait here until the game moves them into mods/.
#define MOD_STAGED_DIRECTORY ".r5f/staged"
#define MAX_MODS_TO_LOAD 1024
#define MOD_MAX_MANIFEST_BYTES (4 * 1024 * 1024)
#define MOD_MAX_SCAN_DEPTH 8
#define MOD_ATTESTATION_MAX_LEN 256
#define MOD_MAX_OWNED_FILES 8192
#define MOD_MAX_MAPS 16
#define MOD_MAX_WEAPONS 16
#define MOD_MAX_OVERRIDES 64
#define MOD_MAX_OVERRIDE_ENTRIES 64
#define MOD_MAX_OVERRIDE_TOTAL 128
#define MOD_MAX_WEAPON_PATCH_FILES 16
#define MOD_MAX_WEAPON_PATCH_WEAPONS 32
#define MOD_MAX_WEAPON_PATCH_FIELDS 64
#define MOD_MAX_DEPENDENCIES 64
#define MOD_MAX_FEATURES 64
#define MOD_MAX_CONVARS 128
#define MOD_MAX_CONSTANTS 32
#define MOD_NAMESPACE_SEPARATOR "__"
#define MOD_MAX_SCRIPT_WRAPS 64
// 1 << script VM context (server 0, client 1, ui 2)
#define MOD_WRAP_VM_SERVER (1 << 0)
#define MOD_WRAP_VM_CLIENT (1 << 1)
#define MOD_WRAP_VM_UI (1 << 2)
#define MOD_MAX_SCRIPT_BYTES (4 * 1024 * 1024)
// Two edits per wrapped definition; a real target is defined a handful of times per file.
#define MOD_WRAP_MAX_EDITS_PER_FILE 512
#define MOD_WRAP_MAX_CHAINS 256

bool ModSystem_IsSafeRelativePath(const char* const pPath);
KeyValues* ModSystem_LoadKeyValuesCapped(const char* const pszPath, const char* const pszPathID,
	const char* const pszRootName, const ssize_t nMaxBytes);
bool ModSystem_IsProtectedLocKey(const char* const pszKey);

class CModAppSystemGroup;

class CModSystem
{
public:
	enum eModState : int8_t
	{
		UNLOADED = -1, // loading was unsuccessful (error occurred)
		LOADING,       // if mod is being loaded
		LOADED,        // if a mod has been loaded
		DISABLED,      // if disabled by user
		ENABLED,       // if enabled by user and loaded properly
	};

	struct ModInstance_t
	{
		enum eModRealm : int8_t
		{
			MOD_REALM_BOTH = 0,
			MOD_REALM_CLIENT,
			MOD_REALM_SERVER,
		};

		// bProbe: validate a folder under MOD_STAGED_DIRECTORY; never activated.
		ModInstance_t(CModSystem* const _parentClass, const CUtlString& basePath, const bool bProbe = false);
		~ModInstance_t();

		// True when part of the mod only takes effect at process start (ConVars, text,
		// audio bank, preload paks, configs, menu scripts...); pszWhy names the first one.
		bool NeedsRestart(char* const pszWhy, const size_t nWhy) const;

		bool ParseSettings();
		void Activate();
		void ParseConVars();
		void ParseDependencies();
		bool ParseRequiredFeatures();
		void ParseLocalizationFiles();
		bool ParseConstants();
		bool ParseMaps();
		bool ParseWeapons();
		bool ParseItemFlavors();
		bool ParseOverrides();
		bool ParseWeaponPatches();
		bool ParseAISettings();
		bool ParseRigExtend();
		bool ParseScriptWraps();
		bool VerifyScriptWraps();
		bool ParseHttpHosts();
		bool MayDefineLocKey(const char* const pszKey) const;
		bool VerifyOwnedFiles();
		bool OwnsPath(const char* const pszRel) const;

		inline void SetState(const eModState newState) { state = newState; };

		inline bool IsLoaded() const { return state == eModState::LOADED; };
		inline bool IsEnabled() const { return state == eModState::ENABLED; };

		bool ShouldLoadPaks(const char* const targetPlaylist) const;

		inline const CUtlString& GetBasePath() const { return basePath; };
		inline CUtlString GetScriptCompileListPath() const { return basePath + GAME_SCRIPT_COMPILELIST; };

		KeyValues* GetSettingsKeyRequired(const char* settingsPath, const char* key) const;

		inline RSON::Node_t* LoadScriptCompileList(bool* const parseFailure) const
		{
			return RSON::LoadFromFile(GetScriptCompileListPath().Get(), "GAME", parseFailure);
		};

		CModSystem* parentClass;
		KeyValues* settingsKV;

		UtlHashHandle_t idHashHandle;

		eModState state = eModState::UNLOADED;
		eModRealm realm = MOD_REALM_BOTH;
		bool hasSearchPath;
		bool hasPrecompiledScripts;
		bool hasScripts;
		bool userEnabled;
		bool activated;
		bool probe;
		int loadOrder; // resolved execution index; mods.vdf uses m_ModList order

		CUtlVector<CUtlString> localizationFiles;
		CUtlVector<ConVar*> conVars;
		CUtlVector<CUtlString> dependencies;
		CUtlVector<CUtlString> loadAfter;
		CUtlVector<CUtlString> maps;
		CUtlVector<CUtlString> weapons; // declared mp_weapon_* names the base does not ship
		CUtlVector<CUtlString> datatableOverrides; // stock table stems, lowercase, optional "sub/" prefix
		CUtlVector<CUtlString> datatableAppends; // table stems this mod adds rows to (datatable_append/<stem>.csv)
		CUtlVector<CUtlString> localizationOverrides; // stock human tokens

		struct Override_t
		{
			CUtlString stock;
			CUtlString mod;
		};
		CUtlVector<Override_t> modelOverrides;
		CUtlVector<Override_t> soundOverrides;
		CUtlVector<Override_t> settingOverrides;

		struct WeaponPatch_t
		{
			CUtlString weapon;
			CUtlString field;
			CUtlString op;
			double value;
		};
		CUtlVector<WeaponPatch_t> weaponPatches;

		CUtlVector<CUtlString> aiSettingsFiles; // scripts/aisettings/<namespace>__*.txt, in declared order
		CUtlVector<CUtlString> rigExtendFiles; // full paths of append-only rig_extend row files

		struct ItemFlavor_t
		{
			CUtlString root; // base_itemflavors array the flavor joins
			CUtlString path; // settings/itemflav/.../<namespace>__*.rpak
			uint32_t id;     // ModItemFlavor_IdForPath
		};
		CUtlVector<ItemFlavor_t> itemFlavors;

		struct ScriptWrap_t
		{
			CUtlString target;   // base script function
			CUtlString function; // the mod's function, "<namespace>__*"
			int contextMask;     // MOD_WRAP_VM_*
			bool replace;        // same signature as the target, never sees the original
		};
		CUtlVector<ScriptWrap_t> scriptWraps;

		struct Const_t
		{
			CUtlString name;
			CUtlString target;
		};
		CUtlVector<Const_t> constants; // mod.vdf Constants, compile-time bools for the mod's own files
		CUtlVector<CUtlString> httpHosts; // mod.vdf HttpHosts, lowercase host names

		CUtlString author;
		CUtlString name;
		CUtlString id;
		CUtlString description;
		CUtlString version;

		CUtlString basePath;
		CUtlString nameSpace; // lowercase id, '.' as '_'; every file the mod ships carries it
		CUtlString sigConVars;
		CUtlString sigSettingsOverrides;
		CUtlString sigHttpHosts;
		CUtlString sigPaks;
		CUtlString sigPlugins;
	};

	CModSystem();
	~CModSystem();

	void Init();
	void Shutdown();

	// Main thread, between sessions. Re-reads mods/ and mods.vdf. Instances whose folder is
	// not in touchedFolders ("mods/<folder>/") are kept with their ConVars; touched and
	// vanished ones leave the lists but stay allocated until Shutdown, since nothing
	// guarantees no caller still holds one.
	void Rescan(const CUtlVector<CUtlString>& touchedFolders);
	// -moddev only: reparse existing mods' scripts, wraps, weapon files and patches in place.
	// A changed mod set, ConVars, paks, plugins, HttpHosts or settings overrides is reported
	// and left for a restart.
	void ModDevReload(void);

	// load mod enabled/disabled status from file on disk
	void LoadModStatusList(CUtlMap<CUtlString, bool>& enabledList, CUtlVector<CUtlString>* pOrderOut = nullptr);
	void WriteModStatusList();
	// Writes mods.vdf. Session end only.
	bool StageUserList(const char* const* pIds, const bool* pEnabled, int nCount);
	// Writes mods.vdf from ids alone; read by the next Init or Rescan.
	bool WriteStatusListRaw(const char* const* pIds, const bool* pEnabled, int nCount);

	// required mods list lives in a separate file
	void LoadRequiredMods();

	void LoadAllowedMods();

	bool IsEnabled() const;
	// True once Init has run, with or without mods: the resolved list is final for boot readers.
	bool IsInitDone() const { return m_bInitDone.load(std::memory_order_acquire); }
	void SetInitDone(void) { m_bInitDone.store(true, std::memory_order_release); }

	const inline CUtlVector<ModInstance_t*>& GetModList() { return m_ModList; };
	const inline CUtlVector<ModInstance_t*>& GetResolvedModList() { return m_ResolvedModList; };
	const void LockModList() { m_ModListMutex.Lock(); }
	const void UnlockModList() { m_ModListMutex.Unlock(); }

	// Required mods (read from MOD_REQUIRED_LIST_FILE)
	const inline CUtlVector<CUtlString>& GetRequiredMods() const { return m_RequiredMods; }
	inline void SetRequiredMods(const CUtlVector<CUtlString>& mods) { m_RequiredMods = mods; }

	const inline CUtlVector<CUtlString>& GetAllowedMods() const { return m_AllowedMods; }
	inline void SetAllowedMods(const CUtlVector<CUtlString>& mods) { m_AllowedMods = mods; }

	const CUtlString& GetNormalizedModID(const ModInstance_t* const mod) const;

private:
	void AssignLoadOrder(const CUtlVector<CUtlString>& statusOrder);
	void StableSortByLoadOrder(void);
	void ApplyStatusEnabled(const CUtlMap<CUtlString, bool>& enabledList);
	bool IsStatusListDirty(const CUtlVector<CUtlString>& statusOrder) const;
	void ApplyRealmFilter(void);
	void ResolveHardDependencies(void);
	void SortByDependencies(void);
	ModInstance_t* FindModById(const char* const pszId) const;
	int IndexOfModId(const char* const pszId) const;
	void RebuildIdHashMap(void);
	void ResolveModList(void);

	CUtlVector<ModInstance_t*> m_ModList;
	CUtlVector<ModInstance_t*> m_RetiredMods;
	CUtlVector<ModInstance_t*> m_ResolvedModList;
	CUtlHash<CUtlString> m_ModIdHashMap;
	CThreadMutex m_ModListMutex;
	std::atomic<bool> m_bInitDone = false;
	CUtlVector<CUtlString> m_RequiredMods;
	CUtlVector<CUtlString> m_AllowedMods;
};

extern CModSystem g_ModSystem;

FORCEINLINE CModSystem* ModSystem()
{
	return &g_ModSystem;
}

const char* ModSystem_StateToString(const CModSystem::eModState state);
const char* ModSystem_RealmToString(const CModSystem::ModInstance_t::eModRealm realm);
// True when the process was launched with -moddev; cached after the first call.
bool ModSystem_DevMode();
// Queue a moddev_reload command to run outside VM execution on the next host frame.
void ModSystem_ModDevReloadFrame(void);
// Writes the id of the enabled mod whose "<namespace>/" folder appears in the
// script path; false when no enabled mod owns it.
bool ModSystem_ModIdForPath(const char* const pszPath, char* const pszOutId, const size_t nOutSize);
unsigned ModSystem_ModListEpoch(void);
// Win32 leaf-name enumeration of one mod subdirectory. Engine FindFirstEx is
// unusable on the S21 client, so this never touches the engine filesystem.
bool ModSystem_ListModFiles(const CModSystem::ModInstance_t* const mod, const char* const pszSubDir,
	const char* const pszExt, CUtlVector<CUtlString>& outFiles);
bool ModSystem_ResolveWeaponFile(const char* const pszWeapon, char* const pszOut, const size_t nOutSize);
bool ModSystem_ReadWeaponFile(const char* const pszWeapon, std::string& out);
bool ModSystem_ResolveOverride(const char* section, const char* key, char* out, size_t outSize);
bool ModSystem_ResolveOverrideEx(const char* section, const char* key, ModOverrideValue_t& out);
void ModSystem_CollectOverrides(const char* section, std::vector<ModOverrideEntry_t>& out, bool bActiveOnly);
void ModSystem_MarkOverrideRefused(const char* section, const char* key, const char* reason);
void ModSystem_ApplyWeaponPatches(const char* weapon, std::string& text);
bool ModSystem_GetPatchedWeaponFields(const char* weapon, std::vector<std::pair<std::string, std::string>>& out);

struct ModItemFlavorEntry_t
{
	std::string root;
	std::string path;
	std::string modId;
	uint32_t id;
};
// Item flavors of enabled mods in load order. A flavor whose id another mod already
// took is left out, so every reader sees the same set.
void ModSystem_CollectItemFlavors(std::vector<ModItemFlavorEntry_t>& out);

struct ModRigExtendFile_t
{
	std::string path;
	std::string nameSpace;
};
// RigExtend row files of enabled mods in load order.
void ModSystem_CollectRigExtendFiles(std::vector<ModRigExtendFile_t>& out);
void ModSystem_PrewarmWeaponFiles(void);
bool ModSystem_ApplyAutoloadLine(const CModSystem::ModInstance_t* const mod, const char* const pszLine);

// FNV-1a checksum over the transmitted payload; detects corruption, not a MAC.
bool ModSystem_BuildAttestation(char* const pBuf, const size_t bufSize);
bool ModSystem_ParseAttestation(const char* const pAttestation, CUtlVector<CUtlString>& outIds,
	bool& bTruncated, CUtlVector<CUtlString>* pOutEngineMods = nullptr);
void ModSystem_ComputeMissing(const CUtlVector<CUtlString>& required, CUtlVector<CUtlString>& outMissing);
bool ModSystem_HasRequiredMods(const CUtlVector<CUtlString>& required);
