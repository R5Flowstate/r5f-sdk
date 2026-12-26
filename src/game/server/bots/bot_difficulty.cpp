//=============================================================================//
//
// Purpose: The difficulty scalar autoplayers scale from, and every system that
// moves it: the named difficulty profiles, the behaviour-profile document, the
// scaling controller, the alive-count ramp and AFK takeover.
//
// The scalar is the only difficulty number; combat, aim and the profile writes
// read it from here. Profiles are data: a built-in table of the six named
// profiles, replaced by the document when one parses.
//
//=============================================================================//
#include "core/stdafx.h"
#include "tier0/dbg.h"
#include "tier1/cvar.h"
#include "tier1/keyvalues.h"
#include "mathlib/mathlib.h"
#include "common/protocol.h"
#include "common/global.h"
#include "public/edict.h"
#include "filesystem/filesystem.h"
#include "rtech/playlists/playlists.h"
#include "game/server/game_globals.h"
#include "game/server/player.h"
#include "game/server/util_server.h"
#include "game/shared/usercmd.h"
#include "engine/server/server.h"
#include "engine/client/client.h"
#include "bot_tunable.h"
#include "bot_manager.h"
#include "bot_combat.h"
#include "bot_difficulty.h"
#include "pluginsystem/modsystem.h"
#include <ctime>

static ConVar bot_difficulty("bot_difficulty", "0.2", FCVAR_RELEASE,
	"Difficulty every autoplayer scales from. The scaling and dynamic systems rewrite it at runtime.",
	true, 0.001f, true, 1.f);
static ConVar bot_difficulty_min("bot_difficulty_min", "0.001", FCVAR_RELEASE,
	"Low end of the difficulty the scaling controller may reach.", true, 0.001f, true, 1.f);
static ConVar bot_difficulty_max("bot_difficulty_max", "1.0", FCVAR_RELEASE,
	"High end of the difficulty the scaling controller may reach.", true, 0.001f, true, 1.f);
static ConVar bot_difficulty_offset("bot_difficulty_offset", "0.0", FCVAR_RELEASE,
	"Added to a scaling result after the min..max lerp, before the bounds clamp.", true, -1.f, true, 1.f);
static ConVar bot_difficulty_spread("bot_difficulty_spread", "0", FCVAR_RELEASE,
	"Give each autoplayer its own difficulty rolled in bot_difficulty_min..max instead of the one scalar.");
static ConVar bot_difficulty_use_granular("bot_difficulty_use_granular", "0", FCVAR_RELEASE,
	"Per-autoplayer difficulty: each bot keeps its own value and its own profile band.");
static ConVar bot_difficulty_use_scaling("bot_difficulty_use_scaling", "0", FCVAR_RELEASE,
	"Let the scaling controller move the difficulty from kills, damage taken and time.");
static ConVar bot_difficulty_use_dynamic("bot_difficulty_use_dynamic", "0", FCVAR_RELEASE,
	"Raise the difficulty as fewer autoplayers are left alive.");
static ConVar bot_difficulty_use_profiles("bot_difficulty_use_profiles", "0", FCVAR_RELEASE,
	"Apply the threshold profile for the current difficulty whenever the difficulty changes.");
static ConVar bot_difficulty_use_mmr("bot_difficulty_use_mmr", "1", FCVAR_RELEASE,
	"Pick a behaviour profile from the document by MMR, playlist and time window.");
static ConVar bot_difficulty_profile("bot_difficulty_profile", "", FCVAR_RELEASE,
	"Applies one named difficulty profile: unplugged-mouse - bot - gamer - gfuel-enjoyer - bald-wraith-main - straight-up-saucing.");
static ConVar bot_difficulty_profiles_file("bot_difficulty_profiles_file",
	"scripts/vscripts/autoplayer/behaviour_profiles.rson", FCVAR_RELEASE,
	"Behaviour profile document (JSON/RSON) read at level init; empty or unreadable keeps the built-in profiles.");
static ConVar bot_difficulty_time_to_max("bot_difficulty_time_to_max", "10.0", FCVAR_RELEASE,
	"Minutes in which the scaling difficulty reaches bot_difficulty_max with no kills and no damage.", true, 0.1f, true, 120.f);
static ConVar bot_difficulty_scaling_p("bot_difficulty_scaling_p", "0.1", FCVAR_RELEASE,
	"Scaling proportional gain: how fast difficulty answers a change in the feedback signal.", true, 0.f, true, 10.f);
static ConVar bot_difficulty_scaling_i("bot_difficulty_scaling_i", "0.3", FCVAR_RELEASE,
	"Scaling integral gain: how much previous error is carried forward.", true, 0.f, true, 10.f);
static ConVar bot_difficulty_scaling_d("bot_difficulty_scaling_d", "0.5", FCVAR_RELEASE,
	"Scaling derivative gain: how much the rate of change is anticipated.", true, 0.f, true, 10.f);
static ConVar bot_difficulty_scaling_refresh("bot_difficulty_scaling_refresh", "1.0", FCVAR_RELEASE,
	"Seconds between two scaling difficulty recalculations.", true, 0.1f, true, 10.f);
static ConVar bot_difficulty_scaling_kill_factor("bot_difficulty_scaling_kill_factor", "1.0", FCVAR_RELEASE,
	"Weight of autoplayer kills in the scaling signal.", true, 0.f, true, 10.f);
static ConVar bot_difficulty_scaling_hurt_factor("bot_difficulty_scaling_hurt_factor", "0.0", FCVAR_RELEASE,
	"Weight of damage taken in the scaling signal; it lowers difficulty.", true, 0.f, true, 10.f);
static ConVar bot_difficulty_scaling_damage_cooldown("bot_difficulty_scaling_damage_cooldown", "20.0", FCVAR_RELEASE,
	"Half-life in seconds of the damage the scaling signal still counts.", true, 0.1f, true, 600.f);
static ConVar bot_difficulty_scaling_action_cooldown("bot_difficulty_scaling_action_cooldown", "10.0", FCVAR_RELEASE,
	"Seconds after a kill or a hit before the time term starts to climb again.", true, 0.f, true, 600.f);
static ConVar bot_difficulty_scaling_time_factor("bot_difficulty_scaling_time_factor", "1.0", FCVAR_RELEASE,
	"Weight of the elapsed time in the scaling signal.", true, 0.f, true, 10.f);
static ConVar bot_difficulty_scaling_time_velocity("bot_difficulty_scaling_time_velocity", "1.0", FCVAR_RELEASE,
	"Multiplier added to the time accumulator every scaling tick.", true, 0.f, true, 10.f);
static ConVar bot_difficulty_scaling_use_pid("bot_difficulty_scaling_use_pid", "1", FCVAR_RELEASE,
	"Run the scaling feedback through the PID controller instead of the plain lerp.");
static ConVar bot_difficulty_scaling_wait_grounded("bot_difficulty_scaling_wait_for_grounded", "0", FCVAR_RELEASE,
	"Hold the scaling controller until the autoplayers of a match are all spawned.");
static ConVar bot_afk_takeover("bot_afk_takeover", "-1.0", FCVAR_RELEASE,
	"Seconds of client inactivity before the server takes the slot over; negative is off, under 0.5 takes over at once.",
	true, -1.f, true, 3600.f);
static ConVar autoplayer_gameplay_mode("autoplayer_gameplay_mode", "1", FCVAR_RELEASE,
	"Bots play like squadmates rather than test drivers (starter legends, coherent squad behavior).");
static ConVar bot_difficulty_log("bot_difficulty_log", "0", FCVAR_DEVELOPMENTONLY,
	"Log [BOT-DIFF] profile applies, selections and difficulty changes.");

static BotTunable s_tun_bot_difficulty(bot_difficulty, "ap_raw_difficulty");
static BotTunable s_tun_bot_difficulty_min(bot_difficulty_min, "ap_min_difficulty");
static BotTunable s_tun_bot_difficulty_max(bot_difficulty_max, "ap_max_difficulty");
static BotTunable s_tun_bot_difficulty_offset(bot_difficulty_offset, "ap_difficulty_offset");
static BotTunable s_tun_bot_difficulty_use_granular(bot_difficulty_use_granular, "ap_granular_difficulty");
static BotTunable s_tun_bot_difficulty_use_scaling(bot_difficulty_use_scaling, "ap_use_scaling_difficulty");
static BotTunable s_tun_bot_difficulty_use_dynamic(bot_difficulty_use_dynamic, "ap_use_dynamic_difficulty");
static BotTunable s_tun_bot_difficulty_use_profiles(bot_difficulty_use_profiles, "ap_use_behaviour_profiles");
static BotTunable s_tun_bot_difficulty_use_mmr(bot_difficulty_use_mmr, "ap_use_mmr_behaviour_profiles");
static BotTunable s_tun_bot_difficulty_profile(bot_difficulty_profile, "ap_difficulty_profile");
static BotTunable s_tun_bot_difficulty_time_to_max(bot_difficulty_time_to_max, "ap_difficulty_time_to_max");

static constexpr float BOTDIFF_LN2 = 0.69314718f;
static constexpr float BOTDIFF_PROFILE_CHECK = 0.5f;
static constexpr float BOTDIFF_AFK_CHECK = 0.25f;
static constexpr float BOTDIFF_AFK_IMMEDIATE = 0.5f;
static constexpr int   BOTDIFF_MAX_PROFILES = 32;
static constexpr int   BOTDIFF_MAX_GAME_MODES = 8;
static constexpr int   BOTDIFF_MODE_LEN = 32;
static constexpr int   BOTDIFF_NAME_LEN = 64;
static constexpr int   BOTDIFF_DOC_MAX = 256 * 1024;
static constexpr int   BOTDIFF_MISSING_KEYS = 16;
static constexpr int   BOTDIFF_RSON_DEPTH = 8;
static constexpr int   BOTDIFF_PLAYLIST_HOPS = 16;

struct BotDifficultyState_s
{
	float m_flRaw;
	float m_flMin;
	float m_flMax;
	float m_flOffset;
	float m_flBaseline;
	bool  m_bGranular;
	bool  m_bScaling;
	bool  m_bDynamic;

	// Scaling controller.
	float m_flError;
	float m_flIntegral;
	float m_flPreviousFactor;
	float m_flTimeAccumulator;
	float m_flNextUpdate;
	int   m_nMatchBots;
	int   m_nKills;
	int   m_nHurt;
	float m_flLastDamage;
	float m_flLastAction;

	// Alive-count ramp.
	int   m_nAliveBots;
	int   m_nOldBotCount;
	float m_flDynamicValue;

	int   m_nCurrentProfile;
	int   m_nDifficultyIndex;
	float m_flPreviousDifficulty;
	float m_flNextProfileCheck;
	char  m_szAppliedProfile[BOTDIFF_NAME_LEN];

	float m_flNextAfkCheck;
	bool  m_bAfkStubLogged;
	bool  m_bInitialised;
};

static BotDifficultyState_s s_state;

struct BotProfileDef_s
{
	char  m_szName[BOTDIFF_NAME_LEN];
	float m_flThreshold;
	float m_flWeight;
	int   m_nMmrMin;
	int   m_nMmrMax;
	int   m_nStartTime;
	int   m_nFinishTime;
	int   m_nVersion;
	char  m_szGameModes[BOTDIFF_MAX_GAME_MODES][BOTDIFF_MODE_LEN];
	int   m_nGameModeCount;
	int   m_nDataCenterCount;
	float m_flValue[BOTPROFILE_COUNT];
	bool  m_bNamed[BOTPROFILE_COUNT];
};

static BotProfileDef_s s_profiles[BOTDIFF_MAX_PROFILES];
static int s_nProfileCount;

struct BotProfileKeyInfo_s
{
	const char* m_pszName;
	bool        m_bWhole;    // logged as an integer
};

// Setting names as the document spells them.
static const BotProfileKeyInfo_s s_keyInfo[BOTPROFILE_COUNT] =
{
	{ "RawDifficulty", false },
	{ "EvasiveManeuversInvertStrafeDurationMin", false },
	{ "EvasiveManeuversInvertStrafeDurationMax", false },
	{ "EvasiveManeuversCrouchProbability", false },
	{ "EvasiveManeuversCrouchDuration", false },
	{ "SuppressiveFireModeEnabled", true },
	{ "HumanPityTimer", false },
	{ "SuppressiveFireModeTimeThreshold", false },
	{ "SuppressiveFireModeTimeout", false },
	{ "UseDynamicDifficulty", true },
};

struct BotProfileWrite_s
{
	BotProfileKey_t m_eKey;
	float           m_flValue;
};

// Every profile names every key it can, including the crouch duration the
// shipped table leaves out, so reselecting profiles in any order is stable.
static const BotProfileWrite_s s_writeUnplugged[] =
{
	{ BOTPROFILE_RAW_DIFFICULTY,        0.001f },
	{ BOTPROFILE_STRAFE_PRESS_MIN,      0.0f },
	{ BOTPROFILE_STRAFE_PRESS_MAX,      0.0f },
	{ BOTPROFILE_CROUCH_PROBABILITY,    0.0f },
	{ BOTPROFILE_CROUCH_DURATION,       1.0f },
	{ BOTPROFILE_SUPPRESSIVE_FIRE,      1.0f },
	{ BOTPROFILE_HUMAN_PITY_TIMER,      120.0f },
	{ BOTPROFILE_SUPPRESSIVE_THRESHOLD, 60.0f },
	{ BOTPROFILE_SUPPRESSIVE_TIMEOUT,   180.0f },
	{ BOTPROFILE_USE_DYNAMIC,           0.0f },
};

static const BotProfileWrite_s s_writeBot[] =
{
	{ BOTPROFILE_RAW_DIFFICULTY,      0.2f },
	{ BOTPROFILE_STRAFE_PRESS_MIN,    2.0f },
	{ BOTPROFILE_STRAFE_PRESS_MAX,    1.0f },
	{ BOTPROFILE_CROUCH_PROBABILITY,  0.0f },
	{ BOTPROFILE_CROUCH_DURATION,     1.0f },
	{ BOTPROFILE_SUPPRESSIVE_FIRE,    0.0f },
	{ BOTPROFILE_HUMAN_PITY_TIMER,    0.0f },
	{ BOTPROFILE_USE_DYNAMIC,         0.0f },
};

static const BotProfileWrite_s s_writeGamer[] =
{
	{ BOTPROFILE_RAW_DIFFICULTY,      0.4f },
	{ BOTPROFILE_STRAFE_PRESS_MIN,    1.0f },
	{ BOTPROFILE_STRAFE_PRESS_MAX,    0.5f },
	{ BOTPROFILE_CROUCH_PROBABILITY,  0.1f },
	{ BOTPROFILE_CROUCH_DURATION,     0.5f },
	{ BOTPROFILE_SUPPRESSIVE_FIRE,    0.0f },
	{ BOTPROFILE_HUMAN_PITY_TIMER,    0.0f },
	{ BOTPROFILE_USE_DYNAMIC,         0.0f },
};

static const BotProfileWrite_s s_writeGfuel[] =
{
	{ BOTPROFILE_RAW_DIFFICULTY,      0.5f },
	{ BOTPROFILE_STRAFE_PRESS_MIN,    0.7f },
	{ BOTPROFILE_STRAFE_PRESS_MAX,    0.4f },
	{ BOTPROFILE_CROUCH_PROBABILITY,  0.2f },
	{ BOTPROFILE_CROUCH_DURATION,     0.2f },
	{ BOTPROFILE_SUPPRESSIVE_FIRE,    0.0f },
	{ BOTPROFILE_HUMAN_PITY_TIMER,    0.0f },
	{ BOTPROFILE_USE_DYNAMIC,         0.0f },
};

static const BotProfileWrite_s s_writeBaldWraith[] =
{
	{ BOTPROFILE_RAW_DIFFICULTY,      0.7f },
	{ BOTPROFILE_STRAFE_PRESS_MIN,    0.5f },
	{ BOTPROFILE_STRAFE_PRESS_MAX,    0.3f },
	{ BOTPROFILE_CROUCH_PROBABILITY,  0.3f },
	{ BOTPROFILE_CROUCH_DURATION,     0.2f },
	{ BOTPROFILE_SUPPRESSIVE_FIRE,    0.0f },
	{ BOTPROFILE_HUMAN_PITY_TIMER,    0.0f },
	{ BOTPROFILE_USE_DYNAMIC,         0.0f },
};

static const BotProfileWrite_s s_writeSaucing[] =
{
	{ BOTPROFILE_RAW_DIFFICULTY,      1.0f },
	{ BOTPROFILE_STRAFE_PRESS_MIN,    0.4f },
	{ BOTPROFILE_STRAFE_PRESS_MAX,    0.2f },
	{ BOTPROFILE_CROUCH_PROBABILITY,  0.4f },
	{ BOTPROFILE_CROUCH_DURATION,     0.1f },
	{ BOTPROFILE_SUPPRESSIVE_FIRE,    0.0f },
	{ BOTPROFILE_HUMAN_PITY_TIMER,    0.0f },
	{ BOTPROFILE_USE_DYNAMIC,         0.0f },
};

struct BotProfileRow_s
{
	const char*             m_pszName;
	float                   m_flThreshold;
	const BotProfileWrite_s* m_pWrites;
	int                     m_nWrites;
};

// The strafe pairs are unordered: the low value of the pair is the press time
// of one leg, the high value the other, and the consumer sorts them.
static const BotProfileRow_s s_builtinRows[] =
{
	{ "unplugged-mouse",     0.001f, s_writeUnplugged,   V_ARRAYSIZE(s_writeUnplugged) },
	{ "bot",                 0.2f,   s_writeBot,         V_ARRAYSIZE(s_writeBot) },
	{ "gamer",               0.4f,   s_writeGamer,       V_ARRAYSIZE(s_writeGamer) },
	{ "gfuel-enjoyer",       0.5f,   s_writeGfuel,       V_ARRAYSIZE(s_writeGfuel) },
	{ "bald-wraith-main",    0.7f,   s_writeBaldWraith,  V_ARRAYSIZE(s_writeBaldWraith) },
	{ "straight-up-saucing", 1.0f,   s_writeSaucing,     V_ARRAYSIZE(s_writeSaucing) },
};

// Playlists the shipped document names, so a profile is valid on every mode
// this build ships.
static const char* const s_builtinModes[] =
{
	"survival_ring_solo", "survival_ring_small", "survival_ring_tropics",
	"survival_ring_desertlands", "survival_ring_large", "arenas_ring",
	"survival_staging_baseline"
};

static bool BotDifficulty_CanLog(void)
{
	return bot_difficulty_log.GetBool();
}

static void BotDifficulty_SetStateFromConvars(void)
{
	s_state.m_flMin = Clamp(s_tun_bot_difficulty_min.GetFloat(), 0.001f, 1.0f);
	s_state.m_flMax = Clamp(s_tun_bot_difficulty_max.GetFloat(), 0.001f, 1.0f);
	s_state.m_flOffset = Clamp(s_tun_bot_difficulty_offset.GetFloat(), -1.0f, 1.0f);
	s_state.m_bGranular = s_tun_bot_difficulty_use_granular.GetBool();
	s_state.m_bScaling = s_tun_bot_difficulty_use_scaling.GetBool();
	s_state.m_bDynamic = s_tun_bot_difficulty_use_dynamic.GetBool();
}

//-----------------------------------------------------------------------------
// Profiles
//-----------------------------------------------------------------------------
static void BotDifficulty_ClearProfile(BotProfileDef_s& prof)
{
	memset(&prof, 0, sizeof(prof));
}

static void BotDifficulty_BuildBuiltins(void)
{
	s_nProfileCount = 0;
	for (int i = 0; i < static_cast<int>(V_ARRAYSIZE(s_builtinRows)) && i < BOTDIFF_MAX_PROFILES; ++i)
	{
		const BotProfileRow_s& row = s_builtinRows[i];
		BotProfileDef_s& prof = s_profiles[s_nProfileCount++];
		BotDifficulty_ClearProfile(prof);
		V_strncpy(prof.m_szName, row.m_pszName, sizeof(prof.m_szName));
		prof.m_flThreshold = row.m_flThreshold;
		prof.m_flWeight = 1.0f;
		prof.m_nMmrMin = 0;
		prof.m_nMmrMax = 100000;
		prof.m_nVersion = 1;
		for (int m = 0; m < static_cast<int>(V_ARRAYSIZE(s_builtinModes)) && m < BOTDIFF_MAX_GAME_MODES; ++m)
		{
			V_strncpy(prof.m_szGameModes[m], s_builtinModes[m], sizeof(prof.m_szGameModes[m]));
			prof.m_nGameModeCount = m + 1;
		}
		for (int w = 0; w < row.m_nWrites; ++w)
		{
			const BotProfileWrite_s& write = row.m_pWrites[w];
			if (write.m_eKey < 0 || write.m_eKey >= BOTPROFILE_COUNT)
				continue;
			prof.m_flValue[write.m_eKey] = write.m_flValue;
			prof.m_bNamed[write.m_eKey] = true;
		}
	}
}

static int BotDifficulty_KeyFromName(const char* const pszName)
{
	if (!pszName || !pszName[0])
		return -1;
	for (int i = 0; i < BOTPROFILE_COUNT; ++i)
	{
		if (V_stricmp(pszName, s_keyInfo[i].m_pszName) == 0)
			return i;
	}
	return -1;
}

const char* BotDifficulty_KeyName(const int nKey)
{
	return (nKey >= 0 && nKey < BOTPROFILE_COUNT) ? s_keyInfo[nKey].m_pszName : "";
}

bool BotDifficulty_KeyIsWhole(const int nKey)
{
	return nKey >= 0 && nKey < BOTPROFILE_COUNT && s_keyInfo[nKey].m_bWhole;
}

static int BotDifficulty_FindProfileName(const char* const pszName)
{
	if (!pszName || !pszName[0])
		return -1;
	for (int i = 0; i < s_nProfileCount; ++i)
	{
		if (V_stricmp(pszName, s_profiles[i].m_szName) == 0)
			return i;
	}
	return -1;
}

// Last profile whose threshold is at or below this difficulty; the list is in
// ascending threshold order.
int BotDifficulty_BandIndex(const float flSkill)
{
	if (s_nProfileCount <= 0)
		return -1;
	int nPick = 0;
	for (int i = 0; i < s_nProfileCount; ++i)
	{
		if (s_profiles[i].m_flThreshold > flSkill)
			break;
		nPick = i;
	}
	return nPick;
}

bool BotDifficulty_BandValue(const float flSkill, const BotProfileKey_t eKey, float& flOut)
{
	const int nKey = static_cast<int>(eKey);
	if (nKey < 0 || nKey >= BOTPROFILE_COUNT)
		return false;
	const int nIndex = BotDifficulty_BandIndex(flSkill);
	if (nIndex < 0 || !s_profiles[nIndex].m_bNamed[nKey])
		return false;
	flOut = s_profiles[nIndex].m_flValue[nKey];
	return true;
}

const char* BotDifficulty_ProfileNameForSkill(const float flSkill)
{
	const int nIndex = BotDifficulty_BandIndex(flSkill);
	return nIndex >= 0 ? s_profiles[nIndex].m_szName : "";
}

int BotDifficulty_ProfileCount(void)
{
	return s_nProfileCount;
}

const char* BotDifficulty_ProfileName(const int nIndex)
{
	return (nIndex >= 0 && nIndex < s_nProfileCount) ? s_profiles[nIndex].m_szName : "";
}

float BotDifficulty_ProfileThreshold(const int nIndex)
{
	return (nIndex >= 0 && nIndex < s_nProfileCount) ? s_profiles[nIndex].m_flThreshold : 0.0f;
}

int BotDifficulty_FindProfile(const char* const pszName)
{
	return BotDifficulty_FindProfileName(pszName);
}

bool BotDifficulty_GetProfileKeyValue(const char* const pszName, const BotProfileKey_t eKey, float& flOut)
{
	const int nKey = static_cast<int>(eKey);
	const int nIndex = BotDifficulty_FindProfileName(pszName);
	if (nIndex < 0 || nKey < 0 || nKey >= BOTPROFILE_COUNT || !s_profiles[nIndex].m_bNamed[nKey])
		return false;
	flOut = s_profiles[nIndex].m_flValue[nKey];
	return true;
}

const char* BotDifficulty_CurrentProfileName(void)
{
	if (s_state.m_nCurrentProfile < 0 || s_state.m_nCurrentProfile >= s_nProfileCount)
		return "";
	return s_profiles[s_state.m_nCurrentProfile].m_szName;
}

//-----------------------------------------------------------------------------
// The scalar
//-----------------------------------------------------------------------------
float BotDifficulty_GetRaw(void)
{
	if (!s_state.m_bInitialised)
		return Clamp(s_tun_bot_difficulty.GetFloat(), 0.001f, 1.0f);
	return s_state.m_flRaw;
}

float BotDifficulty_GetMin(void)
{
	return s_state.m_flMin;
}

float BotDifficulty_GetMax(void)
{
	return s_state.m_flMax;
}

bool BotDifficulty_GetGranular(void)
{
	return s_state.m_bGranular;
}

bool BotDifficulty_GetSpread(void)
{
	return bot_difficulty_spread.GetBool();
}

bool BotDifficulty_GetGameplayMode(void)
{
	return autoplayer_gameplay_mode.GetBool();
}

bool BotDifficulty_GetUseDynamic(void)
{
	return s_state.m_bDynamic;
}

void BotDifficulty_SetRaw(const float flValue)
{
	if (!IsFinite(flValue))
		return;
	const float flClamped = Clamp(flValue, 0.001f, 1.0f);
	const bool bChanged = fabsf(flClamped - s_state.m_flRaw) > 0.0001f;
	s_state.m_flRaw = flClamped;
	bot_difficulty.SetValue(flClamped);
	if (bChanged && BotDifficulty_CanLog())
		Msg(eDLL_T::SERVER, "[BOT-DIFF] raw=%.3f\n", flClamped);
}

// A named profile switches the alive-count ramp off as a side effect of the
// keys it writes; the convar is the record of that.
static void BotDifficulty_ForceDynamicOff(void)
{
	if (!s_state.m_bDynamic)
		return;
	bot_difficulty_use_dynamic.SetValue(0);
	s_state.m_bDynamic = false;
	if (BotDifficulty_CanLog())
		Msg(eDLL_T::SERVER, "[BOT-DIFF] dynamic difficulty off: a named profile set it\n");
}

//-----------------------------------------------------------------------------
// Applying a profile
//-----------------------------------------------------------------------------
static void BotDifficulty_ApplyDef(const BotProfileDef_s& prof, const int nIndex, const bool bWriteRaw)
{
	if (BotDifficulty_CanLog())
		Msg(eDLL_T::SERVER, "[BOT-DIFF] Applying behaviour profile %s\n", prof.m_szName);

	for (int i = 0; i < BOTPROFILE_COUNT; ++i)
	{
		if (!prof.m_bNamed[i])
			continue;
		const float flValue = prof.m_flValue[i];
		const bool bWhole = s_keyInfo[i].m_bWhole;
		if (!IsFinite(flValue))
			continue;

		if (i == BOTPROFILE_RAW_DIFFICULTY)
		{
			// A band applied because the difficulty changed must not move it.
			if (!bWriteRaw)
				continue;
			BotDifficulty_SetRaw(flValue);
		}
		else if (i == BOTPROFILE_USE_DYNAMIC)
			BotDifficulty_ForceDynamicOff();
		else
			BotProfile_WriteKey(static_cast<BotProfileKey_t>(i), flValue);

		if (BotDifficulty_CanLog())
		{
			if (bWhole)
				Msg(eDLL_T::SERVER, "[BOT-DIFF] apx::settings::%s = %d\n", s_keyInfo[i].m_pszName, static_cast<int>(flValue));
			else
				Msg(eDLL_T::SERVER, "[BOT-DIFF] apx::settings::%s = %.3f\n", s_keyInfo[i].m_pszName, flValue);
		}
	}

	// A profile that names RawDifficulty also competes at that difficulty.
	if (bWriteRaw && prof.m_bNamed[BOTPROFILE_RAW_DIFFICULTY])
		s_state.m_flPreviousDifficulty = s_state.m_flRaw;

	// A band applied on a difficulty change is recorded by its own index, not
	// as the profile a convar or a pick chose.
	if (bWriteRaw)
	{
		s_state.m_nCurrentProfile = nIndex;
		V_strncpy(s_state.m_szAppliedProfile, prof.m_szName, sizeof(s_state.m_szAppliedProfile));
	}
	if (BotDifficulty_CanLog())
		Msg(eDLL_T::SERVER, "[BOT-DIFF] profile %s applied\n", prof.m_szName);
}

bool BotDifficulty_ApplyProfile(const int nIndex)
{
	if (nIndex < 0 || nIndex >= s_nProfileCount)
		return false;
	BotDifficulty_ApplyDef(s_profiles[nIndex], nIndex, true);
	return true;
}

bool BotDifficulty_ApplyProfileByName(const char* const pszName)
{
	if (!pszName || !pszName[0])
		return false;
	const int nIndex = BotDifficulty_FindProfileName(pszName);
	if (nIndex < 0)
	{
		Warning(eDLL_T::SERVER, "[BOT-DIFF] Unknown difficulty profile set %s\n", pszName);
		return false;
	}
	return BotDifficulty_ApplyProfile(nIndex);
}

//-----------------------------------------------------------------------------
// Playlist gate for a profile's GameModes
//-----------------------------------------------------------------------------
static bool BotDifficulty_PlaylistMatches(const char* const pszName)
{
	if (!pszName || !pszName[0])
		return false;

	const char* const pszCurrent = Playlists_GetCurrentName();
	if (pszCurrent && V_stricmp(pszName, pszCurrent) == 0)
		return true;

	KeyValues* const pRoot = Playlists_GetRootKV();
	KeyValues* const pPlaylists = pRoot ? pRoot->FindKey("Playlists") : nullptr;
	if (!pPlaylists || !pszCurrent || !pszCurrent[0])
		return false;

	KeyValues* pPl = pPlaylists->FindKey(pszCurrent);
	for (int i = 0; pPl && i < BOTDIFF_PLAYLIST_HOPS; ++i)
	{
		const char* const pszParent = pPl->GetString("inherit", "");
		if (!pszParent[0])
			break;
		if (V_stricmp(pszName, pszParent) == 0)
			return true;
		pPl = pPlaylists->FindKey(pszParent);
	}
	return false;
}

static bool BotDifficulty_ProfileModeOk(const BotProfileDef_s& prof)
{
	// A profile that names no game mode is never valid.
	for (int i = 0; i < prof.m_nGameModeCount; ++i)
	{
		if (BotDifficulty_PlaylistMatches(prof.m_szGameModes[i]))
			return true;
	}
	return false;
}

static bool BotDifficulty_ProfileTimeOk(const BotProfileDef_s& prof, const int nNow)
{
	if (prof.m_nStartTime > 0 && nNow < prof.m_nStartTime)
		return false;
	if (prof.m_nFinishTime > 0 && nNow > prof.m_nFinishTime)
		return false;
	return true;
}

// Every profile that passes its gates, with the accepted weight total.
static int BotDifficulty_CollectValid(int* const pOut, const int nMax, const bool bMMR, const int nRoundedMmr,
	float& flWeightSum)
{
	flWeightSum = 0.0f;
	int nCount = 0;
	const int nNow = static_cast<int>(time(nullptr));

	for (int i = 0; i < s_nProfileCount && nCount < nMax; ++i)
	{
		const BotProfileDef_s& prof = s_profiles[i];
		if (!BotDifficulty_ProfileModeOk(prof))
			continue;
		if (!BotDifficulty_ProfileTimeOk(prof, nNow))
			continue;
		if (bMMR)
		{
			// Inclusive both ends: overlapping bands both count.
			if (nRoundedMmr > prof.m_nMmrMax || nRoundedMmr < prof.m_nMmrMin)
				continue;
			flWeightSum += prof.m_flWeight;
		}
		pOut[nCount++] = i;
	}
	return nCount;
}

static float BotDifficulty_Roll01(void)
{
	return static_cast<float>(rand() % 10000) / 10000.0f;
}

void BotDifficulty_SelectByMMR(const float flAverageMMR)
{
	if (!s_tun_bot_difficulty_use_mmr.GetBool() || !IsFinite(flAverageMMR))
		return;

	const int nRounded = static_cast<int>(flAverageMMR + (flAverageMMR >= 0.0f ? 0.5f : -0.5f));
	int nValid[BOTDIFF_MAX_PROFILES];
	float flWeightSum = 0.0f;
	const int nCount = BotDifficulty_CollectValid(nValid, BOTDIFF_MAX_PROFILES, true, nRounded, flWeightSum);

	if (BotDifficulty_CanLog())
	{
		Msg(eDLL_T::SERVER, "[BOT-DIFF] MMR profile valid index count %d/%d playlist:%s mmr:%d original mmr:%f\n",
			nCount, s_nProfileCount, Playlists_GetCurrentName(), nRounded, flAverageMMR);
	}
	if (nCount == 0)
		return;

	// Weights are absolute probabilities, not a share: the walk only reaches a
	// profile the running weight total passes.
	const float flRoll = BotDifficulty_Roll01();
	float flCumulative = 0.0f;
	for (int i = 0; i < nCount; ++i)
	{
		const int nIndex = nValid[i];
		flCumulative += s_profiles[nIndex].m_flWeight;
		if (flCumulative <= flRoll)
			continue;
		BotDifficulty_ApplyProfile(nIndex);
		if (BotDifficulty_CanLog())
			Msg(eDLL_T::SERVER, "[BOT-DIFF] MMR profile find index %i %s\n", nIndex, s_profiles[nIndex].m_szName);
		return;
	}
}

bool BotDifficulty_SelectByIndex(const int nSelection)
{
	if (!s_tun_bot_difficulty_use_mmr.GetBool())
		return false;

	int nValid[BOTDIFF_MAX_PROFILES];
	float flWeightSum = 0.0f;
	const int nCount = BotDifficulty_CollectValid(nValid, BOTDIFF_MAX_PROFILES, false, 0, flWeightSum);

	// Ascending threshold, so a selection index is the difficulty ladder.
	for (int i = 1; i < nCount; ++i)
	{
		const int nIndex = nValid[i];
		const float flThreshold = s_profiles[nIndex].m_flThreshold;
		int j = i - 1;
		while (j >= 0 && s_profiles[nValid[j]].m_flThreshold > flThreshold)
		{
			nValid[j + 1] = nValid[j];
			--j;
		}
		nValid[j + 1] = nIndex;
	}

	if (BotDifficulty_CanLog())
	{
		Msg(eDLL_T::SERVER, "[BOT-DIFF] MMR profile from selection valid index count %d/%d playlist:%s selection:%d\n",
			nCount, s_nProfileCount, Playlists_GetCurrentName(), nSelection);
	}
	if (nSelection < 0 || nSelection >= nCount)
	{
		Warning(eDLL_T::SERVER, "[BOT-DIFF] MMR profile from selection invalid selection:%d count:%d\n",
			nSelection, nCount);
		return false;
	}

	const int nIndex = nValid[nSelection];
	if (!BotDifficulty_ApplyProfile(nIndex))
		return false;
	if (BotDifficulty_CanLog())
		Msg(eDLL_T::SERVER, "[BOT-DIFF] MMR profile from selection find index %i %s\n", nIndex, s_profiles[nIndex].m_szName);
	return true;
}

const char* BotDifficulty_CurrentMMRProfileName(void)
{
	if (s_state.m_nCurrentProfile < 0 || s_state.m_nCurrentProfile >= s_nProfileCount)
		return "None";
	return s_profiles[s_state.m_nCurrentProfile].m_szName;
}

//-----------------------------------------------------------------------------
// Document: JSON with the shape the backend delivers
//-----------------------------------------------------------------------------
struct BotRsonCursor_s
{
	const char* m_pCur;
	const char* m_pEnd;
};

static void BotRson_SkipWs(BotRsonCursor_s& c)
{
	while (c.m_pCur < c.m_pEnd)
	{
		const char ch = *c.m_pCur;
		if (ch != ' ' && ch != '\t' && ch != '\r' && ch != '\n' && ch != '\0')
			break;
		++c.m_pCur;
	}
}

static bool BotRson_Peek(BotRsonCursor_s& c, char& ch)
{
	BotRson_SkipWs(c);
	if (c.m_pCur >= c.m_pEnd)
		return false;
	ch = *c.m_pCur;
	return true;
}

static bool BotRson_Expect(BotRsonCursor_s& c, const char chWanted)
{
	char ch = 0;
	if (!BotRson_Peek(c, ch) || ch != chWanted)
		return false;
	++c.m_pCur;
	return true;
}

static bool BotRson_ParseString(BotRsonCursor_s& c, char* const pOut, const size_t nOut)
{
	if (!BotRson_Expect(c, '\"'))
		return false;
	size_t nLen = 0;
	while (c.m_pCur < c.m_pEnd)
	{
		const char ch = *c.m_pCur++;
		if (ch == '\"')
		{
			if (pOut && nOut > 0)
			{
				const size_t nStop = nLen < nOut ? nLen : nOut - 1;
				pOut[nStop] = '\0';
			}
			return true;
		}
		if (ch == '\\' && c.m_pCur < c.m_pEnd)
			++c.m_pCur;
		if (pOut && nLen + 1 < nOut)
			pOut[nLen] = ch;
		++nLen;
	}
	return false;
}

static bool BotRson_ParseInt(BotRsonCursor_s& c, int& nOut)
{
	BotRson_SkipWs(c);
	if (c.m_pCur >= c.m_pEnd)
		return false;
	char szText[32];
	size_t nLen = 0;
	if (*c.m_pCur == '-' && nLen + 1 < sizeof(szText))
		szText[nLen++] = *c.m_pCur++;
	while (c.m_pCur < c.m_pEnd && nLen + 1 < sizeof(szText))
	{
		const char ch = *c.m_pCur;
		if (ch < '0' || ch > '9')
			break;
		szText[nLen++] = ch;
		++c.m_pCur;
	}
	szText[nLen] = '\0';
	if (nLen == 0 || (nLen == 1 && szText[0] == '-'))
		return false;
	nOut = atoi(szText);
	return true;
}

static bool BotRson_ParseFloat(BotRsonCursor_s& c, float& flOut)
{
	BotRson_SkipWs(c);
	if (c.m_pCur >= c.m_pEnd)
		return false;
	const char* const pStart = c.m_pCur;
	while (c.m_pCur < c.m_pEnd)
	{
		const char ch = *c.m_pCur;
		const bool bNumber = (ch >= '0' && ch <= '9') || ch == '-' || ch == '+' || ch == '.' || ch == 'e' || ch == 'E';
		if (!bNumber)
			break;
		++c.m_pCur;
	}
	if (c.m_pCur == pStart)
		return false;
	const float flValue = static_cast<float>(atof(pStart));
	if (!IsFinite(flValue))
		return false;
	flOut = flValue;
	return true;
}

static bool BotRson_ParseBool(BotRsonCursor_s& c, bool& bOut)
{
	BotRson_SkipWs(c);
	const size_t nLeft = static_cast<size_t>(c.m_pEnd - c.m_pCur);
	if (nLeft >= 4 && V_strncmp(c.m_pCur, "true", 4) == 0)
	{
		c.m_pCur += 4;
		bOut = true;
		return true;
	}
	if (nLeft >= 5 && V_strncmp(c.m_pCur, "false", 5) == 0)
	{
		c.m_pCur += 5;
		bOut = false;
		return true;
	}
	return false;
}

static bool BotRson_SkipValue(BotRsonCursor_s& c, const int nDepth);

static bool BotRson_SkipArray(BotRsonCursor_s& c, const int nDepth)
{
	if (!BotRson_Expect(c, '['))
		return false;
	char ch = 0;
	if (!BotRson_Peek(c, ch))
		return false;
	if (ch == ']')
	{
		++c.m_pCur;
		return true;
	}
	for (;;)
	{
		if (!BotRson_SkipValue(c, nDepth + 1))
			return false;
		if (!BotRson_Peek(c, ch))
			return false;
		if (ch == ']')
		{
			++c.m_pCur;
			return true;
		}
		if (ch != ',')
			return false;
		++c.m_pCur;
	}
}

static bool BotRson_SkipObject(BotRsonCursor_s& c, const int nDepth)
{
	if (!BotRson_Expect(c, '{'))
		return false;
	char ch = 0;
	if (!BotRson_Peek(c, ch))
		return false;
	if (ch == '}')
	{
		++c.m_pCur;
		return true;
	}
	for (;;)
	{
		if (!BotRson_ParseString(c, nullptr, 0))
			return false;
		if (!BotRson_Expect(c, ':'))
			return false;
		if (!BotRson_SkipValue(c, nDepth + 1))
			return false;
		if (!BotRson_Peek(c, ch))
			return false;
		if (ch == '}')
		{
			++c.m_pCur;
			return true;
		}
		if (ch != ',')
			return false;
		++c.m_pCur;
	}
}

static bool BotRson_SkipValue(BotRsonCursor_s& c, const int nDepth)
{
	if (nDepth > BOTDIFF_RSON_DEPTH)
		return false;
	char ch = 0;
	if (!BotRson_Peek(c, ch))
		return false;
	if (ch == '{')
		return BotRson_SkipObject(c, nDepth);
	if (ch == '[')
		return BotRson_SkipArray(c, nDepth);
	if (ch == '\"')
		return BotRson_ParseString(c, nullptr, 0);
	float flValue = 0.0f;
	if (BotRson_ParseFloat(c, flValue))
		return true;
	bool bValue = false;
	return BotRson_ParseBool(c, bValue);
}

static bool BotRson_ParseStringArray(BotRsonCursor_s& c, char (*pOut)[BOTDIFF_MODE_LEN], int& nCount)
{
	nCount = 0;
	if (!BotRson_Expect(c, '['))
		return false;
	char ch = 0;
	if (!BotRson_Peek(c, ch))
		return false;
	if (ch == ']')
	{
		++c.m_pCur;
		return true;
	}
	for (;;)
	{
		char szText[BOTDIFF_MODE_LEN];
		szText[0] = '\0';
		if (!BotRson_ParseString(c, szText, sizeof(szText)))
			return false;
		if (pOut && nCount < BOTDIFF_MAX_GAME_MODES)
			V_strncpy(pOut[nCount], szText, BOTDIFF_MODE_LEN);
		++nCount;
		if (!BotRson_Peek(c, ch))
			return false;
		if (ch == ']')
		{
			++c.m_pCur;
			return true;
		}
		if (ch != ',')
			return false;
		++c.m_pCur;
	}
}

// A key this build does not carry is reported once and skipped; the rest of the
// profile still applies.
static char s_szMissingKeys[BOTDIFF_MISSING_KEYS][BOTDIFF_NAME_LEN];
static int s_nMissingKeys;

static void BotDifficulty_ReportMissingKey(const char* const pszKey)
{
	for (int i = 0; i < s_nMissingKeys; ++i)
	{
		if (V_stricmp(s_szMissingKeys[i], pszKey) == 0)
			return;
	}
	if (s_nMissingKeys < BOTDIFF_MISSING_KEYS)
		V_strncpy(s_szMissingKeys[s_nMissingKeys++], pszKey, BOTDIFF_NAME_LEN);
	Warning(eDLL_T::SERVER, "[BOT-DIFF] setting key '%s' does not exist\n", pszKey);
}

static bool BotRson_ParseBehaviourProfile(BotRsonCursor_s& c, BotProfileDef_s& prof)
{
	if (!BotRson_Expect(c, '{'))
		return false;
	char ch = 0;
	if (!BotRson_Peek(c, ch))
		return false;
	if (ch == '}')
	{
		++c.m_pCur;
		return true;
	}
	for (;;)
	{
		char szKey[BOTDIFF_NAME_LEN];
		szKey[0] = '\0';
		if (!BotRson_ParseString(c, szKey, sizeof(szKey)))
			return false;
		if (!BotRson_Expect(c, ':'))
			return false;

		const int nKey = BotDifficulty_KeyFromName(szKey);
		if (nKey < 0)
		{
			BotDifficulty_ReportMissingKey(szKey);
			if (!BotRson_SkipValue(c, 1))
				return false;
		}
		else if (s_keyInfo[nKey].m_bWhole)
		{
			bool bValue = false;
			float flValue = 0.0f;
			int nValue = 0;
			if (BotRson_ParseBool(c, bValue))
				flValue = bValue ? 1.0f : 0.0f;
			else if (BotRson_ParseInt(c, nValue))
				flValue = static_cast<float>(nValue);
			else
			{
				Warning(eDLL_T::SERVER, "[BOT-DIFF] setting key '%s' wants a bool\n", szKey);
				if (!BotRson_SkipValue(c, 1))
					return false;
				goto NextKey;
			}
			prof.m_flValue[nKey] = flValue;
			prof.m_bNamed[nKey] = true;
		}
		else
		{
			float flValue = 0.0f;
			int nValue = 0;
			bool bValue = false;
			if (BotRson_ParseFloat(c, flValue))
			{
			}
			else if (BotRson_ParseInt(c, nValue))
				flValue = static_cast<float>(nValue);
			else if (BotRson_ParseBool(c, bValue))
				flValue = bValue ? 1.0f : 0.0f;
			else
			{
				Warning(eDLL_T::SERVER, "[BOT-DIFF] setting key '%s' wants a number\n", szKey);
				if (!BotRson_SkipValue(c, 1))
					return false;
				goto NextKey;
			}
			prof.m_flValue[nKey] = flValue;
			prof.m_bNamed[nKey] = true;
			// Naming RawDifficulty also sets the band this profile competes at.
			if (nKey == BOTPROFILE_RAW_DIFFICULTY)
				prof.m_flThreshold = flValue;
		}

	NextKey:
		if (!BotRson_Peek(c, ch))
			return false;
		if (ch == '}')
		{
			++c.m_pCur;
			return true;
		}
		if (ch != ',')
			return false;
		++c.m_pCur;
	}
}

static bool BotRson_ParseProfile(BotRsonCursor_s& c, BotProfileDef_s& prof)
{
	BotDifficulty_ClearProfile(prof);

	if (!BotRson_Expect(c, '{'))
		return false;
	char ch = 0;
	if (!BotRson_Peek(c, ch))
		return false;
	if (ch == '}')
	{
		++c.m_pCur;
		return false;
	}

	bool bName = false;
	bool bWeight = false;
	bool bMmrMin = false;
	bool bMmrMax = false;

	for (;;)
	{
		char szKey[BOTDIFF_NAME_LEN];
		szKey[0] = '\0';
		if (!BotRson_ParseString(c, szKey, sizeof(szKey)))
			return false;
		if (!BotRson_Expect(c, ':'))
			return false;

		bool bOk = true;
		if (V_stricmp(szKey, "ProfieName") == 0)
		{
			bOk = BotRson_ParseString(c, prof.m_szName, sizeof(prof.m_szName));
			bName = bOk;
		}
		else if (V_stricmp(szKey, "Weight") == 0)
		{
			bOk = BotRson_ParseFloat(c, prof.m_flWeight);
			bWeight = bOk;
		}
		else if (V_stricmp(szKey, "MMR_Min") == 0)
		{
			bOk = BotRson_ParseInt(c, prof.m_nMmrMin);
			bMmrMin = bOk;
		}
		else if (V_stricmp(szKey, "MMR_Max") == 0)
		{
			bOk = BotRson_ParseInt(c, prof.m_nMmrMax);
			bMmrMax = bOk;
		}
		else if (V_stricmp(szKey, "StartTime") == 0 || V_stricmp(szKey, "FinishTime") == 0)
		{
			const bool bStart = V_stricmp(szKey, "StartTime") == 0;
			char szText[BOTDIFF_MODE_LEN];
			szText[0] = '\0';
			int nValue = 0;
			if (BotRson_ParseString(c, szText, sizeof(szText)))
			{
				// A date string needs the script-side converter, which the
				// engine does not carry: only a plain epoch parses here.
				if (szText[0] && (szText[0] == '-' || (szText[0] >= '0' && szText[0] <= '9')))
					nValue = atoi(szText);
			}
			else if (BotRson_ParseInt(c, nValue))
			{
			}
			else
			{
				bOk = BotRson_SkipValue(c, 1);
			}
			if (bStart)
				prof.m_nStartTime = nValue;
			else
				prof.m_nFinishTime = nValue;
		}
		else if (V_stricmp(szKey, "GameModes") == 0)
		{
			bOk = BotRson_ParseStringArray(c, prof.m_szGameModes, prof.m_nGameModeCount);
		}
		else if (V_stricmp(szKey, "DataCenters") == 0)
		{
			// Parsed for the document's sake; nothing selects on it.
			char szCenters[BOTDIFF_MAX_GAME_MODES][BOTDIFF_MODE_LEN];
			bOk = BotRson_ParseStringArray(c, szCenters, prof.m_nDataCenterCount);
		}
		else if (V_stricmp(szKey, "BehaviourProfile") == 0)
		{
			bOk = BotRson_ParseBehaviourProfile(c, prof);
		}
		else
		{
			bOk = BotRson_SkipValue(c, 1);
		}

		if (!bOk)
			return false;

		if (!BotRson_Peek(c, ch))
			return false;
		if (ch == '}')
		{
			++c.m_pCur;
			break;
		}
		if (ch != ',')
			return false;
		++c.m_pCur;
	}

	// One profile missing any of these discards the whole document.
	if (!bName || !bWeight || !bMmrMin || !bMmrMax || !prof.m_szName[0])
	{
		Warning(eDLL_T::SERVER, "[BOT-DIFF] profile info invalid in '%s', document rejected\n",
			prof.m_szName[0] ? prof.m_szName : "?");
		return false;
	}
	return true;
}

static bool BotRson_ParseDocument(const char* const pszText, BotProfileDef_s* const pProfiles, int& nCount,
	int& nVersion)
{
	BotRsonCursor_s c;
	c.m_pCur = pszText;
	c.m_pEnd = pszText + strlen(pszText);
	nCount = 0;
	nVersion = 0;

	if (!BotRson_Expect(c, '{'))
	{
		Warning(eDLL_T::SERVER, "[BOT-DIFF] document does not start with an object, document rejected\n");
		return false;
	}

	char ch = 0;
	if (!BotRson_Peek(c, ch))
		return false;

	bool bProfiles = false;
	bool bVersion = false;
	for (;;)
	{
		char szKey[BOTDIFF_NAME_LEN];
		szKey[0] = '\0';
		if (!BotRson_ParseString(c, szKey, sizeof(szKey)))
		{
			Warning(eDLL_T::SERVER, "[BOT-DIFF] document key does not parse, document rejected\n");
			return false;
		}
		if (!BotRson_Expect(c, ':'))
			return false;

		if (V_stricmp(szKey, "versionNum") == 0)
		{
			bVersion = BotRson_ParseInt(c, nVersion);
			if (!bVersion)
			{
				Warning(eDLL_T::SERVER, "[BOT-DIFF] got invalid versionNum, document rejected\n");
				return false;
			}
		}
		else if (V_stricmp(szKey, "Profiles") == 0)
		{
			if (!BotRson_Expect(c, '['))
			{
				Warning(eDLL_T::SERVER, "[BOT-DIFF] got invalid profiles, document rejected\n");
				return false;
			}
			bProfiles = true;
			char chArray = 0;
			if (!BotRson_Peek(c, chArray))
				return false;
			if (chArray != ']')
			{
				for (;;)
				{
					if (nCount >= BOTDIFF_MAX_PROFILES)
					{
						Warning(eDLL_T::SERVER, "[BOT-DIFF] more than %d profiles, document rejected\n",
							BOTDIFF_MAX_PROFILES);
						return false;
					}
					if (!BotRson_Peek(c, chArray))
						return false;
					if (chArray == ']')
						break;
					if (!BotRson_ParseProfile(c, pProfiles[nCount]))
						return false;
					++nCount;
					if (!BotRson_Peek(c, chArray))
						return false;
					if (chArray == ']')
						break;
					if (chArray != ',')
						return false;
					++c.m_pCur;
				}
			}
			if (!BotRson_Expect(c, ']'))
				return false;
		}
		else if (!BotRson_SkipValue(c, 0))
		{
			return false;
		}

		if (!BotRson_Peek(c, ch))
			return false;
		if (ch == '}')
		{
			++c.m_pCur;
			break;
		}
		if (ch != ',')
			return false;
		++c.m_pCur;
	}

	if (!bProfiles || !bVersion)
	{
		Warning(eDLL_T::SERVER, "[BOT-DIFF] document has no Profiles or no versionNum, document rejected\n");
		return false;
	}
	if (nCount <= 0)
	{
		Warning(eDLL_T::SERVER, "[BOT-DIFF] document has an empty profile list, document rejected\n");
		return false;
	}
	return true;
}

// Weights are probabilities, not a share, so a set whose valid weights sum
// under 1 can leave its tail profiles unreachable. Report, do not normalise.
static void BotDifficulty_WarnWeights(void)
{
	float flSum = 0.0f;
	for (int i = 0; i < s_nProfileCount; ++i)
		flSum += s_profiles[i].m_flWeight;
	if (s_nProfileCount > 1 && flSum < 1.0f)
	{
		Warning(eDLL_T::SERVER,
			"[BOT-DIFF] profile weights sum to %.3f: a profile past that roll never applies\n", flSum);
	}
}

bool BotDifficulty_SetProfileDocument(const char* const pszText, const int nLen, const bool bIsMMR)
{
	if (!pszText || nLen <= 0 || nLen > BOTDIFF_DOC_MAX)
	{
		Warning(eDLL_T::SERVER, "[BOT-DIFF] document size %d rejected\n", nLen);
		return false;
	}

	BotProfileDef_s scratch[BOTDIFF_MAX_PROFILES];
	int nCount = 0;
	int nVersion = 0;
	if (!BotRson_ParseDocument(pszText, scratch, nCount, nVersion))
	{
		Warning(eDLL_T::SERVER, "[BOT-DIFF] document rejected (%d profiles kept)\n", s_nProfileCount);
		return false;
	}

	memcpy(s_profiles, scratch, sizeof(BotProfileDef_s) * static_cast<size_t>(nCount));
	for (int i = 0; i < nCount; ++i)
		s_profiles[i].m_nVersion = nVersion;
	s_nProfileCount = nCount;
	s_state.m_nCurrentProfile = -1;
	s_nMissingKeys = 0;

	if (BotDifficulty_CanLog())
	{
		Msg(eDLL_T::SERVER, "[BOT-DIFF] document %s: %d profiles, version %d\n",
			bIsMMR ? "MMR" : "named", nCount, nVersion);
	}
	BotDifficulty_WarnWeights();
	return true;
}

static bool BotDifficulty_ReadFile(const char* const pszPath, char* const pBuf, const int nBufSize, int& nOut)
{
	nOut = 0;
	if (!pszPath || !pszPath[0])
		return false;
	// The path comes from a convar scripts can set: game-relative files only.
	if (!ModSystem_IsSafeRelativePath(pszPath))
	{
		Warning(eDLL_T::SERVER, "[BOT-DIFF] profile file '%.128s' refused: not a safe relative path\n", pszPath);
		return false;
	}

	FileHandle_t hFile = FileSystem()->Open(pszPath, "rb", "GAME");
	if (!hFile)
		hFile = FileSystem()->Open(pszPath, "rb", "MOD");
	if (!hFile)
		return false;

	const ssize_t nSize = FileSystem()->Size(hFile);
	if (nSize <= 0 || nSize >= nBufSize)
	{
		FileSystem()->Close(hFile);
		return false;
	}
	const ssize_t nRead = FileSystem()->Read(pBuf, nSize, hFile);
	FileSystem()->Close(hFile);
	if (nRead <= 0)
		return false;

	pBuf[nRead] = '\0';
	nOut = static_cast<int>(nRead);
	return true;
}

bool BotDifficulty_ReloadProfiles(void)
{
	const bool bMmr = s_tun_bot_difficulty_use_mmr.GetBool();
	const char* const pszProfile = s_tun_bot_difficulty_profile.GetString();
	const bool bNamed = pszProfile && pszProfile[0];

	BotDifficulty_BuildBuiltins();
	s_state.m_nCurrentProfile = -1;

	if (!bMmr && !bNamed)
		return false;

	const char* const pszPath = bot_difficulty_profiles_file.GetString();
	if (!pszPath || !pszPath[0])
	{
		if (BotDifficulty_CanLog())
			Msg(eDLL_T::SERVER, "[BOT-DIFF] built-in table (%d profiles)\n", s_nProfileCount);
		return false;
	}

	static char s_szDocument[BOTDIFF_DOC_MAX];
	int nLen = 0;
	if (!BotDifficulty_ReadFile(pszPath, s_szDocument, BOTDIFF_DOC_MAX, nLen))
	{
		if (BotDifficulty_CanLog())
			Msg(eDLL_T::SERVER, "[BOT-DIFF] built-in table (%d profiles), %s not readable\n", s_nProfileCount, pszPath);
		return false;
	}

	if (!BotDifficulty_SetProfileDocument(s_szDocument, nLen, bMmr))
		return false;

	if (BotDifficulty_CanLog())
		Msg(eDLL_T::SERVER, "[BOT-DIFF] %d profiles from %s\n", s_nProfileCount, pszPath);
	return true;
}

//-----------------------------------------------------------------------------
// Live profile following (threshold profiles and the per-bot band)
//-----------------------------------------------------------------------------
static void BotDifficulty_ApplyThresholdProfile(void)
{
	if (!s_tun_bot_difficulty_use_profiles.GetBool())
		return;
	if (s_state.m_flRaw == s_state.m_flPreviousDifficulty)
		return;

	const int nIndex = BotDifficulty_BandIndex(s_state.m_flRaw);
	s_state.m_flPreviousDifficulty = s_state.m_flRaw;
	if (nIndex < 0 || nIndex == s_state.m_nDifficultyIndex)
		return;
	s_state.m_nDifficultyIndex = nIndex;
	if (BotDifficulty_CanLog())
	{
		Msg(eDLL_T::SERVER, "[BOT-DIFF] difficulty %.3f -> band %d %s\n",
			s_state.m_flRaw, nIndex, s_profiles[nIndex].m_szName);
	}
	BotDifficulty_ApplyDef(s_profiles[nIndex], nIndex, false);
}

//-----------------------------------------------------------------------------
// Scaling controller
//-----------------------------------------------------------------------------
static float BotDifficulty_HealthRatio(void)
{
	float flMin = 1.0f;
	bool bAny = false;
	for (int i = 0; i < MAX_PLAYERS; ++i)
	{
		if (!BotManager_IsAutoPlayerSlot(i))
			continue;
		float flShield = 0.0f;
		float flHealth = 0.0f;
		if (!BotCombat_GetVitals(i, flShield, flHealth))
			continue;
		flMin = bAny ? Min(flMin, flHealth) : flHealth;
		bAny = true;
	}
	// No sample reads as "nothing hurt": the zeroed record the controller would
	// otherwise read is a fully damaged roster.
	return bAny ? flMin : 1.0f;
}

static float BotDifficulty_BuildSignal(const float flNow, const float flRefresh)
{
	const float flDamageCooldown = Clamp(bot_difficulty_scaling_damage_cooldown.GetFloat(), 0.1f, 600.0f);
	const float flActionCooldown = Clamp(bot_difficulty_scaling_action_cooldown.GetFloat(), 0.0f, 600.0f);
	const float flTimeToMax = Clamp(s_tun_bot_difficulty_time_to_max.GetFloat(), 0.0f, 120.0f);

	// The damage cooldown is a half-life, not a timeout.
	const float flSinceDamage = Max(0.0f, flNow - s_state.m_flLastDamage);
	const float flDamageWeight = 1.0f - (1.0f - BotDifficulty_HealthRatio())
		* expf(-BOTDIFF_LN2 / flDamageCooldown * flSinceDamage);

	// Time only climbs once the last kill or hit is old enough.
	const float flSinceAction = Max(0.0f, flNow - s_state.m_flLastAction);
	const bool bTimeRuns = flSinceAction > flActionCooldown && flSinceDamage > flActionCooldown;
	if (bTimeRuns)
	{
		s_state.m_flTimeAccumulator += flRefresh
			* Clamp(bot_difficulty_scaling_time_velocity.GetFloat(), 0.0f, 10.0f);
	}
	const float flTimeTerm = (flTimeToMax <= 0.0f) ? 0.0f : s_state.m_flTimeAccumulator / (flTimeToMax * 60.0f);

	const int nBots = s_state.m_nMatchBots > 0 ? s_state.m_nMatchBots : 1;
	const float flKillTerm = flDamageWeight * Clamp(bot_difficulty_scaling_kill_factor.GetFloat(), 0.0f, 10.0f)
		* (static_cast<float>(s_state.m_nKills) / static_cast<float>(nBots));

	const float flSignal = flKillTerm
		+ flTimeTerm * Clamp(bot_difficulty_scaling_time_factor.GetFloat(), 0.0f, 10.0f)
		- static_cast<float>(s_state.m_nHurt) * Clamp(bot_difficulty_scaling_hurt_factor.GetFloat(), 0.0f, 10.0f);

	s_state.m_nKills = 0;
	s_state.m_nHurt = 0;

	return Clamp(flSignal, 0.0f, 1.0f);
}

static void BotDifficulty_ScalingTick(const float flNow)
{
	if (!s_state.m_bScaling)
		return;

	const bool bWaitGrounded = bot_difficulty_scaling_wait_grounded.GetBool();
	if (bWaitGrounded && s_state.m_nMatchBots <= 0)
		return;

	// The next tick is due; a level change resets the clock.
	if (s_state.m_flNextUpdate > 0.0f && s_state.m_flNextUpdate >= flNow)
		return;

	const float flMin = Clamp(s_tun_bot_difficulty_min.GetFloat(), 0.001f, 1.0f);
	const float flMax = Clamp(s_tun_bot_difficulty_max.GetFloat(), 0.001f, 1.0f);
	if (flMin != s_state.m_flMin || flMax != s_state.m_flMax)
	{
		s_state.m_flMin = flMin;
		s_state.m_flMax = flMax;
		s_state.m_flPreviousFactor = 0.0f;
		s_state.m_flError = 0.0f;
		s_state.m_flIntegral = 0.0f;
		s_state.m_flTimeAccumulator = 0.0f;
		Warning(eDLL_T::SERVER, "[BOT-DIFF] min/max difficulty changed, resetting the scaling controller\n");
	}

	const float flRefresh = Clamp(bot_difficulty_scaling_refresh.GetFloat(), 0.1f, 10.0f);
	const float flSignal = BotDifficulty_BuildSignal(flNow, flRefresh);

	if (bot_difficulty_scaling_use_pid.GetBool())
	{
		const float flGainP = Clamp(bot_difficulty_scaling_p.GetFloat(), 0.0f, 10.0f);
		const float flGainI = Clamp(bot_difficulty_scaling_i.GetFloat(), 0.0f, 10.0f);
		const float flGainD = Clamp(bot_difficulty_scaling_d.GetFloat(), 0.0f, 10.0f);

		const float flError = flSignal - s_state.m_flPreviousFactor;
		const float flIntegral = (s_state.m_flIntegral + flError * flRefresh) * flGainI;
		float flControl = ((flError - s_state.m_flError) / flRefresh) * flGainD
			+ (flError * flGainP + flIntegral) + s_state.m_flPreviousFactor;
		flControl = Clamp(flControl, 0.0f, 1.0f);

		const float flTarget = Clamp((s_state.m_flMax - s_state.m_flMin) * flControl
			+ s_state.m_flMin + s_state.m_flOffset, 0.0f, 1.0f);

		s_state.m_flError = flError;
		s_state.m_flPreviousFactor = flSignal;
		s_state.m_flIntegral = flIntegral;
		BotDifficulty_SetRaw(Min(Max(flTarget, s_state.m_flMin), s_state.m_flMax));
	}
	else
	{
		const float flTarget = Clamp((s_state.m_flMax - s_state.m_flMin) * flSignal
			+ s_state.m_flMin + s_state.m_flOffset, 0.0f, 1.0f);
		BotDifficulty_SetRaw(Min(Max(flTarget, s_state.m_flMin), s_state.m_flMax));
	}

	s_state.m_flNextUpdate = flNow + flRefresh;
}

//-----------------------------------------------------------------------------
// Alive-count ramp
//-----------------------------------------------------------------------------
static void BotDifficulty_UpdateSpawnedBotCount(const int nDelta)
{
	s_state.m_nAliveBots += nDelta;
	if (s_state.m_nAliveBots < 0)
		s_state.m_nAliveBots = 0;
	if (s_state.m_nMatchBots > 0 && s_state.m_nAliveBots > s_state.m_nMatchBots)
		s_state.m_nAliveBots = s_state.m_nMatchBots;
	if (s_state.m_nMatchBots <= 0 || s_state.m_nOldBotCount == s_state.m_nAliveBots)
		return;

	const float flRatio = static_cast<float>(s_state.m_nAliveBots) / static_cast<float>(s_state.m_nMatchBots);
	s_state.m_flDynamicValue = Clamp(flRatio * (s_state.m_flMin - s_state.m_flMax) + s_state.m_flMax, 0.0f, 1.0f);
	s_state.m_nOldBotCount = s_state.m_nAliveBots;

	if (!BotDifficulty_GetGameplayMode() || !s_state.m_bDynamic)
		return;
	if (BotDifficulty_CanLog())
	{
		Msg(eDLL_T::SERVER, "[BOT-DIFF] dynamic alive=%d/%d value=%.3f\n",
			s_state.m_nAliveBots, s_state.m_nMatchBots, s_state.m_flDynamicValue);
	}
	BotDifficulty_SetRaw(s_state.m_flDynamicValue);
}

//-----------------------------------------------------------------------------
// Per-autoplayer difficulty
//-----------------------------------------------------------------------------
float BotDifficulty_GetAgent(const int nSlot)
{
	if (nSlot < 0 || nSlot >= MAX_PLAYERS || !BotManager_IsAutoPlayerSlot(nSlot))
		return -1.0f;
	if (!s_state.m_bGranular)
		return BotDifficulty_GetRaw();
	return BotCombat_GetSkill(nSlot);
}

bool BotDifficulty_SetAgent(const int nSlot, const float flValue)
{
	if (nSlot < 0 || nSlot >= MAX_PLAYERS || !IsFinite(flValue))
		return false;
	if (!BotManager_IsAutoPlayerSlot(nSlot))
		return false;

	CPlayer* const pPlayer = reinterpret_cast<CPlayer*>(UTIL_PlayerByIndex(nSlot + 1));
	if (!pPlayer)
		return false;

	BotCombat_SetSkill(pPlayer, Clamp(flValue, 0.001f, 1.0f));

	if (!s_state.m_bGranular)
	{
		bot_difficulty_use_granular.SetValue(1);
		s_state.m_bGranular = true;
	}
	if (s_state.m_bScaling || s_state.m_bDynamic)
	{
		Warning(eDLL_T::SERVER,
			"[BOT-DIFF] granular difficulty on, scaling and dynamic off: they would fight the value\n");
		bot_difficulty_use_scaling.SetValue(0);
		bot_difficulty_use_dynamic.SetValue(0);
		s_state.m_bScaling = false;
		s_state.m_bDynamic = false;
	}
	return true;
}

void BotDifficulty_SetSquad(const int nTeam, const float flValue)
{
	if (!IsFinite(flValue))
		return;
	for (int i = 0; i < MAX_PLAYERS; ++i)
	{
		if (!BotManager_IsAutoPlayerSlot(i))
			continue;
		CPlayer* const pPlayer = reinterpret_cast<CPlayer*>(UTIL_PlayerByIndex(i + 1));
		if (!pPlayer || !pPlayer->IsConnected() || pPlayer->GetTeamNum() != nTeam)
			continue;
		BotDifficulty_SetAgent(i, flValue);
	}
}

int BotDifficulty_GetAgentCount(void)
{
	return BotManager_GetAutoPlayerCount();
}

int BotDifficulty_GetAliveCount(void)
{
	return s_state.m_nAliveBots;
}

//-----------------------------------------------------------------------------
// AFK takeover
//-----------------------------------------------------------------------------
float BotDifficulty_GetAFKTakeover(void)
{
	return bot_afk_takeover.GetFloat();
}

bool BotDifficulty_ShouldTakeoverAFK(const float flInactivity)
{
	const float flThreshold = BotDifficulty_GetAFKTakeover();
	if (flThreshold < 0.0f)
		return false;
	if (flThreshold >= BOTDIFF_AFK_IMMEDIATE)
		return flInactivity > flThreshold;
	// Any positive threshold under half a second means "at once".
	return true;
}

static float s_flClientIdle[MAX_PLAYERS];
static bool  s_bClientAfk[MAX_PLAYERS];

static void BotDifficulty_AfkSweep(const float flInterval)
{
	if (BotDifficulty_GetAFKTakeover() < 0.0f || !g_pServer || !g_ServerGlobalVariables)
		return;

	const int nMaxClients = g_ServerGlobalVariables->maxClients < MAX_PLAYERS
		? g_ServerGlobalVariables->maxClients : MAX_PLAYERS;
	for (int i = 0; i < nMaxClients; ++i)
	{
		const CClient* const pClient = g_pServer->GetClient(i);
		if (!pClient || !pClient->IsConnected() || pClient->IsFakeClient())
		{
			s_flClientIdle[i] = 0.0f;
			s_bClientAfk[i] = false;
			continue;
		}

		const CPlayer* const pPlayer = reinterpret_cast<const CPlayer*>(UTIL_PlayerByIndex(i + 1));
		if (!pPlayer || !pPlayer->HasCurrentUserCommand())
			continue;
		const CUserCmd* const pCmd = pPlayer->GetCurrentUserCommand();
		if (!pCmd)
			continue;

		const bool bInput = pCmd->buttons != 0 || pCmd->forwardmove != 0.0f
			|| pCmd->sidemove != 0.0f || pCmd->upmove != 0.0f;
		if (bInput)
		{
			if (s_bClientAfk[i])
			{
				// The first real input hands the slot back.
				s_bClientAfk[i] = false;
				if (BotDifficulty_CanLog())
					Msg(eDLL_T::SERVER, "[BOT-DIFF] afk release slot=%d\n", i);
			}
			s_flClientIdle[i] = 0.0f;
			continue;
		}

		s_flClientIdle[i] += flInterval;
		if (s_bClientAfk[i] || !BotDifficulty_ShouldTakeoverAFK(s_flClientIdle[i]))
			continue;

		s_bClientAfk[i] = true;
		Warning(eDLL_T::SERVER, "[BOT-DIFF] afk takeover slot=%d after %.1f s\n", i, s_flClientIdle[i]);
		if (!s_state.m_bAfkStubLogged)
		{
			s_state.m_bAfkStubLogged = true;
			Warning(eDLL_T::SERVER, "[BOT-STUB] afk takeover marks the slot only: driving a non-fake "
				"client's commands is outside the bots module\n");
		}
	}
}

//-----------------------------------------------------------------------------
// Feedback
//-----------------------------------------------------------------------------
void BotDifficulty_NotifyKill(const int nSlot)
{
	(void)nSlot;
	if (!s_state.m_bScaling)
		return;
	++s_state.m_nKills;
	BotDifficulty_NotifyAction();
}

void BotDifficulty_NotifyHurt(const int nSlot)
{
	(void)nSlot;
	if (!s_state.m_bScaling)
		return;
	++s_state.m_nHurt;
	s_state.m_flLastDamage = gpGlobals ? gpGlobals->curTime : 0.0f;
	BotDifficulty_NotifyAction();
}

void BotDifficulty_NotifyAction(void)
{
	s_state.m_flLastAction = gpGlobals ? gpGlobals->curTime : 0.0f;
}

void BotDifficulty_NotifySpawned(void)
{
	if (s_state.m_nMatchBots <= 0)
	{
		s_state.m_nMatchBots = BotManager_GetAutoPlayerCount();
		s_state.m_nAliveBots = 0;
		s_state.m_nOldBotCount = 0;
	}
	BotDifficulty_UpdateSpawnedBotCount(1);
}

void BotDifficulty_NotifyDespawned(void)
{
	BotDifficulty_UpdateSpawnedBotCount(-1);
}

//-----------------------------------------------------------------------------
// Lifecycle
//-----------------------------------------------------------------------------
void BotDifficulty_Init(void)
{
	memset(&s_state, 0, sizeof(s_state));
	memset(s_flClientIdle, 0, sizeof(s_flClientIdle));
	memset(s_bClientAfk, 0, sizeof(s_bClientAfk));
	s_state.m_nCurrentProfile = -1;
	s_state.m_nDifficultyIndex = -1;
	s_state.m_flPreviousDifficulty = -1.0f;
	s_state.m_flBaseline = 0.0f;
	s_state.m_bInitialised = false;
	BotDifficulty_SetStateFromConvars();
	s_state.m_flRaw = Clamp(s_tun_bot_difficulty.GetFloat(), 0.001f, 1.0f);
	BotDifficulty_BuildBuiltins();
}

void BotDifficulty_Shutdown(void)
{
	BotDifficulty_Init();
	s_nMissingKeys = 0;
	BotProfile_ResetWrites();
}

static void BotDifficulty_StartLevel(void)
{
	BotDifficulty_Init();

	const bool bScaling = s_tun_bot_difficulty_use_scaling.GetBool();
	const bool bDynamic = s_tun_bot_difficulty_use_dynamic.GetBool();
	BotDifficulty_SetStateFromConvars();

	// The two systems move the same number, so only one may run.
	if (bScaling && bDynamic)
	{
		Warning(eDLL_T::SERVER, "[BOT-DIFF] scaling and dynamic difficulty both on, dynamic stays off\n");
		bot_difficulty_use_dynamic.SetValue(0);
		s_state.m_bDynamic = false;
	}

	// Either controller starts from the lower bound and climbs.
	if (s_state.m_bScaling || s_state.m_bDynamic)
	{
		BotDifficulty_SetRaw(s_state.m_flMin);
		s_state.m_flBaseline = s_state.m_flMin;
	}

	BotDifficulty_ReloadProfiles();

	// The pinned profile wins over the playlist value, which wins over the default.
	const char* const pszProfile = s_tun_bot_difficulty_profile.GetString();
	if (pszProfile && pszProfile[0])
		BotDifficulty_ApplyProfileByName(pszProfile);

	if (BotDifficulty_CanLog())
	{
		Msg(eDLL_T::SERVER, "[BOT-DIFF] init raw=%.3f min=%.3f max=%.3f profiles=%d scaling=%d dynamic=%d mmr=%d\n",
			s_state.m_flRaw, s_state.m_flMin, s_state.m_flMax, s_nProfileCount,
			s_state.m_bScaling ? 1 : 0, s_state.m_bDynamic ? 1 : 0,
			s_tun_bot_difficulty_use_mmr.GetBool() ? 1 : 0);
	}

	s_state.m_bInitialised = true;
}

void BotDifficulty_Think(void)
{
	if (!s_state.m_bInitialised)
		BotDifficulty_StartLevel();

	BotDifficulty_SetStateFromConvars();
	const float flNow = gpGlobals ? gpGlobals->curTime : 0.0f;

	// A profile named on the convar or its playlist key applies once.
	if (flNow >= s_state.m_flNextProfileCheck)
	{
		s_state.m_flNextProfileCheck = flNow + BOTDIFF_PROFILE_CHECK;
		const char* const pszProfile = s_tun_bot_difficulty_profile.GetString();
		if (pszProfile && pszProfile[0] && V_strcmp(pszProfile, s_state.m_szAppliedProfile) != 0)
			BotDifficulty_ApplyProfileByName(pszProfile);
	}

	if (s_state.m_bScaling)
		BotDifficulty_ScalingTick(flNow);

	BotDifficulty_ApplyThresholdProfile();

	if (s_state.m_flNextAfkCheck <= flNow)
	{
		s_state.m_flNextAfkCheck = flNow + BOTDIFF_AFK_CHECK;
		BotDifficulty_AfkSweep(BOTDIFF_AFK_CHECK);
	}
}
