//=============================================================================//
//
// Purpose: weapon_kv_s21_ext.h implementation. See that header.
//
//=============================================================================//
#include "core/stdafx.h"


#include "weapon_kv_s21_ext.h"
#include "akimbo.h"
#include "weapon_mods_ext.h"
#include "gameinterface.h"
#include "pluginsystem/modsystem.h"
#include "tier1/keyvalues.h"
#include "filesystem/filesystem.h"

#include <atomic>
#include <cstdlib>
#include <mutex>
#include <string>
#include <unordered_map>

static ConVar bridge_weapon_kv_s21ext("bridge_weapon_kv_s21ext", "1", FCVAR_RELEASE,
	"Read S21-only weapon KV keys from scripts/weapons/<name>.txt. 0 = all defaults.");

static SRWLOCK s_extLock = SRWLOCK_INIT;
static std::unordered_map<std::string, WeaponKVS21Ext_t> s_extCache;
// Per-command lookups hash the name once instead of building a std::string.
static std::unordered_map<uint64_t, std::pair<const char*, const WeaponKVS21Ext_t*>> s_extByHash;

// Bumped under the exclusive lock whenever the caches are cleared.
static std::atomic<uint32_t> s_nExtGeneration{ 1 };
static std::atomic<uint32_t> s_nSeenLevelGeneration{ 0 };
static std::atomic<int> s_nLevelSync{ 0 };

struct WeaponKVS21ExtHit_s
{
	uint64_t                m_nHash;
	uint32_t                m_nGeneration;
	const char*             m_pszName;
	const WeaponKVS21Ext_t* m_pExt;
};

static constexpr int WPNKV_HIT_SLOTS = 32;
static thread_local WeaponKVS21ExtHit_s t_extHits[WPNKV_HIT_SLOTS];

// One pass for the name hash and the path-safety rules: at most 64 chars, no '/', '\\' or "..".
static bool WeaponKVS21Ext_HashSafeName(const char* pszName, uint64_t* pnHash)
{
	if (!pszName || !pszName[0])
		return false;

	uint64_t nHash = 0xCBF29CE484222325ull;
	int nLen = 0;
	unsigned char cPrev = 0;
	for (const unsigned char* p = reinterpret_cast<const unsigned char*>(pszName); *p; ++p)
	{
		const unsigned char c = *p;
		if (++nLen > 64 || c == '/' || c == '\\' || (c == '.' && cPrev == '.'))
			return false;
		nHash = (nHash ^ c) * 0x100000001B3ull;
		cPrev = c;
	}
	*pnHash = nHash;
	return true;
}

static const char* const s_pszBoolKeys[] = {
	"offhand_instant_swap_to_offhand",
	"offhand_allow_swap_to_on_zipline",
	"offhand_only_swap_to_on_ground",
	"offhand_cancelled_by_melee",
	"offhand_match_player_skin",
	"offhand_disable_other_offhands",
	"update_player_last_fire_time",
	"reload_allow_ads",
	"offhand_script_activate_ignores_ready_check",
	"offhand_can_interrupt_itself",
};
static_assert(SDK_ARRAYSIZE(s_pszBoolKeys) == static_cast<size_t>(WeaponS21Bool_e::COUNT), "bool key table");

static const char* const s_pszFlightKeys[] = {
	"projectile_air_friction",
	"projectile_air_friction_2",
	"projectile_air_friction_final",
	"projectile_gravity_scale_2",
	"projectile_gravity_scale_time_2",
	"projectile_gravity_scale_final",
	"projectile_gravity_scale_time_final",
};
static_assert(SDK_ARRAYSIZE(s_pszFlightKeys) == static_cast<size_t>(WeaponS21Flight_e::COUNT), "flight key table");

// Server CWeaponX.
static constexpr ptrdiff_t WPNKV_WEAPON_OFF_MODBITS   = 0x157C; // m_modBitfieldCurrent
static constexpr ptrdiff_t WPNKV_WEAPON_OFF_CLASSNAME = 0x15B0; // m_weaponName[65]
static constexpr ptrdiff_t WPNKV_WEAPON_OFF_INFO      = 0x15A8;

static bool KvValueStartsWithStar(KeyValues* pKey)
{
	if (!pKey)
		return false;

	const char* const psz = pKey->GetString();
	return psz && psz[0] == '*';
}

static bool TryReadFloatKey(KeyValues* pBlock, const char* pszKey, float* pOut)
{
	KeyValues* const pKey = pBlock->FindKey(pszKey, false);
	if (!pKey || KvValueStartsWithStar(pKey))
		return false;

	const char* const psz = pKey->GetString();
	if (!psz || !psz[0])
		return false;

	char* pszEnd = nullptr;
	const float fl = strtof(psz, &pszEnd);
	if (pszEnd == psz)
		return false;

	*pOut = fl;
	return true;
}

static bool TryReadBoolKey(KeyValues* pBlock, const char* pszKey, bool* pOut)
{
	KeyValues* const pKey = pBlock->FindKey(pszKey, false);
	if (!pKey || KvValueStartsWithStar(pKey))
		return false;

	*pOut = pKey->GetInt(nullptr, 0) != 0;
	return true;
}

// True when the key exists; *pHasTrail says whether it names an effect.
static bool TryReadTrail3pKey(KeyValues* pBlock, int nIndex, bool* pHasTrail)
{
	char szKey[48];
	V_snprintf(szKey, sizeof(szKey), "projectile_trail_effect_%d_3p", nIndex);

	KeyValues* const pKey = pBlock->FindKey(szKey, false);
	if (!pKey)
		return false;

	const char* const psz = pKey->GetString();
	*pHasTrail = psz && psz[0];
	return true;
}

static KeyValues* FindWeaponDataBlock(KeyValues* pKv)
{
	if (!pKv)
		return nullptr;

	const char* const pszName = pKv->GetName();
	if (pszName && _stricmp(pszName, "WeaponData") == 0)
		return pKv;

	return pKv->FindKey("WeaponData", false);
}

static void NoteFoundKey(char* pszFound, int nFoundMax, int* pFoundCount, const char* pszKey)
{
	if (pszFound[0])
		V_strcat_sized(pszFound, " ", nFoundMax);
	V_strcat_sized(pszFound, pszKey, nFoundMax);
	++(*pFoundCount);
}

static WeaponKVS21Ext_t ParseWeaponKVS21Ext(const char* pszWeaponName)
{
	WeaponKVS21Ext_t ext;

	std::string text;
	if (!ModSystem_ReadWeaponFile(pszWeaponName, text) || text.empty())
		return ext;

	char szPath[MAX_PATH];
	V_snprintf(szPath, sizeof(szPath), "scripts/weapons/%s.txt", pszWeaponName);

	KeyValues* const pKv = new KeyValues("WeaponData");
	if (!pKv->LoadFromBuffer(szPath, text.c_str(), FileSystem(), "GAME"))
	{
		pKv->DeleteThis();
		return ext;
	}

	KeyValues* const pData = FindWeaponDataBlock(pKv);
	if (!pData)
	{
		pKv->DeleteThis();
		return ext;
	}

	char szFound[512];
	szFound[0] = '\0';
	int nFound = 0;

	if (TryReadFloatKey(pData, "projectile_inherit_base_velocity_scale", &ext.flInheritBaseVelocityScale))
		NoteFoundKey(szFound, sizeof(szFound), &nFound, "projectile_inherit_base_velocity_scale");
	for (size_t i = 0; i < SDK_ARRAYSIZE(s_pszFlightKeys); ++i)
	{
		if (TryReadFloatKey(pData, s_pszFlightKeys[i], &ext.flight.afl[i]))
		{
			ext.bAnyFlight = true;
			NoteFoundKey(szFound, sizeof(szFound), &nFound, s_pszFlightKeys[i]);
		}
	}
	if (TryReadFloatKey(pData, "spread_min_kick", &ext.flSpreadMinKick))
	{
		ext.bHasSpreadMinKick = true;
		NoteFoundKey(szFound, sizeof(szFound), &nFound, "spread_min_kick");
	}
	if (TryReadFloatKey(pData, "regen_ammo_forced_delay", &ext.flRegenAmmoForcedDelay))
		NoteFoundKey(szFound, sizeof(szFound), &nFound, "regen_ammo_forced_delay");
	if (TryReadFloatKey(pData, "regen_ammo_refill_rate_per_clip", &ext.flRegenAmmoPerClip))
		NoteFoundKey(szFound, sizeof(szFound), &nFound, "regen_ammo_refill_rate_per_clip");
	if (TryReadBoolKey(pData, "regen_ammo_directly_to_stockpile", &ext.bRegenDirectlyToStockpile))
		NoteFoundKey(szFound, sizeof(szFound), &nFound, "regen_ammo_directly_to_stockpile");
	if (TryReadBoolKey(pData, "regen_ammo_stockpile_only_when_idle", &ext.bRegenStockpileOnlyWhenIdle))
		NoteFoundKey(szFound, sizeof(szFound), &nFound, "regen_ammo_stockpile_only_when_idle");
	if (TryReadBoolKey(pData, "toss_has_post_loop", &ext.bTossHasPostLoop))
		NoteFoundKey(szFound, sizeof(szFound), &nFound, "toss_has_post_loop");
	if (TryReadBoolKey(pData, "spread_update_hipfire_in_ads", &ext.bSpreadUpdateHipfireInAds))
		NoteFoundKey(szFound, sizeof(szFound), &nFound, "spread_update_hipfire_in_ads");
	if (TryReadBoolKey(pData, "offhand_deactivate_on_jump_toggle_or_release", &ext.bOffhandJumpToggle))
		NoteFoundKey(szFound, sizeof(szFound), &nFound, "offhand_deactivate_on_jump_toggle_or_release");
	if (TryReadBoolKey(pData, "offhand_instant_swap_to_offhand", &ext.bOffhandInstantSwap))
		NoteFoundKey(szFound, sizeof(szFound), &nFound, "offhand_instant_swap_to_offhand");
	if (TryReadBoolKey(pData, "offhand_holds_on_tactical", &ext.bOffhandHoldsOnTactical))
		NoteFoundKey(szFound, sizeof(szFound), &nFound, "offhand_holds_on_tactical");
	if (TryReadBoolKey(pData, "offhand_switch_slot", &ext.bOffhandSwitchSlot))
		NoteFoundKey(szFound, sizeof(szFound), &nFound, "offhand_switch_slot");
	if (TryReadBoolKey(pData, "is_heirloom", &ext.bIsHeirloom))
		NoteFoundKey(szFound, sizeof(szFound), &nFound, "is_heirloom");
	if (TryReadBoolKey(pData, "is_artifact", &ext.bIsArtifact))
		NoteFoundKey(szFound, sizeof(szFound), &nFound, "is_artifact");

	if (KeyValues* const pKey = pData->FindKey("OnActivateGlideAnimEvent", false))
	{
		ext.strOnActivateGlideAnimEvent = pKey->GetString();
		NoteFoundKey(szFound, sizeof(szFound), &nFound, "OnActivateGlideAnimEvent");
	}

	for (size_t i = 0; i < SDK_ARRAYSIZE(s_pszBoolKeys); ++i)
	{
		if (TryReadBoolKey(pData, s_pszBoolKeys[i], &ext.abBool[i]))
		{
			char szKey[96];
			V_snprintf(szKey, sizeof(szKey), "%s=%d", s_pszBoolKeys[i], ext.abBool[i] ? 1 : 0);
			NoteFoundKey(szFound, sizeof(szFound), &nFound, szKey);
		}
	}

	for (int i = 0; i < WEAPON_S21_TRAIL_COUNT; ++i)
		TryReadTrail3pKey(pData, i, &ext.abTrail3p[i]);

	KeyValues* const pMods = pData->FindKey("Mods", false);
	if (pMods && pMods->FindKey("heirloom", false))
	{
		ext.bHasHeirloomMod = true;
		NoteFoundKey(szFound, sizeof(szFound), &nFound, "Mods.heirloom");
	}

	if (pMods)
	{
		for (KeyValues* pMod = pMods->GetFirstTrueSubKey(); pMod; pMod = pMod->GetNextTrueSubKey())
		{
			for (size_t i = 0; i < SDK_ARRAYSIZE(s_pszBoolKeys); ++i)
			{
				bool bValue = false;
				if (!TryReadBoolKey(pMod, s_pszBoolKeys[i], &bValue))
					continue;

				WeaponKVS21ModBool_t entry;
				entry.modName = pMod->GetName();
				entry.key = static_cast<WeaponS21Bool_e>(i);
				entry.value = bValue;
				ext.modBools.push_back(entry);

				char szMod[96];
				V_snprintf(szMod, sizeof(szMod), "%s.%s=%d", pMod->GetName(), s_pszBoolKeys[i], bValue ? 1 : 0);
				NoteFoundKey(szFound, sizeof(szFound), &nFound, szMod);
			}

			float flPerClip = 0.0f;
			if (TryReadFloatKey(pMod, "regen_ammo_refill_rate_per_clip", &flPerClip))
			{
				WeaponKVS21ModFloat_t entry;
				entry.modName = pMod->GetName();
				entry.value = flPerClip;
				ext.modRegenPerClip.push_back(entry);
				NoteFoundKey(szFound, sizeof(szFound), &nFound, "Mods.regen_ammo_refill_rate_per_clip");
			}

			WeaponKVS21ModSpread_t spread;
			spread.bHasMinKick = TryReadFloatKey(pMod, "spread_min_kick", &spread.flMinKick);
			spread.bHasHipInAds = TryReadBoolKey(pMod, "spread_update_hipfire_in_ads", &spread.bHipInAds);
			if (spread.bHasMinKick || spread.bHasHipInAds)
			{
				spread.modName = pMod->GetName();
				ext.modSpread.push_back(spread);
				NoteFoundKey(szFound, sizeof(szFound), &nFound, "Mods.spread_min_kick");
			}

			bool bModFlight = false;
			for (size_t i = 0; i < SDK_ARRAYSIZE(s_pszFlightKeys); ++i)
			{
				float flValue = 0.0f;
				if (!TryReadFloatKey(pMod, s_pszFlightKeys[i], &flValue))
					continue;

				WeaponKVS21ModFlight_t entry;
				entry.modName = pMod->GetName();
				entry.key = static_cast<WeaponS21Flight_e>(i);
				entry.value = flValue;
				ext.modFlight.push_back(entry);
				ext.bAnyFlight = true;
				bModFlight = true;
			}
			if (bModFlight)
			{
				char szMod[96];
				V_snprintf(szMod, sizeof(szMod), "%s.projectile_flight", pMod->GetName());
				NoteFoundKey(szFound, sizeof(szFound), &nFound, szMod);
			}

			for (int i = 0; i < WEAPON_S21_TRAIL_COUNT; ++i)
			{
				bool bHasTrail = false;
				if (!TryReadTrail3pKey(pMod, i, &bHasTrail))
					continue;

				WeaponKVS21ModTrail_t entry;
				entry.modName = pMod->GetName();
				entry.nIndex = i;
				entry.bHasTrail = bHasTrail;
				ext.modTrails.push_back(entry);
			}
		}
	}

	pKv->DeleteThis();

	if (nFound > 0)
	{
		ext.bLoaded = true;
	}

	return ext;
}

static void WeaponKVS21Ext_SyncLevel(void)
{
	const uint32_t nLevel = ServerGameDLL_GetLevelGeneration();
	if (s_nSeenLevelGeneration.load(std::memory_order_acquire) == nLevel)
		return;

	int nExpected = 0;
	if (!s_nLevelSync.compare_exchange_strong(nExpected, 1, std::memory_order_acq_rel))
	{
		while (s_nSeenLevelGeneration.load(std::memory_order_acquire) != nLevel)
			YieldProcessor();
		return;
	}

	if (s_nSeenLevelGeneration.load(std::memory_order_relaxed) != nLevel)
		WeaponKVS21Ext_LevelShutdown();
	s_nSeenLevelGeneration.store(nLevel, std::memory_order_release);
	s_nLevelSync.store(0, std::memory_order_release);
}

const WeaponKVS21Ext_t& WeaponKVS21Ext_Get(const char* pszWeaponName)
{
	static const WeaponKVS21Ext_t s_defaults;

	if (!bridge_weapon_kv_s21ext.GetBool())
		return s_defaults;

	WeaponKVS21Ext_SyncLevel();

	uint64_t nHash;
	if (!WeaponKVS21Ext_HashSafeName(pszWeaponName, &nHash))
		return s_defaults;

	const uint32_t nGeneration = s_nExtGeneration.load(std::memory_order_acquire);
	WeaponKVS21ExtHit_s& slot = t_extHits[nHash & (WPNKV_HIT_SLOTS - 1)];
	if (slot.m_nGeneration == nGeneration && slot.m_nHash == nHash && !strcmp(slot.m_pszName, pszWeaponName))
		return *slot.m_pExt;

	AcquireSRWLockShared(&s_extLock);
	const auto hit = s_extByHash.find(nHash);
	if (hit != s_extByHash.end() && !strcmp(hit->second.first, pszWeaponName))
	{
		const WeaponKVS21Ext_t& ext = *hit->second.second;
		slot = { nHash, nGeneration, hit->second.first, &ext };
		ReleaseSRWLockShared(&s_extLock);
		return ext;
	}
	ReleaseSRWLockShared(&s_extLock);

	AcquireSRWLockExclusive(&s_extLock);
	auto it = s_extCache.find(pszWeaponName);
	if (it == s_extCache.end())
		it = s_extCache.emplace(pszWeaponName, ParseWeaponKVS21Ext(pszWeaponName)).first;
	// A hash collision keeps the first name; the other takes this slow path.
	s_extByHash.emplace(nHash, std::make_pair(it->first.c_str(), &it->second));
	const WeaponKVS21Ext_t& ext = it->second;
	ReleaseSRWLockExclusive(&s_extLock);
	return ext;
}

bool WeaponKVS21Ext_GetBool(const void* pWeapon, WeaponS21Bool_e key)
{
	const size_t nKey = static_cast<size_t>(key);
	if (!pWeapon || nKey >= static_cast<size_t>(WeaponS21Bool_e::COUNT))
		return false;

	char szName[65];
	V_strncpy(szName, static_cast<const char*>(pWeapon) + WPNKV_WEAPON_OFF_CLASSNAME, sizeof(szName));

	const WeaponKVS21Ext_t& ext = WeaponKVS21Ext_Get(szName);
	bool bValue = ext.abBool[nKey];
	if (ext.modBools.empty())
		return bValue;

	const uint32_t nModBits = *reinterpret_cast<const uint32_t*>(
		static_cast<const uint8_t*>(pWeapon) + WPNKV_WEAPON_OFF_MODBITS);
	if (!nModBits)
		return bValue;
	const void* const pInfo = *reinterpret_cast<const void* const*>(static_cast<const uint8_t*>(pWeapon) + WPNKV_WEAPON_OFF_INFO);

	for (const WeaponKVS21ModBool_t& mod : ext.modBools)
	{
		if (mod.key != key)
			continue;
		if (mod.nBit == -2)
			mod.nBit = WeaponMods_FindBit(pWeapon, mod.modName.c_str());
		if (mod.nBit >= 0 && WeaponModsExt_FileModActive(pInfo, nModBits, mod.nBit))
			bValue = mod.value;
	}
	return bValue;
}

float WeaponKVS21Ext_GetRegenPerClip(const void* pWeapon)
{
	if (!pWeapon)
		return 0.0f;

	char szName[65];
	V_strncpy(szName, static_cast<const char*>(pWeapon) + WPNKV_WEAPON_OFF_CLASSNAME, sizeof(szName));

	const WeaponKVS21Ext_t& ext = WeaponKVS21Ext_Get(szName);
	float flValue = ext.flRegenAmmoPerClip;
	const uint32_t nModBits = *reinterpret_cast<const uint32_t*>(
		static_cast<const uint8_t*>(pWeapon) + WPNKV_WEAPON_OFF_MODBITS);
	if (!nModBits)
		return flValue;
	const void* const pInfo = *reinterpret_cast<const void* const*>(static_cast<const uint8_t*>(pWeapon) + WPNKV_WEAPON_OFF_INFO);

	for (const WeaponKVS21ModFloat_t& mod : ext.modRegenPerClip)
	{
		if (mod.nBit == -2)
			mod.nBit = WeaponMods_FindBit(pWeapon, mod.modName.c_str());
		if (mod.nBit >= 0 && WeaponModsExt_FileModActive(pInfo, nModBits, mod.nBit))
			flValue = mod.value;
	}
	return flValue;
}

void WeaponKVS21Ext_GetSpreadKick(const void* pWeapon, float* pflMinKick, bool* pbHipInAds)
{
	*pflMinKick = 0.0f;
	*pbHipInAds = false;
	if (!pWeapon)
		return;

	char szName[65];
	V_strncpy(szName, static_cast<const char*>(pWeapon) + WPNKV_WEAPON_OFF_CLASSNAME, sizeof(szName));

	const WeaponKVS21Ext_t& ext = WeaponKVS21Ext_Get(szName);
	*pflMinKick = ext.flSpreadMinKick;
	*pbHipInAds = ext.bSpreadUpdateHipfireInAds;
	const uint32_t nModBits = *reinterpret_cast<const uint32_t*>(
		static_cast<const uint8_t*>(pWeapon) + WPNKV_WEAPON_OFF_MODBITS);
	if (!nModBits)
		return;
	const void* const pInfo = *reinterpret_cast<const void* const*>(static_cast<const uint8_t*>(pWeapon) + WPNKV_WEAPON_OFF_INFO);

	for (const WeaponKVS21ModSpread_t& mod : ext.modSpread)
	{
		if (mod.nBit == -2)
			mod.nBit = WeaponMods_FindBit(pWeapon, mod.modName.c_str());
		if (mod.nBit < 0 || !WeaponModsExt_FileModActive(pInfo, nModBits, mod.nBit))
			continue;
		if (mod.bHasMinKick)
			*pflMinKick = mod.flMinKick;
		if (mod.bHasHipInAds)
			*pbHipInAds = mod.bHipInAds;
	}
}

bool WeaponKVS21Ext_HasTrail3p(const void* pWeapon, const uint32_t nModBits, const int nIndex)
{
	if (!pWeapon || nIndex < 0 || nIndex >= WEAPON_S21_TRAIL_COUNT)
		return false;

	char szName[65];
	V_strncpy(szName, static_cast<const char*>(pWeapon) + WPNKV_WEAPON_OFF_CLASSNAME, sizeof(szName));

	const WeaponKVS21Ext_t& ext = WeaponKVS21Ext_Get(szName);
	bool bHasTrail = ext.abTrail3p[nIndex];
	if (!nModBits)
		return bHasTrail;
	const void* const pInfo = *reinterpret_cast<const void* const*>(static_cast<const uint8_t*>(pWeapon) + WPNKV_WEAPON_OFF_INFO);

	for (const WeaponKVS21ModTrail_t& mod : ext.modTrails)
	{
		if (mod.nIndex != nIndex)
			continue;
		if (mod.nBit == -2)
			mod.nBit = WeaponMods_FindBit(pWeapon, mod.modName.c_str());
		if (mod.nBit >= 0 && WeaponModsExt_FileModActive(pInfo, nModBits, mod.nBit))
			bHasTrail = mod.bHasTrail;
	}
	return bHasTrail;
}

void WeaponKVS21Ext_GetFlight(const void* pWeapon, const uint32_t nModBits, WeaponKVS21Flight_t* pOut)
{
	*pOut = WeaponKVS21Flight_t();
	if (!pWeapon)
		return;

	char szName[65];
	V_strncpy(szName, static_cast<const char*>(pWeapon) + WPNKV_WEAPON_OFF_CLASSNAME, sizeof(szName));

	const WeaponKVS21Ext_t& ext = WeaponKVS21Ext_Get(szName);
	if (!ext.bAnyFlight)
		return;

	*pOut = ext.flight;
	if (!nModBits || ext.modFlight.empty())
		return;
	const void* const pInfo = *reinterpret_cast<const void* const*>(static_cast<const uint8_t*>(pWeapon) + WPNKV_WEAPON_OFF_INFO);

	for (const WeaponKVS21ModFlight_t& mod : ext.modFlight)
	{
		if (mod.nBit == -2)
			mod.nBit = WeaponMods_FindBit(pWeapon, mod.modName.c_str());
		if (mod.nBit >= 0 && WeaponModsExt_FileModActive(pInfo, nModBits, mod.nBit))
			pOut->afl[static_cast<size_t>(mod.key)] = mod.value;
	}
}

void WeaponKVS21Ext_LevelShutdown(void)
{
	AcquireSRWLockExclusive(&s_extLock);
	s_extByHash.clear();
	s_extCache.clear();
	s_nExtGeneration.fetch_add(1, std::memory_order_release);
	ReleaseSRWLockExclusive(&s_extLock);
}

//-----------------------------------------------------------------------------
// The engine reads a weapon's settings file here, at precache during level load
// (and on first spawn for an unprecached weapon). Parse ours with it so no
// gameplay frame pays a disk read.
//-----------------------------------------------------------------------------
static void* (*v_WeaponSettings_Load)(void* pCache, const char* pszWeapon) = nullptr;

static void* Hook_WeaponSettings_Load(void* pCache, const char* pszWeapon)
{
	void* const pResult = v_WeaponSettings_Load(pCache, pszWeapon);
	if (pResult && pszWeapon)
	{
		char szName[72];
		V_strncpy(szName, pszWeapon, sizeof(szName));
		char* const pExt = V_strstr(szName, ".txt");
		if (pExt)
			*pExt = '\0';
		WeaponKVS21Ext_Get(szName);
	}
	return pResult;
}

void VWeaponKVS21Ext::GetAdr(void) const
{
	LogFunAdr("WeaponSettings_Load", v_WeaponSettings_Load);
}

void VWeaponKVS21Ext::GetFun(void) const
{
	Module_FindPattern(g_GameDll,
		"48 89 5C 24 08 57 48 81 EC 20 01 00 00 48 8B DA 4C 8D 05 ?? ?? ?? ?? 48 8B F9 4C 8B CA BA 00 01 00 00 48 8D 4C 24 20 E8")
		.GetPtr(v_WeaponSettings_Load);
	if (!v_WeaponSettings_Load)
		Warning(eDLL_T::SERVER, "[WPNKV-S21] weapon settings loader unresolved -- weapon files parse on first use\n");
}

void VWeaponKVS21Ext::Detour(const bool bAttach) const
{
	if (v_WeaponSettings_Load)
		DetourSetup(&v_WeaponSettings_Load, &Hook_WeaponSettings_Load, bAttach);
}

