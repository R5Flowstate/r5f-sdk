#ifndef CORE_S30_MODS_S30_H
#define CORE_S30_MODS_S30_H
//=============================================================================//
//
// Purpose: SDK mods for the S30 client: mods/<folder>/mod.vdf, read with the
// same rules the S21 client and the dedi apply (one install folder serves all).
//
//=============================================================================//
#include <cstdint>
#include <string>
#include <utility>
#include <vector>
#include "pluginsystem/mod_overrides_util.h"
#include "pluginsystem/mod_settings.h"

struct S30ModConVar_t
{
	std::string name;
	std::string defaultValue;
	std::string help;
	int flags = 0;
	bool hasMin = false;
	bool hasMax = false;
	float min = 0.f;
	float max = 0.f;
	bool hasSetting = false;
	ModSetting_t setting;
};

enum S30ModWrapVM_e
{
	S30_MODWRAP_SERVER = 1 << 0,
	S30_MODWRAP_CLIENT = 1 << 1,
	S30_MODWRAP_UI = 1 << 2,
};

// "ScriptWraps" { "<target>" { "Function" "<ns>__fn" "VM" "CLIENT UI" "Replace" "0" } }
struct S30ModWrap_t
{
	std::string target;
	std::string function;
	int vmMask = 0;
	bool replace = false;
};

struct S30ModConst_t
{
	std::string name;
	std::string target;
};

// "ItemFlavors" { "settings/itemflav/.../<ns>__x.rpak" "<root>" } (public/mod_itemflavor.h)
struct S30ModItemFlavor_t
{
	std::string root;
	std::string path;
	uint32_t id = 0;
};

struct S30ModOverride_t
{
	std::string stock;
	std::string mod;
};

struct S30Mod_t
{
	std::string basePath;  // "mods/<folder>/"
	std::string id;
	std::string name;
	std::string author;
	std::string version;
	std::string nameSpace; // lowercase id, '.' as '_'; every file the mod ships carries it
	std::string realm = "both"; // "both", "client" or "server", lowercase
	bool enabled = false;
	bool userEnabled = false;
	bool hasScripts = false;
	bool realmBoth = true; // realm "both" (the default); "client" mods are client-only
	int loadOrder = 0;
	std::vector<std::string> dependencies;
	std::vector<std::string> loadAfter;
	std::vector<std::string> maps;
	std::vector<std::string> weapons;
	std::vector<std::string> datatableOverrides;
	std::vector<std::string> datatableAppends;
	std::vector<std::string> localizationOverrides;
	std::vector<std::string> localizationFiles;
	std::vector<S30ModOverride_t> modelOverrides;
	std::vector<S30ModOverride_t> soundOverrides;
	std::vector<S30ModOverride_t> settingOverrides;
	std::vector<ModOverridesWeaponPatch_t> weaponPatches; // weapon_patches/<namespace>__*.vdf
	std::vector<std::string> aiSettingsFiles; // scripts/aisettings/<namespace>__*.txt, in declared order
	std::vector<std::string> rigExtendFiles;  // "mods/<folder>/<rel>" append-only rig_extend row files
	std::vector<S30ModConVar_t> conVars;
	std::vector<S30ModWrap_t> scriptWraps;
	std::vector<S30ModConst_t> constants; // mod.vdf Constants, compile-time bools for its own scripts
	std::vector<std::string> httpHosts; // mod.vdf HttpHosts, lowercase host names
	std::vector<S30ModItemFlavor_t> itemFlavors;
	std::string devConfigSig;
};

// -moddev: say when the mod list, mod.vdf, settings or plugins changed and need a restart.
void S30Mods_DevReload(void);
// -moddev: read weapon_patches again. Called under the weapon settings lock.
void S30Mods_DevReloadWeaponPatches(void);
// Scans and resolves the mod list once, before any script or pak loads. Afterwards
// only `enabled` changes, and only through the session mask below.
void S30Mods_Init(void);
// True when the process was launched with -moddev; cached after the first call.
bool S30Mods_DevMode(void);
// Writes the id of the enabled mod whose "<namespace>/" folder appears in the
// script path; false when no enabled mod owns it.
bool S30Mods_ModIdForPath(const char* pszPath, char* pszOutId, size_t nOutSize);
// Session mask: the two-sided mods whose id is not in keep are off until the mask is
// set again or cleared; off lists them. sdk_mods follows, so the server sees the set
// that runs. Both return true when the set of mods that are on changed: script VMs
// compiled before that still carry the old set.
bool S30Mods_SetSessionKeep(const std::vector<std::string>& keep, std::vector<std::string>& off);
bool S30Mods_ClearSessionOff(void);
// Changes whenever the session mask turns mods off or back on; a cache built from
// the enabled mods is stale once this differs from the value it was built at.
unsigned S30Mods_SessionEpoch(void);
// Enabled mods in load order: id and absolute base path (with trailing backslash).
void S30Mods_EngineDirs(std::vector<std::pair<std::string, std::string>>& out);
// Mods in load order: enabled ones first (dependencies before dependents), then the rest.
const std::vector<const S30Mod_t*>& S30Mods_Resolved(void);
// Case-insensitive id lookup across every parsed mod (enabled or not), or null.
const S30Mod_t* S30Mods_FindMod(const char* pszId);
// Install folder with a trailing backslash.
const std::string& S30Mods_InstallRoot(void);
bool S30Mods_IsSafeRelativePath(const char* pszPath);
// The sdk_mods UserInfo value: "<sorted ids>#<FNV-1a 64>", "-" for none.
const char* S30Mods_Attestation(void);
// Rebuilds sdk_mods after engine mods load or the session mask changes.
void S30Mods_RebuildAttestation(void);
// A mod may define "<namespace>__*" tokens and the ones it lists under
// LocalizationOverrides, never a protected one.
bool S30Mods_MayDefineLocKey(const S30Mod_t& mod, const char* pszKey);
// "<path>|<id>" for each item flavor enabled mods add to a base_itemflavors root, in load
// order. A flavor whose id an earlier mod already took is left out, as on the server.
std::vector<std::string> S30Mods_ItemFlavorRecords(const char* pszRoot);
// Registers the enabled mods' ConVars once ICvar is up. Returns the number registered.
int S30Mods_RegisterConVars(void);
// Mod id that registered this convar at boot, or "" when no mod owns it.
std::string S30Mods_ConVarOwner(const char* pszName);
// One record per declared setting of an enabled mod whose convar this mod really
// registered; fields separated by 0x1F.
void S30Mods_SettingsRecords(std::vector<std::string>& out);
// Overrides lookup: enabled mods in load order, case-insensitive stock key match.
// 2+ matches on one section+key log a conflict once and return false.
bool S30Mods_ResolveOverride(const char* pszSection, const char* pszKey, char* pszOut, size_t nOutSize);
bool S30Mods_ResolveOverrideEx(const char* pszSection, const char* pszKey, ModOverrideValue_t& out);
// Snapshot of the override table (all entries or active only), in mod load order.
void S30Mods_CollectOverrides(const char* pszSection, std::vector<ModOverrideEntry_t>& out, bool bActiveOnly);
// Marks a matching active entry refused with a reason; loader threads keep reading the old snapshot.
void S30Mods_MarkOverrideRefused(const char* pszSection, const char* pszKey, const char* pszReason);
// Says why the stock asset is in use for now ("" clears it). The entry stays active and is tried again.
void S30Mods_NoteOverride(const char* pszSection, const char* pszKey, const char* pszNote);
// Changes whenever the override table is published (mod set, mask or a refusal changed).
unsigned S30Mods_OverrideTableVersion(void);
// The enabled mod that owns a loose file "mods/<folder>/<rel>" for a game path,
// or null. The base game's own file always wins; this is for paths it lacks.
const S30Mod_t* S30Mods_FindOwnedFile(const char* pszGamePath, std::string& outAbsolute);

#endif // CORE_S30_MODS_S30_H
