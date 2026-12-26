//=============================================================================//
//
// Purpose: "Visual clutter" setting for the S21 client.
//
// cl_visual_clutter 0 = Full (every hook passes through).
// cl_visual_clutter 1 = Minimal (ship default): weapon muzzle flashes only.
//   - H1: all weapon muzzle flashes (1P + 3P, self + enemies) dropped at the
//     merged PlayWeaponParticleEffect funnel, matched by effect name.
//   - H2: engine anim-event weapon FX (event classes 18/20/115) dropped.
//
// Shield hits, impacts, tracers and kill/death FX are untouched.
//
//=============================================================================//
#include "core/stdafx.h"
#include "tier1/cvar.h"
#include "game/client/visual_clutter.h"

//-----------------------------------------------------------------------------
// ConVars
//-----------------------------------------------------------------------------
static ConVar cl_visual_clutter("cl_visual_clutter", "1", FCVAR_RELEASE | FCVAR_ARCHIVE,
	"Visual clutter: 0=Full, 1=Minimal (no weapon muzzle flashes).");

static ConVar cl_visual_clutter_ship("cl_visual_clutter_ship", "0", FCVAR_ARCHIVE,
	"Internal: 1 after applying the Minimal Visual Clutter default.");

// Per-bucket kill-switches. Default 1 (bucket active under minimal); set 0
// to force that bucket to passthrough for bisection.
static ConVar cl_visual_clutter_h1("cl_visual_clutter_h1", "1", FCVAR_RELEASE,
	"Minimal mode drops script/anim muzzle flashes at the weapon funnel.");
static ConVar cl_visual_clutter_h2("cl_visual_clutter_h2", "1", FCVAR_RELEASE,
	"Minimal mode drops engine anim-event weapon FX (classes 18/20/115).");

static bool VisualClutter_Minimal(void)
{
	return cl_visual_clutter.GetInt() != 0;
}

//-----------------------------------------------------------------------------
// Muzzle name match. Case-insensitive substring over a bounded
// prefix of the string; anything malformed fails open to full FX.
//-----------------------------------------------------------------------------
static bool VisClutter_CharEqCI(const char a, const char b)
{
	char ca = a, cb = b;
	if (ca >= 'A' && ca <= 'Z')
		ca = static_cast<char>(ca + ('a' - 'A'));
	if (cb >= 'A' && cb <= 'Z')
		cb = static_cast<char>(cb + ('a' - 'A'));
	return ca == cb;
}

static bool VisClutter_HasSubCI(const char* s, const char* needle)
{
	if (!s || !*s || !needle || !*needle)
		return false;
	for (int i = 0; i < 256 && s[i]; ++i)
	{
		int j = 0;
		while (needle[j] && i + j < 256 && s[i + j] && VisClutter_CharEqCI(s[i + j], needle[j]))
			++j;
		if (!needle[j])
			return true;
	}
	return false;
}

static bool VisClutter_IsMuzzleName(const char* const name)
{
	return VisClutter_HasSubCI(name, "muzzleflash")
		|| VisClutter_HasSubCI(name, "muzzle_flash")
		|| VisClutter_HasSubCI(name, "mflash");
}

//-----------------------------------------------------------------------------
// Hooks
//-----------------------------------------------------------------------------
static char __fastcall Hook_PlayWeaponFx(int64_t weapon, const char* viewName, const char* worldName,
	char a4, char a5, int a6, char a7, char a8, int a9)
{
	if (VisualClutter_Minimal() && cl_visual_clutter_h1.GetBool()
		&& (VisClutter_IsMuzzleName(viewName) || VisClutter_IsMuzzleName(worldName)))
		return 0;
	return v_VisClutter_PlayWeaponFx(weapon, viewName, worldName, a4, a5, a6, a7, a8, a9);
}

static char __fastcall Hook_AnimWeaponFx(int64_t a1, int a2, int a3, int a4, int a5, void* a6, int64_t a7, int64_t a8)
{
	if (VisualClutter_Minimal() && cl_visual_clutter_h2.GetBool() && (a4 == 18 || a4 == 20 || a4 == 115))
		return 1; // handled: 0 re-dispatches into script
	return v_VisClutter_AnimWeaponFx(a1, a2, a3, a4, a5, a6, a7, a8);
}

///////////////////////////////////////////////////////////////////////////////
void VVisualClutter::GetFun(void) const
{
	// Merged PlayWeaponParticleEffect funnel: script PlayWeaponEffect*
	// variants, viewmodel/worldmodel setup and the OnIdx resolve bottom out
	// here with plain effect names.
	Module_FindPattern(g_GameDll, "44 88 4C 24 ? 55 53")
		.GetPtr(v_VisClutter_PlayWeaponFx);

	// Anim-event weapon-FX dispatcher (weapon-FX branch at classes 18/20/115).
	Module_FindPattern(g_GameDll, "48 89 5C 24 ? 48 89 7C 24 ? 55 41 54 41 55 41 56 41 57 48 8D 6C 24")
		.GetPtr(v_VisClutter_AnimWeaponFx);

	if (!v_VisClutter_PlayWeaponFx)
		Warning(eDLL_T::CLIENT, "[VISCLUTTER] PlayWeaponFx pattern unresolved -- muzzle suppression off\n");
	if (!v_VisClutter_AnimWeaponFx)
		Warning(eDLL_T::CLIENT, "[VISCLUTTER] AnimWeaponFx pattern unresolved -- anim muzzle suppression off\n");
}

///////////////////////////////////////////////////////////////////////////////
void VVisualClutter::Detour(const bool bAttach) const
{
	if (v_VisClutter_PlayWeaponFx)
		DetourSetup(&v_VisClutter_PlayWeaponFx, &Hook_PlayWeaponFx, bAttach);
	else if (bAttach)
		Warning(eDLL_T::CLIENT, "[VISCLUTTER] disabled: PlayWeaponFx unresolved\n");

	if (v_VisClutter_AnimWeaponFx)
		DetourSetup(&v_VisClutter_AnimWeaponFx, &Hook_AnimWeaponFx, bAttach);
	else if (bAttach)
		Warning(eDLL_T::CLIENT, "[VISCLUTTER] disabled: AnimWeaponFx unresolved\n");

}
