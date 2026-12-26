//=============================================================================//
//
// Purpose: convars the scripts read that the S30 client does not define. A script
// reading an unknown convar raises an error that disconnects the client.
//
//=============================================================================//
#include <windows.h>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <type_traits>
#include "tier0/basetypes.h"
#include "convar_stubs.h"
#include "concommand.h"
#include "console.h"
#include "s30_log.h"

namespace
{
struct ConVarStub_t
{
	const char* pszName;
	const char* pszDefault;
	const char* pszHelp;
	int nFlags;
};

constexpr int kFlags = S30_FCVAR_RELEASE | S30_FCVAR_CLIENTDLL;
constexpr int kFlagsArchive = kFlags | S30_FCVAR_ARCHIVE;

const ConVarStub_t s_stubs[] = {
	{ "CrossProgression_Ready", "0", "", kFlags },
	{ "NewAoCDownloadComplete", "0", "New AoC download complete.", kFlags },
	{ "cl_visual_clutter_ship", "0", "", kFlags },
	{ "client_boostcount", "0", "Client boost count.", kFlags },
	{ "crossPlay_enabled", "0", "Cross-play enabled.", kFlags },
	{ "customMatch_BannedLegends", "0", "", kFlags },
	{ "fps_max_unlimited", "0", "", kFlags },
	{ "hover_vehicle_boost_cooldown", "0", "", kFlags },
	{ "hover_vehicle_boost_speed_min", "0", "", kFlags },
	{ "hover_vehicle_speed", "0", "", kFlags },
	{ "hud_setting_chat", "0", "Chat display: 0=Full, 1=opt-out server msgs, 2=disconnect.", kFlagsArchive },
	{ "lab_menu_last_tab", "0", "Inventory menu reopens on the Lab tab (set by the UI when the Lab was the tab last shown).", kFlagsArchive },
	{ "loadouts_ignore_persistence", "0", "", kFlags },
	{ "miles_spatial_menuoption", "0", "", kFlags },
	{ "motion_use_per_scope_sensitivity_scalars", "0", "Use per-scope motion sensitivity scalars.", kFlagsArchive },
	{ "mtx_dev_pack_grant_grx_ref", "0", "", kFlags },
	{ "mtx_escrow_trusted_level", "0", "Escrow trusted level threshold.", kFlags },
	{ "mtx_hardenDirtyOffers", "0", "Harden dirty offer validation.", kFlags },
	{ "mtx_store_sections_enabled", "0", "Enable store sections.", kFlags },
	{ "mtx_useClientContainers", "0", "", kFlags },
	{ "perf_metrics", "0", "", kFlags },
	{ "perf_metrics_drawing_enabled", "0", "", kFlags },
	{ "persistence_development_mode", "0", "", kFlags },
	{ "player_setting_enable_heartbeat_sounds", "1", "Enable heartbeat sounds when low health.", kFlagsArchive },
	{ "r5f_display_version", SDK_DISPLAY_VERSION, "Player-facing product version shown in HUD.", kFlags },
	{ "ranked_assert_on_invalid_client_data", "0", "", kFlags },
	{ "ranked_rumble_enabled", "0", "", kFlags },
	{ "ranked_rumble_skip_orientation", "0", "", kFlags },
	{ "ranked_rumble_skip_training", "0", "", kFlags },
	{ "rtk_enableApexPacksScreen", "0", "", kFlags },
	{ "seasonquest_force_pages_read_count", "-1", "Force pages read count (-1 = default).", kFlags },
	{ "speex_audio_value", "0", "", kFlags },
	{ "speex_quiet_threshold", "0", "", kFlags },
	{ "steam_useProperHardware", "0", "", kFlags },
	{ "thirdperson_override", "0", "", kFlags },
	{ "ui_automation_challenges_enabled", "0", "", kFlags },
	{ "ui_automation_delay_s", "0", "", kFlags },
	{ "ui_automation_enabled", "0", "Enable UI automation.", kFlags },
	{ "ui_automation_gamemodeslot", "0", "", kFlags },
	{ "ui_automation_match_count", "0", "", kFlags },
	{ "ui_automation_match_count_quit", "0", "", kFlags },
	{ "ui_automation_matchmaking_timeout_enabled", "0", "", kFlags },
	{ "ui_automation_matchmaking_timeout_s", "0", "", kFlags },
	{ "ui_automation_packs_enabled", "0", "", kFlags },
	{ "ui_automation_playlist", "", "UI automation playlist.", kFlags },
	{ "ui_automation_queue_for_playlists_enabled", "0", "", kFlags },
	{ "ui_automation_requeue", "0", "", kFlags },
	{ "ui_automation_store_enabled", "0", "", kFlags },
	{ "ui_automation_wait_for_postmatch", "0", "", kFlags },
};
}

void S30ConVarStubs_Register(void)
{
	for (const ConVarStub_t& stub : s_stubs)
		S30ConCommand_RegisterConVarEx(stub.pszName, stub.pszDefault, stub.pszHelp, stub.nFlags, false, 0.f, false, 0.f);
}

namespace
{
struct ConVarDefault_t
{
	const char* pszName;
	const char* pszDefault;
};

const ConVarDefault_t s_defaults[] = {
	// Nonzero caps the frame rate in the lobby and character select (60 shipped); 0 follows fps_max.
	{ "lobby_max_fps", "0" },
};
}

// The static-prop fade test scales its range by (1 + f)^2; past f = 4 (~20x the 0.1
// default) the visible set overruns the prop batch builder's 2048-entry and vertex caps,
// and the tail it drops changes every frame, which reads as map-wide flicker.
static constexpr float kFadeRangeFractionMax = 4.0f;

static void ConVarBounds_FadeRangeFraction(void)
{
	if (!S30ConCommand_SetBounds("model_fadeRangeFraction", 0.0f, kFadeRangeFractionMax))
	{
		S30Log("[CVAR] model_fadeRangeFraction not registered -- fade range unbounded\n");
		return;
	}
	const float* const pValue = S30ConCommand_GetFloatSlot("model_fadeRangeFraction");
	if (pValue && (*pValue > kFadeRangeFractionMax || *pValue < 0.0f))
	{
		S30Log("[CVAR] model_fadeRangeFraction %.1f clamped to [0, %.0f] -- higher values overrun the prop batch caps and the map flickers\n",
			*pValue, kFadeRangeFractionMax);
		char szLine[64];
		snprintf(szLine, sizeof(szLine), "model_fadeRangeFraction %.1f", *pValue < 0.0f ? 0.0f : kFadeRangeFractionMax);
		S30Console_SendToEngine(szLine);
	}
}

void S30ConVarDefaults_Apply(void)
{
	ConVarBounds_FadeRangeFraction();
	for (const ConVarDefault_t& def : s_defaults)
	{
		if (!S30ConCommand_SetDefault(def.pszName, def.pszDefault))
		{
			S30Log("[CVAR] %s not registered -- shipped default kept\n", def.pszName);
			continue;
		}
		char szLine[128];
		snprintf(szLine, sizeof(szLine), "%s %s", def.pszName, def.pszDefault);
		S30Console_SendToEngine(szLine);
	}
}
