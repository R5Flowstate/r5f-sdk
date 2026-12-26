//=============================================================================//
//
// Purpose: player aim assist strength sliders and local-play aim assist tuning.
// See aimassist_tune_s30.h.
//
// The magnet scale the look compose applies is F(player) * ((1 - m) * k + m),
// finished by one `mulss xmm8, xmm1` with rbx = the player. That instruction is
// routed through a cave that also multiplies by the hip or ADS strength.
//
// Every aim assist playlist var is read through one playlist var reader; in a
// local session with aimassist_local_override on, it answers the whitelisted
// names from the aimassist_local_* convars instead. The PLV filter values are
// cached by the engine's refresh, which is re-run whenever the answers change.
//
//=============================================================================//
#include <windows.h>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include "thirdparty/detours/include/detours.h"
#include "aimassist_tune.h"
#include "bridge_handshake.h"
#include "bridge_hud.h"
#include "concommand.h"
#include "main_pump.h"
#include "s30_image.h"
#include "s30_log.h"
#include "s30_pattern.h"
#include "script_natives.h"

// Playlist var reader as the magnet scale calls it: g1, g2, g3, g4 ? g4->+0x20 : 0, name.
static const char* const s_pszPatternPlaylistVar =
	"48 8B 0D ?? ?? ?? ?? 76 27 48 85 C9 74 ?? 4C 8B 0D ?? ?? ?? ?? 4D 85 C9 74 0D 4D 8B 49 20 "
	"48 8D 05 ?? ?? ?? ?? EB 25 48 8D 05 ?? ?? ?? ?? EB 1C 48 85 C9 74 ?? 4C 8B 0D ?? ?? ?? ?? "
	"4D 85 C9 74 04 4D 8B 49 20 48 8D 05 ?? ?? ?? ?? 4C 8B 05 ?? ?? ?? ?? 48 8B 15 ?? ?? ?? ?? "
	"48 89 44 24 20 E8";
static const ptrdiff_t kVarG1 = 0x03;   // mov rcx, [rip]
static const ptrdiff_t kVarG4 = 0x11;   // mov r9, [rip]
static const ptrdiff_t kVarG3 = 0x4F;   // mov r8, [rip]
static const ptrdiff_t kVarG2 = 0x56;   // mov rdx, [rip]
static const ptrdiff_t kVarCall = 0x60; // call rel32

// GetRawMagnetScale, pitch cutoff, then the blend into xmm8.
static const char* const s_pszPatternSite =
	"48 8B CB E8 ?? ?? ?? ?? 48 8B CB 0F 28 F0 E8 ?? ?? ?? ?? 69 0D ?? ?? ?? ?? FD 43 03 00 "
	"0F 28 CF F3 0F 5C CE 44 0F 28 C0 81 C1 C3 9E 26 00 F3 0F 59 8D ?? ?? ?? ?? 89 0D ?? ?? ?? ?? "
	"F3 0F 58 CE F3 44 0F 59 C1";
static const ptrdiff_t kSiteOffset = 0x40;
static const uint8_t s_siteBytes[] = { 0xF3, 0x44, 0x0F, 0x59, 0xC1 }; // mulss xmm8, xmm1
static const int32_t kPlayerAds = 0x1CE1; // byte the magnet scale reads as "zoomed"

// PLV filter refresh: reads the aimassist_filter_plv_* playlist vars into the engine's
// cached globals; the engine runs it on playlist load and on the aimassist_filter_* convars.
static const char* const s_pszPatternPlvRefresh =
	"48 83 EC 28 48 8B 05 ?? ?? ?? ?? 48 8D 0D ?? ?? ?? ?? 83 78 5C 00 0F 95 C2 E8 ?? ?? ?? ?? 88 05";

typedef const char* (*PlaylistVarRaw_t)(void* p1, void* p2, void* p3, void* p4, const char* pszName);
typedef void (*PlvRefresh_t)(void* p1, void* p2);

static void** s_ppVarG1 = nullptr;
static void** s_ppVarG2 = nullptr;
static void** s_ppVarG3 = nullptr;
static uint8_t** s_ppVarG4 = nullptr;
static PlaylistVarRaw_t v_PlaylistVarRaw = nullptr;
static PlvRefresh_t v_PlvRefresh = nullptr;

static volatile float* s_pflScaleHip = nullptr;
static volatile float* s_pflScaleAds = nullptr;
static float* s_pflUserHip = nullptr;
static float* s_pflUserAds = nullptr;
static ULONGLONG s_nNextTune = 0;
static ULONGLONG s_nNextLocal = 0;
static int s_nLoggedState = -1;

//-----------------------------------------------------------------------------
// Local-play overrides
//-----------------------------------------------------------------------------
struct AimVar_t
{
	const char* pszVar;    // playlist var the engine reads
	const char* pszConVar; // SDK convar holding the local-play value
	const char* pszDefault;
	bool bBool;
	const char* pszHelp;
};

// Defaults: the default playlist's value where it sets one, else the engine's fallback.
static const AimVar_t s_aimVars[] =
{
	{ "aimassist_magnet_pc", "aimassist_local_magnet_pc", "0.30", false, "Aim assist slowdown (magnet) strength on targets." },
	{ "aimassist_magnet_sniper_scopes_pc", "aimassist_local_magnet_sniper_scopes_pc", "0.30", false, "Magnet strength while zoomed with sniper scopes." },
	{ "aimassist_magnet_vantage_small_scope_pc", "aimassist_local_magnet_vantage_small_scope_pc", "0.40", false, "Magnet strength for Vantage's small scope." },
	{ "aimassist_magnet_vantage_large_scope_pc", "aimassist_local_magnet_vantage_large_scope_pc", "0.40", false, "Magnet strength for Vantage's large scope." },
	{ "aimassist_enabled_sniper_scopes", "aimassist_local_enabled_sniper_scopes", "0", true, "Aim assist works with sniper scopes." },
	{ "aimassist_sp_rules", "aimassist_local_sp_rules", "0", true, "Single-player aim assist rules (stronger, high-speed assists)." },
	{ "aimassist_plv_target_radius_velocityScale_enabled", "aimassist_local_plv_target_radius_velocityScale_enabled", "1", true, "Target radius grows with target speed." },
	// The engine asks for this name with a leading space, so no playlist can set it.
	{ " aimassist_plv_target_radius_velocityScale_to_lerpEnabled", "aimassist_local_plv_target_radius_velocityScale_to_lerpEnabled", "0", true, "Target radius velocity scale blends in smoothly." },
	{ "aimassist_filter_plv_enabled", "aimassist_local_filter_plv_enabled", "1", true, "PLV input filters on." },
	{ "aimassist_filter_plv_aim_enabled", "aimassist_local_filter_plv_aim_enabled", "1", true, "Filter the look input." },
	{ "aimassist_filter_plv_aim_coefficient", "aimassist_local_filter_plv_aim_coefficient", "0.05", false, "Look input filter time constant." },
	{ "aimassist_filter_plv_movement_enabled", "aimassist_local_filter_plv_movement_enabled", "0", true, "Filter the movement input." },
	{ "aimassist_filter_plv_movement_coefficient", "aimassist_local_filter_plv_movement_coefficient", "0.1", false, "Movement input filter time constant." },
	{ "aimassist_filter_plv_final_enabled", "aimassist_local_filter_plv_final_enabled", "0", true, "Filter the final aim assist output." },
	{ "aimassist_filter_plv_final_coefficient", "aimassist_local_filter_plv_final_coefficient", "0.02", false, "Final output filter time constant." },
	{ "aimassist_filter_plv_threshold_aim_enabled", "aimassist_local_filter_plv_threshold_aim_enabled", "1", true, "Filter the look input the magnet gate reads." },
	{ "aimassist_filter_plv_threshold_aim_coefficient", "aimassist_local_filter_plv_threshold_aim_coefficient", "0.05", false, "Magnet gate look filter time constant." },
	{ "aimassist_filter_plv_threshold_movement_enabled", "aimassist_local_filter_plv_threshold_movement_enabled", "0", true, "Filter the movement input the magnet gate reads." },
	{ "aimassist_filter_plv_threshold_movement_coefficient", "aimassist_local_filter_plv_threshold_movement_coefficient", "0.05", false, "Magnet gate movement filter time constant." },
	{ "aimassist_magnet_plv_inputThresholdLook", "aimassist_local_magnet_plv_inputThresholdLook", "0.03", false, "Look input above this switches the magnet on." },
	{ "aimassist_magnet_plv_inputThresholdMove", "aimassist_local_magnet_plv_inputThresholdMove", "0.10", false, "Movement input above this switches the magnet on." },
};
static const int kAimVarCount = static_cast<int>(sizeof(s_aimVars) / sizeof(s_aimVars[0]));

struct AimValues_t
{
	char sz[kAimVarCount][24];
};
static AimValues_t s_values[2];
static int s_nWriteBuf = 0;
static AimValues_t* volatile s_pActive = nullptr; // null: every name goes to the playlist
static float* s_pflLocal[kAimVarCount] = {};
static float* s_pflOverride = nullptr;
static bool s_bLocalLogged = false;

static bool Tune_IsLoopbackHost(const char* psz)
{
	return !strncmp(psz, "127.", 4) || !_strnicmp(psz, "localhost", 9) || !strncmp(psz, "[::1]", 5) || !strncmp(psz, "::1", 3);
}

// Connected through the bridge to a server on this machine: the local lobby, a local match
// or a dedi the player runs themselves.
bool S30LocalPlay_IsActive(void)
{
	if (!strcmp(S30Bridge_StateName(), "idle"))
		return false;
	char szHost[128];
	return S30Bridge_LastConnectHost(szHost, sizeof(szHost)) && Tune_IsLoopbackHost(szHost);
}

static const char* Hook_PlaylistVarRaw(void* p1, void* p2, void* p3, void* p4, const char* pszName)
{
	if (pszName)
	{
		const char* const pszOverride = S30PlaylistOverrides_Find(pszName);
		if (pszOverride)
			return pszOverride;
	}
	const AimValues_t* const pValues = s_pActive;
	if (pValues && pszName && (pszName[0] == 'a' || pszName[0] == ' '))
	{
		for (int i = 0; i < kAimVarCount; ++i)
		{
			if (!strcmp(pszName, s_aimVars[i].pszVar))
				return pValues->sz[i];
		}
	}
	return v_PlaylistVarRaw(p1, p2, p3, p4, pszName);
}

static void Local_RunPlvRefresh(void)
{
	if (!v_PlvRefresh)
		return;
	__try
	{
		v_PlvRefresh(nullptr, nullptr);
	}
	__except (EXCEPTION_EXECUTE_HANDLER)
	{
		S30Log("[AA-LOCAL] PLV refresh faulted\n");
	}
}

// Main thread. Publishes the local values (or none) and re-runs the PLV refresh on a change.
static void Local_Refresh(void)
{
	if (!s_pflOverride)
	{
		s_pflOverride = S30ConCommand_GetFloatSlot("aimassist_local_override");
		for (int i = 0; i < kAimVarCount; ++i)
			s_pflLocal[i] = S30ConCommand_GetFloatSlot(s_aimVars[i].pszConVar);
	}
	const bool bLocal = S30LocalPlay_IsActive();
	const bool bActive = bLocal && s_pflOverride && *s_pflOverride != 0.0f;

	if (!bActive)
	{
		if (s_pActive)
		{
			s_pActive = nullptr;
			Local_RunPlvRefresh();
			S30Log("[AA-LOCAL] local aim assist tuning off; playlist values apply\n");
		}
		return;
	}

	AimValues_t& next = s_values[s_nWriteBuf];
	for (int i = 0; i < kAimVarCount; ++i)
	{
		float f = s_pflLocal[i] ? *s_pflLocal[i] : static_cast<float>(atof(s_aimVars[i].pszDefault));
		if (!(f >= 0.0f))
			f = 0.0f;
		if (f > 1.0f)
			f = 1.0f;
		if (s_aimVars[i].bBool)
			snprintf(next.sz[i], sizeof(next.sz[i]), "%d", f >= 0.5f ? 1 : 0);
		else
			snprintf(next.sz[i], sizeof(next.sz[i]), "%.4f", f);
	}
	const AimValues_t* const pCur = s_pActive;
	if (pCur)
	{
		int i = 0;
		while (i < kAimVarCount && !strcmp(pCur->sz[i], next.sz[i]))
			++i;
		if (i == kAimVarCount)
			return;
	}
	s_pActive = &next;
	s_nWriteBuf ^= 1;
	Local_RunPlvRefresh();
	if (!s_bLocalLogged || !pCur)
	{
		s_bLocalLogged = true;
		S30Log("[AA-LOCAL] local aim assist tuning on (magnet %s, PLV filters %s)\n", next.sz[0], next.sz[8]);
	}
}

static int64_t Script_LocalPlay_IsActive(HSQUIRRELVM_S30 v)
{
	return S30Sq_ReturnBool(v, S30LocalPlay_IsActive());
}

//-----------------------------------------------------------------------------
// Strength sliders
//-----------------------------------------------------------------------------
static uint8_t* Tune_RipTarget(uint8_t* pDisp)
{
	int32_t nRel = 0;
	memcpy(&nRel, pDisp, sizeof(nRel));
	return pDisp + 4 + nRel;
}

// Unhooked read: the playlist's own value even while local overrides are published.
static const char* Tune_PlaylistVar(const char* pszName)
{
	const char* const pszOverride = S30PlaylistOverrides_Find(pszName);
	if (pszOverride)
		return pszOverride;
	if (!v_PlaylistVarRaw || !*s_ppVarG1)
		return nullptr;
	uint8_t* const pG4 = *s_ppVarG4;
	void* const pArg4 = pG4 ? *reinterpret_cast<void**>(pG4 + 0x20) : nullptr;
	__try
	{
		return v_PlaylistVarRaw(*s_ppVarG1, *s_ppVarG2, *s_ppVarG3, pArg4, pszName);
	}
	__except (EXCEPTION_EXECUTE_HANDLER)
	{
		return nullptr;
	}
}

static float Tune_PlaylistFloat(const char* pszName, float flMiss)
{
	const char* const pszValue = Tune_PlaylistVar(pszName);
	return pszValue && pszValue[0] ? static_cast<float>(atof(pszValue)) : flMiss;
}

static float Tune_Clamp(const float* pflUser, float flMin, float flMax)
{
	const float f = pflUser ? *pflUser : 1.0f;
	if (!(f >= flMin))
		return flMin;
	return f > flMax ? flMax : f;
}

static void Tune_Refresh(void)
{
	const ULONGLONG nNow = GetTickCount64();
	if (nNow >= s_nNextLocal)
	{
		s_nNextLocal = nNow + 250;
		Local_Refresh();
	}
	if (!s_pflScaleHip || nNow < s_nNextTune)
		return;
	s_nNextTune = nNow + 250;

	if (!s_pflUserHip)
		s_pflUserHip = S30ConCommand_GetFloatSlot("gamepad_custom_assist_strength");
	if (!s_pflUserAds)
		s_pflUserAds = S30ConCommand_GetFloatSlot("gamepad_custom_assist_strength_ads");

	// Local play: the player owns the match, so the full slider range applies.
	const bool bLocal = S30LocalPlay_IsActive();
	const bool bAllowed = bLocal || Tune_PlaylistFloat("aimassist_player_tune_allowed", 0.0f) != 0.0f;
	float flMin = bLocal ? 0.0f : Tune_PlaylistFloat("aimassist_player_tune_min", 0.5f);
	float flMax = bLocal ? 2.0f : Tune_PlaylistFloat("aimassist_player_tune_max", 1.0f);
	if (!(flMin >= 0.0f))
		flMin = 0.0f;
	if (!(flMax <= 2.0f))
		flMax = 2.0f;
	if (flMax < flMin)
		flMax = flMin;

	*s_pflScaleHip = bAllowed ? Tune_Clamp(s_pflUserHip, flMin, flMax) : 1.0f;
	*s_pflScaleAds = bAllowed ? Tune_Clamp(s_pflUserAds, flMin, flMax) : 1.0f;

	const int nState = (bAllowed ? 1 : 0) | (bLocal ? 2 : 0);
	if (s_nLoggedState != nState)
	{
		s_nLoggedState = nState;
		S30Log("[AA-TUNE] strength %s%s (min %.2f max %.2f) -> hip %.2f ads %.2f\n",
			bAllowed ? "allowed" : "off", bLocal ? " (local play)" : "", flMin, flMax, *s_pflScaleHip, *s_pflScaleAds);
	}
}

static uint8_t* Tune_EmitMulss(uint8_t* p, volatile float* pflSrc)
{
	// mulss xmm8, [rip+rel32]
	*p++ = 0xF3; *p++ = 0x44; *p++ = 0x0F; *p++ = 0x59; *p++ = 0x05;
	const int32_t nRel = int32_t(reinterpret_cast<const volatile uint8_t*>(pflSrc) - (p + 4));
	memcpy(p, &nRel, sizeof(nRel));
	return p + sizeof(nRel);
}

static bool Tune_PatchSite(uint8_t* const pSite)
{
	if (memcmp(pSite, s_siteBytes, sizeof(s_siteBytes)) != 0)
	{
		S30Log("[AA-TUNE] magnet site bytes unexpected at %p; not patched\n", pSite);
		return false;
	}
	uint8_t* const pAlloc = S30Image_AllocNear(0x2000, PAGE_READWRITE);
	if (!pAlloc)
		return false;

	volatile float* const pHip = reinterpret_cast<volatile float*>(pAlloc + 0x1000);
	volatile float* const pAds = pHip + 1;
	*pHip = 1.0f;
	*pAds = 1.0f;

	uint8_t* p = pAlloc;
	memcpy(p, s_siteBytes, sizeof(s_siteBytes));
	p += sizeof(s_siteBytes);
	// cmp byte ptr [rbx+kPlayerAds], 0
	*p++ = 0x80; *p++ = 0xBB;
	memcpy(p, &kPlayerAds, sizeof(kPlayerAds));
	p += sizeof(kPlayerAds);
	*p++ = 0x00;
	*p++ = 0x75; *p++ = 0x0B; // jne ads
	p = Tune_EmitMulss(p, pHip);
	*p++ = 0xEB; *p++ = 0x09; // jmp back
	p = Tune_EmitMulss(p, pAds);
	*p++ = 0xE9;
	const int32_t nBack = int32_t((pSite + sizeof(s_siteBytes)) - (p + 4));
	memcpy(p, &nBack, sizeof(nBack));

	DWORD dwOld = 0;
	if (!VirtualProtect(pAlloc, 0x1000, PAGE_EXECUTE_READ, &dwOld))
	{
		VirtualFree(pAlloc, 0, MEM_RELEASE);
		return false;
	}
	FlushInstructionCache(GetCurrentProcess(), pAlloc, 0x1000);

	uint8_t jmp[sizeof(s_siteBytes)] = { 0xE9 };
	const int32_t nTo = int32_t(pAlloc - (pSite + 5));
	memcpy(jmp + 1, &nTo, sizeof(nTo));
	if (!VirtualProtect(pSite, sizeof(jmp), PAGE_EXECUTE_READWRITE, &dwOld))
	{
		VirtualFree(pAlloc, 0, MEM_RELEASE);
		return false;
	}
	memcpy(pSite, jmp, sizeof(jmp));
	VirtualProtect(pSite, sizeof(jmp), dwOld, &dwOld);
	FlushInstructionCache(GetCurrentProcess(), pSite, sizeof(jmp));

	s_pflScaleHip = pHip;
	s_pflScaleAds = pAds;
	return true;
}

void S30AimAssistTune_RegisterConVars(void)
{
	const int nFlags = S30_FCVAR_RELEASE | S30_FCVAR_CLIENTDLL | S30_FCVAR_ARCHIVE;
	S30ConCommand_RegisterConVarEx("gamepad_custom_assist_strength", "1.0",
		"Hip-fire aim assist strength multiplier. Applied where the playlist sets aimassist_player_tune_allowed 1 (clamped to its min/max), and in local play.",
		nFlags, true, 0.0f, true, 2.0f);
	S30ConCommand_RegisterConVarEx("gamepad_custom_assist_strength_ads", "1.0",
		"ADS aim assist strength multiplier. Same rules as the hip value.",
		nFlags, true, 0.0f, true, 2.0f);
	S30ConCommand_RegisterConVarEx("aimassist_local_override", "0",
		"Local play only: the aimassist_local_* values replace the playlist's aim assist settings.",
		nFlags, true, 0.0f, true, 1.0f);
	for (const AimVar_t& var : s_aimVars)
		S30ConCommand_RegisterConVarEx(var.pszConVar, var.pszDefault, var.pszHelp, nFlags, true, 0.0f, true, 1.0f);
}

bool S30AimAssistTune_Install(void)
{
	S30Natives_Add(S30_VM_CLIENT | S30_VM_UI, "LocalPlay_IsActive", "bool", "", Script_LocalPlay_IsActive);

	int nVar = 0;
	uint8_t* const pVar = S30Pattern_FindUnique(s_pszPatternPlaylistVar, &nVar);
	int nSite = 0;
	uint8_t* const pSite = S30Pattern_FindUnique(s_pszPatternSite, &nSite);
	if (!pVar || !pSite)
	{
		S30Log("[AA-TUNE] unresolved (playlist var %d, magnet site %d matches); aim assist strength and local tuning do nothing\n", nVar, nSite);
		return false;
	}

	s_ppVarG1 = reinterpret_cast<void**>(Tune_RipTarget(pVar + kVarG1));
	s_ppVarG2 = reinterpret_cast<void**>(Tune_RipTarget(pVar + kVarG2));
	s_ppVarG3 = reinterpret_cast<void**>(Tune_RipTarget(pVar + kVarG3));
	s_ppVarG4 = reinterpret_cast<uint8_t**>(Tune_RipTarget(pVar + kVarG4));
	v_PlaylistVarRaw = reinterpret_cast<PlaylistVarRaw_t>(Tune_RipTarget(pVar + kVarCall));

	int nPlv = 0;
	v_PlvRefresh = reinterpret_cast<PlvRefresh_t>(S30Pattern_FindUnique(s_pszPatternPlvRefresh, &nPlv));
	if (!v_PlvRefresh)
		S30Log("[AA-LOCAL] PLV refresh unresolved (%d matches); local PLV values apply after the next playlist load\n", nPlv);

	DetourTransactionBegin();
	DetourUpdateThread(GetCurrentThread());
	DetourAttach(&reinterpret_cast<PVOID&>(v_PlaylistVarRaw), reinterpret_cast<PVOID>(&Hook_PlaylistVarRaw));
	const LONG nError = DetourTransactionCommit();
	if (nError != NO_ERROR)
		S30Log("[AA-LOCAL] playlist var reader hook failed (%ld); local aim assist tuning off\n", nError);

	if (!Tune_PatchSite(pSite + kSiteOffset))
		return false;

	S30MainPump_Register(Tune_Refresh);
	S30Log("[AA-TUNE] magnet scale routed through %p; playlist var reader %s\n",
		const_cast<const float*>(s_pflScaleHip), nError == NO_ERROR ? "hooked" : "unhooked");
	return true;
}
