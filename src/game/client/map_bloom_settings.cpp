//=============================================================================//
//
// Purpose: per-map wide bloom and bloom cutoff settings for the CLIENT VM.
//
// The S21 renderer reads both terms from a ConVar: the bloom downsample takes
// its cutoff from mat_bloom_cutoff, the post composite scales wide bloom by
// mat_bloom_wide_amount. Each read is a single 'mov rax, [rip+m_pParent]' then
// '[rax+60h]'. The load is repointed at an SDK slot that holds the real parent
// while no map value is set, and a shadow float while one is. Map values reset
// on every level init, alongside the engine's own map settings.
//
//=============================================================================//
#include "core/stdafx.h"

#include "tier0/dbg.h"
#include "tier0/memory_patch.h"
#include "tier1/cvar.h"
#include "tier1/convar.h"
#include "vscript/vscript.h"
#include "vscript/languages/squirrel_re/include/sqvm.h"
#include "vscript/vsquirrel_s21.h"
#include "vscript/languages/squirrel_re/vsquirrel.h"
#include "game/shared/vscript_gamedll_defs.h"
#include "map_bloom_settings.h"
#include <cmath>

// ConVar::m_Value.m_fValue, as read through m_pParent at both sites.
static constexpr ptrdiff_t MBS_CVAR_OFF_FLOAT = 0x60;

// 'mov rax, [rip+disp32]': disp at +3, instruction length 7.
static constexpr ptrdiff_t MBS_LOAD_DISP = 3;
static constexpr ptrdiff_t MBS_LOAD_LEN  = 7;

static constexpr ptrdiff_t MBS_CUTOFF_LOAD_OFF = 25;
static constexpr ptrdiff_t MBS_WIDE_LOAD_OFF   = 5;

struct MapBloomSlots_s
{
	void* m_pCutoffParent;
	void* m_pWideParent;
	float m_flCutoff;
	float m_flWide;
};

struct MapBloomSite_s
{
	uint8_t* m_pLoad;
	int32_t  m_nDispOrig;
	void**   m_ppParent;   // engine global holding the ConVar's m_pParent
	bool     m_bPatched;
};

static void* (*v_MapSettings_LevelInit)(void* thisptr) = nullptr;

static MapBloomSite_s s_cutoffSite = {};
static MapBloomSite_s s_wideSite = {};
static MapBloomSlots_s* s_pSlots = nullptr;
static bool s_bInstallTried = false;

static float s_flCutoffOverride = -1.0f;
static float s_flWideScale = 1.0f;

static ConVar* s_pWideVar = nullptr;

//-----------------------------------------------------------------------------
static void* MapBloom_ShadowParent(float* const pValue)
{
	return reinterpret_cast<uint8_t*>(pValue) - MBS_CVAR_OFF_FLOAT;
}

static void MapBloom_PublishCutoff(void)
{
	if (!s_pSlots)
		return;

	void* pParent = *s_cutoffSite.m_ppParent;
	if (s_flCutoffOverride >= 0.0f)
	{
		s_pSlots->m_flCutoff = s_flCutoffOverride;
		pParent = MapBloom_ShadowParent(&s_pSlots->m_flCutoff);
	}
	InterlockedExchangePointer(&s_pSlots->m_pCutoffParent, pParent);
}

static void MapBloom_PublishWide(void)
{
	if (!s_pSlots)
		return;

	void* pParent = *s_wideSite.m_ppParent;
	if (s_flWideScale != 1.0f && s_pWideVar)
	{
		s_pSlots->m_flWide = s_pWideVar->GetFloat() * s_flWideScale;
		pParent = MapBloom_ShadowParent(&s_pSlots->m_flWide);
	}
	InterlockedExchangePointer(&s_pSlots->m_pWideParent, pParent);
}

static void MapBloomWideAmountChanged_f(IConVar* var, const char* pOldValue, float flOldValue, ChangeUserData_t pUserData)
{
	NOTE_UNUSED(var);
	NOTE_UNUSED(pOldValue);
	NOTE_UNUSED(flOldValue);
	NOTE_UNUSED(pUserData);
	MapBloom_PublishWide();
}

//-----------------------------------------------------------------------------
// Purpose: repoint a load at its slot; the slot already holds the real parent.
//-----------------------------------------------------------------------------
static bool MapBloom_PatchSite(MapBloomSite_s& site, void** const pSlot)
{
	const int32_t disp = static_cast<int32_t>(
		reinterpret_cast<uint8_t*>(pSlot) - (site.m_pLoad + MBS_LOAD_LEN));
	if (!Mem_PatchCode(site.m_pLoad + MBS_LOAD_DISP, &disp, sizeof(disp)))
		return false;
	site.m_bPatched = true;
	return true;
}

static void MapBloom_UnpatchSite(MapBloomSite_s& site)
{
	if (!site.m_bPatched)
		return;
	Mem_PatchCode(site.m_pLoad + MBS_LOAD_DISP, &site.m_nDispOrig, sizeof(site.m_nDispOrig));
	site.m_bPatched = false;
}

//-----------------------------------------------------------------------------
// Purpose: install on first use; the ConVar parents are only valid once the
// engine's static init has run, which a running CLIENT VM guarantees.
//-----------------------------------------------------------------------------
static bool MapBloom_EnsureInstalled(void)
{
	if (s_pSlots || s_bInstallTried)
		return s_pSlots != nullptr;
	s_bInstallTried = true;

	if (!s_cutoffSite.m_pLoad || !s_wideSite.m_pLoad)
	{
		Warning(eDLL_T::CLIENT, "[MAP-BLOOM] read sites unresolved (cutoff=%p wide=%p) -- map bloom settings have no effect\n",
			s_cutoffSite.m_pLoad, s_wideSite.m_pLoad);
		return false;
	}
	if (!*s_cutoffSite.m_ppParent || !*s_wideSite.m_ppParent)
	{
		Warning(eDLL_T::CLIENT, "[MAP-BLOOM] bloom ConVars not initialised -- map bloom settings have no effect\n");
		return false;
	}

	MapBloomSlots_s* const pSlots = reinterpret_cast<MapBloomSlots_s*>(
		Mem_AllocNearModule(g_GameDll, sizeof(MapBloomSlots_s)));
	if (!pSlots)
	{
		Warning(eDLL_T::CLIENT, "[MAP-BLOOM] slot alloc failed -- map bloom settings have no effect\n");
		return false;
	}
	pSlots->m_pCutoffParent = *s_cutoffSite.m_ppParent;
	pSlots->m_pWideParent = *s_wideSite.m_ppParent;
	pSlots->m_flCutoff = 0.0f;
	pSlots->m_flWide = 0.0f;

	if (!MapBloom_PatchSite(s_cutoffSite, &pSlots->m_pCutoffParent) ||
		!MapBloom_PatchSite(s_wideSite, &pSlots->m_pWideParent))
	{
		MapBloom_UnpatchSite(s_cutoffSite);
		MapBloom_UnpatchSite(s_wideSite);
		VirtualFree(pSlots, 0, MEM_RELEASE);
		Warning(eDLL_T::CLIENT, "[MAP-BLOOM] read site patch failed -- map bloom settings have no effect\n");
		return false;
	}
	s_pSlots = pSlots;

	s_pWideVar = g_pCVar ? g_pCVar->FindVar("mat_bloom_wide_amount") : nullptr;
	if (s_pWideVar)
		s_pWideVar->InstallChangeCallback(MapBloomWideAmountChanged_f, nullptr, false);
	else
		Warning(eDLL_T::CLIENT, "[MAP-BLOOM] mat_bloom_wide_amount not found -- wide bloom scale has no effect\n");

	Msg(eDLL_T::CLIENT, "[MAP-BLOOM] installed (cutoff load %p, wide load %p)\n",
		s_cutoffSite.m_pLoad, s_wideSite.m_pLoad);
	return true;
}

static void MapBloom_Reset(void)
{
	s_flCutoffOverride = -1.0f;
	s_flWideScale = 1.0f;
	MapBloom_PublishCutoff();
	MapBloom_PublishWide();
}

//-----------------------------------------------------------------------------
// Purpose: engine map-settings reset (fog, CSM, bloom amount) at level init
//-----------------------------------------------------------------------------
static void* Hook_MapSettings_LevelInit(void* thisptr)
{
	void* const pRet = v_MapSettings_LevelInit(thisptr);
	MapBloom_Reset();
	return pRet;
}

static bool MapBloom_ReadFloatArg(HSQUIRRELVM v, const char* const pszName, float& flOut)
{
	SQFloat fl = 0.0f;
	sq_getfloat(v, 2, &fl);
	if (!std::isfinite(fl))
	{
		Warning(eDLL_T::CLIENT, "[MAP-BLOOM] %s: non-finite value ignored\n", pszName);
		return false;
	}
	flOut = fl;
	return true;
}

//-----------------------------------------------------------------------------
// Purpose: SetMapSetting_WideBloomAmount( float ) -- scales the wide portion of
// bloom for this map (1 = stock).
//-----------------------------------------------------------------------------
static SQRESULT ClientScript_SetMapSetting_WideBloomAmount(HSQUIRRELVM v)
{
	float fl = 1.0f;
	if (MapBloom_ReadFloatArg(v, "SetMapSetting_WideBloomAmount", fl))
	{
		s_flWideScale = fl;
		if (MapBloom_EnsureInstalled())
			MapBloom_PublishWide();
		DevMsg(eDLL_T::CLIENT, "[MAP-BLOOM] wide bloom amount %.3f\n", fl);
	}
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

//-----------------------------------------------------------------------------
// Purpose: SetMapSetting_BloomCutoffOverride( float ) -- replaces the bloom
// cutoff for this map; a negative value restores the default.
//-----------------------------------------------------------------------------
static SQRESULT ClientScript_SetMapSetting_BloomCutoffOverride(HSQUIRRELVM v)
{
	float fl = -1.0f;
	if (MapBloom_ReadFloatArg(v, "SetMapSetting_BloomCutoffOverride", fl))
	{
		s_flCutoffOverride = fl;
		if (MapBloom_EnsureInstalled())
			MapBloom_PublishCutoff();
		DevMsg(eDLL_T::CLIENT, "[MAP-BLOOM] bloom cutoff override %.3f\n", fl);
	}
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

void MapBloomSettings_RegisterClientFunctions(CSquirrelVM* s)
{
	if (!s)
		return;

	if (Script_RegisterFuncTC_S21(s, "SetMapSetting_WideBloomAmount",
			reinterpret_cast<void*>(ClientScript_SetMapSetting_WideBloomAmount), "void", "float amount") == SQ_ERROR)
		Warning(eDLL_T::CLIENT, "[S21-REG] SetMapSetting_WideBloomAmount registration FAILED\n");

	if (Script_RegisterFuncTC_S21(s, "SetMapSetting_BloomCutoffOverride",
			reinterpret_cast<void*>(ClientScript_SetMapSetting_BloomCutoffOverride), "void", "float cutoff") == SQ_ERROR)
		Warning(eDLL_T::CLIENT, "[S21-REG] SetMapSetting_BloomCutoffOverride registration FAILED\n");
}

//-----------------------------------------------------------------------------
void VMapBloomSettings::GetAdr(void) const
{
	LogFunAdr("MapSettings_LevelInit", v_MapSettings_LevelInit);
	LogFunAdr("MapBloom_CutoffLoad", s_cutoffSite.m_pLoad);
	LogFunAdr("MapBloom_WideLoad", s_wideSite.m_pLoad);
}

static void MapBloom_ResolveSite(MapBloomSite_s& site, const CMemory& match, const ptrdiff_t nLoadOff)
{
	if (!match)
		return;
	const CMemory load = match.Offset(nLoadOff);
	site.m_pLoad = load.RCast<uint8_t*>();
	memcpy(&site.m_nDispOrig, site.m_pLoad + MBS_LOAD_DISP, sizeof(site.m_nDispOrig));
	site.m_ppParent = load.ResolveRelativeAddress(MBS_LOAD_DISP, MBS_LOAD_LEN).RCast<void**>();
}

void VMapBloomSettings::GetFun(void) const
{
	// Map settings reset: fog on, CSM texel scales and bloom amount to 1.
	Module_FindPattern(g_GameDll,
		"48 8B 05 ?? ?? ?? ?? C6 80 89 09 00 00 01 C7 80 8C 09 00 00 00 00 80 3F "
		"48 C7 80 90 09 00 00 00 00 80 3F C7 80 98 09 00 00 00 00 80 3F C3")
		.GetPtr(v_MapSettings_LevelInit);

	// Bloom downsample cutoff: ring ramp, else mat_bloom_cutoff.
	MapBloom_ResolveSite(s_cutoffSite, Module_FindPattern(g_GameDll,
		"84 C0 74 05 0F 57 C0 EB 1C E8 ?? ?? ?? ?? 84 C0 74 07 E8 ?? ?? ?? ?? EB 0C "
		"48 8B 05 ?? ?? ?? ?? F3 0F 10 40 60"), MBS_CUTOFF_LOAD_OFF);

	// Post composite wide bloom weight: bloom amount * mat_bloom_wide_amount.
	MapBloom_ResolveSite(s_wideSite, Module_FindPattern(g_GameDll,
		"F3 0F 59 50 60 48 8B 05 ?? ?? ?? ?? F3 0F 59 CC F3 0F 59 C3 F3 0F 11 8D ?? ?? ?? ?? "
		"F3 0F 10 4D ?? F3 0F 11 85 ?? ?? ?? ?? 0F 28 C1 F3 0F 59 40 60"), MBS_WIDE_LOAD_OFF);

	if (!v_MapSettings_LevelInit || !s_cutoffSite.m_pLoad || !s_wideSite.m_pLoad)
		Warning(eDLL_T::CLIENT, "[MAP-BLOOM] pattern unresolved (reset=%p cutoff=%p wide=%p) -- map bloom settings have no effect\n",
			reinterpret_cast<void*>(v_MapSettings_LevelInit), s_cutoffSite.m_pLoad, s_wideSite.m_pLoad);
}

void VMapBloomSettings::Detour(const bool bAttach) const
{
	if (!bAttach)
	{
		MapBloom_UnpatchSite(s_cutoffSite);
		MapBloom_UnpatchSite(s_wideSite);
	}

	if (v_MapSettings_LevelInit)
		DetourSetup(&v_MapSettings_LevelInit, &Hook_MapSettings_LevelInit, bAttach);
}
