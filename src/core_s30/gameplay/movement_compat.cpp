//=============================================================================//
//
// Purpose: Flowstate movement script names on S30. See movement_compat_s30.h.
//
// The mantle boost getters read the local player's state; the sweet-spot and
// view-angle getters call S30's own player methods. Sparrow's mantle profile,
// double-jump power and wall launch are settings fields on S30, so the
// SetLocal* calls have nothing to drive.
//
//=============================================================================//
#include <windows.h>
#include <cstdint>
#include <cstdlib>
#include "movement_compat.h"
#include "classvar.h"
#include "concommand.h"
#include "script_natives.h"
#include "s30_log.h"
#include "s30_pattern.h"

static const ptrdiff_t PL_MANTLEBOOSTSTATE = 0x2C6C;
static const ptrdiff_t PL_TRAVERSALPROGRESS = 0x2C0C;

static const char* const s_pszPatternSweetSpot =
	"48 89 7C 24 20 41 56 48 81 EC E0 00 00 00 8B 15 ?? ?? ?? ?? 48 8B F9 48 8B 81 80 26 00 00 F3 0F 10 05";
static const char* const s_pszPatternViewOffset =
	"48 8B C4 48 81 EC B8 00 00 00 8B 15 ?? ?? ?? ?? 0F 29 70 E8 0F 28 35 ?? ?? ?? ?? 0F 29 78 D8 0F 28 3D";

typedef float (*PlayerFloat_t)(uintptr_t pPlayer);
static PlayerFloat_t v_SweetSpotFrac = nullptr;
static PlayerFloat_t v_ViewAngleOffset = nullptr;

static int64_t MantleBoost_GetState(HSQUIRRELVM_S30 v)
{
	const uintptr_t pPlayer = S30ClassVar_LocalPlayer();
	return S30Sq_ReturnInt(v, pPlayer ? *reinterpret_cast<const int*>(pPlayer + PL_MANTLEBOOSTSTATE) : 0);
}

static int64_t MantleBoost_GetUiSetting(HSQUIRRELVM_S30 v)
{
	const char* const pszValue = S30ConCommand_GetString("mantle_boost_ui_setting");
	return S30Sq_ReturnInt(v, pszValue ? atoi(pszValue) : 3);
}

static int64_t MantleBoost_GetTraversalProgress(HSQUIRRELVM_S30 v)
{
	const uintptr_t pPlayer = S30ClassVar_LocalPlayer();
	return S30Sq_ReturnFloat(v, pPlayer ? *reinterpret_cast<const float*>(pPlayer + PL_TRAVERSALPROGRESS) : 0.0f);
}

static int64_t MantleBoost_GetSweetSpotFrac(HSQUIRRELVM_S30 v)
{
	const uintptr_t pPlayer = S30ClassVar_LocalPlayer();
	return S30Sq_ReturnFloat(v, pPlayer && v_SweetSpotFrac ? v_SweetSpotFrac(pPlayer) : 0.0f);
}

static int64_t MantleBoost_GetViewAngleRuiOffset(HSQUIRRELVM_S30 v)
{
	const uintptr_t pPlayer = S30ClassVar_LocalPlayer();
	return S30Sq_ReturnFloat(v, pPlayer && v_ViewAngleOffset ? v_ViewAngleOffset(pPlayer) : 0.0f);
}

static int64_t MantleBoost_GetCrosshairRuiOffset(HSQUIRRELVM_S30 v)
{
	static volatile long s_nLogged = 0;
	S30Natives_Stub(&s_nLogged, "MantleBoost_GetCrosshairRuiOffset", "S30 has no crosshair correction for the ring");
	return S30Sq_ReturnFloat(v, 0.0f);
}

static int64_t SetLocalMantleBoostProfile(HSQUIRRELVM_S30 v)
{
	static volatile long s_nLogged = 0;
	if (!InterlockedExchange(&s_nLogged, 1))
		S30Log("[MOVE-COMPAT] SetLocalMantleBoostProfile: the S30 setfile carries the mantle profile\n");
	return S30Sq_ReturnVoid(v);
}

static int64_t SetLocalDoubleJumpPowerEnabled(HSQUIRRELVM_S30 v)
{
	static volatile long s_nLogged = 0;
	if (!InterlockedExchange(&s_nLogged, 1))
		S30Log("[MOVE-COMPAT] SetLocalDoubleJumpPowerEnabled: driven by the doubleJumpPower* settings on S30\n");
	return S30Sq_ReturnVoid(v);
}

static int64_t SetLocalWallLaunchEnabled(HSQUIRRELVM_S30 v)
{
	static volatile long s_nLogged = 0;
	if (!InterlockedExchange(&s_nLogged, 1))
		S30Log("[MOVE-COMPAT] SetLocalWallLaunchEnabled: driven by wallBounceEnabled on S30\n");
	return S30Sq_ReturnVoid(v);
}

static int64_t HasLocalUsedWallLaunch(HSQUIRRELVM_S30 v)
{
	static volatile long s_nLogged = 0;
	S30Natives_Stub(&s_nLogged, "HasLocalUsedWallLaunch", "S30 keeps no client-visible used flag for the wall bounce");
	return S30Sq_ReturnBool(v, false);
}

void S30MovementCompat_Register(void)
{
	int nSweet = 0, nView = 0;
	v_SweetSpotFrac = reinterpret_cast<PlayerFloat_t>(S30Pattern_FindUnique(s_pszPatternSweetSpot, &nSweet));
	v_ViewAngleOffset = reinterpret_cast<PlayerFloat_t>(S30Pattern_FindUnique(s_pszPatternViewOffset, &nView));
	if (!v_SweetSpotFrac || !v_ViewAngleOffset)
		S30Log("[MOVE-COMPAT] mantle boost RUI getters unresolved (sweet spot %d, view offset %d matches) -- they return 0\n", nSweet, nView);

	S30Natives_Add(S30_VM_CLIENT, "MantleBoost_GetState", "int", "", MantleBoost_GetState);
	S30Natives_Add(S30_VM_CLIENT, "MantleBoost_GetUiSetting", "int", "", MantleBoost_GetUiSetting);
	S30Natives_Add(S30_VM_CLIENT, "MantleBoost_GetTraversalAnimFrac", "float", "", MantleBoost_GetTraversalProgress);
	S30Natives_Add(S30_VM_CLIENT, "MantleBoost_GetTraversalProgress", "float", "", MantleBoost_GetTraversalProgress);
	S30Natives_Add(S30_VM_CLIENT, "MantleBoost_GetSweetSpotFrac", "float", "", MantleBoost_GetSweetSpotFrac);
	S30Natives_Add(S30_VM_CLIENT, "MantleBoost_GetViewAngleRuiOffset", "float", "", MantleBoost_GetViewAngleRuiOffset);
	S30Natives_Add(S30_VM_CLIENT, "MantleBoost_GetCrosshairRuiOffset", "float", "", MantleBoost_GetCrosshairRuiOffset);
	S30Natives_Add(S30_VM_CLIENT, "SetLocalMantleBoostProfile", "void", "float heightScale, float sprintScale", SetLocalMantleBoostProfile);
	S30Natives_Add(S30_VM_CLIENT, "SetLocalDoubleJumpPowerEnabled", "void", "bool enabled", SetLocalDoubleJumpPowerEnabled);
	S30Natives_Add(S30_VM_CLIENT, "SetLocalWallLaunchEnabled", "void", "bool enabled", SetLocalWallLaunchEnabled);
	S30Natives_Add(S30_VM_CLIENT, "HasLocalUsedWallLaunch", "bool", "", HasLocalUsedWallLaunch);
}
