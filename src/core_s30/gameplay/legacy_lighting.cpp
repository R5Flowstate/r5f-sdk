//=============================================================================//
//
// Purpose: run maps baked with the S21 lighting model on the S21 lighting path.
//
//=============================================================================//
#include <windows.h>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include "legacy_lighting.h"
#include "concommand.h"
#include "console.h"
#include "s30_pattern.h"
#include "s30_log.h"

// Engine lightmap state, filled by the lightmap header loader at map load.
static constexpr ptrdiff_t LMSTATE_OFF_PAGECOUNT = 0xEC; // int, lightmap pages of the loaded map
static constexpr ptrdiff_t LMSTATE_OFF_LEGACY = 0xF2;    // byte, 1 when page 0 is type 1 or 4..8

static constexpr int FCVAR_DEVELOPMENTONLY_S30 = 1 << 1;
static constexpr int S21_TONEMAP_CURVE = 4;
// r_s29_lighting_mode 0 makes the engine apply tonemap curve 6 once it notices the change.
static constexpr int LEGACY_MODE_TONEMAP_CURVE = 6;
static constexpr int TONEMAP_WAIT_PUMPS = 30;

enum class LightingEra_t
{
	UNKNOWN,
	S30,
	LEGACY,
};

static uint8_t** s_ppLightmapState = nullptr; // set only while a map loads
static const uint8_t* s_pLightmapState = nullptr; // the state itself, kept until the next map load
static LightingEra_t s_eApplied = LightingEra_t::UNKNOWN;
static int s_nTonemapWait = 0;

static bool LegacyLighting_Enabled(void)
{
	const char* const pszValue = S30ConCommand_GetString("sdk_legacy_lighting");
	return !pszValue || atoi(pszValue) != 0;
}

static int LegacyLighting_GetInt(const char* pszName)
{
	const char* const pszValue = S30ConCommand_GetString(pszName);
	return pszValue ? atoi(pszValue) : -1;
}

static void LegacyLighting_Send(const char* pszCommand)
{
	if (!S30Console_SendToEngine(pszCommand))
		S30Log("[LOOK] Cbuf_AddText unresolved -- '%s' not sent\n", pszCommand);
}

bool S30LegacyLighting_Init(void)
{
	// Mod_LoadLightmapHeaders: lump 0x53 read, then 'mov r14, [rip+lightmapState]'.
	uint8_t* const p = S30Pattern_FindUnique(
		"BA 53 00 00 00 48 8D 4C 24 20 E8 ?? ?? ?? ?? 8B 44 24 24 4C 8B 35 ?? ?? ?? ?? 99 83 E2 07");
	if (!p)
	{
		S30Log("[LOOK] lightmap header loader signature unresolved -- legacy lighting switch disabled\n");
		return false;
	}
	uint8_t* const pMov = p + 19;
	int32_t nDisp = 0;
	memcpy(&nDisp, pMov + 3, sizeof(nDisp));
	s_ppLightmapState = reinterpret_cast<uint8_t**>(pMov + 7 + nDisp);

	// CMapLoadHelper::Init: lea rax, [state]; mov [lightmapState], rax.
	uint8_t* const pSet = S30Pattern_FindUnique("48 8D 05 ?? ?? ?? ?? 48 89 05 ?? ?? ?? ?? EB ?? 48 8B");
	int32_t nState = 0;
	int32_t nSlot = 0;
	if (pSet)
	{
		memcpy(&nState, pSet + 3, sizeof(nState));
		memcpy(&nSlot, pSet + 10, sizeof(nSlot));
	}
	if (!pSet || reinterpret_cast<uint8_t**>(pSet + 14 + nSlot) != s_ppLightmapState)
	{
		S30Log("[LOOK] lightmap state object unresolved -- legacy lighting switch disabled\n");
		return false;
	}
	s_pLightmapState = pSet + 7 + nState;
	S30Log("[LOOK] lightmap state at %p\n", static_cast<const void*>(s_pLightmapState));
	return true;
}

void S30LegacyLighting_RegisterConVars(void)
{
	const bool bOk = S30ConCommand_RegisterConVar("sdk_legacy_lighting", "1",
		"Maps baked with S21-era lightmaps run r_s29_lighting_mode 0 and S21 tonemap curve 4; "
		"S30-baked maps get the stock settings back. 0 = never touch the lighting mode.");
	if (!bOk)
		S30Log("[LOOK] sdk_legacy_lighting not registered\n");
}

// Particle shaders ported with an S21 map read the first draw record only; the engine's bindless path
// merges draws of different emitters and materials into one.
static void LegacyLighting_SetParticleMerging(bool bEnable)
{
	S30ConCommand_ClearFlags("particle_enable_bindless", FCVAR_DEVELOPMENTONLY_S30);
	LegacyLighting_Send(bEnable ? "particle_enable_bindless 1" : "particle_enable_bindless 0");
}

static void LegacyLighting_Apply(LightingEra_t eEra)
{
	LegacyLighting_SetParticleMerging(eEra != LightingEra_t::LEGACY);
	if (eEra == LightingEra_t::LEGACY)
	{
		LegacyLighting_Send("r_s29_lighting_mode 0");
		s_nTonemapWait = TONEMAP_WAIT_PUMPS;
	}
	else
	{
		LegacyLighting_Send("r_s29_lighting_mode 1");
		s_nTonemapWait = 0;
	}
	s_eApplied = eEra;
	S30Log("[LOOK] map lighting era %s: r_s29_lighting_mode %d, particle_enable_bindless %d\n",
		eEra == LightingEra_t::LEGACY ? "S21 (legacy lightmaps)" : "S30", eEra == LightingEra_t::LEGACY ? 0 : 1,
		eEra == LightingEra_t::LEGACY ? 0 : 1);
}

static void LegacyLighting_PumpTonemap(void)
{
	if (s_nTonemapWait <= 0)
		return;
	const int nCurve = LegacyLighting_GetInt("mat_debug_tonemapping");
	if (nCurve != LEGACY_MODE_TONEMAP_CURVE && --s_nTonemapWait > 0)
		return;
	s_nTonemapWait = 0;
	if (nCurve != LEGACY_MODE_TONEMAP_CURVE)
		S30Log("[LOOK] engine did not apply the legacy lighting mode (tonemap %d); setting curve %d anyway\n",
			nCurve, S21_TONEMAP_CURVE);
	S30ConCommand_ClearFlags("mat_debug_tonemapping", FCVAR_DEVELOPMENTONLY_S30);
	LegacyLighting_Send("mat_debug_tonemapping 4");
	S30Log("[LOOK] tonemap curve %d -> %d (S21)\n", nCurve, S21_TONEMAP_CURVE);
}

// Logs the engine's lightmap state when it changes, so a map that keeps the wrong lighting shows why.
static void LegacyLighting_LogState(void)
{
	const int nPages = *reinterpret_cast<const int*>(s_pLightmapState + LMSTATE_OFF_PAGECOUNT);
	const int nLegacy = s_pLightmapState[LMSTATE_OFF_LEGACY];
	const bool bEnabled = LegacyLighting_Enabled();
	static int s_nPages = -2, s_nLegacy = -2;
	static bool s_bEnabled = true;
	if (nPages == s_nPages && nLegacy == s_nLegacy && bEnabled == s_bEnabled)
		return;
	s_nPages = nPages;
	s_nLegacy = nLegacy;
	s_bEnabled = bEnabled;
	S30Log("[LOOK] lightmap pages %d, legacy flag %d, sdk_legacy_lighting %d, applied era %d\n",
		nPages, nLegacy, bEnabled ? 1 : 0, static_cast<int>(s_eApplied));
}

void S30LegacyLighting_Pump(void)
{
	if (!s_pLightmapState || !S30ConCommand_IsReady())
		return;
	LegacyLighting_LogState();
	LegacyLighting_PumpTonemap();
	if (!LegacyLighting_Enabled())
		return;

	if (*reinterpret_cast<const int*>(s_pLightmapState + LMSTATE_OFF_PAGECOUNT) <= 0)
		return;
	const bool bLegacy = s_pLightmapState[LMSTATE_OFF_LEGACY] != 0;
	// The loader clears the flag before it reads the map's lightmap types.
	if (!bLegacy && *s_ppLightmapState)
		return;

	const LightingEra_t eEra = bLegacy ? LightingEra_t::LEGACY : LightingEra_t::S30;
	if (eEra == s_eApplied)
		return;
	// A first S30 map needs nothing: the engine already runs its own defaults.
	if (s_eApplied == LightingEra_t::UNKNOWN && eEra == LightingEra_t::S30)
	{
		s_eApplied = eEra;
		return;
	}
	LegacyLighting_Apply(eEra);
}
