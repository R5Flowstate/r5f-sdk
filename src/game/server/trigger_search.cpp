//=============================================================================//
//
// Purpose: SearchForNewTouchingEntity tests only its own trigger.
//
// The script native enumerates the trigger's box and, for every entity found,
// re-runs that entity's touch test against every trigger it overlaps: entities
// x triggers per call, which a crowd inside smoke canisters or fire-ring
// segments turns into hundreds of ms per tick. The engine's trigger-moved query
// does what the native is named for: one box enumeration, then one
// entity-trigger touch per hit.
//
//=============================================================================//
#include "core/stdafx.h"
#include "tier1/cvar.h"
#include "engine/server/netmode.h"
#include "trigger_search.h"

static ConVar sv_trigger_search_pairwise("sv_trigger_search_pairwise", "-1", FCVAR_RELEASE,
	"SearchForNewTouchingEntity tests the entities in the trigger's box against that trigger only. "
	"-1 = auto (on in the 120 Hz netmode, else off); 0 = stock: each entity found is re-tested against every trigger it overlaps; 1 = on.");

static constexpr ptrdiff_t ENT_OFF_EDICT       = 0x58;  // uint16 edict index, 0xFFFF when none
static constexpr ptrdiff_t ENT_OFF_SOLIDFLAGS  = 0x350;
static constexpr uint32_t  FSOLID_TRIGGER      = 0x8;
static constexpr int       ENGINE_SLOT_TRIGGER_MOVED = 0x3A8 / 8;

static void (*v_TriggerSearchNewTouching)(void* pTrigger) = nullptr;
static void** s_ppEngineServer = nullptr;

static void Hook_TriggerSearchNewTouching(void* pTrigger)
{
	if (!NetMode_LeverOn(sv_trigger_search_pairwise.GetInt()) || !pTrigger || !s_ppEngineServer || !*s_ppEngineServer)
	{
		v_TriggerSearchNewTouching(pTrigger);
		return;
	}

	const uint8_t* const pEnt = static_cast<const uint8_t*>(pTrigger);
	const uint16_t nEdict = *reinterpret_cast<const uint16_t*>(pEnt + ENT_OFF_EDICT);
	const uint32_t nSolidFlags = *reinterpret_cast<const uint32_t*>(pEnt + ENT_OFF_SOLIDFLAGS);
	if (nEdict == 0xFFFF || !(nSolidFlags & FSOLID_TRIGGER))
	{
		v_TriggerSearchNewTouching(pTrigger);
		return;
	}

	void* const pEngine = *s_ppEngineServer;
	using TriggerMoved_t = void(__fastcall*)(void* pEngine, int nEdict);
	const TriggerMoved_t pfnTriggerMoved = (*reinterpret_cast<TriggerMoved_t**>(pEngine))[ENGINE_SLOT_TRIGGER_MOVED];
	pfnTriggerMoved(pEngine, nEdict);
}

void VTriggerSearch::GetAdr(void) const
{
	LogFunAdr("Trigger_SearchNewTouching", v_TriggerSearchNewTouching);
	LogVarAdr("g_pEngineServerTriggers", s_ppEngineServer);
}

void VTriggerSearch::GetFun(void) const
{
	// Body of the script native: bounds of the collision property at +0x328, then the box query.
	Module_FindPattern(g_GameDll, "48 89 5C 24 10 57 48 81 EC E0 00 00 00 48 8B D9 48 8D 54 24 30 48 81 C1 28 03 00 00 E8 ?? ?? ?? ?? F3 0F 10 4C 24 34 48 8D 05")
		.GetPtr(v_TriggerSearchNewTouching);
}

void VTriggerSearch::GetVar(void) const
{
	// The entity touch update's trigger branch: mov rcx, [engine]; movzx edx, r14w; call [rax+3A8h].
	const CMemory site = Module_FindPattern(g_GameDll, "48 8B 0D ?? ?? ?? ?? 41 0F B7 D6 48 8B 01 FF 90 A8 03 00 00");
	if (site)
		s_ppEngineServer = site.ResolveRelativeAddress(0x3, 0x7).RCast<void**>();
}

void VTriggerSearch::Detour(const bool bAttach) const
{
	if (!v_TriggerSearchNewTouching || !s_ppEngineServer)
	{
		if (bAttach)
			Warning(eDLL_T::SERVER, "[TRIGGER-SEARCH] anchors not found -- SearchForNewTouchingEntity stays stock\n");
		return;
	}
	DetourSetup(&v_TriggerSearchNewTouching, &Hook_TriggerSearchNewTouching, bAttach);
}
