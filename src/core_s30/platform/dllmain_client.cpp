//=============================================================================//
//
// Purpose: client_s30 entry points.
//
// loader.dll calls S30_EarlyInit from its DllMain (before any host code runs)
// and SDK_Init from the LauncherMain gate, the same gate the S21 client uses.
//
//=============================================================================//
#include <windows.h>
#include "listen_host.h"
#include "s30_image.h"
#include "s30_log.h"
#include "net_guard.h"
#include "stringtable_guard.h"
#include "hw_survey.h"
#include "fov_limit.h"
#include "offline.h"
#include "origin_offline.h"
#include "crash.h"
#include "console.h"
#include "engine_log.h"
#include "script_print.h"
#include "script_convar_guard.h"
#include "sdk_commands.h"
#include "overlay.h"
#include "overlay_guard.h"
#include "pso_diag.h"
#include "legacy_lighting.h"
#include "model_fade_set.h"
#include "concommand.h"
#include "net_diag.h"
#include "identity.h"
#include "bridge_signon.h"
#include "bridge_worldextent.h"
#include "script_natives.h"
#include "bridge_netchan.h"
#include "bridge_props.h"
#include "bridge_persistence.h"
#include "bridge_frametime.h"
#include "array_clamp.h"
#include "delta_header_guard.h"
#include "persistence_def_guard.h"
#include "merge_prop_guard.h"
#include "tokenize_bounds.h"
#include "bridge_netrate.h"
#include "convar_stubs.h"
#include "browser.h"
#include "hostctl.h"
#include "spire.h"
#include "bridge_usercmd.h"
#include "bridge_c2s.h"
#include "bridge_scriptremote.h"
#include "bridge_usermessage.h"
#include "bridge_activity.h"
#include "bridge_grapplediag.h"
#include "bridge_wallclimbdiag.h"
#include "bridge_hud.h"
#include "bridge_animtrace.h"
#include "bridge_prederr.h"
#include "bridge_predicon.h"
#include "bridge_fxbind.h"
#include "fx_preview.h"
#include "bridge_matmiss.h"
#include "bridge_noclip.h"
#include "bridge_guards.h"
#include "bridge_netvars.h"
#include "devmode.h"
#include "scripts_disk.h"
#include "mods.h"
#include "mod_sync.h"
#include "pak_preload.h"
#include "pak_unsigned.h"
#include "pak_bounds.h"
#include "convar_policy.h"
#include "pak_mods.h"
#include "pak_hd_drop.h"
#include "pak_module.h"
#include "natives.h"
#include "mod_manager.h"
#include "script_console.h"
#include "gameplay.h"
#include "loc_disk.h"
#include "datatable_disk.h"
#include "settings_disk.h"
#include "weapon_mod_names.h"
#include "weaponkv_disk.h"
#include "plugins.h"
#include "res_disk.h"
#include "media_disk.h"
#include "aisettings_mods.h"
#include "rig_extend.h"
#include "miles_banks.h"
#include "model_guard.h"
#include "map_lump_guard.h"
#include "keyvalues_depth.h"
#include "runtime_patches.h"
#include "pak_relink_guard.h"
#include "sceneview.h"
#include "recoil_practice.h"
#include "demo_overlay.h"
#include "demo_view.h"
#include "demo_record.h"
#include "bspcoll_debug.h"
#include "cubemap_capture.h"
#include "portal_class.h"
#include "portal_teleport.h"
#include "staticprop_probe.h"
#include "portal_surface.h"
#include "s30_pattern.h"


static bool s_bEarlyInitDone = false;
static bool s_bSdkInitDone = false;

//-----------------------------------------------------------------------------
// Once-a-second pump: identity, lighting, and engine command registration once
// the engine's cvar system is up.
//-----------------------------------------------------------------------------
static DWORD WINAPI BootWatch_Thread(LPVOID)
{
	for (;;)
	{
		Sleep(1000);
		S30Identity_Pump();
		S30ModSync_Pump();
		S30LegacyLighting_Pump();
		S30ModelFadeSet_Pump();
		// Engine registration waits for the engine's own statics (ICvar ready).
		static bool s_bEngineCommandsDone = false;
		if (!s_bEngineCommandsDone && S30ConCommand_IsReady())
		{
			s_bEngineCommandsDone = true;
			S30ConCommand_BeginLateTracking();
			S30ConCommand_RegisterSdkCommands();
			S30DevMode_RegisterConVars();
			S30NetRate_RegisterConVars();
			S30PredErr_RegisterConVars();
			S30Netchan_RegisterConVars();
			S30LegacyLighting_RegisterConVars();
			S30Spire_RegisterConVars();
			S30ConCommand_WrapConnect();
			S30Panels_OnEngineCommandsReady();
			S30StaticPropProbe_OnEngineCommandsReady();
			S30NativeFamilies_RegisterConVars();
			S30Gameplay_RegisterConVars();
			S30Mods_RegisterConVars();
			S30ConVarStubs_Register();
			S30ConVarDefaults_Apply();
			S30Hud_RegisterConVars();
			S30Usercmd_RegisterConVars();
			S30SceneView_RegisterConVars();
			S30DemoView_RegisterConVars();
			S30DemoRecord_RegisterConVars();
			S30BspCollDebug_RegisterConVars();
			S30PortalClass_RegisterConVars();
			S30PortalClass_Link();
			S30ConVarPolicy_ApplyToEngine();
			S30ConCommand_RestoreLateArchiveValues();
		}
	}
}

//-----------------------------------------------------------------------------
// Exports
//-----------------------------------------------------------------------------
// Boot cost: an installer taking 10 ms or more is logged with its time.
static LARGE_INTEGER s_bootFreq, s_bootStart;
static double S30Boot_MsSince(const LARGE_INTEGER& from)
{
	LARGE_INTEGER now;
	QueryPerformanceCounter(&now);
	return static_cast<double>(now.QuadPart - from.QuadPart) * 1000.0 / static_cast<double>(s_bootFreq.QuadPart);
}
#define S30_TIMED(call) \
	do { LARGE_INTEGER t0_; QueryPerformanceCounter(&t0_); call; const double ms_ = S30Boot_MsSince(t0_); \
		if (ms_ >= 10.0) S30Log("[BOOT-T] %s %.1f ms\n", #call, ms_); } while (0)

extern "C" __declspec(dllexport) bool S30_EarlyInit(void)
{
	if (s_bEarlyInitDone)
		return true;

	QueryPerformanceFrequency(&s_bootFreq);
	QueryPerformanceCounter(&s_bootStart);
	S30Log_Init();
	S30Console_Init();
	const S30Image_t* const pImage = S30Image_Get();
	S30Log("[S30] client_s30 early init, host base %p\n", reinterpret_cast<void*>(S30Image_Base()));
	if (!pImage)
	{
		// The loader only picks client_s30 for a known image; reaching this is a loader bug.
		S30Log("[S30] host image is not a supported S30 build -- refusing\n");
		return false;
	}
	S30Log("[S30] host build %s\n", pImage->pszBuild);
	S30Log("[S30] cmdline: %s\n", GetCommandLineA());
	S30_TIMED(S30OverlayGuard_Install());
	S30_TIMED(S30WorldExtent_Install());
	S30_TIMED(S30Crash_Install());
	S30_TIMED(S30RuntimePatches_Install());
	S30_TIMED(S30DevMode_Install());
	S30_TIMED(S30ModManager_ApplyAtBoot());
	S30_TIMED(S30ScriptConsole_Install());
	S30_TIMED(S30AgentLink_Install());
	S30_TIMED(S30Mods_Init());
	S30_TIMED(S30ScriptsDisk_Install());
	S30_TIMED(S30PakUnsigned_Install());
	S30_TIMED(S30PakBounds_Install());
	S30_TIMED(S30PersistenceGuard_Install());
	S30_TIMED(S30PakModule_Install());
	S30_TIMED(S30PakMods_Install());
	S30_TIMED(S30PakHdDrop_Install());
	S30_TIMED(S30PakPreload_Install());
	S30_TIMED(S30PakRelinkGuard_Install());
	S30_TIMED(S30ResDisk_Install());
	S30_TIMED(S30MediaDisk_Install());
	S30_TIMED(S30AISettingsMods_Install());
	S30_TIMED(S30SettingsDisk_Install());
	S30_TIMED(S30DatatableDisk_Install());
	// After the datatable loader: its name hash scan reads the prologue this detours.
	S30_TIMED(S30LocDisk_Install());
	S30_TIMED(S30RigExtend_Install());
	S30_TIMED(S30WeaponKvDisk_Install());
	S30_TIMED(S30WeaponModNames_Install());
	S30_TIMED(S30MilesBanks_Install());

	if (!S30NetGuard_Install())
		return false;
	if (!S30Offline_Install())
		return false;
	S30_TIMED(S30Offline_DisableSteamPlatform());
	S30_TIMED(S30Offline_DisableSteamRelay());
	S30_TIMED(S30Offline_QuietRulesRead());
	// A failed patch is not a network risk (the spawn watchdog still refuses the
	// EA app); the client then exits on its own, which the log explains.
	S30_TIMED(S30OriginOffline_Apply());
	S30_TIMED(S30EngineLog_Install());
	S30_TIMED(S30ScriptPrint_Install());
	S30_TIMED(S30ScriptConVarGuard_Install());
	S30_TIMED(S30StringTableGuard_Install());
	S30_TIMED(S30HwSurvey_Install());
	S30_TIMED(S30FovLimit_Install());
	S30_TIMED(S30Commands_RegisterBuiltins());
	S30_TIMED(S30AnimTrace_RegisterCommands());
	S30_TIMED(S30PredErr_RegisterCommands());
	S30_TIMED(S30Browser_RegisterCommands());
	S30_TIMED(S30Panels_RegisterCommands());
	S30_TIMED(S30ConCommand_Init());
	S30_TIMED(S30NetDiag_Install());
	S30_TIMED(S30Signon_Install());
	S30_TIMED(S30DeltaHeaderGuard_Install());
	S30_TIMED(S30Netchan_Install());
	S30_TIMED(S30Props_Install());
	S30_TIMED(S30Persistence_Install());
	S30_TIMED(S30Usercmd_Install());
	S30_TIMED(S30FrameTime_Install());
	S30_TIMED(S30ArrayClamp_Install());
	S30_TIMED(S30MergePropGuard_Install());
	S30_TIMED(S30TokenizeBounds_Install());
	S30_TIMED(S30NetRate_Install());
	S30_TIMED(S30ScriptRemote_Install());
	S30_TIMED(S30Natives_Install());
	S30_TIMED(S30UserMessage_Install());
	S30_TIMED(S30Activity_Install());
	S30_TIMED(S30GrappleDiag_Install());
	S30_TIMED(S30WallClimbDiag_Install());
	S30_TIMED(S30Hud_Install());
	S30_TIMED(S30PredErr_Install());
	S30_TIMED(S30PredIcon_Install());
	S30_TIMED(S30FxBind_Install());
	S30_TIMED(S30FxPreview_Install());
	S30_TIMED(S30MatMiss_Install());
	S30_TIMED(S30Noclip_Install());
	S30_TIMED(S30Guards_Install());
	S30_TIMED(S30NetVars_Install());
	S30_TIMED(S30Gameplay_Install());
	S30_TIMED(S30PortalTeleport_Install());
	S30_TIMED(S30StaticPropProbe_Install());
	S30_TIMED(S30ModelGuard_Install());
	S30_TIMED(S30MapLumpGuard_Install());
	S30_TIMED(S30KeyValuesDepth_Install());
	S30_TIMED(S30SceneView_Install());
	S30_TIMED(S30PortalSurface_Install());
	S30_TIMED(S30Identity_Init());
	S30Identity_RegisterCommands();
	S30_TIMED(S30HostCtl_Init());
	S30_TIMED(S30Console_StartInput());
	S30_TIMED(S30Recoil_RegisterNatives());
	S30_TIMED(S30PortalClass_RegisterNatives());
	S30_TIMED(S30Recoil_Install());
	S30_TIMED(S30Demo_RegisterNatives());
	S30_TIMED(S30Demo_Install());
	S30_TIMED(S30DemoOverlay_Install());
	S30_TIMED(S30DemoView_Install());
	S30_TIMED(S30BspCollDebug_Install());
	S30_TIMED(S30Cubemap_Install());

	S30Log("[BOOT-T] early init %.0f ms, %ld pattern scans\n", S30Boot_MsSince(s_bootStart), g_nS30PatternScans);
	s_bEarlyInitDone = true;
	S30LocalLobby_BootEarly();
	return true;
}

extern "C" __declspec(dllexport) void SDK_Init(void)
{
	if (s_bSdkInitDone)
		return;
	s_bSdkInitDone = true;

	if (!s_bEarlyInitDone)
	{
		// The early stage is what keeps the client off the network; without it, stop.
		S30Log("[S30] SDK_Init without early init -- terminating\n");
		TerminateProcess(GetCurrentProcess(), 0xE0E0);
		return;
	}

	S30Log("[S30] SDK_Init at LauncherMain gate\n");
	// Both chain the D3D12CreateDevice import, which the engine calls after LauncherMain.
	S30PsoDiag_EnableDebugLayerIfAsked();
	S30_TIMED(S30PsoDiag_Install());
	S30_TIMED(S30LegacyLighting_Init());
	S30_TIMED(S30ModelFadeSet_Init());
	S30_TIMED(S30Overlay_Install());
	S30_TIMED(S30Plugins_Install());
	S30_TIMED(S30Gameplay_Start());
	CloseHandle(CreateThread(NULL, 0, BootWatch_Thread, NULL, 0, NULL));
	S30Log("[BOOT-T] SDK_Init done at %.0f ms, entering LauncherMain\n", S30Boot_MsSince(s_bootStart));
}

BOOL APIENTRY DllMain(HMODULE hModule, DWORD nReason, LPVOID)
{
	if (nReason == DLL_PROCESS_ATTACH)
		DisableThreadLibraryCalls(hModule);
	else if (nReason == DLL_PROCESS_DETACH)
	{
		S30Log("[S30] detach, net_blocked=%ld\n", S30NetGuard_BlockedCount());
		S30Log_Shutdown();
	}
	return TRUE;
}
