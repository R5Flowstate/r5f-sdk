//=============================================================================//
//
// Purpose: script net data setup skips an owner whose net data entity was not
// created.
//
// Spawns that own a script net data entity (death boxes, players) create it
// and hand it straight to the setup that copies the category's defaults into
// it. With the edict table full the create returns null and the setup reads
// through it. The owner now spawns without its net data.
//
//=============================================================================//
#include "core/stdafx.h"
#include "tier0/dbg.h"
#include "public/tier0/memaddr.h"
#include "scriptnetdata_spawn.h"

typedef int64_t (__fastcall* NetDataSetup_t)(void* pNetData, void* pOwner, int nCategory);
static NetDataSetup_t v_NetDataSetup = nullptr;

static int64_t __fastcall Hook_NetDataSetup(void* const pNetData, void* const pOwner, const int nCategory)
{
	if (!pNetData)
	{
		static int s_nLogged = 0;
		if (s_nLogged++ < 8)
			Warning(eDLL_T::SERVER, "[NETDATA] category %d owner %p spawned without its net data entity (edicts full?)\n",
				nCategory, pOwner);
		return 0;
	}
	return v_NetDataSetup(pNetData, pOwner, nCategory);
}

void VScriptNetDataSpawn::GetAdr(void) const
{
	LogFunAdr("ScriptNetData_Setup", v_NetDataSetup);
}

void VScriptNetDataSpawn::GetFun(void) const
{
	// Clears the net data's changed bit in the edict flags first (lock and), then copies per-category defaults.
	Module_FindPattern(g_GameDll,
		"48 89 5C 24 20 56 57 41 57 48 83 EC 20 48 8B 05 ?? ?? ?? ?? 48 8B F1 48 89 6C 24 40 48 8B DA")
		.GetPtr(v_NetDataSetup);
}

void VScriptNetDataSpawn::Detour(const bool bAttach) const
{
	if (!v_NetDataSetup)
	{
		if (bAttach)
			Warning(eDLL_T::SERVER, "[NETDATA] setup not found -- a failed net data create still faults\n");
		return;
	}
	DetourSetup(&v_NetDataSetup, &Hook_NetDataSetup, bAttach);
}
