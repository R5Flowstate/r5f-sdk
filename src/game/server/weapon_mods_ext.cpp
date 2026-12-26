//=============================================================================//
//
// Purpose: weapon files with more Mods than the engine's 31 slots.
//
// The engine parses the first mods of such a file into its own slots. The rest
// are parsed with the engine's entry parser into the tail of the weapon info,
// and a mod mask names the active ones by a set number in its high bits, so a
// mask keeps its meaning wherever the engine copies it. When mod values are
// baked, the active mods of both kinds are handed to the engine as one compact
// list in file order.
//
//=============================================================================//
#include "core/stdafx.h"
#include "tier1/keyvalues.h"
#include "game/shared/weapon_legendary_ext.h"
#include "weapon_mods_ext.h"
#include "pluginsystem/modsystem.h"

#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

// WeaponInfo, server half.
static constexpr ptrdiff_t WINFO_OFF_PRECACHED  = 0x4;
static constexpr ptrdiff_t WINFO_OFF_MOD_DESC   = 0x2450; // 8 B per slot: u16 name, u16 first entry, u16 entries, u16 activity modifier
static constexpr ptrdiff_t WINFO_OFF_MOD_POOL   = 0x2550; // 16 B entries, indexed from here
static constexpr ptrdiff_t WINFO_OFF_MOD_COUNT  = 0x4550;
static constexpr ptrdiff_t WINFO_OFF_POOL_USED  = 0x4554;
static constexpr int ENGINE_MAX_MODS = 31;
static constexpr int ENGINE_DESC_BYTES = 0x100;

// A weapon past the cap keeps this many engine slots; mask bits 23..30 number the set of the rest.
static constexpr int EXT_ENGINE_SLOTS = 23;
static constexpr int EXT_SET_BITS = 8;
static constexpr uint32_t EXT_SET_MASK = ((1u << EXT_SET_BITS) - 1) << EXT_ENGINE_SLOTS;
static constexpr int EXT_MAX_SETS = (1 << EXT_SET_BITS) - 1;
static constexpr int EXT_MAX_MODS = 64;
static constexpr int EXT_COLLECT_SLOT = 31; // never an engine slot

// CWeaponX
static constexpr ptrdiff_t WEAPON_OFF_MODS_INTERNAL = 0x1578;
static constexpr ptrdiff_t WEAPON_OFF_MODS_CURRENT  = 0x157C;
static constexpr ptrdiff_t WEAPON_OFF_INFO          = 0x15A8;
static constexpr ptrdiff_t WEAPON_OFF_MOD_VALUES    = 0x17E0;

// CProjectile
static constexpr ptrdiff_t PROJECTILE_OFF_HAS_WEAPON = 0x11FC;
static constexpr ptrdiff_t PROJECTILE_OFF_MODS       = 0x120C;
static constexpr ptrdiff_t PROJECTILE_OFF_INFO       = 0x1228;
static constexpr ptrdiff_t PROJECTILE_OFF_INFO_NODE  = 0x1230; // u16 into the weapon info registry

// Survival weapon prop
static constexpr ptrdiff_t PROP_OFF_WEAPON_NAME = 0x11FC; // 255 = none
static constexpr ptrdiff_t PROP_OFF_MODS        = 0x1200;
static constexpr ptrdiff_t PROP_OFF_INFO_NODE   = 0x1204;

static constexpr uint32_t MAP_MAGIC = 0x58444F4D;

struct WeaponModMap_t
{
	uint32_t      nMagic = MAP_MAGIC;
	int           nEngineSlots = 0;
	int           nExt = 0;
	uint64_t      extDesc[EXT_MAX_MODS] = {};
	std::string   extNames[EXT_MAX_MODS];
	volatile LONG nSets = 0;
	uint64_t      sets[EXT_MAX_SETS] = {};
	char          szWeapon[72] = {};
};

// Never freed: a weapon info, and any copy of one, keeps its pointer across level loads.
static std::unordered_map<std::string, WeaponModMap_t*> s_maps;

struct ModCollect_t
{
	const WeaponModMap_t* pMap = nullptr;
	uint64_t nSet = 0;
};
static thread_local ModCollect_t t_collect;

// Sets are added from the main thread and, for a masked wire value, from the snapshot encode.
static SRWLOCK s_setLock = SRWLOCK_INIT;

static void (*v_ParseWeaponInfo)(uint8_t* pInfo, KeyValues* pKv, const char* pszName) = nullptr;
static void (*v_ParseModEntries)(KeyValues* pMod, uint8_t* pInfo, const char* pszWeapon, void* pDesc, uint16_t* pUnused) = nullptr;
static void (*v_PrecacheWeaponInfo)(uint8_t* pInfo) = nullptr;
static void (*v_PrecacheModAssets)(uint8_t* pInfo, void* pDesc) = nullptr;
static void (*v_PrecacheModStrings)(uint8_t* pInfo, void* pDesc) = nullptr;
static char (*v_CalcWeaponMods)(int nMask, uint8_t* pInfo, char* pOut, char bA, char bB, int nFlagMask) = nullptr;
static char (*v_WeaponInfo_FindMod)(const uint8_t* pszMod, uint8_t* pInfo, uint32_t* pnSlot) = nullptr;
static char (*v_ModNamesToMask)(void* pVM, int nStackIndex, uint8_t* pInfo, uint32_t* pnMask) = nullptr;
static uint8_t (*v_Weapon_HasMod)(uint8_t* pWeapon, const uint8_t* pszMod) = nullptr;
static int64_t (*v_Weapon_GetMods)(uint8_t* pWeapon, void* pVM) = nullptr;
static int64_t (*v_Weapon_GetModsWithQueued)(uint8_t* pWeapon, void* pVM) = nullptr;
static char (*v_Weapon_RealtimeModAdd)(uint8_t* pWeapon, char* pszMod) = nullptr;
static char (*v_Weapon_RealtimeModRemove)(uint8_t* pWeapon, char* pszMod) = nullptr;
static int64_t (*v_Weapon_SetInternalMods)(uint8_t* pWeapon, int nMask) = nullptr;
static void (*v_Weapon_ModsChanged)(uint8_t* pWeapon) = nullptr;
static int64_t (*v_Weapon_ViewModelOwner)(uint8_t* pWeapon) = nullptr;
static void (*v_Weapon_ApplyModBodygroups)(int64_t pOwner, uint8_t* pWeapon, uint8_t* pInfo, uint8_t* pModValues) = nullptr;
static uint8_t (*v_Projectile_HasMod)(uint8_t* pProjectile, const uint8_t* pszMod, int64_t a3) = nullptr;
static int64_t (*v_Projectile_GetMods)(uint8_t* pProjectile, void* pVM) = nullptr;
static int64_t (*v_WeaponProp_GetMods)(uint8_t* pProp, void* pVM) = nullptr;
static void* (*v_GetWeaponMods_Global)(void* pOut, char* pszWeapon) = nullptr;
static uint8_t* (*v_WeaponInfo_ByName)(const uint8_t* pszWeapon) = nullptr;
static void* (*v_ServerScriptVM)(void) = nullptr;
static void (*v_ScriptArray_AppendString)(void* pVM, void* hArray, const char* psz) = nullptr;
static void (*v_Sq_PushString)(void* pVM, const char* psz, int nLen) = nullptr; // nLen < 0 = measure
static void (*v_Sq_ArrayAppend)(void* pVM, int nStackIndex) = nullptr;
static uint8_t** s_ppWeaponInfoRegistry = nullptr; // 24 B nodes, info at +0x10

static bool WeaponModsExt_Tail(uint32_t* pnMapOff, uint32_t* pnPoolOff, uint32_t* pnPoolEntries)
{
	return WeaponLegendaryExt_ServerModTail(pnMapOff, pnPoolOff, pnPoolEntries);
}

static WeaponModMap_t* WeaponModsExt_Map(const void* pInfo)
{
	uint32_t nMapOff, nPoolOff, nPoolEntries;
	if (!pInfo || !WeaponModsExt_Tail(&nMapOff, &nPoolOff, &nPoolEntries))
		return nullptr;
	WeaponModMap_t* const pMap = *reinterpret_cast<WeaponModMap_t* const*>(static_cast<const uint8_t*>(pInfo) + nMapOff);
	return (pMap && pMap->nMagic == MAP_MAGIC) ? pMap : nullptr;
}

static uint64_t WeaponModsExt_Set(const WeaponModMap_t* pMap, uint32_t nMask)
{
	const int nId = static_cast<int>((nMask & EXT_SET_MASK) >> EXT_ENGINE_SLOTS);
	return (nId > 0 && nId <= pMap->nSets) ? pMap->sets[nId - 1] : 0;
}

static uint32_t WeaponModsExt_EngineBits(const WeaponModMap_t* pMap, uint32_t nMask)
{
	return nMask & ((1u << pMap->nEngineSlots) - 1);
}

static uint32_t WeaponModsExt_Compose(WeaponModMap_t* pMap, uint32_t nEngineBits, uint64_t nSet)
{
	if (!nSet)
		return nEngineBits;
	int nKnown = pMap->nSets;
	for (int i = 0; i < nKnown; ++i)
	{
		if (pMap->sets[i] == nSet)
			return nEngineBits | (static_cast<uint32_t>(i + 1) << EXT_ENGINE_SLOTS);
	}

	AcquireSRWLockExclusive(&s_setLock);
	int nId = 0;
	const int nSets = pMap->nSets;
	for (int i = nKnown; i < nSets && !nId; ++i)
	{
		if (pMap->sets[i] == nSet)
			nId = i + 1;
	}
	if (!nId && nSets < EXT_MAX_SETS)
	{
		pMap->sets[nSets] = nSet;
		InterlockedExchange(&pMap->nSets, nSets + 1);
		nId = nSets + 1;
	}
	ReleaseSRWLockExclusive(&s_setLock);

	if (!nId)
	{
		static volatile LONG s_nWarned = 0;
		if (InterlockedIncrement(&s_nWarned) <= 16)
			Warning(eDLL_T::SERVER, "[WEAPON-MODS] %s: %d mod combinations past the engine slots are in use -- the new one is dropped\n",
				pMap->szWeapon, EXT_MAX_SETS);
	}
	return nEngineBits | (static_cast<uint32_t>(nId) << EXT_ENGINE_SLOTS);
}

static int WeaponModsExt_FindName(const WeaponModMap_t* pMap, const char* pszMod)
{
	for (int e = 0; e < pMap->nExt; ++e)
	{
		if (!_stricmp(pMap->extNames[e].c_str(), pszMod))
			return e;
	}
	return -1;
}

void WeaponModsExt_FileBits(const void* pInfo, uint32_t nMask, uint32_t out[WEAPON_MODS_FILE_WORDS])
{
	out[0] = nMask;
	out[1] = out[2] = 0;
	const WeaponModMap_t* const pMap = WeaponModsExt_Map(pInfo);
	if (!pMap)
		return;
	out[0] = WeaponModsExt_EngineBits(pMap, nMask);
	const uint64_t nSet = WeaponModsExt_Set(pMap, nMask);
	for (int e = 0; e < pMap->nExt; ++e)
	{
		if (!(nSet & (1ull << e)))
			continue;
		const int f = pMap->nEngineSlots + e;
		if (f < WEAPON_MODS_FILE_WORDS * 32)
			out[f / 32] |= 1u << (f % 32);
	}
}

bool WeaponModsExt_FileModActive(const void* pInfo, uint32_t nMask, int nFileIndex)
{
	if (nFileIndex < 0 || nFileIndex >= WEAPON_MODS_FILE_WORDS * 32)
		return false;
	uint32_t bits[WEAPON_MODS_FILE_WORDS];
	WeaponModsExt_FileBits(pInfo, nMask, bits);
	return (bits[nFileIndex / 32] >> (nFileIndex % 32)) & 1;
}

uint32_t WeaponModsExt_MaskFromFileBits(const void* pInfo, const uint32_t bits[WEAPON_MODS_FILE_WORDS])
{
	WeaponModMap_t* const pMap = WeaponModsExt_Map(pInfo);
	if (!pMap)
		return bits[0] & 0x7FFFFFFF;
	uint64_t nSet = 0;
	for (int e = 0; e < pMap->nExt; ++e)
	{
		const int f = pMap->nEngineSlots + e;
		if (f < WEAPON_MODS_FILE_WORDS * 32 && ((bits[f / 32] >> (f % 32)) & 1))
			nSet |= 1ull << e;
	}
	return WeaponModsExt_Compose(pMap, WeaponModsExt_EngineBits(pMap, bits[0]), nSet);
}

uint32_t WeaponModsExt_MaskMinus(const void* pInfo, uint32_t nMask, uint32_t nRemove)
{
	WeaponModMap_t* const pMap = WeaponModsExt_Map(pInfo);
	if (!pMap)
		return nMask & ~nRemove;
	return WeaponModsExt_Compose(pMap,
		WeaponModsExt_EngineBits(pMap, nMask) & ~WeaponModsExt_EngineBits(pMap, nRemove),
		WeaponModsExt_Set(pMap, nMask) & ~WeaponModsExt_Set(pMap, nRemove));
}

int WeaponModsExt_FindFileIndex(const void* pInfo, const char* pszMod)
{
	if (!pInfo || !pszMod || !v_WeaponInfo_FindMod)
		return -1;
	uint32_t nSlot = 0;
	if (v_WeaponInfo_FindMod(reinterpret_cast<const uint8_t*>(pszMod), const_cast<uint8_t*>(static_cast<const uint8_t*>(pInfo)), &nSlot))
		return nSlot < ENGINE_MAX_MODS ? static_cast<int>(nSlot) : -1;
	const WeaponModMap_t* const pMap = WeaponModsExt_Map(pInfo);
	const int nExt = pMap ? WeaponModsExt_FindName(pMap, pszMod) : -1;
	return nExt >= 0 ? pMap->nEngineSlots + nExt : -1;
}

int WeaponModsExt_FileModCount(const void* pInfo)
{
	if (!pInfo)
		return 0;
	const WeaponModMap_t* const pMap = WeaponModsExt_Map(pInfo);
	return static_cast<int>(*reinterpret_cast<const uint32_t*>(static_cast<const uint8_t*>(pInfo) + WINFO_OFF_MOD_COUNT))
		+ (pMap ? pMap->nExt : 0);
}

int WeaponModsExt_EngineSlots(const void* pInfo)
{
	const WeaponModMap_t* const pMap = WeaponModsExt_Map(pInfo);
	return pMap ? pMap->nEngineSlots : ENGINE_MAX_MODS;
}

const char* WeaponModsExt_ExtModName(const void* pInfo, int nFileIndex)
{
	const WeaponModMap_t* const pMap = pInfo ? WeaponModsExt_Map(pInfo) : nullptr;
	if (!pMap)
		return nullptr;
	const int nExt = nFileIndex - pMap->nEngineSlots;
	return nExt >= 0 && nExt < pMap->nExt ? pMap->extNames[nExt].c_str() : nullptr;
}

static bool WeaponModsExt_SetOnWeapon(uint8_t* pWeapon, WeaponModMap_t* pMap, int nExt, bool bOn)
{
	if (!v_Weapon_SetInternalMods)
		return false;
	uint8_t* const pInfo = *reinterpret_cast<uint8_t**>(pWeapon + WEAPON_OFF_INFO);
	const uint32_t nInternal = *reinterpret_cast<const uint32_t*>(pWeapon + WEAPON_OFF_MODS_INTERNAL);
	const uint64_t nOld = WeaponModsExt_Set(pMap, nInternal);
	const uint64_t nNew = bOn ? (nOld | (1ull << nExt)) : (nOld & ~(1ull << nExt));
	if (nNew == nOld)
		return true;

	const uint32_t nMask = WeaponModsExt_Compose(pMap, WeaponModsExt_EngineBits(pMap, nInternal), nNew);
	if (!static_cast<uint8_t>(v_Weapon_SetInternalMods(pWeapon, static_cast<int>(nMask))))
	{
		Warning(eDLL_T::SERVER, "[WEAPON-MODS] %s: mod '%s' could not be baked -- see the lines above\n",
			pMap->szWeapon, pMap->extNames[nExt].c_str());
		v_Weapon_SetInternalMods(pWeapon, static_cast<int>(nInternal));
		return false;
	}
	if (v_Weapon_ViewModelOwner && v_Weapon_ApplyModBodygroups)
		v_Weapon_ApplyModBodygroups(v_Weapon_ViewModelOwner(pWeapon), pWeapon, pInfo, pWeapon + WEAPON_OFF_MOD_VALUES);
	if (v_Weapon_ModsChanged)
		v_Weapon_ModsChanged(pWeapon);
	return true;
}

bool WeaponModsExt_SetFileMod(void* pWeapon, int nFileIndex, bool bOn)
{
	if (!pWeapon)
		return false;
	uint8_t* const pEnt = static_cast<uint8_t*>(pWeapon);
	WeaponModMap_t* const pMap = WeaponModsExt_Map(*reinterpret_cast<uint8_t**>(pEnt + WEAPON_OFF_INFO));
	if (!pMap || nFileIndex < pMap->nEngineSlots || nFileIndex >= pMap->nEngineSlots + pMap->nExt)
		return false;
	return WeaponModsExt_SetOnWeapon(pEnt, pMap, nFileIndex - pMap->nEngineSlots, bOn);
}

//-----------------------------------------------------------------------------
// Weapon file parse
//-----------------------------------------------------------------------------
static void Hook_ParseWeaponInfo(uint8_t* pInfo, KeyValues* pKv, const char* pszName)
{
	if (pKv && pszName && pszName[0])
	{
		std::vector<std::pair<std::string, std::string>> patched;
		if (ModSystem_GetPatchedWeaponFields(pszName, patched))
		{
			for (const std::pair<std::string, std::string>& field : patched)
				pKv->SetString(field.first.c_str(), field.second.c_str());
		}
	}

	uint32_t nMapOff = 0, nPoolOff = 0, nPoolEntries = 0;
	if (!v_ParseWeaponInfo)
		return;
	if (!v_ParseModEntries || !v_CalcWeaponMods || !v_WeaponInfo_FindMod || !v_ModNamesToMask)
	{
		v_ParseWeaponInfo(pInfo, pKv, pszName);
		return;
	}
	const bool bTail = WeaponModsExt_Tail(&nMapOff, &nPoolOff, &nPoolEntries);

	// The client does not count a block that holds blocks as a mod.
	std::vector<KeyValues*> detached;
	std::vector<KeyValues*> ext;
	KeyValues* const pMods = pKv ? pKv->FindKey("Mods", false) : nullptr;
	if (pMods)
	{
		std::vector<KeyValues*> blocks;
		for (KeyValues* pMod = pMods->GetFirstTrueSubKey(); pMod; pMod = pMod->GetNextTrueSubKey())
		{
			if (pMod->GetFirstTrueSubKey())
				detached.push_back(pMod);
			else
				blocks.push_back(pMod);
		}
		if (blocks.size() > ENGINE_MAX_MODS)
		{
			if (bTail)
			{
				for (size_t i = EXT_ENGINE_SLOTS; i < blocks.size(); ++i)
				{
					detached.push_back(blocks[i]);
					if (ext.size() < EXT_MAX_MODS)
						ext.push_back(blocks[i]);
				}
				if (blocks.size() - EXT_ENGINE_SLOTS > EXT_MAX_MODS)
					Warning(eDLL_T::SERVER, "[WEAPON-MODS] %s: %zu mods, %d is the limit -- the last ones do not exist on the server\n",
						pszName, blocks.size(), EXT_ENGINE_SLOTS + EXT_MAX_MODS);
			}
			else
			{
				Warning(eDLL_T::SERVER, "[WEAPON-MODS] %s: %zu mods and the weapon info is at its stock size -- mods past %d do not exist on the server\n",
					pszName, blocks.size(), ENGINE_MAX_MODS);
			}
		}
		for (KeyValues* const pMod : detached)
			pMods->RemoveSubKey(pMod);
	}

	v_ParseWeaponInfo(pInfo, pKv, pszName);

	if (bTail)
	{
		WeaponModMap_t* pMap = nullptr;
		if (!ext.empty() && v_ParseModEntries)
		{
			WeaponModMap_t*& pSlot = s_maps[pszName ? pszName : ""];
			if (!pSlot)
				pSlot = new WeaponModMap_t();
			pMap = pSlot;
			InterlockedExchange(&pMap->nSets, 0);
			V_strncpy(pMap->szWeapon, pszName ? pszName : "", sizeof(pMap->szWeapon));
			pMap->nEngineSlots = static_cast<int>(*reinterpret_cast<const uint32_t*>(pInfo + WINFO_OFF_MOD_COUNT));
			pMap->nExt = static_cast<int>(ext.size());

			const uint32_t nPoolBase = (nPoolOff - static_cast<uint32_t>(WINFO_OFF_MOD_POOL)) / 16;
			const uint32_t nEngineUsed = *reinterpret_cast<const uint32_t*>(pInfo + WINFO_OFF_POOL_USED);
			uint32_t nUsed = 0;
			for (int e = 0; e < pMap->nExt; ++e)
			{
				KeyValues* const pMod = ext[e];
				pMap->extNames[e] = pMod->GetName();
				pMap->extDesc[e] = 0;

				uint32_t nValues = 0;
				for (KeyValues* pValue = pMod->GetFirstSubKey(); pValue; pValue = pValue->GetNextKey())
					++nValues;
				if (nUsed + nValues > nPoolEntries)
				{
					Warning(eDLL_T::SERVER, "[WEAPON-MODS] %s: mod '%s' does not fit the %u entries past the engine slots -- it changes nothing on the server\n",
						pszName, pMap->extNames[e].c_str(), nPoolEntries);
					continue;
				}
				*reinterpret_cast<uint32_t*>(pInfo + WINFO_OFF_POOL_USED) = nPoolBase + nUsed;
				v_ParseModEntries(pMod, pInfo, pszName, &pMap->extDesc[e], nullptr);
				nUsed = *reinterpret_cast<const uint32_t*>(pInfo + WINFO_OFF_POOL_USED) - nPoolBase;
			}
			*reinterpret_cast<uint32_t*>(pInfo + WINFO_OFF_POOL_USED) = nEngineUsed;

			Msg(eDLL_T::SERVER, "[WEAPON-MODS] %s: %d engine mods, %d more with %u entries\n",
				pszName, pMap->nEngineSlots, pMap->nExt, nUsed);
		}
		*reinterpret_cast<WeaponModMap_t**>(pInfo + nMapOff) = pMap;
	}

	if (pMods)
	{
		for (KeyValues* const pMod : detached)
			pMods->AddSubKey(pMod);
	}
}

static void Hook_PrecacheWeaponInfo(uint8_t* pInfo)
{
	const bool bWasPrecached = pInfo[WINFO_OFF_PRECACHED] != 0;
	v_PrecacheWeaponInfo(pInfo);
	if (bWasPrecached || !pInfo[WINFO_OFF_PRECACHED] || !v_PrecacheModAssets || !v_PrecacheModStrings)
		return;
	WeaponModMap_t* const pMap = WeaponModsExt_Map(pInfo);
	if (!pMap)
		return;
	for (int e = 0; e < pMap->nExt; ++e)
		v_PrecacheModAssets(pInfo, &pMap->extDesc[e]);
	for (int e = 0; e < pMap->nExt; ++e)
		v_PrecacheModStrings(pInfo, &pMap->extDesc[e]);
}

//-----------------------------------------------------------------------------
// Mod values
//-----------------------------------------------------------------------------
static char Hook_CalcWeaponMods(int nMask, uint8_t* pInfo, char* pOut, char bA, char bB, int nFlagMask)
{
	const WeaponModMap_t* const pMap = WeaponModsExt_Map(pInfo);
	if (!pMap)
		return v_CalcWeaponMods(nMask, pInfo, pOut, bA, bB, nFlagMask);

	const uint32_t nEngine = WeaponModsExt_EngineBits(pMap, static_cast<uint32_t>(nMask));
	const uint64_t nSet = WeaponModsExt_Set(pMap, static_cast<uint32_t>(nMask));
	static volatile LONG s_nBusy = 0;
	if (!nSet || InterlockedCompareExchange(&s_nBusy, 1, 0) != 0)
		return v_CalcWeaponMods(static_cast<int>(nEngine), pInfo, pOut, bA, bB, nFlagMask & ((1 << pMap->nEngineSlots) - 1));

	// The engine walks its slot table, so the active mods take its place for this call.
	uint8_t saved[ENGINE_DESC_BYTES];
	uint8_t* const pDesc = pInfo + WINFO_OFF_MOD_DESC;
	uint32_t* const pnCount = reinterpret_cast<uint32_t*>(pInfo + WINFO_OFF_MOD_COUNT);
	const uint32_t nSavedCount = *pnCount;
	memcpy(saved, pDesc, sizeof(saved));

	uint64_t active[ENGINE_MAX_MODS];
	int nActive = 0;
	uint32_t nFlags = 0;
	bool bDropped = false;
	for (int f = 0; f < pMap->nEngineSlots + pMap->nExt; ++f)
	{
		uint64_t nDesc;
		bool bFlag = false;
		if (f < pMap->nEngineSlots)
		{
			if (!(nEngine & (1u << f)))
				continue;
			memcpy(&nDesc, saved + 8 * f, sizeof(nDesc));
			bFlag = (static_cast<uint32_t>(nFlagMask) >> f) & 1;
		}
		else
		{
			if (!(nSet & (1ull << (f - pMap->nEngineSlots))))
				continue;
			nDesc = pMap->extDesc[f - pMap->nEngineSlots];
		}
		if (nActive == ENGINE_MAX_MODS)
		{
			bDropped = true;
			break;
		}
		if (bFlag)
			nFlags |= 1u << nActive;
		active[nActive++] = nDesc;
	}
	if (bDropped)
	{
		static volatile LONG s_nWarned = 0;
		if (InterlockedIncrement(&s_nWarned) <= 16)
			Warning(eDLL_T::SERVER, "[WEAPON-MODS] %s: more than %d mods active at once -- the last ones are not applied\n",
				pMap->szWeapon, ENGINE_MAX_MODS);
	}

	memset(pDesc, 0, ENGINE_DESC_BYTES);
	memcpy(pDesc, active, 8 * static_cast<size_t>(nActive));
	*pnCount = static_cast<uint32_t>(nActive);
	const char bResult = v_CalcWeaponMods(static_cast<int>((1u << nActive) - 1), pInfo, pOut, bA, bB, static_cast<int>(nFlags));
	memcpy(pDesc, saved, sizeof(saved));
	*pnCount = nSavedCount;

	InterlockedExchange(&s_nBusy, 0);
	return bResult;
}

//-----------------------------------------------------------------------------
// Names
//-----------------------------------------------------------------------------
static char Hook_WeaponInfo_FindMod(const uint8_t* pszMod, uint8_t* pInfo, uint32_t* pnSlot)
{
	if (v_WeaponInfo_FindMod(pszMod, pInfo, pnSlot))
		return 1;
	const WeaponModMap_t* const pMap = WeaponModsExt_Map(pInfo);
	if (!pMap || !pszMod)
		return 0;
	const int nExt = WeaponModsExt_FindName(pMap, reinterpret_cast<const char*>(pszMod));
	if (nExt < 0)
		return 0;
	if (t_collect.pMap == pMap)
	{
		t_collect.nSet |= 1ull << nExt;
		*pnSlot = EXT_COLLECT_SLOT;
		return 1;
	}

	static volatile LONG s_nWarned = 0;
	if (InterlockedIncrement(&s_nWarned) <= 32)
		Warning(eDLL_T::SERVER, "[WEAPON-MODS] %s: mod '%s' is past the %d engine slots and this caller names one engine slot -- not found\n",
			pMap->szWeapon, reinterpret_cast<const char*>(pszMod), pMap->nEngineSlots);
	return 0;
}

static char Hook_ModNamesToMask(void* pVM, int nStackIndex, uint8_t* pInfo, uint32_t* pnMask)
{
	WeaponModMap_t* const pMap = WeaponModsExt_Map(pInfo);
	if (!pMap)
		return v_ModNamesToMask(pVM, nStackIndex, pInfo, pnMask);

	t_collect.pMap = pMap;
	t_collect.nSet = 0;
	const char bResult = v_ModNamesToMask(pVM, nStackIndex, pInfo, pnMask);
	const uint64_t nSet = t_collect.nSet;
	t_collect.pMap = nullptr;
	if (bResult)
		*pnMask = WeaponModsExt_Compose(pMap, WeaponModsExt_EngineBits(pMap, *pnMask), nSet);
	return bResult;
}

static void WeaponModsExt_AppendNames(void* pVM, const void* pInfo, uint32_t nMask)
{
	const WeaponModMap_t* const pMap = WeaponModsExt_Map(pInfo);
	if (!pMap || !v_Sq_PushString || !v_Sq_ArrayAppend)
		return;
	const uint64_t nSet = WeaponModsExt_Set(pMap, nMask);
	for (int e = 0; e < pMap->nExt; ++e)
	{
		if (!(nSet & (1ull << e)))
			continue;
		v_Sq_PushString(pVM, pMap->extNames[e].c_str(), -1);
		v_Sq_ArrayAppend(pVM, -2);
	}
}

static uint8_t* WeaponModsExt_InfoAtNode(uint16_t nNode)
{
	if (!s_ppWeaponInfoRegistry || !*s_ppWeaponInfoRegistry || nNode == 0xFFFF)
		return nullptr;
	return *reinterpret_cast<uint8_t**>(*s_ppWeaponInfoRegistry + 24ull * nNode + 0x10);
}

//-----------------------------------------------------------------------------
// CWeaponX script functions
//-----------------------------------------------------------------------------
static int WeaponModsExt_WeaponExtIndex(uint8_t* pWeapon, const uint8_t* pszMod, WeaponModMap_t** ppMap)
{
	if (!pWeapon || !pszMod || !*pszMod)
		return -1;
	uint8_t* const pInfo = *reinterpret_cast<uint8_t**>(pWeapon + WEAPON_OFF_INFO);
	WeaponModMap_t* const pMap = WeaponModsExt_Map(pInfo);
	if (!pMap)
		return -1;
	*ppMap = pMap;
	return WeaponModsExt_FindName(pMap, reinterpret_cast<const char*>(pszMod));
}

static uint8_t Hook_Weapon_HasMod(uint8_t* pWeapon, const uint8_t* pszMod)
{
	WeaponModMap_t* pMap = nullptr;
	const int nExt = WeaponModsExt_WeaponExtIndex(pWeapon, pszMod, &pMap);
	if (nExt < 0)
		return v_Weapon_HasMod(pWeapon, pszMod);
	return (WeaponModsExt_Set(pMap, *reinterpret_cast<const uint32_t*>(pWeapon + WEAPON_OFF_MODS_CURRENT)) >> nExt) & 1;
}

bool WeaponModsExt_TrySetNamedMod(void* pWeapon, const char* pszMod, bool bOn)
{
	WeaponModMap_t* pMap = nullptr;
	uint8_t* const pEnt = static_cast<uint8_t*>(pWeapon);
	const int nExt = WeaponModsExt_WeaponExtIndex(pEnt, reinterpret_cast<const uint8_t*>(pszMod), &pMap);
	if (nExt < 0)
		return false;
	WeaponModsExt_SetOnWeapon(pEnt, pMap, nExt, bOn);
	return true;
}

// A mod past the engine slots has no place in the engine's queue of pending toggles; it applies at once.
static char Hook_Weapon_RealtimeModAdd(uint8_t* pWeapon, char* pszMod)
{
	WeaponModMap_t* pMap = nullptr;
	const int nExt = WeaponModsExt_WeaponExtIndex(pWeapon, reinterpret_cast<const uint8_t*>(pszMod), &pMap);
	if (nExt < 0)
		return v_Weapon_RealtimeModAdd(pWeapon, pszMod);
	return WeaponModsExt_SetOnWeapon(pWeapon, pMap, nExt, true);
}

static char Hook_Weapon_RealtimeModRemove(uint8_t* pWeapon, char* pszMod)
{
	WeaponModMap_t* pMap = nullptr;
	const int nExt = WeaponModsExt_WeaponExtIndex(pWeapon, reinterpret_cast<const uint8_t*>(pszMod), &pMap);
	if (nExt < 0)
		return v_Weapon_RealtimeModRemove(pWeapon, pszMod);
	return WeaponModsExt_SetOnWeapon(pWeapon, pMap, nExt, false);
}

static int64_t Hook_Weapon_GetMods(uint8_t* pWeapon, void* pVM)
{
	const int64_t nResult = v_Weapon_GetMods(pWeapon, pVM);
	WeaponModsExt_AppendNames(pVM, *reinterpret_cast<uint8_t**>(pWeapon + WEAPON_OFF_INFO),
		*reinterpret_cast<const uint32_t*>(pWeapon + WEAPON_OFF_MODS_CURRENT));
	return nResult;
}

static int64_t Hook_Weapon_GetModsWithQueued(uint8_t* pWeapon, void* pVM)
{
	const int64_t nResult = v_Weapon_GetModsWithQueued(pWeapon, pVM);
	WeaponModsExt_AppendNames(pVM, *reinterpret_cast<uint8_t**>(pWeapon + WEAPON_OFF_INFO),
		*reinterpret_cast<const uint32_t*>(pWeapon + WEAPON_OFF_MODS_CURRENT));
	return nResult;
}

//-----------------------------------------------------------------------------
// Projectiles, weapon props, global lists
//-----------------------------------------------------------------------------
static uint8_t Hook_Projectile_HasMod(uint8_t* pProjectile, const uint8_t* pszMod, int64_t a3)
{
	if (pProjectile && pszMod && *pszMod && pProjectile[PROJECTILE_OFF_HAS_WEAPON])
	{
		const WeaponModMap_t* const pMap = WeaponModsExt_Map(
			WeaponModsExt_InfoAtNode(*reinterpret_cast<const uint16_t*>(pProjectile + PROJECTILE_OFF_INFO_NODE)));
		const int nExt = pMap ? WeaponModsExt_FindName(pMap, reinterpret_cast<const char*>(pszMod)) : -1;
		if (nExt >= 0)
			return (WeaponModsExt_Set(pMap, *reinterpret_cast<const uint32_t*>(pProjectile + PROJECTILE_OFF_MODS)) >> nExt) & 1;
	}
	return v_Projectile_HasMod(pProjectile, pszMod, a3);
}

static int64_t Hook_Projectile_GetMods(uint8_t* pProjectile, void* pVM)
{
	const int64_t nResult = v_Projectile_GetMods(pProjectile, pVM);
	WeaponModsExt_AppendNames(pVM, *reinterpret_cast<uint8_t**>(pProjectile + PROJECTILE_OFF_INFO),
		*reinterpret_cast<const uint32_t*>(pProjectile + PROJECTILE_OFF_MODS));
	return nResult;
}

static int64_t Hook_WeaponProp_GetMods(uint8_t* pProp, void* pVM)
{
	const int64_t nResult = v_WeaponProp_GetMods(pProp, pVM);
	if (*reinterpret_cast<const int*>(pProp + PROP_OFF_WEAPON_NAME) != 255)
	{
		WeaponModsExt_AppendNames(pVM, WeaponModsExt_InfoAtNode(*reinterpret_cast<const uint16_t*>(pProp + PROP_OFF_INFO_NODE)),
			*reinterpret_cast<const uint32_t*>(pProp + PROP_OFF_MODS));
	}
	return nResult;
}

static void* Hook_GetWeaponMods_Global(void* pOut, char* pszWeapon)
{
	void* const pResult = v_GetWeaponMods_Global(pOut, pszWeapon);
	if (!pszWeapon || !v_WeaponInfo_ByName || !v_ServerScriptVM || !v_ScriptArray_AppendString)
		return pResult;
	const WeaponModMap_t* const pMap = WeaponModsExt_Map(v_WeaponInfo_ByName(reinterpret_cast<const uint8_t*>(pszWeapon)));
	void* const hArray = *static_cast<void**>(pOut);
	if (!pMap || !hArray)
		return pResult;
	void* const pVM = v_ServerScriptVM();
	for (int e = 0; e < pMap->nExt; ++e)
		v_ScriptArray_AppendString(pVM, hArray, pMap->extNames[e].c_str());
	return pResult;
}

//-----------------------------------------------------------------------------
void VWeaponModsExt::GetFun(void) const
{
	Module_FindPattern(g_GameDll, "48 89 5C 24 10 48 89 6C 24 18 48 89 74 24 20 57 41 54 41 55 41 56 41 57 48 81 EC A0 00 00 00 4D 8B E0 C6 41 02 01")
		.GetPtr(v_ParseWeaponInfo);
	Module_FindPattern(g_GameDll, "4C 89 4C 24 20 4C 89 44 24 18 48 89 54 24 10 53 55 56 57 41 56 41 57 48 83 EC 58 4D 8B F1 48 8B E9 48 85 C9 0F 84 27 01 00 00 0F B6 41 03 0F B7 51 2A 48 8D 0D 47")
		.GetPtr(v_ParseModEntries);
	Module_FindPattern(g_GameDll, "40 53 48 83 EC 30 80 79 04 00 48 8B D9 0F 85 C4")
		.GetPtr(v_PrecacheWeaponInfo);
	Module_FindPattern(g_GameDll, "48 89 5C 24 10 48 89 6C 24 18 48 89 74 24 20 57 48 83 EC 30 33 ED 48 8B FA")
		.GetPtr(v_PrecacheModAssets);
	Module_FindPattern(g_GameDll, "48 89 5C 24 10 48 89 74 24 18 57 48 83 EC 20 33 DB 48 8B FA 48 8B F1 66 3B 5A 04 73 66")
		.GetPtr(v_PrecacheModStrings);
	Module_FindPattern(g_GameDll, "48 89 5C 24 08 4C 89 44 24 18 55 56 57 41 54 41 55 41 56 41 57 48 83 EC 70 4D 8B F0 48 8D 82 00 13 00 00")
		.GetPtr(v_CalcWeaponMods);
	Module_FindPattern(g_GameDll, "48 89 5C 24 08 48 89 6C 24 10 48 89 74 24 18 48 89 7C 24 20 41 56 8B BA 50 45 00 00 45 33 DB")
		.GetPtr(v_WeaponInfo_FindMod);
	Module_FindPattern(g_GameDll, "48 89 5C 24 08 48 89 6C 24 10 48 89 74 24 18 4C 89 4C 24 20 57 41 54 41 55 41 56 41 57 48 83 EC 40 33 F6 4D 8B E8 44 8B FE 44 8B E2 48 8B D9 E8 1C")
		.GetPtr(v_ModNamesToMask);
	Module_FindPattern(g_GameDll, "40 53 48 83 EC 20 48 8B C2 48 8B D9 48 85 D2 74 33 80 3A 00 74 2E 48 8B 91 A8 15 00 00")
		.GetPtr(v_Weapon_HasMod);
	Module_FindPattern(g_GameDll, "48 89 5C 24 10 48 89 6C 24 18 48 89 74 24 20 41 56 48 83 EC 20 48 8B EA 4C 8B F1 48 8B CD 33 D2 E8 DB")
		.GetPtr(v_Weapon_GetMods);
	Module_FindPattern(g_GameDll, "48 89 5C 24 10 48 89 6C 24 18 48 89 74 24 20 41 56 48 83 EC 20 48 8B EA 48 8B D9 48 8B CD 33 D2 E8 1B")
		.GetPtr(v_Weapon_GetModsWithQueued);
	Module_FindPattern(g_GameDll, "48 89 5C 24 10 57 48 83 EC 20 48 8B FA 4C 8D 44 24 30 48 8B 91 A8 15 00 00 48 8B D9 48 8B CF E8 3C")
		.GetPtr(v_Weapon_RealtimeModAdd);
	Module_FindPattern(g_GameDll, "48 89 5C 24 10 57 48 83 EC 20 48 8B FA 4C 8D 44 24 30 48 8B 91 A8 15 00 00 48 8B D9 48 8B CF E8 9C")
		.GetPtr(v_Weapon_RealtimeModRemove);
	Module_FindPattern(g_GameDll, "8B 81 78 15 00 00 44 8B CA 4C 8B C1")
		.GetPtr(v_Weapon_SetInternalMods);
	Module_FindPattern(g_GameDll, "40 57 48 83 EC 20 8B 91 F0 11 00 00 48 8B F9 83 FA FF 0F 84 86")
		.GetPtr(v_Weapon_ModsChanged);
	Module_FindPattern(g_GameDll, "48 89 5C 24 08 48 89 74 24 10 57 48 83 EC 20 8B 91 F0 11 00 00 48 8B F9 83")
		.GetPtr(v_Weapon_ViewModelOwner);
	Module_FindPattern(g_GameDll, "48 89 5C 24 08 48 89 6C 24 10 48 89 74 24 18 57 41 54 41 55 41 56 41 57 48 83 EC 20 4C 8B E1 4D 8B F1 49 8B 89 D8 0E 00 00")
		.GetPtr(v_Weapon_ApplyModBodygroups);
	Module_FindPattern(g_GameDll, "40 53 48 83 EC 20 4C 8B CA 48 8B D9 48 85 D2 74 4C 80 3A 00 74 47 80 B9 FC 11 00 00 00")
		.GetPtr(v_Projectile_HasMod);
	Module_FindPattern(g_GameDll, "48 89 6C 24 18 56 48 83 EC 20 48 8B EA 48 8B F1 48 8B CD 33 D2 E8 A6 60")
		.GetPtr(v_Projectile_GetMods);
	Module_FindPattern(g_GameDll, "48 89 6C 24 20 41 56 48 83 EC 20 4C 8B F2 48 8B E9 49 8B CE 33 D2 E8 55")
		.GetPtr(v_WeaponProp_GetMods);
	Module_FindPattern(g_GameDll, "48 89 5C 24 18 55 56 57 48 83 EC 30 48 8B E9 33 DB 48 8B CA")
		.GetPtr(v_GetWeaponMods_Global);
	Module_FindPattern(g_GameDll, "48 89 5C 24 08 48 89 6C 24 10 48 89 74 24 18 57 48 83 EC 30 48 85 C9 74 7E 0F B7 1D D0")
		.GetPtr(v_WeaponInfo_ByName);
	Module_FindPattern(g_GameDll, "48 83 EC 28 FF 15 0E 1E 65 00 33 D2")
		.GetPtr(v_ServerScriptVM);
	if (v_GetWeaponMods_Global)
	{
		// call inside the global mod list that appends one name to its script array
		CMemory(v_GetWeaponMods_Global).Offset(0xA5).FollowNearCallSelf().GetPtr(v_ScriptArray_AppendString);
	}
	Module_FindPattern(g_GameDll, "40 56 48 83 EC 30 48 8B F1 48 85 D2 0F 84 8F")
		.GetPtr(v_Sq_PushString);
	Module_FindPattern(g_GameDll, "40 53 48 83 EC 20 8B 41 78 48 8B D9 2B 41 54 83 F8 02 7D")
		.GetPtr(v_Sq_ArrayAppend);

	if (!v_ParseWeaponInfo || !v_ParseModEntries || !v_CalcWeaponMods || !v_WeaponInfo_FindMod || !v_ModNamesToMask)
		Warning(eDLL_T::SERVER, "[WEAPON-MODS] parse or bake patterns unresolved -- weapons keep the engine's 31 mods\n");
	if (!v_Weapon_HasMod || !v_Weapon_GetMods || !v_Weapon_GetModsWithQueued
		|| !v_Weapon_RealtimeModAdd || !v_Weapon_RealtimeModRemove || !v_Weapon_SetInternalMods || !v_Weapon_ModsChanged
		|| !v_Weapon_ViewModelOwner || !v_Weapon_ApplyModBodygroups || !v_Projectile_HasMod || !v_Projectile_GetMods
		|| !v_WeaponProp_GetMods || !v_GetWeaponMods_Global || !v_WeaponInfo_ByName || !v_ServerScriptVM
		|| !v_ScriptArray_AppendString || !v_Sq_PushString || !v_Sq_ArrayAppend || !v_PrecacheWeaponInfo
		|| !v_PrecacheModAssets || !v_PrecacheModStrings)
		Warning(eDLL_T::SERVER, "[WEAPON-MODS] a script or precache pattern is unresolved -- mods past the engine slots are partly unreachable\n");
}

void VWeaponModsExt::GetVar(void) const
{
	// mov rdx, [weapon info registry] in the projectile mod test
	if (v_Projectile_HasMod)
	{
		CMemory(v_Projectile_HasMod).Offset(0x2B).ResolveRelativeAddress(3, 7).GetPtr(s_ppWeaponInfoRegistry);
	}
}

void VWeaponModsExt::GetAdr(void) const
{
	LogFunAdr("WeaponInfo_Parse", v_ParseWeaponInfo);
	LogFunAdr("WeaponInfo_ParseModEntries", v_ParseModEntries);
	LogFunAdr("WeaponInfo_Precache", v_PrecacheWeaponInfo);
	LogFunAdr("WeaponInfo_CalcMods", v_CalcWeaponMods);
	LogFunAdr("WeaponInfo_FindMod", v_WeaponInfo_FindMod);
	LogFunAdr("WeaponInfo_ModNamesToMask", v_ModNamesToMask);
	LogFunAdr("CWeaponX::HasMod", v_Weapon_HasMod);
	LogFunAdr("CWeaponX::GetMods", v_Weapon_GetMods);
	LogFunAdr("CWeaponX::SetInternalMods", v_Weapon_SetInternalMods);
	LogFunAdr("CProjectile::HasMod", v_Projectile_HasMod);
	LogFunAdr("GetWeaponMods_Global", v_GetWeaponMods_Global);
	LogVarAdr("g_WeaponInfoRegistry", s_ppWeaponInfoRegistry);
}

void VWeaponModsExt::Detour(const bool bAttach) const
{
	if (v_ParseWeaponInfo)
		DetourSetup(&v_ParseWeaponInfo, &Hook_ParseWeaponInfo, bAttach);
	if (!v_ParseWeaponInfo || !v_ParseModEntries || !v_CalcWeaponMods || !v_WeaponInfo_FindMod || !v_ModNamesToMask)
		return;

	DetourSetup(&v_CalcWeaponMods, &Hook_CalcWeaponMods, bAttach);
	DetourSetup(&v_WeaponInfo_FindMod, &Hook_WeaponInfo_FindMod, bAttach);
	DetourSetup(&v_ModNamesToMask, &Hook_ModNamesToMask, bAttach);
	if (v_PrecacheWeaponInfo)
		DetourSetup(&v_PrecacheWeaponInfo, &Hook_PrecacheWeaponInfo, bAttach);
	if (v_Weapon_HasMod)
		DetourSetup(&v_Weapon_HasMod, &Hook_Weapon_HasMod, bAttach);
	if (v_Weapon_RealtimeModAdd)
		DetourSetup(&v_Weapon_RealtimeModAdd, &Hook_Weapon_RealtimeModAdd, bAttach);
	if (v_Weapon_RealtimeModRemove)
		DetourSetup(&v_Weapon_RealtimeModRemove, &Hook_Weapon_RealtimeModRemove, bAttach);
	if (v_Weapon_GetMods)
		DetourSetup(&v_Weapon_GetMods, &Hook_Weapon_GetMods, bAttach);
	if (v_Weapon_GetModsWithQueued)
		DetourSetup(&v_Weapon_GetModsWithQueued, &Hook_Weapon_GetModsWithQueued, bAttach);
	if (v_Projectile_HasMod)
		DetourSetup(&v_Projectile_HasMod, &Hook_Projectile_HasMod, bAttach);
	if (v_Projectile_GetMods)
		DetourSetup(&v_Projectile_GetMods, &Hook_Projectile_GetMods, bAttach);
	if (v_WeaponProp_GetMods)
		DetourSetup(&v_WeaponProp_GetMods, &Hook_WeaponProp_GetMods, bAttach);
	if (v_GetWeaponMods_Global)
		DetourSetup(&v_GetWeaponMods_Global, &Hook_GetWeaponMods_Global, bAttach);
}
