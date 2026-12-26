//=============================================================================//
//
// Purpose: visual clutter setting. See visual_clutter_s30.h.
//
// The weapon effect funnel and the weapon anim-event handler are hooked. At
// minimal clutter the muzzle effects (anim events 18, 20 and 118) are dropped.
//
//=============================================================================//
#include <windows.h>
#include <cstdint>
#include <cmath>
#include "thirdparty/detours/include/detours.h"
#include "visual_clutter.h"
#include "concommand.h"
#include "s30_log.h"
#include "s30_pattern.h"

static const char* const s_pszPatternWeaponFx =
	"44 88 4C 24 20 55 53 57 41 54 41 55 48 8D 6C 24 F9 48 81 EC C0 00 00 00 49 8B D8 48 8B FA 4C 8B E9";
static const char* const s_pszPatternAnimEvent =
	"48 89 5C 24 10 48 89 7C 24 18 55 41 54 41 55 41 56 41 57 48 8D 6C 24 E9 48 81 EC E0 00 00 00 44 8B 7D 67 41 8B D9";

static const int kAnimEventMuzzle1 = 18;
static const int kAnimEventMuzzle2 = 20;
static const int kAnimEventMuzzle3 = 118;

typedef char (*WeaponFx_t)(int64_t pWeapon, const char* pszView, const char* pszWorld, char a4, char a5, int a6, char a7,
	char a8, int a9, int a10, int a11, int a12);
typedef char (*AnimEvent_t)(int64_t pWeapon, int a2, int a3, int nEvent, int a5, void* a6, int64_t a7, int64_t a8);

static WeaponFx_t v_WeaponFx = nullptr;
static AnimEvent_t v_AnimEvent = nullptr;
static const float* s_pflClutter = nullptr;

static bool Clutter_Minimal(void)
{
	// Unregistered (or unreadable) means the shipped default, minimal.
	return !s_pflClutter || *s_pflClutter != 0.0f;
}

// Case-insensitive substring over a bounded prefix; malformed names fail open.
static bool Clutter_HasSubCI(const char* s, const char* pszNeedle)
{
	if (!s || !*s)
		return false;
	for (int i = 0; i < 256 && s[i]; ++i)
	{
		int j = 0;
		while (pszNeedle[j] && i + j < 256 && s[i + j] && (s[i + j] | 0x20) == (pszNeedle[j] | 0x20))
			++j;
		if (!pszNeedle[j])
			return true;
	}
	return false;
}

static bool Clutter_IsMuzzle(const char* pszName)
{
	return Clutter_HasSubCI(pszName, "muzzleflash") || Clutter_HasSubCI(pszName, "muzzle_flash") || Clutter_HasSubCI(pszName, "mflash");
}

static char h_WeaponFx(int64_t pWeapon, const char* pszView, const char* pszWorld, char a4, char a5, int a6, char a7, char a8,
	int a9, int a10, int a11, int a12)
{
	if (Clutter_Minimal() && (Clutter_IsMuzzle(pszView) || Clutter_IsMuzzle(pszWorld)))
		return 0;
	return v_WeaponFx(pWeapon, pszView, pszWorld, a4, a5, a6, a7, a8, a9, a10, a11, a12);
}

static char h_AnimEvent(int64_t pWeapon, int a2, int a3, int nEvent, int a5, void* a6, int64_t a7, int64_t a8)
{
	if (Clutter_Minimal() && (nEvent == kAnimEventMuzzle1 || nEvent == kAnimEventMuzzle2 || nEvent == kAnimEventMuzzle3))
		return 1;
	return v_AnimEvent(pWeapon, a2, a3, nEvent, a5, a6, a7, a8);
}

void S30VisualClutter_RegisterConVars(void)
{
	if (!S30ConCommand_RegisterConVar("cl_visual_clutter", "1", "Visual clutter: 0=Full, 1=Minimal (no weapon muzzle flashes)."))
	{
		S30Log("[VISCLUTTER] cl_visual_clutter not registered -- minimal stays on\n");
		return;
	}
	const int nFlags = S30ConCommand_GetFlags("cl_visual_clutter");
	if (nFlags >= 0)
		S30ConCommand_SetFlags("cl_visual_clutter", nFlags | S30_FCVAR_ARCHIVE);
	s_pflClutter = S30ConCommand_GetFloatSlot("cl_visual_clutter");
}

bool S30VisualClutter_Install(void)
{
	int nFx = 0, nAnim = 0;
	v_WeaponFx = reinterpret_cast<WeaponFx_t>(S30Pattern_FindUnique(s_pszPatternWeaponFx, &nFx));
	v_AnimEvent = reinterpret_cast<AnimEvent_t>(S30Pattern_FindUnique(s_pszPatternAnimEvent, &nAnim));
	if (!v_WeaponFx || !v_AnimEvent)
	{
		S30Log("[VISCLUTTER] unresolved (weapon fx %d, anim event %d matches) -- setting has no effect\n", nFx, nAnim);
		v_WeaponFx = nullptr;
		v_AnimEvent = nullptr;
		return false;
	}
	DetourTransactionBegin();
	DetourUpdateThread(GetCurrentThread());
	DetourAttach(&reinterpret_cast<PVOID&>(v_WeaponFx), h_WeaponFx);
	DetourAttach(&reinterpret_cast<PVOID&>(v_AnimEvent), h_AnimEvent);
	const LONG nError = DetourTransactionCommit();
	S30Log("[VISCLUTTER] muzzle flash filter %s\n", nError == NO_ERROR ? "hooked" : "FAILED");
	return nError == NO_ERROR;
}
