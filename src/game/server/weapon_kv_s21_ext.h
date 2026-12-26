//=============================================================================//
//
// Purpose: S21-only weapon KV keys the dedi schema cannot hold.
//
//=============================================================================//
#ifndef WEAPON_KV_S21_EXT_H
#define WEAPON_KV_S21_EXT_H

#include <string>
#include <vector>

// Bool keys whose value follows the weapon's active mods, as the client's
// mod assembly resolves them.
enum class WeaponS21Bool_e : uint8_t
{
	OFFHAND_INSTANT_SWAP_TO_OFFHAND,
	OFFHAND_ALLOW_SWAP_TO_ON_ZIPLINE,
	OFFHAND_ONLY_SWAP_TO_ON_GROUND,
	OFFHAND_CANCELLED_BY_MELEE,
	OFFHAND_MATCH_PLAYER_SKIN,
	OFFHAND_DISABLE_OTHER_OFFHANDS,
	UPDATE_PLAYER_LAST_FIRE_TIME,
	RELOAD_ALLOW_ADS,
	OFFHAND_SCRIPT_ACTIVATE_IGNORES_READY_CHECK,
	OFFHAND_CAN_INTERRUPT_ITSELF,

	COUNT
};

struct WeaponKVS21ModBool_t
{
	std::string     modName;
	WeaponS21Bool_e key;
	bool            value;
	mutable int     nBit = -2; // position in the file's Mods; -2 unresolved, -1 not a mod of this weapon
};

static constexpr int WEAPON_S21_TRAIL_COUNT = 5; // projectile_trail_effect_0..4

struct WeaponKVS21ModTrail_t
{
	std::string modName;
	int         nIndex;
	bool        bHasTrail;
	mutable int nBit = -2;
};

struct WeaponKVS21ModSpread_t
{
	std::string modName;
	bool        bHasMinKick = false;
	float       flMinKick = 0.0f;
	bool        bHasHipInAds = false;
	bool        bHipInAds = false;
	mutable int nBit = -2;
};

struct WeaponKVS21ModFloat_t
{
	std::string modName;
	float       value;
	mutable int nBit = -2;
};

// Staged projectile flight keys; the dedi schema only holds projectile_gravity_scale.
enum class WeaponS21Flight_e : uint8_t
{
	AIR_FRICTION,
	AIR_FRICTION_2,
	AIR_FRICTION_FINAL,
	GRAVITY_SCALE_2,
	GRAVITY_SCALE_TIME_2,
	GRAVITY_SCALE_FINAL,
	GRAVITY_SCALE_TIME_FINAL,

	COUNT
};

struct WeaponKVS21ModFlight_t
{
	std::string       modName;
	WeaponS21Flight_e key;
	float             value;
	mutable int       nBit = -2;
};

struct WeaponKVS21Flight_t
{
	float afl[static_cast<size_t>(WeaponS21Flight_e::COUNT)] = {};

	float Get(WeaponS21Flight_e key) const { return afl[static_cast<size_t>(key)]; }
	// Both stage durations set: the projectile flies staged gravity + friction instead of drag.
	bool Uses(void) const { return Get(WeaponS21Flight_e::GRAVITY_SCALE_TIME_2) > 0.0f && Get(WeaponS21Flight_e::GRAVITY_SCALE_TIME_FINAL) > 0.0f; }
};

struct WeaponKVS21Ext_t
{
	float flInheritBaseVelocityScale = 1.0f;  // projectile_inherit_base_velocity_scale
	WeaponKVS21Flight_t flight;
	std::vector<WeaponKVS21ModFlight_t> modFlight;
	bool  bAnyFlight                 = false; // base or any mod sets a flight key
	float flSpreadMinKick            = 0.0f;  // spread_min_kick
	float flRegenAmmoForcedDelay     = 0.0f;  // regen_ammo_forced_delay
	float flRegenAmmoPerClip         = 0.0f;  // regen_ammo_refill_rate_per_clip
	bool  bRegenDirectlyToStockpile  = false; // regen_ammo_directly_to_stockpile
	bool  bRegenStockpileOnlyWhenIdle = false; // regen_ammo_stockpile_only_when_idle
	bool  bTossHasPostLoop           = false; // toss_has_post_loop
	std::vector<WeaponKVS21ModFloat_t> modRegenPerClip;
	std::vector<WeaponKVS21ModSpread_t> modSpread;
	bool  bSpreadUpdateHipfireInAds  = false; // spread_update_hipfire_in_ads
	bool  bOffhandJumpToggle         = false; // offhand_deactivate_on_jump_toggle_or_release
	bool  bOffhandInstantSwap        = false; // offhand_instant_swap_to_offhand
	bool  bOffhandHoldsOnTactical    = false; // offhand_holds_on_tactical
	bool  bOffhandSwitchSlot         = false; // offhand_switch_slot
	bool  bIsHeirloom                = false; // is_heirloom
	bool  bIsArtifact                = false; // is_artifact
	bool  bHasHeirloomMod            = false; // Mods { "heirloom" }
	bool  bLoaded                    = false;
	std::string strOnActivateGlideAnimEvent; // OnActivateGlideAnimEvent
	bool  bHasSpreadMinKick          = false;

	// Client parse-table defaults, in WeaponS21Bool_e order.
	bool  abBool[static_cast<size_t>(WeaponS21Bool_e::COUNT)] = { false, true, false, false, false, false, true, false, false, false };
	std::vector<WeaponKVS21ModBool_t> modBools;

	// projectile_trail_effect_<n>_3p is set and non-empty.
	bool  abTrail3p[WEAPON_S21_TRAIL_COUNT] = {};
	std::vector<WeaponKVS21ModTrail_t> modTrails;
};

const WeaponKVS21Ext_t& WeaponKVS21Ext_Get(const char* pszWeaponName);
// Base value, then every active mod that sets the key, in Mods order.
bool WeaponKVS21Ext_GetBool(const void* pWeapon, WeaponS21Bool_e key);
// regen_ammo_refill_rate_per_clip after the weapon's active mods.
float WeaponKVS21Ext_GetRegenPerClip(const void* pWeapon);
// spread_min_kick and spread_update_hipfire_in_ads after the weapon's active mods.
void WeaponKVS21Ext_GetSpreadKick(const void* pWeapon, float* pflMinKick, bool* pbHipInAds);
// Whether the weapon's third-person trail <nIndex> is set under modBits.
bool WeaponKVS21Ext_HasTrail3p(const void* pWeapon, uint32_t nModBits, int nIndex);
// Flight keys of the weapon under modBits (a projectile's fire-time mods).
void WeaponKVS21Ext_GetFlight(const void* pWeapon, uint32_t nModBits, WeaponKVS21Flight_t* pOut);
void WeaponKVS21Ext_LevelShutdown(void);

///////////////////////////////////////////////////////////////////////////////
class VWeaponKVS21Ext : public IDetour
{
	virtual void GetAdr(void) const;
	virtual void GetFun(void) const;
	virtual void GetVar(void) const { }
	virtual void GetCon(void) const { }
	virtual void Detour(const bool bAttach) const;
};
///////////////////////////////////////////////////////////////////////////////

#endif // WEAPON_KV_S21_EXT_H
