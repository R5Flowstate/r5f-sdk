//=============================================================================//
//
// Purpose: script grenade/missile fire returns null instead of creating into a
//          full edict table.
//
// The grenade and missile create helpers use the new entity without a null
// test, so a failed create at edict exhaustion crashes the host. Scripts
// already handle a null FireWeaponGrenade/FireWeaponMissile result (it is the
// native's own refusal value), so the script methods refuse while the edict
// reserve is low.
//
//=============================================================================//
#include "core/stdafx.h"
#include "vscript/languages/squirrel_re/include/squirrel.h"
#include "tier1/cvar.h"
#include "engine/server/edict_reserve.h"
#include "game/shared/sdk_entity_state.h"
#include "game/shared/dt_extend.h"
#include "baseentity.h"
#include "player.h"
#include "projectile_create.h"

typedef SQRESULT(__fastcall* ScriptWeaponMethod_t)(void* pThis, HSQUIRRELVM v);
static ScriptWeaponMethod_t v_Script_FireWeaponGrenade = nullptr;
static ScriptWeaponMethod_t v_Script_FireWeaponMissile = nullptr;

static SQRESULT ProjectileCreate_Refuse(HSQUIRRELVM v)
{
	static int s_nLogs = 0;
	if (s_nLogs < 8)
	{
		++s_nLogs;
		Warning(eDLL_T::SERVER, "[PROJ-CREATE] edicts nearly full -- script projectile not created\n");
	}
	sq_pushnull(v);
	return 1;
}

static ConVar sdk_proj_runaway_diag("sdk_proj_runaway_diag", "1", FCVAR_DEVELOPMENTONLY,
	"Logs [PROJ-RUNAWAY] when one weapon fires script grenades or missiles far faster than any ability does.");

static constexpr ptrdiff_t PROJ_WEAPON_OFF_OWNER = 0x11F0; // CWeaponX m_weaponOwner
static constexpr uint64_t  PROJ_RUNAWAY_WINDOW_MS = 5000;
static constexpr uint64_t  PROJ_RUNAWAY_RELOG_MS  = 30000;
static constexpr int       PROJ_RUNAWAY_GRENADES  = 12;
static constexpr int       PROJ_RUNAWAY_MISSILES  = 120;

struct ProjRunawaySlot
{
	uintptr_t weapon; // identity only, never dereferenced
	uint64_t  windowStartMs;
	uint64_t  lastLogMs;
	int       count;
	bool      missile;
};
static ProjRunawaySlot s_runaway[32];

class CProjClassnameAccess : public CBaseEntity
{
public:
	using CBaseEntity::m_iClassname;
};

static void ProjectileCreate_CountFire(void* const pWeapon, const bool bMissile)
{
	if (!pWeapon || !sdk_proj_runaway_diag.GetBool())
		return;

	const uint64_t nowMs = GetTickCount64();
	ProjRunawaySlot* slot = nullptr;
	ProjRunawaySlot* oldest = &s_runaway[0];
	for (ProjRunawaySlot& s : s_runaway)
	{
		if (s.weapon == reinterpret_cast<uintptr_t>(pWeapon) && s.missile == bMissile)
		{
			slot = &s;
			break;
		}
		if (s.windowStartMs < oldest->windowStartMs)
			oldest = &s;
	}
	if (!slot || nowMs - slot->windowStartMs > PROJ_RUNAWAY_WINDOW_MS)
	{
		if (!slot)
		{
			slot = oldest;
			slot->lastLogMs = 0;
		}
		slot->weapon = reinterpret_cast<uintptr_t>(pWeapon);
		slot->missile = bMissile;
		slot->windowStartMs = nowMs;
		slot->count = 0;
	}

	const int limit = bMissile ? PROJ_RUNAWAY_MISSILES : PROJ_RUNAWAY_GRENADES;
	if (++slot->count != limit + 1 || (slot->lastLogMs && nowMs - slot->lastLogMs < PROJ_RUNAWAY_RELOG_MS))
		return;
	slot->lastLogMs = nowMs;

	const CBaseEntity* const pEnt = reinterpret_cast<const CBaseEntity*>(pWeapon);
	const char* const pszClass = STRING(static_cast<const CProjClassnameAccess*>(pEnt)->m_iClassname);
	if (!DTExtend_EntityHasSendTable(pWeapon, "DT_WeaponX"))
	{
		Warning(eDLL_T::SERVER, "[PROJ-RUNAWAY] '%s' fired more than %d script %s in %llu ms; not a weapon; %d edicts free\n",
			pszClass ? pszClass : "?", limit, bMissile ? "missiles" : "grenades",
			static_cast<unsigned long long>(nowMs - slot->windowStartMs),
			EdictReserve_FreeCount());
		return;
	}
	const uint32_t hOwner = *reinterpret_cast<const uint32_t*>(reinterpret_cast<uintptr_t>(pWeapon) + PROJ_WEAPON_OFF_OWNER);
	const CPlayer* const pOwner = hOwner != 0xFFFFFFFFu
		? reinterpret_cast<const CPlayer*>(SDKEntityState_Resolve(SDKEntityHandle(hOwner), ESide::Server)) : nullptr;
	const bool bPlayer = pOwner && !V_strcmp(STRING(reinterpret_cast<const CProjClassnameAccess*>(pOwner)->m_iClassname), "player");

	Warning(eDLL_T::SERVER, "[PROJ-RUNAWAY] '%s' fired more than %d script %s in %llu ms; owner '%s' bot=%d; %d edicts free\n",
		pszClass ? pszClass : "?", limit, bMissile ? "missiles" : "grenades",
		static_cast<unsigned long long>(nowMs - slot->windowStartMs),
		bPlayer ? pOwner->GetNetName() : "(not a player)", bPlayer ? (pOwner->IsBot() ? 1 : 0) : -1,
		EdictReserve_FreeCount());
}

static SQRESULT __fastcall Hook_Script_FireWeaponGrenade(void* pThis, HSQUIRRELVM v)
{
	if (EdictReserve_Low())
		return ProjectileCreate_Refuse(v);
	ProjectileCreate_CountFire(pThis, false);
	return v_Script_FireWeaponGrenade(pThis, v);
}

static SQRESULT __fastcall Hook_Script_FireWeaponMissile(void* pThis, HSQUIRRELVM v)
{
	if (EdictReserve_Low())
		return ProjectileCreate_Refuse(v);
	ProjectileCreate_CountFire(pThis, true);
	return v_Script_FireWeaponMissile(pThis, v);
}

void VProjectileCreate::GetAdr(void) const
{
	LogFunAdr("Script_FireWeaponGrenade", v_Script_FireWeaponGrenade);
	LogFunAdr("Script_FireWeaponMissile", v_Script_FireWeaponMissile);
}

void VProjectileCreate::GetFun(void) const
{
	// Weapon script methods: (this, vm); the vm stack base is read from [rdx+58h].
	Module_FindPattern(g_GameDll,
		"48 89 5C 24 20 48 89 4C 24 08 55 56 57 41 54 41 55 41 56 41 57 48 81 EC 80 00 00 00 "
		"4C 8B 42 58 48 8B DA 0F 29 74 24 70")
		.GetPtr(v_Script_FireWeaponGrenade);
	Module_FindPattern(g_GameDll,
		"48 89 5C 24 08 48 89 6C 24 18 48 89 74 24 20 57 41 54 41 55 41 56 41 57 48 83 EC 60 "
		"4C 8B 42 58 48 8B DA 0F 29 74 24 50")
		.GetPtr(v_Script_FireWeaponMissile);
}

void VProjectileCreate::Detour(const bool bAttach) const
{
	if (v_Script_FireWeaponGrenade)
		DetourSetup(&v_Script_FireWeaponGrenade, &Hook_Script_FireWeaponGrenade, bAttach);
	else if (bAttach)
		Warning(eDLL_T::SERVER, "[PROJ-CREATE] FireWeaponGrenade method unresolved -- a full edict table still crashes it\n");

	if (v_Script_FireWeaponMissile)
		DetourSetup(&v_Script_FireWeaponMissile, &Hook_Script_FireWeaponMissile, bAttach);
	else if (bAttach)
		Warning(eDLL_T::SERVER, "[PROJ-CREATE] FireWeaponMissile method unresolved -- a full edict table still crashes it\n");
}
