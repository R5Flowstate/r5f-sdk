//=============================================================================//
//
// Purpose: Perception, target choice and fire control for server-driven bots.
//
//=============================================================================//
#include "core/stdafx.h"
#include "tier0/dbg.h"
#include "tier0/threadtools.h"
#include "tier1/cvar.h"
#include "mathlib/mathlib.h"
#include "common/protocol.h"
#include "game/server/player.h"
#include "game/server/util_server.h"
#include "game/server/bot_cmd.h"
#include "game/server/bot_buttons.h"
#include "public/game/shared/in_buttons.h"
#include "game/server/headglitch_detect.h"
#include "public/cmodel.h"
#include "public/bspflags.h"
#include "public/const.h"
#include "public/engine/IEngineTrace.h"
#include "common/global.h"
#include "engine/enginetrace.h"
#include "bot_tunable.h"
#include "bot_manager.h"
#include "bot_nav.h"
#include "bot_aim.h"
#include "bot_abilities.h"
#include "bot_tasks.h"
#include "game/shared/sdk_entity_state.h"
#include "game/shared/dt_extend.h"
#include "bot_combat.h"

static ConVar bot_difficulty_profiles("bot_difficulty_profiles", "bot,gamer,gfuel-enjoyer,bald-wraith-main", FCVAR_RELEASE,
	"Profiles dealt out evenly (comma list): a new autoplayer gets the one the fewest current autoplayers have, with a difficulty inside that profile's band. Empty = random difficulty in bot_difficulty_min..max.");
static ConVar bot_strafe_press_min("bot_strafe_press_min", "0.0", FCVAR_RELEASE,
	"Shortest strafe leg in seconds; 0 leaves the value to the difficulty profile's band.", true, 0.f, true, 3.f);
static ConVar bot_strafe_press_max("bot_strafe_press_max", "0.0", FCVAR_RELEASE,
	"Longest strafe leg in seconds; 0 turns strafing off, leaving the profile's band in charge.", true, 0.f, true, 3.f);
static ConVar bot_crouch_probability("bot_crouch_probability", "0.0", FCVAR_RELEASE,
	"Chance a strafe leg is a crouched leg.", true, 0.f, true, 1.f);
static ConVar bot_crouch_duration("bot_crouch_duration", "1.0", FCVAR_RELEASE,
	"Seconds a crouched strafe leg lasts.", true, 0.f, true, 3.f);
static ConVar bot_sight_range("bot_sight_range", "7874.0195", FCVAR_RELEASE,
	"How far an autoplayer looks for enemies.", true, 500.f, true, 30000.f);
static ConVar bot_los_traces_per_frame("bot_los_traces_per_frame", "128", FCVAR_RELEASE,
	"Cover-line traces the bot system may issue in one server frame.", true, 4.f, true, 256.f);
static ConVar bot_engage_scale("bot_engage_scale", "0.75", FCVAR_RELEASE,
	"Share of a weapon's range at which autoplayers start shooting.", true, 0.05f, true, 1.f);
static ConVar bot_combat_log("bot_combat_log", "0", FCVAR_DEVELOPMENTONLY,
	"Log [BOT-COMBAT] at most once per autoplayer per second.");

static ConVar bot_sight_fov("bot_sight_fov", "180", FCVAR_RELEASE,
	"Field of view in degrees an autoplayer spots enemies in; 360 sees all around.", true, 10.f, true, 360.f);
static ConVar bot_lof_reaction("bot_lof_reaction", "0.1", FCVAR_RELEASE,
	"Seconds an enemy must stay in line of sight before an autoplayer engages.", true, 0.f, true, 3.f);
static ConVar bot_target_min_switch("bot_target_min_switch", "3.0", FCVAR_RELEASE,
	"Seconds an autoplayer keeps its target before it may switch to a better one.", true, 0.f, true, 30.f);
static ConVar bot_target_chase_duration("bot_target_chase_duration", "10", FCVAR_RELEASE,
	"Seconds an autoplayer remembers a target it lost sight of.", true, 0.f, true, 60.f);
static ConVar bot_target_lost_pursue_duration("bot_target_lost_pursue_duration", "7.0", FCVAR_RELEASE,
	"Seconds an autoplayer walks to where it last saw a lost target before giving the target up.", true, 0.f, true, 60.f);
static ConVar bot_target_scan_cooldown("bot_target_scan_cooldown", "0.2", FCVAR_RELEASE,
	"Seconds between two target scans of the same autoplayer.", true, 0.f, true, 5.f);
static ConVar bot_bot_on_bot_difficulty("bot_bot_on_bot_difficulty", "0.11", FCVAR_RELEASE,
	"Aim difficulty an autoplayer uses when its target is another bot; negative keeps its own.", true, -1.f, true, 1.f);
static ConVar bot_human_pity_timer("bot_human_pity_timer", "0", FCVAR_RELEASE,
	"Seconds an autoplayer waits before hitting a human at or below half health; 0 leaves the value to the difficulty profile.",
	true, 0.f, true, 600.f);
static ConVar bot_suppressive_fire_enabled("bot_suppressive_fire_enabled", "1", FCVAR_RELEASE,
	"Autoplayers that lose sight of a human keep shooting where they saw them instead of chasing: 0 off, 1 when the difficulty profile has it, 2 every autoplayer.",
	true, 0.f, true, 2.f);
static ConVar bot_suppressive_fire_time_threshold("bot_suppressive_fire_time_threshold", "60", FCVAR_RELEASE,
	"Seconds of suppressive fire before an autoplayer resumes the chase.", true, 0.f, true, 600.f);
static ConVar bot_suppressive_fire_timeout("bot_suppressive_fire_timeout", "180", FCVAR_RELEASE,
	"Seconds on one human target after which an autoplayer no longer uses suppressive fire on it.", true, 0.f, true, 1200.f);
static ConVar bot_ignore_humans("bot_ignore_humans", "0", FCVAR_RELEASE,
	"Autoplayers never target human players, not even when shot by one (retail IgnoreHumanPlayers).");
static ConVar bot_use_cover_system("bot_use_cover_system", "1", FCVAR_RELEASE,
	"Autoplayers fall back to cover during a fight, reload or heal there, then peek out again.");
static ConVar bot_cover_refresh_time("bot_cover_refresh_time", "8.0", FCVAR_RELEASE,
	"Seconds after a cover search before an autoplayer treats that cover as stale and looks again.", true, 0.f, true, 600.f);
static ConVar bot_evade_crouch_prob("bot_evade_crouch_prob", "0.0", FCVAR_RELEASE,
	"Chance an autoplayer crouches instead of jumping when it takes fire.", true, 0.f, true, 1.f);
static BotTunable s_tun_bot_difficulty_profiles(bot_difficulty_profiles);
static BotTunable s_tun_bot_strafe_press_min(bot_strafe_press_min, "ap_min_strafe_press_time");
static BotTunable s_tun_bot_strafe_press_max(bot_strafe_press_max, "ap_max_strafe_press_time");
static BotTunable s_tun_bot_crouch_probability(bot_crouch_probability, "ap_crouch_probability");
static BotTunable s_tun_bot_crouch_duration(bot_crouch_duration, "ap_crouch_duration");
static BotTunable s_tun_bot_sight_range(bot_sight_range);
static BotTunable s_tun_bot_los_traces_per_frame(bot_los_traces_per_frame);
static BotTunable s_tun_bot_engage_scale(bot_engage_scale);
static BotTunable s_tun_bot_sight_fov(bot_sight_fov);
static BotTunable s_tun_bot_lof_reaction(bot_lof_reaction);
static BotTunable s_tun_bot_target_min_switch(bot_target_min_switch);
static BotTunable s_tun_bot_target_chase_duration(bot_target_chase_duration);
static BotTunable s_tun_bot_target_lost_pursue_duration(bot_target_lost_pursue_duration);
static BotTunable s_tun_bot_target_scan_cooldown(bot_target_scan_cooldown);
static BotTunable s_tun_bot_bot_on_bot_difficulty(bot_bot_on_bot_difficulty);
static BotTunable s_tun_bot_human_pity_timer(bot_human_pity_timer);
static BotTunable s_tun_bot_suppressive_fire_enabled(bot_suppressive_fire_enabled);
static BotTunable s_tun_bot_suppressive_fire_time_threshold(bot_suppressive_fire_time_threshold);
static BotTunable s_tun_bot_suppressive_fire_timeout(bot_suppressive_fire_timeout);
static BotTunable s_tun_bot_use_cover_system(bot_use_cover_system);
static BotTunable s_tun_bot_cover_refresh_time(bot_cover_refresh_time, "ap_cover_refresh_time");
static BotTunable s_tun_bot_evade_crouch_prob(bot_evade_crouch_prob);
static BotTunable s_tun_bot_ignore_humans(bot_ignore_humans);

// Off by default: the script brain owns weapon choice (AP_PickBestWeapon) and two pickers fight.
static ConVar bot_auto_weapon_swap("bot_auto_weapon_swap", "0", FCVAR_RELEASE,
	"Autoplayers switch to the weapon that fits the range of the fight, and to one that still has rounds.");
static ConVar bot_force_use_weapon("bot_force_use_weapon", "0", FCVAR_RELEASE,
	"Autoplayers always hold the weapon whose type is bot_force_use_weapon_id.");
static ConVar bot_force_use_weapon_id("bot_force_use_weapon_id", "0", FCVAR_RELEASE,
	"Weapon type to force: 1 rifle, 5 lmg, 7 shotgun, 8 sniper, 9 sidearm, 10 melee, 25 launcher, 26 throwable.",
	true, 0.f, true, 32.f);
static ConVar bot_random_weapon_swap_interval("bot_random_weapon_swap_interval", "-1", FCVAR_RELEASE,
	"Seconds between random weapon switches; below 1 turns the random switch off.", true, -1.f, true, 600.f);
static ConVar bot_weapon_swap_primary_probability("bot_weapon_swap_primary_probability", "0.85", FCVAR_RELEASE,
	"Roll that decides a random switch goes past the first weapon; at 0.85 it almost always picks the first.",
	true, 0.f, true, 1.f);
static ConVar bot_auto_reload("bot_auto_reload", "1", FCVAR_RELEASE,
	"Autoplayers reload a weapon that is not full while they have rounds in reserve.");
static ConVar bot_combat_reload("bot_combat_reload", "1", FCVAR_RELEASE,
	"Reload during a fight too; when off an autoplayer only reloads with no target and no line of fire.");
static ConVar bot_use_cycle_firing_mode("bot_use_cycle_firing_mode", "0", FCVAR_RELEASE,
	"Autoplayers cycle their weapon's firing mode on a cooldown.");
static ConVar bot_cycle_firing_mode_cooldown("bot_cycle_firing_mode_cooldown", "90", FCVAR_RELEASE,
	"Seconds between two firing-mode cycles.", true, 0.f, true, 600.f);
static ConVar bot_use_cycle_scope_mode("bot_use_cycle_scope_mode", "0", FCVAR_RELEASE,
	"Autoplayers cycle their scope mode on a cooldown while zoomed.");
static ConVar bot_cycle_scope_mode_cooldown("bot_cycle_scope_mode_cooldown", "9", FCVAR_RELEASE,
	"Seconds between two scope-mode cycles.", true, 0.f, true, 600.f);
static ConVar bot_use_weapon_weights("bot_use_weapon_weights", "0", FCVAR_RELEASE,
	"Triggers split between the gun and the ability slots by weight instead of firing the gun every time.");
static ConVar bot_default_weapon_weight("bot_default_weapon_weight", "87", FCVAR_RELEASE,
	"Weight of a plain trigger pull when weapon weights are on.", true, 0.f, true, 1000.f);
static ConVar bot_weapon_weight_slot1("bot_weapon_weight_slot1", "0", FCVAR_RELEASE,
	"Weight of ability slot 1 when weapon weights are on.", true, 0.f, true, 1000.f);
static ConVar bot_weapon_weight_slot2("bot_weapon_weight_slot2", "0", FCVAR_RELEASE,
	"Weight of ability slot 2 when weapon weights are on.", true, 0.f, true, 1000.f);
static ConVar bot_weapon_weight_slot3("bot_weapon_weight_slot3", "0", FCVAR_RELEASE,
	"Weight of ability slot 3 when weapon weights are on.", true, 0.f, true, 1000.f);
static ConVar bot_weapon_weight_slot4("bot_weapon_weight_slot4", "0", FCVAR_RELEASE,
	"Weight of ability slot 4 when weapon weights are on.", true, 0.f, true, 1000.f);
static ConVar bot_weapon_weight_slot5("bot_weapon_weight_slot5", "0", FCVAR_RELEASE,
	"Weight of ability slot 5 when weapon weights are on.", true, 0.f, true, 1000.f);
static ConVar bot_weapon_weights_cooldown("bot_weapon_weights_cooldown", "3.0", FCVAR_RELEASE,
	"Seconds after an ability slot won the roll before the next roll may pick one.", true, 0.f, true, 60.f);
static ConVar bot_enable_combat_evasive("bot_enable_combat_evasive", "1", FCVAR_RELEASE,
	"Autoplayers strafe and crouch while they have a target in a valid line of fire.");
static ConVar bot_evasive_invert_strafe_min("bot_evasive_invert_strafe_min", "0.0", FCVAR_RELEASE,
	"Shortest strafe window while evading; 0 with the max at 0 turns strafe inversion off.", true, 0.f, true, 10.f);
static ConVar bot_evasive_invert_strafe_max("bot_evasive_invert_strafe_max", "0.0", FCVAR_RELEASE,
	"Longest strafe window while evading; above 0 turns strafe inversion on.", true, 0.f, true, 10.f);
static ConVar bot_evasive_crouch_probability("bot_evasive_crouch_probability", "0.0", FCVAR_RELEASE,
	"Chance an autoplayer crouches for one window while evading.", true, 0.f, true, 1.f);
static ConVar bot_evasive_crouch_duration("bot_evasive_crouch_duration", "1.0", FCVAR_RELEASE,
	"Length of one evasive crouch window.", true, 0.1f, true, 10.f);
// Off by default: Apex players have no prone stance and BOTBTN_PRONE is not a verified dedi bit.
static ConVar bot_combat_use_prone("bot_combat_use_prone", "0", FCVAR_RELEASE,
	"Autoplayers lie down to shoot from a held position when their weapon reaches.");
static ConVar bot_prone_cooldown("bot_prone_cooldown", "3.0", FCVAR_RELEASE,
	"Seconds between two prone toggles.", true, 0.f, true, 60.f);
static ConVar bot_allow_forced_fire("bot_allow_forced_fire", "0", FCVAR_RELEASE,
	"Autoplayers fire a burst at a target they cannot shoot, one every 5 to 60 seconds.");
static ConVar bot_force_fire_time_min("bot_force_fire_time_min", "5.0", FCVAR_RELEASE,
	"Shortest gap between two forced-fire bursts.", true, 0.1f, true, 600.f);
static ConVar bot_force_fire_time_max("bot_force_fire_time_max", "60.0", FCVAR_RELEASE,
	"Longest gap between two forced-fire bursts.", true, 0.1f, true, 600.f);
static ConVar bot_attacking_ability_left_probability("bot_attacking_ability_left_probability", "0.4", FCVAR_RELEASE,
	"Chance per combat update of opening the left attacking-ability window.", true, 0.f, true, 1.f);
static ConVar bot_attacking_ability_left_duration("bot_attacking_ability_left_duration", "6.0", FCVAR_RELEASE,
	"Seconds the left attacking-ability window stays open.", true, 0.f, true, 60.f);
static ConVar bot_attacking_ability_middle_probability("bot_attacking_ability_middle_probability", "0.4", FCVAR_RELEASE,
	"Chance per combat update of opening the middle attacking-ability window.", true, 0.f, true, 1.f);
static ConVar bot_attacking_ability_middle_duration("bot_attacking_ability_middle_duration", "6.0", FCVAR_RELEASE,
	"Seconds the middle attacking-ability window stays open.", true, 0.f, true, 60.f);
static ConVar bot_attacking_ability_right_probability("bot_attacking_ability_right_probability", "0.4", FCVAR_RELEASE,
	"Chance per combat update of opening the right attacking-ability window.", true, 0.f, true, 1.f);
static ConVar bot_attacking_ability_right_duration("bot_attacking_ability_right_duration", "6.0", FCVAR_RELEASE,
	"Seconds the right attacking-ability window stays open.", true, 0.f, true, 60.f);
static ConVar bot_target_tracker_capacity("bot_target_tracker_capacity", "64", FCVAR_RELEASE,
	"Targets one autoplayer tracks at once; beyond this it keeps the closest.", true, 8.f, true, 128.f);
static ConVar bot_target_tracker_limit_assert("bot_target_tracker_limit_assert", "1", FCVAR_DEVELOPMENTONLY,
	"Assert once when the game-wide target table passes its hard limit (128 entries).");

static BotTunable s_tun_bot_auto_weapon_swap(bot_auto_weapon_swap);
static BotTunable s_tun_bot_force_use_weapon(bot_force_use_weapon);
static BotTunable s_tun_bot_force_use_weapon_id(bot_force_use_weapon_id);
static BotTunable s_tun_bot_random_weapon_swap_interval(bot_random_weapon_swap_interval);
static BotTunable s_tun_bot_weapon_swap_primary_probability(bot_weapon_swap_primary_probability);
static BotTunable s_tun_bot_auto_reload(bot_auto_reload);
static BotTunable s_tun_bot_combat_reload(bot_combat_reload);
static BotTunable s_tun_bot_use_cycle_firing_mode(bot_use_cycle_firing_mode);
static BotTunable s_tun_bot_cycle_firing_mode_cooldown(bot_cycle_firing_mode_cooldown);
static BotTunable s_tun_bot_use_cycle_scope_mode(bot_use_cycle_scope_mode);
static BotTunable s_tun_bot_cycle_scope_mode_cooldown(bot_cycle_scope_mode_cooldown);
static BotTunable s_tun_bot_use_weapon_weights(bot_use_weapon_weights);
static BotTunable s_tun_bot_default_weapon_weight(bot_default_weapon_weight);
static BotTunable s_tun_bot_weapon_weight_slot1(bot_weapon_weight_slot1);
static BotTunable s_tun_bot_weapon_weight_slot2(bot_weapon_weight_slot2);
static BotTunable s_tun_bot_weapon_weight_slot3(bot_weapon_weight_slot3);
static BotTunable s_tun_bot_weapon_weight_slot4(bot_weapon_weight_slot4);
static BotTunable s_tun_bot_weapon_weight_slot5(bot_weapon_weight_slot5);
static BotTunable s_tun_bot_weapon_weights_cooldown(bot_weapon_weights_cooldown);
static BotTunable s_tun_bot_enable_combat_evasive(bot_enable_combat_evasive);
static BotTunable s_tun_bot_evasive_invert_strafe_min(bot_evasive_invert_strafe_min);
static BotTunable s_tun_bot_evasive_invert_strafe_max(bot_evasive_invert_strafe_max);
static BotTunable s_tun_bot_evasive_crouch_probability(bot_evasive_crouch_probability);
static BotTunable s_tun_bot_evasive_crouch_duration(bot_evasive_crouch_duration);
static BotTunable s_tun_bot_combat_use_prone(bot_combat_use_prone);
static BotTunable s_tun_bot_prone_cooldown(bot_prone_cooldown);
static BotTunable s_tun_bot_allow_forced_fire(bot_allow_forced_fire);
static BotTunable s_tun_bot_force_fire_time_min(bot_force_fire_time_min);
static BotTunable s_tun_bot_force_fire_time_max(bot_force_fire_time_max);
static BotTunable s_tun_bot_attacking_ability_left_probability(bot_attacking_ability_left_probability);
static BotTunable s_tun_bot_attacking_ability_left_duration(bot_attacking_ability_left_duration);
static BotTunable s_tun_bot_attacking_ability_middle_probability(bot_attacking_ability_middle_probability);
static BotTunable s_tun_bot_attacking_ability_middle_duration(bot_attacking_ability_middle_duration);
static BotTunable s_tun_bot_attacking_ability_right_probability(bot_attacking_ability_right_probability);
static BotTunable s_tun_bot_attacking_ability_right_duration(bot_attacking_ability_right_duration);
static BotTunable s_tun_bot_target_tracker_capacity(bot_target_tracker_capacity);
static BotTunable s_tun_bot_target_tracker_limit_assert(bot_target_tracker_limit_assert);

static constexpr float BOTCOMBAT_SHOT_WINDOW = 3.0f;
static constexpr float BOTCOMBAT_CHEST_Z = 30.0f;
// A sight result this old is no sight: a trace skipped for budget used to keep
// the last YES, and bots aimed and shot at targets long gone behind walls.
static constexpr float BOTCOMBAT_LOS_STALE = 0.25f;
// Sight lost this briefly keeps the engagement (aim, legs, reaction); the
// trigger still needs real sight.
static constexpr float BOTCOMBAT_LOS_GRACE = 0.8f;
// A better target must score this much higher to take over: squads of similar
// targets made bots hop between them and restart their aim every time.
static constexpr float BOTCOMBAT_SWITCH_MARGIN = 1.5f;
static constexpr float BOTCOMBAT_CHARGE_SLACK = 0.15f;    // held past the charge so the shot goes
static constexpr float BOTCOMBAT_CHARGE_RELEASE = 0.25f;  // let go before the next charge (the Bow fires on release)
// What stops bullets. CONTENTS_SOLID alone missed the bullet-clip walls that
// make up much of the map: bots saw, aimed and shot through them.
static constexpr unsigned int BOTCOMBAT_SIGHT_MASK = CONTENTS_SOLID | CONTENTS_MOVEABLE | CONTENTS_BULLETCLIP;
static constexpr float BOTCOMBAT_AIM_DROP = 22.0f;
static constexpr float BOTCOMBAT_LOG_INTERVAL = 1.0f;
static constexpr float BOTCOMBAT_METERS = 39.370098f;
static constexpr float BOTCOMBAT_MELEE_DIST = 98.425247f;     // 2.5 m
static constexpr float BOTCOMBAT_MELEE_INTERVAL = 10.0f;
static constexpr float BOTCOMBAT_OPTIMAL_DIST = 393.70099f;   // 10 m
static constexpr float BOTCOMBAT_EVADE_JUMP_PROB = 0.15f;
static constexpr float BOTCOMBAT_EVADE_CROUCH_TIME = 1.0f;
static constexpr float BOTCOMBAT_EVADE_COOLDOWN = 1.0f;
static constexpr float BOTCOMBAT_PITY_HEALTH = 0.5f;
static constexpr float BOTCOMBAT_HEALTH_FRESH = 2.0f;
static constexpr float BOTCOMBAT_VITALS_FRESH = 3.0f;
static constexpr float BOTCOMBAT_SUPPRESS_AIM_Z = 48.0f;
static constexpr float BOTCOMBAT_COVER_SEEK_MIN = 20.0f;
static constexpr float BOTCOMBAT_COVER_SEEK_MAX = 30.0f;
static constexpr float BOTCOMBAT_COVER_SWITCH_MIN = 10.0f;
static constexpr float BOTCOMBAT_COVER_SWITCH_MAX = 20.0f;
static constexpr float BOTCOMBAT_COVER_HOLD_MIN = 3.0f;
static constexpr float BOTCOMBAT_COVER_HOLD_MAX = 5.0f;
static constexpr float BOTCOMBAT_COVER_HOLD_CAP = 10.0f;
static constexpr float BOTCOMBAT_COVER_GO_TIMEOUT = 4.0f;
static constexpr float BOTCOMBAT_COVER_RADIUS = 472.44118f;      // 12 m
static constexpr float BOTCOMBAT_COVER_MIN_STEP = 78.740196f;    // 2 m
static constexpr float BOTCOMBAT_COVER_MAX_STEP = 590.55145f;    // 15 m
static constexpr float BOTCOMBAT_COVER_MAX_RISE = 118.11029f;    // 3 m
static constexpr float BOTCOMBAT_COVER_HEAD_Z = 60.0f;
static constexpr float BOTCOMBAT_COVER_ARRIVE = 29.527573f;      // 0.75 m
static constexpr float BOTCOMBAT_COVER_MIN_TARGET = 236.22058f;  // 6 m: closer than this, fight it out
static constexpr float BOTCOMBAT_COVER_BREAK = 314.96078f;       // 8 m: an enemy this close in sight ends cover
static constexpr float BOTCOMBAT_COVER_HURT_HEALTH = 0.6f;
static constexpr int   BOTCOMBAT_COVER_SAMPLES = 6;
static constexpr int   BOTCOMBAT_MAX_PROFILES = 32;
// A target that dies this soon after this bot hit it counts as its kill.
static constexpr float BOTCOMBAT_KILL_WINDOW = 5.0f;
static constexpr int BOTCOVER_NONE = 0;
static constexpr int BOTCOVER_GOING = 1;
static constexpr int BOTCOVER_HOLD = 2;
static constexpr int BOTLOS_SKIP = 0;
static constexpr int BOTLOS_NO = 1;
static constexpr int BOTLOS_YES = 2;

// Behaviour settings a difficulty profile writes live. A key no profile and no
// playlist names falls back to the band for the autoplayer's difficulty.
static BotTunable* const s_keyTunables[BOTPROFILE_COUNT] =
{
	nullptr,                      // BOTPROFILE_RAW_DIFFICULTY
	&s_tun_bot_strafe_press_min,
	&s_tun_bot_strafe_press_max,
	&s_tun_bot_crouch_probability,
	&s_tun_bot_crouch_duration,
	&s_tun_bot_suppressive_fire_enabled,
	&s_tun_bot_human_pity_timer,
	&s_tun_bot_suppressive_fire_time_threshold,
	&s_tun_bot_suppressive_fire_timeout,
	nullptr,                      // BOTPROFILE_USE_DYNAMIC
};

static const float s_flKeyDefault[BOTPROFILE_COUNT] =
{
	0.2f,   // BOTPROFILE_RAW_DIFFICULTY
	0.0f,   // BOTPROFILE_STRAFE_PRESS_MIN
	0.0f,   // BOTPROFILE_STRAFE_PRESS_MAX
	0.0f,   // BOTPROFILE_CROUCH_PROBABILITY
	1.0f,   // BOTPROFILE_CROUCH_DURATION
	1.0f,   // BOTPROFILE_SUPPRESSIVE_FIRE
	0.0f,   // BOTPROFILE_HUMAN_PITY_TIMER
	60.0f,  // BOTPROFILE_SUPPRESSIVE_THRESHOLD
	180.0f, // BOTPROFILE_SUPPRESSIVE_TIMEOUT
	0.0f,   // BOTPROFILE_USE_DYNAMIC
};

static float s_flKeyValue[BOTPROFILE_COUNT];
static bool  s_bKeyWritten[BOTPROFILE_COUNT];

void BotProfile_WriteKey(const BotProfileKey_t eKey, const float flValue)
{
	const int nKey = static_cast<int>(eKey);
	if (nKey < 0 || nKey >= BOTPROFILE_COUNT || !IsFinite(flValue))
		return;
	s_flKeyValue[nKey] = flValue;
	s_bKeyWritten[nKey] = true;
}

void BotProfile_ResetWrites(void)
{
	for (int i = 0; i < BOTPROFILE_COUNT; ++i)
	{
		s_flKeyValue[i] = 0.0f;
		s_bKeyWritten[i] = false;
	}
}

// Precedence: a convar changed from its default wins, then the playlist var,
// then whatever a difficulty profile wrote, then the band, then the default.
float BotProfile_ReadKey(const BotProfileKey_t eKey, const float flSkill)
{
	const int nKey = static_cast<int>(eKey);
	if (nKey < 0 || nKey >= BOTPROFILE_COUNT)
		return 0.0f;

	BotTunable* const pTunable = s_keyTunables[nKey];
	if (pTunable && (pTunable->IsConvarChanged() || pTunable->IsFromPlaylist()))
		return pTunable->GetFloat();
	if (s_bKeyWritten[nKey])
		return s_flKeyValue[nKey];

	float flBand = 0.0f;
	if (BotDifficulty_BandValue(flSkill, eKey, flBand))
		return flBand;
	return s_flKeyDefault[nKey];
}

struct BotContact_s
{
	float    m_flSeenSince;
	float    m_flLastSeen;
	float    m_flLastShotMe;
	float    m_flLastDealt;    // last hit this bot landed on this contact
	float    m_flLowSince;     // human target seen at half health or less since
	Vector3D m_vecLastSeen;
	float    m_flLosProbedAt;  // last real sight trace, YES or NO
	bool     m_bLos;
	bool     m_bHasLast;
};

// Volley timing and range per weapon class.
enum BotWeaponClass_t
{
	BOTWEAP_DEFAULT = 0,
	BOTWEAP_RIFLE,
	BOTWEAP_LMG,
	BOTWEAP_SHOTGUN,
	BOTWEAP_SNIPER,
	BOTWEAP_SIDEARM,
	BOTWEAP_MELEE,
	BOTWEAP_ROCKET,
	BOTWEAP_THROWABLE,
	BOTWEAP_COUNT
};

struct BotWeaponClassInfo_s
{
	const char* m_pszSubClass;
	float       m_flBetween;
	float       m_flHold;
	float       m_flRange;      // 0 = the weapon's own range
};

static const BotWeaponClassInfo_s s_weaponClasses[BOTWEAP_COUNT] =
{
	{ "",                   0.3f,  1.5f, 0.0f },
	{ "rifle",              0.2f,  0.5f, 0.0f },
	{ "lmg",                0.2f,  1.0f, 0.0f },
	{ "projectile_shotgun", 0.7f,  0.2f, 1377.9535f },  // 35 m
	{ "sniper",             0.5f,  0.2f, 0.0f },
	{ "sidearm",            0.05f, 0.2f, 0.0f },
	{ "",                   0.1f,  1.0f, 393.70099f },  // 10 m
	{ "rocket",             0.1f,  0.2f, 0.0f },
	{ "",                   0.2f,  2.0f, 984.25244f },  // 25 m
};

static constexpr float BOTCOMBAT_MIN_WEAPON_RANGE = 19685.049f; // 500 m

// Weapon class -> weapon type id, the numbers the range pick and the skip mask
// are written in.
static const int s_nWeaponType[BOTWEAP_COUNT] =
{
	0, 1, 5, 7, 8, 9, 10, 25, 26
};

struct BotCombat_s
{
	float m_flSkill;
	float m_flFireHold;
	float m_flChargeTime;      // charge weapons: hold the trigger this long per shot
	float m_flFirePause;
	float m_flShootRange;
	float m_flStopShoot;
	int   m_nWeaponClass;
	bool  m_bCanZoom;
	float m_flPursueUntil;
	float m_flTargetSince;
	float m_flNextMelee;
	float m_flNextEvade;
	float m_flLastHadTarget;
	float m_flLastTargetDist;
	float m_flNextLog;
	float m_flShield;
	float m_flHealth;
	float m_flVitalsTime;
	float m_flCoverPhaseEnd;
	float m_flNextCover;
	float m_flNextCoverSearch;
	float m_flNextScan;
	Vector3D m_vecCover;
	int   m_nCover;
	int   m_nTarget;
	bool  m_bOwned;
	bool  m_bInFight;
	bool  m_bPursuing;
	bool  m_bSuppressing;
	bool  m_bSuppressDone;
	bool  m_bUnarmed;
	bool  m_bEnabled;
};

static BotContact_s s_contacts[MAX_PLAYERS][MAX_PLAYERS];
static BotCombat_s s_combat[MAX_PLAYERS];
static float s_flHealthFrac[MAX_PLAYERS];
static float s_flHealthTime[MAX_PLAYERS];
static int s_nLosTick = -1;
static int s_nLosUsed = 0;

//-----------------------------------------------------------------------------
// What the bot carries, how it stands, and the timers of the behaviours that
// only run with a target. Kept apart from BotCombat_s so the fight state stays
// readable and one memset clears a whole autoplayer.
//-----------------------------------------------------------------------------
static constexpr int   BOTCOMBAT_WEAPON_SLOTS = 5;         // main backpack slots 0..4
static constexpr int   BOTCOMBAT_SLOT_EMPTY = -2;
static constexpr int   BOTCOMBAT_SLOT_UNKNOWN = -1;
static constexpr int   BOTCOMBAT_HOLSTERED = 0xFD;
static constexpr float BOTCOMBAT_SWAP_STATE = 3.0f;        // seconds a switch is locked in
static constexpr float BOTCOMBAT_RELOAD_HOLD = 0.2f;
static constexpr float BOTCOMBAT_RELOAD_EVERY = 1.0f;
static constexpr float BOTCOMBAT_WEIGHT_RATE = 0.1f;       // trigger rate window while weighing
static constexpr float BOTCOMBAT_EVADE_YAW = 0.78539819f;  // 45 deg
static constexpr float BOTCOMBAT_PRONE_MIN_TARGET_RANGE = 60.0f; // inches
static constexpr float BOTCOMBAT_PRONE_MIN_AIM_Z = -0.5f;
static constexpr int   BOTCOMBAT_GAME_TRACK_LIMIT = 128;
static constexpr float BOTCOMBAT_GAME_TRACK_WARN = 102.4f;
static constexpr float BOTCOMBAT_GAME_TRACK_NOTIFY = 115.2f;
// Weapon types the range pick and the idle scan never choose: 12, 13, 14, 16,
// 17, 18, 19 and 23.
static constexpr unsigned int BOTCOMBAT_WEAPON_TYPE_SKIP = 0x877000;

// Engine layout, server half: the main weapon block and the selected-slot bytes
// hang off the player, the clip counters off the weapon entity.
static constexpr ptrdiff_t BOTCOMBAT_OFF_WEAPONS = 0x1690;    // m_inventory.weapons[9]
static constexpr ptrdiff_t BOTCOMBAT_OFF_SELECTED = 0x16D8;   // m_selectedWeapons[0]
static constexpr ptrdiff_t BOTCOMBAT_OFF_WP_CLIP = 0x1224;    // m_ammoInClip
static constexpr ptrdiff_t BOTCOMBAT_OFF_WP_STOCK = 0x1228;   // m_ammoInStockpile
static constexpr ptrdiff_t BOTCOMBAT_OFF_WP_CLIPSIZE = 0x1AC8; // m_modVars.ammo_clip_size

struct BotWeaponSlot_s
{
	int   m_nType;        // weapon type, BOTCOMBAT_SLOT_EMPTY when the slot holds none
	float m_flMaxRange;
	float m_flMaxTarget;
	int   m_nMagazine;
	int   m_nCapacity;
	int   m_nStockpile;
};

struct BotCombatExt_s
{
	BotWeaponSlot_s m_slots[BOTCOMBAT_WEAPON_SLOTS];
	int   m_nActiveSlot;
	int   m_nStrafeSide;
	int   m_nTrackedContacts;
	float m_flSwapStateStart;   // 0 = no switch in flight
	float m_flRandomSwapStart;  // 0 = the random-switch interval is not armed
	float m_flNextReload;
	float m_flFireRateAt;
	float m_flWeightReadyAt;
	float m_flNextFireModeCycle;
	float m_flNextScopeCycle;
	float m_flForcedFireStart;  // 0 = not armed
	float m_flForcedFireNext;   // seconds until the next burst
	float m_flForcedBurstUntil;
	float m_flStrafeFlipAt;
	float m_flNextCrouchRoll;
	float m_flNextProne;
	float m_flAbilityUntil[3];
	float m_flNextLog;
	bool  m_bEvade;
	bool  m_bProne;
	bool  m_bWeightsOff;
};

static BotCombatExt_s s_ext[MAX_PLAYERS];
// Game-wide target table: every contact every autoplayer is tracking. The hard
// limit is compiled in; the percentages of it warn.
static int s_nGameTracked = 0;
static float s_flGameTrackWarnAt = 0.0f;
static bool s_bGameTrackAsserted = false;

static void BotCombat_RefreshSlots(const CPlayer* pPlayer, BotCombatExt_s& ext);

static ConVar bot_los_budget_ms("bot_los_budget_ms", "1.5", FCVAR_RELEASE,
	"Milliseconds of sight and cover traces the bot system may spend per tick interval of real time. "
	"A frame that runs several catch-up ticks gets no extra time.", true, 0.2f, true, 8.f);
static ConVar bot_trace_report_sec("bot_trace_report_sec", "10", FCVAR_DEVELOPMENTONLY,
	"Seconds between [BOT-TRACE] cost reports. 0 = off.", true, 0.f, true, 600.f);

struct BotTraceSiteStats_s
{
	uint64_t m_nCount;
	int64_t  m_nTicks;
	int64_t  m_nMaxTicks;
};

static const char* const s_pszTraceSite[BOTTRACE_COUNT] = { "sight", "cover", "move", "door" };
static BotTraceSiteStats_s s_traceStats[BOTTRACE_COUNT];
static int64_t s_nTraceSlowTicks = 0;
static int s_eTraceSlowSite = 0;
static Vector3D s_vecTraceSlowStart, s_vecTraceSlowEnd;
static int64_t s_nTraceReportAt = 0;
static int64_t s_nQpcFreq = 0;
static double s_flLosTokensMs = 0.0;
static int64_t s_nLosRefillAt = 0;
static uint64_t s_nLosBudgetDenied = 0;

static int64_t BotTrace_Now(void)
{
	LARGE_INTEGER t;
	QueryPerformanceCounter(&t);
	if (!s_nQpcFreq)
	{
		LARGE_INTEGER f;
		QueryPerformanceFrequency(&f);
		s_nQpcFreq = f.QuadPart > 0 ? f.QuadPart : 1;
	}
	return t.QuadPart;
}

static double BotTrace_IntervalMs(void)
{
	return (gpGlobals && gpGlobals->tickInterval > 0.0f) ? 1000.0 * gpGlobals->tickInterval : 50.0;
}

static double BotTrace_Ms(const int64_t nTicks)
{
	return s_nQpcFreq ? 1000.0 * static_cast<double>(nTicks) / static_cast<double>(s_nQpcFreq) : 0.0;
}

// Tokens refill with real time, so the budget holds per real tick interval
// however many ticks a slow frame runs back to back.
static bool BotTrace_LosTokensLeft(void)
{
	const int64_t nNow = BotTrace_Now();
	const double flBudget = static_cast<double>(bot_los_budget_ms.GetFloat());
	const double flInterval = BotTrace_IntervalMs();
	if (s_nLosRefillAt)
		s_flLosTokensMs = Min(flBudget, s_flLosTokensMs + BotTrace_Ms(nNow - s_nLosRefillAt) * flBudget / flInterval);
	else
		s_flLosTokensMs = flBudget;
	s_nLosRefillAt = nNow;
	return s_flLosTokensMs > 0.0;
}

static void BotTrace_Report(const int64_t nNow)
{
	const float flSec = bot_trace_report_sec.GetFloat();
	if (flSec <= 0.0f)
		return;
	if (!s_nTraceReportAt)
	{
		s_nTraceReportAt = nNow;
		return;
	}
	const double flElapsedMs = BotTrace_Ms(nNow - s_nTraceReportAt);
	if (flElapsedMs < 1000.0 * flSec)
		return;

	const double flTicks = Max(1.0, flElapsedMs / BotTrace_IntervalMs());
	char szSites[384] = "";
	int nLen = 0;
	for (int i = 0; i < BOTTRACE_COUNT && nLen < 340; ++i)
	{
		const BotTraceSiteStats_s& s = s_traceStats[i];
		nLen += V_snprintf(szSites + nLen, sizeof(szSites) - nLen, "%s%s %.1f/tick %.1f us avg %.0f us max %.3f ms/tick",
			i ? " | " : "", s_pszTraceSite[i], s.m_nCount / flTicks,
			s.m_nCount ? 1000.0 * BotTrace_Ms(s.m_nTicks) / s.m_nCount : 0.0, 1000.0 * BotTrace_Ms(s.m_nMaxTicks),
			BotTrace_Ms(s.m_nTicks) / flTicks);
	}
	const float flLen = (s_vecTraceSlowEnd - s_vecTraceSlowStart).Length();
	Warning(eDLL_T::SERVER, "[BOT-TRACE] %.0f s: %s | los budget denied %llu | slowest %s %.0f us, %.0f units (%.0f %.0f %.0f) -> (%.0f %.0f %.0f)\n",
		flElapsedMs / 1000.0, szSites, static_cast<unsigned long long>(s_nLosBudgetDenied),
		s_pszTraceSite[s_eTraceSlowSite], 1000.0 * BotTrace_Ms(s_nTraceSlowTicks), flLen,
		s_vecTraceSlowStart.x, s_vecTraceSlowStart.y, s_vecTraceSlowStart.z,
		s_vecTraceSlowEnd.x, s_vecTraceSlowEnd.y, s_vecTraceSlowEnd.z);

	memset(s_traceStats, 0, sizeof(s_traceStats));
	s_nTraceSlowTicks = 0;
	s_nLosBudgetDenied = 0;
	s_nTraceReportAt = nNow;
}

void BotTrace_Run(const BotTraceSite_t eSite, const Ray_t& ray, const unsigned int nMask, ITraceFilter* const pFilter, CGameTrace* const pTrace)
{
	// Bot commands run on job workers; the stats and budget belong to the frame thread.
	if (!ThreadInMainOrServerFrameThread())
	{
		g_pEngineTraceServer->TraceRayFiltered(ray, nMask, pFilter, pTrace);
		return;
	}
	const int64_t nStart = BotTrace_Now();
	g_pEngineTraceServer->TraceRayFiltered(ray, nMask, pFilter, pTrace);
	const int64_t nEnd = BotTrace_Now();
	const int64_t nTicks = nEnd - nStart;

	const int i = (eSite >= 0 && eSite < BOTTRACE_COUNT) ? eSite : BOTTRACE_MOVE;
	BotTraceSiteStats_s& s = s_traceStats[i];
	++s.m_nCount;
	s.m_nTicks += nTicks;
	s.m_nMaxTicks = Max(s.m_nMaxTicks, nTicks);
	if (nTicks > s_nTraceSlowTicks)
	{
		s_nTraceSlowTicks = nTicks;
		s_eTraceSlowSite = i;
		s_vecTraceSlowStart = Vector3D(ray.m_Start.x, ray.m_Start.y, ray.m_Start.z);
		s_vecTraceSlowEnd = Vector3D(ray.m_Start.x + ray.m_Delta.x, ray.m_Start.y + ray.m_Delta.y, ray.m_Start.z + ray.m_Delta.z);
	}
	if (i == BOTTRACE_SIGHT || i == BOTTRACE_COVER)
		s_flLosTokensMs -= BotTrace_Ms(nTicks);
	BotTrace_Report(nEnd);
}

static bool BotCombat_SlotOk(const int nSlot)
{
	return nSlot >= 0 && nSlot < MAX_PLAYERS;
}

static int BotCombat_SlotOf(const CPlayer* pPlayer)
{
	if (!pPlayer)
		return -1;
	const int nSlot = static_cast<int>(pPlayer->GetEdict()) - 1;
	return BotCombat_SlotOk(nSlot) ? nSlot : -1;
}

static CPlayer* BotCombat_Player(const int nSlot)
{
	if (!BotCombat_SlotOk(nSlot))
		return nullptr;
	return UTIL_PlayerByIndex(nSlot + 1);
}

static float BotCombat_Rand(const float lo, const float hi)
{
	return lo + (hi - lo) * (static_cast<float>(rand() % 10000) / 10000.0f);
}

static float BotCombat_Dist3(const Vector3D& a, const Vector3D& b)
{
	const float dx = a.x - b.x;
	const float dy = a.y - b.y;
	const float dz = a.z - b.z;
	return sqrtf(dx * dx + dy * dy + dz * dz);
}

static void BotCombat_LosFrame(void)
{
	if (!gpGlobals)
		return;
	if (s_nLosTick != gpGlobals->tickCount)
	{
		s_nLosTick = gpGlobals->tickCount;
		s_nLosUsed = 0;
	}
}

static bool BotCombat_TakeLos(void)
{
	BotCombat_LosFrame();
	const int nMax = Clamp(s_tun_bot_los_traces_per_frame.GetInt(), 4, 256);
	if (s_nLosUsed >= nMax)
		return false;
	if (!BotTrace_LosTokensLeft())
	{
		++s_nLosBudgetDenied;
		return false;
	}
	++s_nLosUsed;
	return true;
}

static int BotCombat_ProfileIndex(const char* const pszName)
{
	return BotDifficulty_FindProfile(pszName);
}

// bot_difficulty_profiles: deal the listed profiles out evenly. Returns false
// when the list is empty or names no profile.
static bool BotCombat_DealProfile(const int nSlot, BotCombat_s& st)
{
	const char* const pszList = s_tun_bot_difficulty_profiles.GetString();
	if (!pszList || !pszList[0])
		return false;

	const int nProfileCount = BotDifficulty_ProfileCount();
	if (nProfileCount <= 0)
		return false;

	int nDeal[BOTCOMBAT_MAX_PROFILES];
	int nDealCount = 0;
	char szList[256];
	V_strncpy(szList, pszList, sizeof(szList));
	char* pszCtx = nullptr;
	for (char* pszTok = strtok_s(szList, ", ", &pszCtx); pszTok; pszTok = strtok_s(nullptr, ", ", &pszCtx))
	{
		const int nProfile = BotCombat_ProfileIndex(pszTok);
		if (nProfile >= 0 && nDealCount < BOTCOMBAT_MAX_PROFILES)
			nDeal[nDealCount++] = nProfile;
	}
	if (nDealCount == 0)
		return false;

	int nHeld[BOTCOMBAT_MAX_PROFILES] = {};
	for (int i = 0; i < MAX_PLAYERS; ++i)
	{
		if (i == nSlot || !BotManager_IsAutoPlayerSlot(i))
			continue;
		const int nBand = BotDifficulty_BandIndex(s_combat[i].m_flSkill);
		if (nBand >= 0 && nBand < BOTCOMBAT_MAX_PROFILES)
			++nHeld[nBand];
	}

	int nPick = -1;
	int nTies = 0;
	for (int k = 0; k < nDealCount; ++k)
	{
		const int nProfile = nDeal[k];
		if (nProfile >= nProfileCount)
			continue;
		if (nPick < 0 || nHeld[nProfile] < nHeld[nPick])
		{
			nPick = nProfile;
			nTies = 1;
		}
		else if (nHeld[nProfile] == nHeld[nPick] && nProfile != nPick && (rand() % ++nTies) == 0)
			nPick = nProfile;
	}
	if (nPick < 0)
		return false;

	// Difficulty inside the profile's band, so its aim varies but its profile holds.
	const float flLo = BotDifficulty_ProfileThreshold(nPick);
	const float flHi = (nPick + 1 < nProfileCount) ? BotDifficulty_ProfileThreshold(nPick + 1) : flLo;
	st.m_flSkill = flLo + (flHi - flLo) * 0.999f * (static_cast<float>(rand() % 10000) / 10000.0f);
	return true;
}

static void BotCombat_RollSkill(const int nSlot, BotCombat_s& st)
{
	// Per-autoplayer difficulty (the per-bot value) and our own spread lever
	// both roll: neither follows the one scalar.
	if (!BotDifficulty_GetGranular() && !BotDifficulty_GetSpread())
	{
		st.m_flSkill = BotDifficulty_GetRaw();
		return;
	}

	if (BotCombat_DealProfile(nSlot, st))
		return;

	float flLo = Clamp(BotDifficulty_GetMin(), 0.001f, 1.0f);
	float flHi = Clamp(BotDifficulty_GetMax(), 0.001f, 1.0f);
	if (flLo > flHi)
	{
		const float flSwap = flLo;
		flLo = flHi;
		flHi = flSwap;
	}
	st.m_flSkill = flLo + (flHi - flLo) * (static_cast<float>(rand() % 10000) / 10000.0f);
}

static void BotCombat_ClearSlot(const int nSlot)
{
	memset(s_contacts[nSlot], 0, sizeof(s_contacts[nSlot]));
	for (int i = 0; i < MAX_PLAYERS; ++i)
	{
		memset(&s_contacts[i][nSlot], 0, sizeof(s_contacts[i][nSlot]));
		if (s_combat[i].m_nTarget == nSlot)
			s_combat[i].m_nTarget = -1;
	}
	memset(&s_combat[nSlot], 0, sizeof(s_combat[nSlot]));
	s_combat[nSlot].m_nTarget = -1;
	memset(&s_ext[nSlot], 0, sizeof(s_ext[nSlot]));
	s_ext[nSlot].m_nActiveSlot = -1;
	for (int i = 0; i < BOTCOMBAT_WEAPON_SLOTS; ++i)
		s_ext[nSlot].m_slots[i].m_nType = BOTCOMBAT_SLOT_EMPTY;
	BotAim_Reset(nSlot);
}

static void BotCombat_ApplyWeaponClass(BotCombat_s& st, const int nClass, const float flVeryFar, const float flNear,
	const float flOptimalM, const float flMaxEngageM, const bool bCanZoom)
{
	const int nPick = Clamp(nClass, 0, BOTWEAP_COUNT - 1);
	const BotWeaponClassInfo_s& info = s_weaponClasses[nPick];
	const float flRange = info.m_flRange > 0.0f ? info.m_flRange : Max(BOTCOMBAT_MIN_WEAPON_RANGE, flVeryFar);

	st.m_nWeaponClass = nPick;
	st.m_flFireHold = info.m_flHold;
	st.m_flFirePause = info.m_flBetween;
	st.m_flShootRange = flRange * Clamp(s_tun_bot_engage_scale.GetFloat(), 0.05f, 1.0f);
	st.m_flStopShoot = Max(flNear, 0.0f) * 0.95f;
	st.m_bCanZoom = bCanZoom;
	if (flOptimalM >= 0.0f)
		st.m_flStopShoot = flOptimalM * BOTCOMBAT_METERS;
	if (flMaxEngageM >= 0.0f)
		st.m_flShootRange = flMaxEngageM * BOTCOMBAT_METERS;
}

static int BotCombat_ClassFromSubClass(const char* const pszSubClass, const float flVeryFar)
{
	if (pszSubClass && pszSubClass[0])
	{
		if (V_stricmp(pszSubClass, "toss") == 0)
			return BOTWEAP_THROWABLE;
		if (V_stricmp(pszSubClass, "marksman") == 0)
			return BOTWEAP_SNIPER;
		for (int i = 1; i < BOTWEAP_COUNT; ++i)
		{
			if (s_weaponClasses[i].m_pszSubClass[0] && V_stricmp(pszSubClass, s_weaponClasses[i].m_pszSubClass) == 0)
				return i;
		}
	}
	return flVeryFar >= BOTCOMBAT_METERS ? BOTWEAP_DEFAULT : BOTWEAP_MELEE;
}

void BotCombat_SetWeaponCharge(CPlayer* pPlayer, const float flChargeTime)
{
	const int nSlot = BotCombat_SlotOf(pPlayer);
	if (nSlot < 0 || !IsFinite(flChargeTime))
		return;
	s_combat[nSlot].m_flChargeTime = Clamp(flChargeTime, 0.0f, 5.0f);
}

// A charge weapon (Charge Rifle, Bow, Triple Take) fires only once the trigger
// has been held through its charge; tapping it in short volleys never fired.
static void BotCombat_FireWindow(CPlayer* pPlayer, const BotCombat_s& st)
{
	if (st.m_flChargeTime > 0.0f)
		BotCmd_DriveFireWindow(pPlayer, st.m_flChargeTime + BOTCOMBAT_CHARGE_SLACK, Max(st.m_flFirePause, BOTCOMBAT_CHARGE_RELEASE));
	else
		BotCmd_DriveFireWindow(pPlayer, st.m_flFireHold, st.m_flFirePause);
}

void BotCombat_SetWeaponInfo(CPlayer* pPlayer, const char* pszSubClass, const float flVeryFar, const float flNear,
	const float flOptimalM, const float flMaxEngageM, const bool bCanZoom)
{
	const int nSlot = BotCombat_SlotOf(pPlayer);
	if (nSlot < 0 || !IsFinite(flVeryFar) || !IsFinite(flNear) || !IsFinite(flOptimalM) || !IsFinite(flMaxEngageM))
		return;

	BotCombat_s& st = s_combat[nSlot];
	const int nClass = BotCombat_ClassFromSubClass(pszSubClass, flVeryFar);
	BotCombat_ApplyWeaponClass(st, nClass, Clamp(flVeryFar, 0.0f, 100000.0f), Clamp(flNear, 0.0f, 100000.0f),
		Clamp(flOptimalM, -1.0f, 2000.0f), Clamp(flMaxEngageM, -1.0f, 2000.0f), bCanZoom);

	// The script reports the weapon in hand; that is the one slot whose type and
	// ranges are known, so the record is filled here and kept while it is held.
	BotCombatExt_s& ext = s_ext[nSlot];
	BotCombat_RefreshSlots(pPlayer, ext);
	const int nActive = ext.m_nActiveSlot;
	if (nActive < 0)
		return;
	BotWeaponSlot_s& ws = ext.m_slots[nActive];
	ws.m_nType = s_nWeaponType[Clamp(nClass, 0, BOTWEAP_COUNT - 1)];
	ws.m_flMaxRange = st.m_flShootRange;
	ws.m_flMaxTarget = st.m_flShootRange;
}

bool BotCombat_GetFacts(const CPlayer* pPlayer, BotCombatFacts_s& out)
{
	memset(&out, 0, sizeof(out));
	const int nSlot = BotCombat_SlotOf(pPlayer);
	if (nSlot < 0 || !gpGlobals)
		return false;

	const BotCombat_s& st = s_combat[nSlot];
	if (!st.m_bEnabled)
		return false;
	out.m_bHasTarget = st.m_nTarget >= 0 && !st.m_bPursuing;
	out.m_bInFight = st.m_bInFight;
	out.m_bPursuing = st.m_bPursuing;
	out.m_bHoldingFire = BotCmd_IsHoldingFire(pPlayer);
	out.m_bShortRangeWeapon = st.m_nWeaponClass == BOTWEAP_SHOTGUN || st.m_nWeaponClass == BOTWEAP_SIDEARM
		|| st.m_nWeaponClass == BOTWEAP_MELEE;
	const BotCombatExt_s& ext = s_ext[nSlot];
	out.m_bWeaponDown = ext.m_nActiveSlot < 0 || ext.m_slots[ext.m_nActiveSlot].m_nMagazine <= 0;
	out.m_flTargetDist = st.m_flLastTargetDist;
	out.m_flSinceTarget = st.m_flLastHadTarget > 0.0f ? gpGlobals->curTime - st.m_flLastHadTarget : 1.0e6f;
	return true;
}

bool BotCombat_CanZoom(const CPlayer* pPlayer)
{
	const int nSlot = BotCombat_SlotOf(pPlayer);
	return nSlot >= 0 && s_combat[nSlot].m_bCanZoom;
}

//-----------------------------------------------------------------------------
// Weapon slots: what the bot carries, what is loaded, which one it should hold.
//-----------------------------------------------------------------------------
static void BotCombat_ExtLog(const int nSlot, BotCombatExt_s& ext, const char* const pszEvent)
{
	if (!bot_combat_log.GetBool() || !gpGlobals || gpGlobals->curTime < ext.m_flNextLog)
		return;
	ext.m_flNextLog = gpGlobals->curTime + BOTCOMBAT_LOG_INTERVAL;
	Msg(eDLL_T::SERVER, "[BOT-WEAPON] slot=%d %s\n", nSlot, pszEvent);
}

static CBaseEntity* BotCombat_SlotWeapon(const CPlayer* pPlayer, const int nSlot)
{
	if (!pPlayer || nSlot < 0 || nSlot >= BOTCOMBAT_WEAPON_SLOTS)
		return nullptr;
	const uint32_t nHandle = *reinterpret_cast<const uint32_t*>(reinterpret_cast<const uint8_t*>(pPlayer)
		+ BOTCOMBAT_OFF_WEAPONS + 4 * nSlot);
	if (nHandle == static_cast<uint32_t>(INVALID_EHANDLE_INDEX))
		return nullptr;
	void* const pEnt = SDKEntityState_Resolve(SDKEntityHandle(nHandle), ESide::Server);
	if (!pEnt || !DTExtend_EntityHasSendTable(pEnt, "DT_WeaponX"))
		return nullptr;
	return reinterpret_cast<CBaseEntity*>(pEnt);
}

static int BotCombat_SelectedSlot(const CPlayer* pPlayer)
{
	if (!pPlayer)
		return -1;
	// A per-hand byte holding the backpack slot number; 0xFD is holstered.
	const unsigned char nSelected = *reinterpret_cast<const unsigned char*>(
		reinterpret_cast<const uint8_t*>(pPlayer) + BOTCOMBAT_OFF_SELECTED);
	if (nSelected >= BOTCOMBAT_WEAPON_SLOTS || nSelected == BOTCOMBAT_HOLSTERED)
		return -1;
	return static_cast<int>(nSelected);
}

static void BotCombat_RefreshSlots(const CPlayer* pPlayer, BotCombatExt_s& ext)
{
	for (int i = 0; i < BOTCOMBAT_WEAPON_SLOTS; ++i)
	{
		BotWeaponSlot_s& ws = ext.m_slots[i];
		const CBaseEntity* const pWeapon = BotCombat_SlotWeapon(pPlayer, i);
		if (!pWeapon)
		{
			ws.m_nType = BOTCOMBAT_SLOT_EMPTY;
			ws.m_flMaxRange = 0.0f;
			ws.m_flMaxTarget = 0.0f;
			ws.m_nMagazine = 0;
			ws.m_nCapacity = 0;
			ws.m_nStockpile = 0;
			continue;
		}
		const uint8_t* const pRaw = reinterpret_cast<const uint8_t*>(pWeapon);
		ws.m_nMagazine = Max(*reinterpret_cast<const int*>(pRaw + BOTCOMBAT_OFF_WP_CLIP), 0);
		ws.m_nStockpile = Max(*reinterpret_cast<const int*>(pRaw + BOTCOMBAT_OFF_WP_STOCK), 0);
		ws.m_nCapacity = Max(*reinterpret_cast<const int*>(pRaw + BOTCOMBAT_OFF_WP_CLIPSIZE), 0);
		if (ws.m_nCapacity < ws.m_nMagazine)
			ws.m_nCapacity = ws.m_nMagazine;
	}
	ext.m_nActiveSlot = BotCombat_SelectedSlot(pPlayer);
}

static bool BotCombat_TypeSkipped(const int nType)
{
	if (nType < 0 || nType >= 32)
		return true;
	return ((BOTCOMBAT_WEAPON_TYPE_SKIP >> nType) & 1u) != 0;
}

// In a fight: the weapon whose range sits closest to the target. Otherwise the
// first slot with rounds that is not a skipped type, with a melee-flavoured slot
// kept as the fallback.
static int BotCombat_PickSlot(const BotCombatExt_s& ext, const bool bInCombat, const float flTargetDist)
{
	if (bInCombat)
	{
		int nBest = -1;
		float flBest = 1.0e12f;
		for (int i = 0; i < BOTCOMBAT_WEAPON_SLOTS; ++i)
		{
			const BotWeaponSlot_s& ws = ext.m_slots[i];
			if (ws.m_nType == BOTCOMBAT_SLOT_EMPTY || ws.m_nMagazine <= 0 || BotCombat_TypeSkipped(ws.m_nType))
				continue;
			const float flDelta = fabsf(ws.m_flMaxRange - flTargetDist);
			if (flDelta < flBest)
			{
				flBest = flDelta;
				nBest = i;
			}
		}
		if (nBest >= 0)
			return nBest;
	}

	int nFallback = -1;
	for (int i = 0; i < BOTCOMBAT_WEAPON_SLOTS; ++i)
	{
		const BotWeaponSlot_s& ws = ext.m_slots[i];
		if (ws.m_nType == BOTCOMBAT_SLOT_EMPTY || ws.m_nMagazine <= 0)
			continue;
		if (ws.m_nType == 10 || ws.m_nType == 23)
			nFallback = i;
		if (BotCombat_TypeSkipped(ws.m_nType))
			continue;
		return i;
	}
	return nFallback;
}

static void BotCombat_WeaponMaintain(CPlayer* pPlayer, const int nSlot, const BotCombat_s& st, BotCombatExt_s& ext)
{
	if (!gpGlobals)
		return;
	const float flNow = gpGlobals->curTime;
	BotCombat_RefreshSlots(pPlayer, ext);

	const int nCurrent = ext.m_nActiveSlot;
	const bool bInCombat = BotCombat_IsInCombat(pPlayer);
	const bool bSwapReady = ext.m_flSwapStateStart <= 0.0f
		|| (flNow - ext.m_flSwapStateStart) >= BOTCOMBAT_SWAP_STATE;
	const bool bOnGround = (pPlayer->GetFlags() & FL_ONGROUND) != 0;

	if (s_tun_bot_auto_weapon_swap.GetBool() && bOnGround && bSwapReady)
	{
		int nTarget = -1;
		if (s_tun_bot_force_use_weapon.GetBool())
		{
			const int nForced = s_tun_bot_force_use_weapon_id.GetInt();
			for (int i = 0; i < BOTCOMBAT_WEAPON_SLOTS; ++i)
			{
				if (ext.m_slots[i].m_nType == nForced)
				{
					nTarget = i;
					break;
				}
			}
		}
		else if (nCurrent >= 0)
			nTarget = BotCombat_PickSlot(ext, bInCombat, st.m_flLastTargetDist);

		if (nTarget >= 0 && nTarget != nCurrent && BotCmd_DriveSelectWeapon(pPlayer, nTarget))
		{
			ext.m_flSwapStateStart = flNow;
			BotCombat_ExtLog(nSlot, ext, "switch for range or rounds");
		}
	}

	// Reload: a weapon that is not full with rounds in reserve. With
	// bot_combat_reload off only while there is no target and no line of fire.
	if (nCurrent >= 0 && s_tun_bot_auto_reload.GetBool() && flNow >= ext.m_flNextReload)
	{
		const BotWeaponSlot_s& ws = ext.m_slots[nCurrent];
		const bool bWants = ws.m_nMagazine < ws.m_nCapacity && ws.m_nStockpile > 0;
		if (bWants && (s_tun_bot_combat_reload.GetBool() || !bInCombat))
		{
			BotCmd_DriveHoldButtons(pPlayer, BOTBTN_RELOAD, BOTCOMBAT_RELOAD_HOLD);
			ext.m_flNextReload = flNow + BOTCOMBAT_RELOAD_EVERY;
			BotCombat_ExtLog(nSlot, ext, "reload");
		}
	}

	// Random switch: an interval, then a roll that almost always lands on the
	// first weapon. Two weapons are the minimum worth switching between.
	int nCarried = 0;
	for (int i = 0; i < BOTCOMBAT_WEAPON_SLOTS; ++i)
	{
		if (ext.m_slots[i].m_nType != BOTCOMBAT_SLOT_EMPTY)
			++nCarried;
	}
	const float flInterval = s_tun_bot_random_weapon_swap_interval.GetFloat();
	if (flInterval < 1.0f || s_tun_bot_force_use_weapon.GetBool() || nCarried < 2)
	{
		ext.m_flRandomSwapStart = 0.0f;
		return;
	}
	if (ext.m_flRandomSwapStart <= 0.0f)
	{
		ext.m_flRandomSwapStart = flNow;
		return;
	}
	if ((flNow - ext.m_flRandomSwapStart) <= flInterval)
		return;

	ext.m_flRandomSwapStart = 0.0f;
	ext.m_flSwapStateStart = flNow;
	const float flProbability = Clamp(s_tun_bot_weapon_swap_primary_probability.GetFloat(), 0.0f, 1.0f);
	int nPick = 0;
	if (flProbability > 0.0f && BotCombat_Rand(0.0f, flProbability) >= flProbability)
		nPick = static_cast<int>(BotCombat_Rand(flProbability, static_cast<float>(nCarried) - flProbability));
	nPick = Clamp(nPick, 0, BOTCOMBAT_WEAPON_SLOTS - 1);
	if (nPick != nCurrent && BotCmd_DriveSelectWeapon(pPlayer, nPick))
		BotCombat_ExtLog(nSlot, ext, "random switch");
}

// Firing-mode and scope-mode cycling need a toggle input the dedi has not been
// confirmed to expose. The cooldowns still run so enabling either is visible,
// and the missing impulse is reported once.
static void BotCombat_CycleModes(BotCombatExt_s& ext, const float flNow)
{
	static bool s_bFireModeStub = false;
	static bool s_bScopeModeStub = false;

	if (s_tun_bot_use_cycle_firing_mode.GetBool())
	{
		const float flCooldown = Max(s_tun_bot_cycle_firing_mode_cooldown.GetFloat(), 0.0f);
		if (ext.m_flNextFireModeCycle <= 0.0f)
			ext.m_flNextFireModeCycle = flNow + flCooldown;
		else if (flNow >= ext.m_flNextFireModeCycle)
		{
			ext.m_flNextFireModeCycle = flNow + flCooldown;
			if (!s_bFireModeStub)
			{
				s_bFireModeStub = true;
				Warning(eDLL_T::SERVER, "[BOT-STUB] firing-mode cycle: no confirmed toggle input bit, nothing sent\n");
			}
		}
	}

	if (s_tun_bot_use_cycle_scope_mode.GetBool())
	{
		const float flCooldown = Max(s_tun_bot_cycle_scope_mode_cooldown.GetFloat(), 0.0f);
		if (ext.m_flNextScopeCycle <= 0.0f)
			ext.m_flNextScopeCycle = flNow + flCooldown;
		else if (flNow >= ext.m_flNextScopeCycle)
		{
			ext.m_flNextScopeCycle = flNow + flCooldown;
			if (!s_bScopeModeStub)
			{
				s_bScopeModeStub = true;
				Warning(eDLL_T::SERVER, "[BOT-STUB] scope-mode cycle: no confirmed toggle input bit, nothing sent\n");
			}
		}
	}
}

//-----------------------------------------------------------------------------
// Trigger shaping: weights, ability windows, forced fire.
//-----------------------------------------------------------------------------
static constexpr int BOTFIRE_ATTACK = -1;

static int BotCombat_WeightRoll(BotCombatExt_s& ext, const float flNow)
{
	const int nDefault = s_tun_bot_default_weapon_weight.GetInt();
	BotTunable* const pSlotWeight[5] =
	{
		&s_tun_bot_weapon_weight_slot1, &s_tun_bot_weapon_weight_slot2, &s_tun_bot_weapon_weight_slot3,
		&s_tun_bot_weapon_weight_slot4, &s_tun_bot_weapon_weight_slot5
	};
	int nWeight[5];
	int nTotal = Max(nDefault, 0);
	for (int i = 0; i < 5; ++i)
	{
		nWeight[i] = Max(pSlotWeight[i]->GetInt(), 0);
		nTotal += nWeight[i];
	}
	if (nTotal <= 0)
		return BOTFIRE_ATTACK;

	const int nRoll = static_cast<int>(BotCombat_Rand(0.0f, 1.0f) * static_cast<float>(nTotal));
	if (nRoll < nDefault)
		return BOTFIRE_ATTACK;

	int nAcc = nDefault;
	for (int i = 0; i < 5; ++i)
	{
		nAcc += nWeight[i];
		if (nRoll < nAcc)
		{
			ext.m_flWeightReadyAt = flNow + Max(s_tun_bot_weapon_weights_cooldown.GetFloat(), 0.0f);
			return i;
		}
	}
	return BOTFIRE_ATTACK;
}

// Three independent windows. Each one presses its ability slot once, on the
// combat update that opens it.
static void BotCombat_AbilityWindows(CPlayer* pPlayer, BotCombatExt_s& ext, const float flNow, const bool bWeightsOn)
{
	BotTunable* const pProbability[3] =
	{
		&s_tun_bot_attacking_ability_left_probability, &s_tun_bot_attacking_ability_middle_probability,
		&s_tun_bot_attacking_ability_right_probability
	};
	BotTunable* const pDuration[3] =
	{
		&s_tun_bot_attacking_ability_left_duration, &s_tun_bot_attacking_ability_middle_duration,
		&s_tun_bot_attacking_ability_right_duration
	};
	for (int i = 0; i < 3; ++i)
	{
		if (ext.m_flAbilityUntil[i] > 0.0f)
		{
			if (flNow >= ext.m_flAbilityUntil[i])
			{
				ext.m_flAbilityUntil[i] = 0.0f;
				continue;
			}
			// A weighted trigger owns the ability slots; the window keeps running.
			if (bWeightsOn)
				continue;
			BotCmd_DrivePressButtons(pPlayer, BOTBTN_ABILITY[i]);
			ext.m_flAbilityUntil[i] = 0.0f;
			continue;
		}
		const float flProbability = Clamp(pProbability[i]->GetFloat(), 0.0f, 1.0f);
		if (flProbability > 0.0f && flProbability > BotCombat_Rand(0.0f, 1.0f))
			ext.m_flAbilityUntil[i] = flNow + Max(pDuration[i]->GetFloat(), 0.0f);
	}
}

// One trigger decision for this update. False means the caller must not drive
// the trigger itself.
static void BotCombat_DriveFire(CPlayer* pPlayer, const BotCombat_s& st, BotCombatExt_s& ext,
	const float flNow, const bool bWantFire)
{
	if (!bWantFire)
	{
		BotCmd_DriveTrigger(pPlayer, false);
		return;
	}
	BotCombat_FireWindow(pPlayer, st);
	if (!s_tun_bot_use_weapon_weights.GetBool())
	{
		BotCmd_DriveTrigger(pPlayer, true);
		return;
	}
	if (ext.m_flFireRateAt > 0.0f && flNow < ext.m_flFireRateAt)
		return;
	ext.m_flFireRateAt = flNow + BOTCOMBAT_WEIGHT_RATE;
	if (flNow < ext.m_flWeightReadyAt)
	{
		BotCmd_DriveTrigger(pPlayer, false);
		return;
	}
	const int nPick = BotCombat_WeightRoll(ext, flNow);
	if (nPick == BOTFIRE_ATTACK)
	{
		BotCmd_DriveTrigger(pPlayer, true);
		return;
	}
	BotCmd_DriveTrigger(pPlayer, false);
	BotCmd_DrivePressButtons(pPlayer, BOTBTN_ABILITY[nPick]);
	BotCombat_ExtLog(BotCombat_SlotOf(pPlayer), ext, "weights routed the trigger to an ability slot");
}

// A target this bot holds but cannot shoot: one burst every 5 to 60 seconds.
static bool BotCombat_ForcedFire(CPlayer* pPlayer, const BotCombat_s& st, BotCombatExt_s& ext, const float flNow)
{
	if (!s_tun_bot_allow_forced_fire.GetBool() || ext.m_nActiveSlot < 0)
		return false;
	if (BotTasks_GetMoveMode(pPlayer) == BOTMOVE_PASSIVE)
		return false;

	const float flMin = Max(s_tun_bot_force_fire_time_min.GetFloat(), 0.1f);
	const float flMax = Max(s_tun_bot_force_fire_time_max.GetFloat(), flMin);
	if (ext.m_flForcedFireStart <= 0.0f)
	{
		ext.m_flForcedFireStart = flNow;
		ext.m_flForcedFireNext = BotCombat_Rand(flMin, flMax);
		return false;
	}
	if (flNow < ext.m_flForcedBurstUntil)
		return true;
	if ((flNow - ext.m_flForcedFireStart) < ext.m_flForcedFireNext)
		return false;

	ext.m_flForcedFireStart = flNow;
	ext.m_flForcedFireNext = BotCombat_Rand(flMin, flMax);
	ext.m_flForcedBurstUntil = flNow + Max(st.m_flFireHold, 0.2f);
	BotCombat_ExtLog(BotCombat_SlotOf(pPlayer), ext, "forced fire burst");
	return true;
}

//-----------------------------------------------------------------------------
// Evasive manoeuvres: strafe inversion windows and the crouch roll.
//-----------------------------------------------------------------------------
static float BotCombat_YawTo(CPlayer* const pPlayer, const Vector3D& from, const Vector3D& to)
{
	QAngle ang;
	if (!pPlayer || !pPlayer->EyeAngles(&ang))
		return 180.0f;
	const float dx = to.x - from.x;
	const float dy = to.y - from.y;
	if ((dx * dx + dy * dy) < 0.01f)
		return 0.0f;
	return fabsf(AngleDiff(RAD2DEG(atan2f(dy, dx)), ang.y));
}

static void BotCombat_EvadeEnd(BotCombatExt_s& ext)
{
	if (!ext.m_bEvade)
		return;
	ext.m_bEvade = false;
	ext.m_flStrafeFlipAt = 0.0f;
	ext.m_flNextCrouchRoll = 0.0f;
	ext.m_nStrafeSide = 0;
}

// Evading needs a target this bot can see in a line of fire, an aggressive
// objective, and the target inside 45 degrees on both the eye and the body.
static bool BotCombat_EvadeGate(CPlayer* pPlayer, const BotCombat_s& st, CPlayer* pTarget,
	const Vector3D& vecEye, const bool bLos)
{
	if (!s_tun_bot_enable_combat_evasive.GetBool() || !bLos || !pTarget)
		return false;
	const int nMoveMode = BotTasks_GetMoveMode(pPlayer);
	if (nMoveMode >= 0 && nMoveMode != BOTMOVE_AGGRESSIVE)
		return false;
	if (st.m_nWeaponClass == BOTWEAP_THROWABLE || st.m_nWeaponClass == BOTWEAP_ROCKET)
		return false;

	Vector3D vecTargetEye;
	if (!pTarget->EyePosition(&vecTargetEye))
		return false;
	if (BotCombat_YawTo(pPlayer, vecEye, vecTargetEye) > RAD2DEG(BOTCOMBAT_EVADE_YAW))
		return false;
	const Vector3D& vecTargetOrg = pTarget->Diag_AbsOrigin();
	if (BotCombat_YawTo(pPlayer, vecEye, vecTargetOrg) >= RAD2DEG(BOTCOMBAT_EVADE_YAW))
		return false;
	return true;
}

static void BotCombat_RunEvade(CPlayer* pPlayer, BotCombatExt_s& ext, const float flNow)
{
	ext.m_bEvade = true;

	const float flMax = s_tun_bot_evasive_invert_strafe_max.GetFloat();
	if (flMax > 0.0f && flNow >= ext.m_flStrafeFlipAt)
	{
		const float flMin = Clamp(s_tun_bot_evasive_invert_strafe_min.GetFloat(), 0.05f, flMax);
		const float flWindow = BotCombat_Rand(flMin, flMax);
		ext.m_flStrafeFlipAt = flNow + flWindow;
		ext.m_nStrafeSide = ext.m_nStrafeSide >= 0 ? -1 : 1;
		BotCmd_DriveStrafe(pPlayer, 160.0f, false, 1.0f);
		BotCmd_DriveStrafeTiming(pPlayer, flWindow, flWindow, false, 0.0f);
	}

	const float flCrouchDuration = Max(s_tun_bot_evasive_crouch_duration.GetFloat(), 0.1f);
	if (flNow >= ext.m_flNextCrouchRoll)
	{
		ext.m_flNextCrouchRoll = flNow + flCrouchDuration;
		const float flProbability = Clamp(s_tun_bot_evasive_crouch_probability.GetFloat(), 0.0f, 1.0f);
		if (flProbability > 0.0f && flProbability > BotCombat_Rand(0.0f, 1.0f))
			BotCmd_DriveHoldButtons(pPlayer, IN_DUCK, flCrouchDuration);
	}
}

//-----------------------------------------------------------------------------
// Prone: a toggle with a cooldown, only from a held position.
//-----------------------------------------------------------------------------
static bool BotCombat_WantsProne(CPlayer* pPlayer, BotCombatExt_s& ext, CPlayer* pTarget,
	const Vector3D& vecEye, const bool bLos, const float flNow)
{
	if (!s_tun_bot_combat_use_prone.GetBool() || !pTarget || !bLos)
		return false;
	if (flNow < ext.m_flNextProne)
		return false;
	// Holding a position: a bot walking a path is not.
	if (BotNav_HasPath(BotCombat_SlotOf(pPlayer)))
		return false;
	if (ext.m_nActiveSlot < 0)
		return false;
	if (ext.m_slots[ext.m_nActiveSlot].m_flMaxTarget <= BOTCOMBAT_PRONE_MIN_TARGET_RANGE)
		return false;

	Vector3D vecTargetEye;
	if (!pTarget->EyePosition(&vecTargetEye))
		return false;
	const Vector3D& vecTargetOrg = pTarget->Diag_AbsOrigin();
	if ((vecEye.z - (vecTargetOrg.z + BOTCOMBAT_CHEST_Z)) <= BOTCOMBAT_PRONE_MIN_AIM_Z)
		return false;
	return true;
}

static void BotCombat_UpdatePose(CPlayer* pPlayer, const int nSlot, BotCombatExt_s& ext,
	const float flNow, const bool bWantsProne)
{
	if (bWantsProne != ext.m_bProne && flNow >= ext.m_flNextProne)
	{
		BotCmd_DrivePressButtons(pPlayer, BOTBTN_PRONE);
		ext.m_bProne = bWantsProne;
		ext.m_flNextProne = flNow + Max(s_tun_bot_prone_cooldown.GetFloat(), 0.0f);
		BotCombat_ExtLog(nSlot, ext, bWantsProne ? "prone down" : "prone up");
	}
	// Crouch and prone never coexist.
	if (ext.m_bProne)
		BotCmd_DriveDuck(pPlayer, false);
}

//-----------------------------------------------------------------------------
// The target table: one autoplayer keeps the closest N, the game keeps 128.
//-----------------------------------------------------------------------------
static void BotCombat_TrackLimit(const float flNow)
{
	if (!gpGlobals)
		return;
	if (s_nGameTracked >= BOTCOMBAT_GAME_TRACK_LIMIT)
	{
		if (!s_bGameTrackAsserted && s_tun_bot_target_tracker_limit_assert.GetBool())
		{
			s_bGameTrackAsserted = true;
			Assert(s_nGameTracked < BOTCOMBAT_GAME_TRACK_LIMIT);
		}
		if (flNow >= s_flGameTrackWarnAt)
		{
			s_flGameTrackWarnAt = flNow + BOTCOMBAT_LOG_INTERVAL;
			Warning(eDLL_T::SERVER, "[BOT-TARGET] target table full: %d of %d entries\n",
				s_nGameTracked, BOTCOMBAT_GAME_TRACK_LIMIT);
		}
		return;
	}
	if (s_nGameTracked >= static_cast<int>(BOTCOMBAT_GAME_TRACK_NOTIFY) && flNow >= s_flGameTrackWarnAt)
	{
		s_flGameTrackWarnAt = flNow + BOTCOMBAT_LOG_INTERVAL;
		Warning(eDLL_T::SERVER, "[BOT-TARGET] target table at %d of %d entries\n",
			s_nGameTracked, BOTCOMBAT_GAME_TRACK_LIMIT);
		return;
	}
	if (s_nGameTracked >= static_cast<int>(BOTCOMBAT_GAME_TRACK_WARN) && flNow >= s_flGameTrackWarnAt)
	{
		s_flGameTrackWarnAt = flNow + BOTCOMBAT_LOG_INTERVAL;
		DevMsg(eDLL_T::SERVER, "[BOT-TARGET] target table at %d of %d entries\n",
			s_nGameTracked, BOTCOMBAT_GAME_TRACK_LIMIT);
	}
}

// Nearest-N insert into a sorted candidate list; false when the list is full and
// this candidate is farther than everything already in it.
struct BotCandidate_s
{
	int   m_nSlot;
	float m_flDistSq;
	bool  m_bEngage;
	bool  m_bLos;
	bool  m_bRemember;
};

static bool BotCombat_TrackCandidate(BotCandidate_s* pOut, int& nCount, const int nCap,
	const BotCandidate_s& cand)
{
	if (nCount >= nCap && cand.m_flDistSq >= pOut[nCount - 1].m_flDistSq)
		return false;

	int nAt = (nCount < nCap) ? nCount++ : nCap - 1;
	while (nAt > 0 && pOut[nAt - 1].m_flDistSq > cand.m_flDistSq)
	{
		pOut[nAt] = pOut[nAt - 1];
		--nAt;
	}
	pOut[nAt] = cand;
	return true;
}

void BotCombat_Reset(const int nSlot)
{
	if (!BotCombat_SlotOk(nSlot))
		return;
	BotCombat_ClearSlot(nSlot);
	BotCombat_RollSkill(nSlot, s_combat[nSlot]);
	s_combat[nSlot].m_bEnabled = true;
	BotCombat_ApplyWeaponClass(s_combat[nSlot], BOTWEAP_DEFAULT, 0.0f, 0.0f, -1.0f, -1.0f, true);
	BotAim_SetEnabled(nSlot, true);
}

void BotCombat_ResetAll(void)
{
	memset(s_contacts, 0, sizeof(s_contacts));
	memset(s_combat, 0, sizeof(s_combat));
	memset(s_flHealthFrac, 0, sizeof(s_flHealthFrac));
	memset(s_flHealthTime, 0, sizeof(s_flHealthTime));
	memset(s_ext, 0, sizeof(s_ext));
	for (int i = 0; i < MAX_PLAYERS; ++i)
	{
		s_combat[i].m_nTarget = -1;
		s_ext[i].m_nActiveSlot = -1;
		for (int s = 0; s < BOTCOMBAT_WEAPON_SLOTS; ++s)
			s_ext[i].m_slots[s].m_nType = BOTCOMBAT_SLOT_EMPTY;
	}
	s_nGameTracked = 0;
	s_bGameTrackAsserted = false;
	s_nLosTick = -1;
	s_nLosUsed = 0;
	BotAim_ResetAll();
}

void BotCombat_OnDeath(const int nSlot)
{
	if (!BotCombat_SlotOk(nSlot))
		return;
	const BotCombat_s keep = s_combat[nSlot];
	BotCombat_ClearSlot(nSlot);
	BotCombat_s& st = s_combat[nSlot];
	st.m_flSkill = keep.m_flSkill;
	st.m_bEnabled = keep.m_bEnabled;
	st.m_flFireHold = keep.m_flFireHold;
	st.m_flChargeTime = keep.m_flChargeTime;
	st.m_flFirePause = keep.m_flFirePause;
	st.m_flShootRange = keep.m_flShootRange;
	st.m_flStopShoot = keep.m_flStopShoot;
	st.m_nWeaponClass = keep.m_nWeaponClass;
	st.m_bCanZoom = keep.m_bCanZoom;
	BotAim_SetEnabled(nSlot, true);
}

static void BotCombat_Leave(CPlayer* pPlayer, BotCombat_s& st)
{
	const int nSlot = BotCombat_SlotOf(pPlayer);
	if (nSlot >= 0)
		BotCombat_EvadeEnd(s_ext[nSlot]);
	if (st.m_bOwned)
	{
		BotCmd_DriveTrigger(pPlayer, false);
		BotCmd_DriveStop(pPlayer);
	}
	st.m_bOwned = false;
	st.m_bInFight = false;
	st.m_bPursuing = false;
	st.m_bSuppressing = false;
	st.m_bSuppressDone = false;
	st.m_nCover = BOTCOVER_NONE;
	st.m_flPursueUntil = 0.0f;
	BotAim_SetHoldHits(BotCombat_SlotOf(pPlayer), false);
}

void BotCombat_Suspend(CPlayer* pPlayer)
{
	const int nSlot = BotCombat_SlotOf(pPlayer);
	if (nSlot < 0)
		return;
	BotCombat_s& st = s_combat[nSlot];
	if (st.m_bOwned)
	{
		BotCmd_DriveTrigger(pPlayer, false);
		BotCmd_DriveStop(pPlayer);
	}
	BotCombat_EvadeEnd(s_ext[nSlot]);
	st.m_bOwned = false;
	st.m_bInFight = false;
	st.m_nCover = BOTCOVER_NONE;
}

int BotCombat_TargetSlot(const int nSlot)
{
	return BotCombat_SlotOk(nSlot) ? s_combat[nSlot].m_nTarget : -1;
}

const char* BotCombat_GetProfileName(CPlayer* const pPlayer)
{
	const int nSlot = BotCombat_SlotOf(pPlayer);
	if (nSlot < 0 || !BotManager_IsAutoPlayerSlot(nSlot))
		return "";
	return BotDifficulty_ProfileNameForSkill(s_combat[nSlot].m_flSkill);
}

void BotCombat_SetSkill(CPlayer* pPlayer, const float flSkill)
{
	const int nSlot = BotCombat_SlotOf(pPlayer);
	if (nSlot < 0 || !IsFinite(flSkill))
		return;
	s_combat[nSlot].m_flSkill = Clamp(flSkill, 0.001f, 1.0f);
}

float BotCombat_GetSkill(const int nSlot)
{
	return BotCombat_SlotOk(nSlot) ? s_combat[nSlot].m_flSkill : 0.0f;
}

bool BotCombat_GetVitals(const int nSlot, float& flShieldFrac, float& flHealthFrac)
{
	flShieldFrac = 0.0f;
	flHealthFrac = 0.0f;
	if (!BotCombat_SlotOk(nSlot) || s_combat[nSlot].m_flVitalsTime <= 0.0f)
		return false;
	flShieldFrac = s_combat[nSlot].m_flShield;
	flHealthFrac = s_combat[nSlot].m_flHealth;
	return true;
}

void BotCombat_SetEnabled(CPlayer* pPlayer, const bool bOn)
{
	const int nSlot = BotCombat_SlotOf(pPlayer);
	if (nSlot < 0)
		return;
	BotCombat_s& st = s_combat[nSlot];
	st.m_bEnabled = bOn;
	if (!bOn)
		BotCombat_Leave(pPlayer, st);
}

bool BotCombat_IsInCombat(const CPlayer* pPlayer)
{
	const int nSlot = BotCombat_SlotOf(pPlayer);
	if (nSlot < 0)
		return false;
	const BotCombat_s& st = s_combat[nSlot];
	return st.m_bInFight || st.m_bPursuing || (st.m_bOwned && st.m_nTarget >= 0);
}

CPlayer* BotCombat_GetTarget(const CPlayer* pPlayer)
{
	const int nSlot = BotCombat_SlotOf(pPlayer);
	if (nSlot < 0)
		return nullptr;
	const int nTarget = s_combat[nSlot].m_nTarget;
	if (nTarget < 0)
		return nullptr;
	CPlayer* const pTarget = BotCombat_Player(nTarget);
	if (!pTarget || pTarget->GetLifeState() != 0)
		return nullptr;
	return pTarget;
}

bool BotCombat_HasTargetLos(const CPlayer* pPlayer)
{
	const int nSlot = BotCombat_SlotOf(pPlayer);
	if (nSlot < 0)
		return false;
	const int nTarget = s_combat[nSlot].m_nTarget;
	if (nTarget < 0)
		return false;
	return s_contacts[nSlot][nTarget].m_bLos;
}

bool BotCombat_GetTargetPos(const CPlayer* pPlayer, Vector3D& out)
{
	out.Init();
	CPlayer* const pTarget = BotCombat_GetTarget(pPlayer);
	if (!pTarget)
		return false;
	const Vector3D& org = pTarget->Diag_AbsOrigin();
	if (!IsFinite(org.x) || !IsFinite(org.y) || !IsFinite(org.z))
		return false;
	out = org;
	return true;
}

static bool BotCombat_CanLog(BotCombat_s& st)
{
	if (!bot_combat_log.GetBool() || !gpGlobals)
		return false;
	if (st.m_flNextLog > 0.0f && gpGlobals->curTime < st.m_flNextLog)
		return false;
	st.m_flNextLog = gpGlobals->curTime + BOTCOMBAT_LOG_INTERVAL;
	return true;
}

static bool BotCombat_InFov(CPlayer* pBot, const Vector3D& vecEye, const Vector3D& vecTgt)
{
	QAngle eye;
	if (!pBot->EyeAngles(&eye))
		return false;
	const float dx = vecTgt.x - vecEye.x;
	const float dy = vecTgt.y - vecEye.y;
	if ((dx * dx + dy * dy) < 1.0f)
		return true;
	const float flWant = RAD2DEG(atan2f(dy, dx));
	const float flFov = Clamp(s_tun_bot_sight_fov.GetFloat(), 10.0f, 360.0f);
	if (flFov >= 360.0f)
		return true;
	return fabsf(AngleDiff(flWant, eye.y)) < (flFov * 0.5f);
}

// Sight is blocked by the world and by entities such as doors; only the two
// players themselves are ignored.
class CTraceFilterBotSight : public CTraceFilter
{
public:
	CTraceFilterBotSight(const void* pA, const void* pB) : m_pA(pA), m_pB(pB) {}

	virtual bool ShouldHitEntity(IHandleEntity* const pEntity, const int contentsMask)
	{
		NOTE_UNUSED(contentsMask);
		return pEntity != m_pA && pEntity != m_pB;
	}

	virtual bool ShouldBlockTrace(trace_t* const pTrace)
	{
		NOTE_UNUSED(pTrace);
		return false;
	}

private:
	const void* m_pA;
	const void* m_pB;
};

static bool BotCombat_SightClear(const CPlayer* pBot, const CPlayer* pTarget, const Vector3D& start, const Vector3D& end)
{
	Ray_t ray(start, end);
	CTraceFilterBotSight filter(pBot, pTarget);
	trace_t tr;
	memset(&tr, 0, sizeof(tr));
	tr.fraction = 1.0f;
	tr.endpos = end;
	BotTrace_Run(BOTTRACE_SIGHT, ray, BOTCOMBAT_SIGHT_MASK, &filter, &tr);
	return tr.fraction >= 1.0f && !tr.startsolid && !tr.allsolid;
}

class CTraceFilterBotWorldOnly : public CTraceFilter
{
public:
	virtual bool ShouldHitEntity(IHandleEntity* const pEntity, const int contentsMask)
	{
		NOTE_UNUSED(pEntity);
		NOTE_UNUSED(contentsMask);
		return false;
	}

	virtual bool ShouldBlockTrace(trace_t* const pTrace)
	{
		NOTE_UNUSED(pTrace);
		return false;
	}
};

bool BotCombat_SightLineClear(const Vector3D& start, const Vector3D& end)
{
	if (!g_pEngineTraceServer)
		return false;
	Ray_t ray(start, end);
	CTraceFilterBotWorldOnly filter;
	trace_t tr;
	memset(&tr, 0, sizeof(tr));
	tr.fraction = 1.0f;
	tr.endpos = end;
	BotTrace_Run(BOTTRACE_COVER, ray, BOTCOMBAT_SIGHT_MASK, &filter, &tr);
	return tr.fraction >= 1.0f && !tr.startsolid && !tr.allsolid;
}

static int BotCombat_Probe(const CPlayer* pBot, const Vector3D& vecEye, CPlayer* pTarget)
{
	Vector3D vecTgt;
	if (!pTarget->EyePosition(&vecTgt))
		return BOTLOS_NO;
	if (!IsFinite(vecEye.x) || !IsFinite(vecEye.y) || !IsFinite(vecEye.z)
		|| !IsFinite(vecTgt.x) || !IsFinite(vecTgt.y) || !IsFinite(vecTgt.z))
		return BOTLOS_NO;
	if (!BotCombat_TakeLos())
		return BOTLOS_SKIP;
	if (BotCombat_SightClear(pBot, pTarget, vecEye, vecTgt))
		return BOTLOS_YES;
	vecTgt.z -= BOTCOMBAT_CHEST_Z;
	if (!BotCombat_TakeLos())
		return BOTLOS_SKIP;
	return BotCombat_SightClear(pBot, pTarget, vecEye, vecTgt) ? BOTLOS_YES : BOTLOS_NO;
}

static void BotCombat_ApplyProbe(BotContact_s& c, const int nProbe, const float flNow, const Vector3D& pos)
{
	if (nProbe == BOTLOS_SKIP)
	{
		if (c.m_bLos && flNow - c.m_flLosProbedAt > BOTCOMBAT_LOS_STALE)
			c.m_bLos = false;
		if (!c.m_bLos && c.m_flSeenSince > 0.0f && flNow - c.m_flLastSeen > BOTCOMBAT_LOS_GRACE)
			c.m_flSeenSince = 0.0f;
		return;
	}
	c.m_flLosProbedAt = flNow;
	if (nProbe == BOTLOS_YES)
	{
		// Seen again within the grace: the reaction already done still counts.
		if (c.m_flSeenSince <= 0.0f)
			c.m_flSeenSince = flNow;
		c.m_bLos = true;
		c.m_bHasLast = true;
		c.m_flLastSeen = flNow;
		c.m_vecLastSeen = pos;
		return;
	}
	c.m_bLos = false;
	// A target that ducks behind a crate for a moment is still the fight: only
	// a longer loss restarts the reaction (every flicker used to send bots into
	// a chase and back, and fire never lasted long enough to kill).
	if (c.m_flSeenSince > 0.0f && flNow - c.m_flLastSeen > BOTCOMBAT_LOS_GRACE)
		c.m_flSeenSince = 0.0f;
}

static float BotCombat_Score(const float flDist, const bool bCurrent, const bool bShotMe)
{
	float fl = 1.0f / Max(flDist, 1.0f);
	if (bCurrent)
		fl *= 1.25f;
	if (bShotMe)
		fl *= 1.40f;
	return fl;
}

static bool BotCombat_ShotMe(const BotContact_s& c, const float flNow)
{
	return c.m_flLastShotMe > 0.0f && (flNow - c.m_flLastShotMe) < BOTCOMBAT_SHOT_WINDOW;
}

static bool BotCombat_Remembers(const BotContact_s& c, const float flNow)
{
	return c.m_bHasLast && (flNow - c.m_flLastSeen) < Clamp(s_tun_bot_target_chase_duration.GetFloat(), 0.0f, 60.0f);
}

// bot_ignore_humans: humans are never a target.
static bool BotCombat_Ignored(const CPlayer* pTarget)
{
	return pTarget && !pTarget->IsBot() && s_tun_bot_ignore_humans.GetBool();
}

// Candidate pass: the current target is probed first so a live engagement
// never loses its sight to the trace budget, then the two nearest other
// enemies in view or that shot this bot.
static void BotCombat_Scan(CPlayer* pPlayer, const int nSlot, BotCombat_s& st, const Vector3D& vecEye,
	const Vector3D& org, const float flSight, const float flNow)
{
	int nExtraSlot[2] = { -1, -1 };
	float flExtraDist[2] = { 1.0e12f, 1.0e12f };
	bool bProbed[MAX_PLAYERS];
	memset(bProbed, 0, sizeof(bProbed));

	for (int t = 0; t < MAX_PLAYERS; ++t)
	{
		if (t == nSlot)
			continue;

		CPlayer* const pTgt = BotCombat_Player(t);
		if (!pTgt || pTgt->GetLifeState() != 0)
		{
			memset(&s_contacts[nSlot][t], 0, sizeof(s_contacts[nSlot][t]));
			if (st.m_nTarget == t)
				st.m_nTarget = -1;
			continue;
		}

		if (pTgt->GetTeamNum() == pPlayer->GetTeamNum())
			continue;
		if (BotCombat_Ignored(pTgt))
		{
			if (st.m_nTarget == t)
				st.m_nTarget = -1;
			continue;
		}

		const Vector3D& tgtOrg = pTgt->Diag_AbsOrigin();
		if (!IsFinite(tgtOrg.x) || !IsFinite(tgtOrg.y) || !IsFinite(tgtOrg.z))
			continue;

		const float flDist = BotCombat_Dist3(org, tgtOrg);
		if (flDist > flSight)
			continue;

		Vector3D vecTgtEye;
		if (!pTgt->EyePosition(&vecTgtEye))
			continue;

		const bool bShot = BotCombat_ShotMe(s_contacts[nSlot][t], flNow);
		if (!bShot && !BotCombat_InFov(pPlayer, vecEye, vecTgtEye) && st.m_nTarget != t)
			continue;

		if (t == st.m_nTarget)
			continue;

		if (flDist < flExtraDist[0])
		{
			flExtraDist[1] = flExtraDist[0];
			nExtraSlot[1] = nExtraSlot[0];
			flExtraDist[0] = flDist;
			nExtraSlot[0] = t;
		}
		else if (flDist < flExtraDist[1])
		{
			flExtraDist[1] = flDist;
			nExtraSlot[1] = t;
		}
	}

	if (st.m_nTarget >= 0)
	{
		CPlayer* const pCur = BotCombat_Player(st.m_nTarget);
		if (pCur && pCur->GetLifeState() == 0)
		{
			BotCombat_ApplyProbe(s_contacts[nSlot][st.m_nTarget], BotCombat_Probe(pPlayer, vecEye, pCur),
				flNow, pCur->Diag_AbsOrigin());
			bProbed[st.m_nTarget] = true;
		}
	}

	for (int i = 0; i < 2; ++i)
	{
		const int t = nExtraSlot[i];
		if (t < 0)
			continue;
		CPlayer* const pTgt = BotCombat_Player(t);
		if (!pTgt)
			continue;
		BotCombat_ApplyProbe(s_contacts[nSlot][t], BotCombat_Probe(pPlayer, vecEye, pTgt),
			flNow, pTgt->Diag_AbsOrigin());
		bProbed[t] = true;
	}

	// A contact this pass did not probe loses its sight, so a target that
	// walked behind a wall between two scans is not kept as seen.
	for (int t = 0; t < MAX_PLAYERS; ++t)
	{
		if (bProbed[t] || !s_contacts[nSlot][t].m_bLos)
			continue;
		s_contacts[nSlot][t].m_bLos = false;
		s_contacts[nSlot][t].m_flSeenSince = 0.0f;
	}
}

void BotCombat_NotifyDamaged(CPlayer* pVictim, CPlayer* pAttacker)
{
	if (!pVictim || !pAttacker || pVictim == pAttacker || !gpGlobals)
		return;
	if (!BotManager_IsAutoPlayer(pVictim) || BotCombat_Ignored(pAttacker))
		return;

	const int nVictim = BotCombat_SlotOf(pVictim);
	const int nAttacker = BotCombat_SlotOf(pAttacker);
	if (nVictim < 0 || nAttacker < 0)
		return;
	if (UTIL_PlayerByIndex(nAttacker + 1) != pAttacker)
		return;

	BotAbilities_OnDamaged(pVictim);

	BotContact_s& c = s_contacts[nVictim][nAttacker];
	c.m_flLastShotMe = gpGlobals->curTime;
	c.m_bHasLast = true;
	c.m_flLastSeen = gpGlobals->curTime;
	c.m_vecLastSeen = pAttacker->Diag_AbsOrigin();

	// The attacker's side of the same hit: the kill check reads it, and the
	// scaling controller counts damage taken.
	s_contacts[nAttacker][nVictim].m_flLastDealt = gpGlobals->curTime;
	BotDifficulty_NotifyHurt(nVictim);

	BotCombat_s& st = s_combat[nVictim];
	if (BotCombat_CanLog(st))
		Msg(eDLL_T::SERVER, "[BOT-COMBAT] slot=%d damaged by=%d\n", nVictim, nAttacker);

	if (!st.m_bEnabled || gpGlobals->curTime < st.m_flNextEvade || pVictim->Diag_HasMoveParent())
		return;
	st.m_flNextEvade = gpGlobals->curTime + BOTCOMBAT_EVADE_COOLDOWN;
	const float flRoll = static_cast<float>(rand() % 10000) / 10000.0f;
	const float flCrouchProb = Clamp(s_tun_bot_evade_crouch_prob.GetFloat(), 0.0f, 1.0f);
	if (flRoll < BOTCOMBAT_EVADE_JUMP_PROB)
		BotCmd_DrivePressButtons(pVictim, IN_JUMP);
	else if (flRoll < BOTCOMBAT_EVADE_JUMP_PROB + flCrouchProb)
		BotCmd_DriveHoldButtons(pVictim, IN_DUCK, BOTCOMBAT_EVADE_CROUCH_TIME);
}

static void BotCombat_StartLegs(CPlayer* pPlayer, const float flSkill)
{
	const float flStrafeMax = BotProfile_ReadKey(BOTPROFILE_STRAFE_PRESS_MAX, flSkill);
	if (flStrafeMax <= 0.0f)
	{
		BotCmd_DriveStop(pPlayer);
		return;
	}
	BotCmd_DriveStrafe(pPlayer, 160.0f * (0.6f + flSkill), flSkill >= 0.5f, 1.0f);
	BotCmd_DriveStrafeTiming(pPlayer, BotProfile_ReadKey(BOTPROFILE_STRAFE_PRESS_MIN, flSkill), flStrafeMax,
		BotProfile_ReadKey(BOTPROFILE_CROUCH_PROBABILITY, flSkill) > 0.0f,
		BotProfile_ReadKey(BOTPROFILE_CROUCH_DURATION, flSkill));
}

// An idle bot joins the fight of its closest squadmate: it takes that
// target as a remembered contact and moves in on its last known position.
static int BotCombat_SquadmateTarget(CPlayer* pPlayer, const int nSlot, const float flNow)
{
	const Vector3D& org = pPlayer->Diag_AbsOrigin();
	const int nTeam = pPlayer->GetTeamNum();
	int nPick = -1;
	float flBest = 1.0e12f;
	for (int m = 0; m < MAX_PLAYERS; ++m)
	{
		if (m == nSlot || s_combat[m].m_nTarget < 0)
			continue;
		CPlayer* const pMate = BotCombat_Player(m);
		if (!pMate || pMate->GetLifeState() != 0 || pMate->GetTeamNum() != nTeam || !BotManager_IsAutoPlayer(pMate))
			continue;
		CPlayer* const pTgt = BotCombat_Player(s_combat[m].m_nTarget);
		if (!pTgt || pTgt->GetLifeState() != 0 || pTgt->GetTeamNum() == nTeam || BotCombat_Ignored(pTgt))
			continue;
		const float flDist = BotCombat_Dist3(org, pMate->Diag_AbsOrigin());
		if (flDist < flBest)
		{
			flBest = flDist;
			nPick = s_combat[m].m_nTarget;
		}
	}
	if (nPick < 0)
		return -1;

	CPlayer* const pTgt = BotCombat_Player(nPick);
	const Vector3D& tgtOrg = pTgt->Diag_AbsOrigin();
	if (!IsFinite(tgtOrg.x) || !IsFinite(tgtOrg.y) || !IsFinite(tgtOrg.z))
		return -1;
	BotContact_s& c = s_contacts[nSlot][nPick];
	c.m_bHasLast = true;
	c.m_flLastSeen = flNow;
	c.m_vecLastSeen = tgtOrg;
	return nPick;
}

void BotCombat_SetArmed(CPlayer* pPlayer, const bool bArmed)
{
	const int nSlot = BotCombat_SlotOf(pPlayer);
	if (nSlot < 0)
		return;
	BotCombat_s& st = s_combat[nSlot];
	if (st.m_bUnarmed == !bArmed)
		return;
	st.m_bUnarmed = !bArmed;
	if (st.m_bUnarmed)
	{
		st.m_nTarget = -1;
		BotCombat_Leave(pPlayer, st);
	}
}

bool BotCombat_IsArmed(const CPlayer* pPlayer)
{
	const int nSlot = BotCombat_SlotOf(pPlayer);
	return nSlot >= 0 && !s_combat[nSlot].m_bUnarmed;
}

void BotCombat_SetVitals(CPlayer* pPlayer, const float flShieldFrac, const float flHealthFrac)
{
	const int nSlot = BotCombat_SlotOf(pPlayer);
	if (nSlot < 0 || !gpGlobals || !IsFinite(flShieldFrac) || !IsFinite(flHealthFrac))
		return;
	BotCombat_s& st = s_combat[nSlot];
	st.m_flShield = Clamp(flShieldFrac, 0.0f, 1.0f);
	st.m_flHealth = Clamp(flHealthFrac, 0.0f, 1.0f);
	st.m_flVitalsTime = gpGlobals->curTime;
}

void BotCombat_SetPlayerHealth(CPlayer* pPlayer, const float flHealthFrac)
{
	const int nSlot = BotCombat_SlotOf(pPlayer);
	if (nSlot < 0 || !gpGlobals || !IsFinite(flHealthFrac))
		return;
	s_flHealthFrac[nSlot] = Clamp(flHealthFrac, 0.0f, 1.0f);
	s_flHealthTime[nSlot] = gpGlobals->curTime;
}

bool BotCombat_IsInCover(const CPlayer* pPlayer)
{
	const int nSlot = BotCombat_SlotOf(pPlayer);
	return nSlot >= 0 && s_combat[nSlot].m_nCover == BOTCOVER_HOLD;
}

void BotCombat_HoldCover(CPlayer* pPlayer, const float flSeconds)
{
	const int nSlot = BotCombat_SlotOf(pPlayer);
	if (nSlot < 0 || !gpGlobals || !IsFinite(flSeconds))
		return;
	BotCombat_s& st = s_combat[nSlot];
	if (st.m_nCover != BOTCOVER_HOLD)
		return;
	st.m_flCoverPhaseEnd = Max(st.m_flCoverPhaseEnd, gpGlobals->curTime + Clamp(flSeconds, 0.0f, BOTCOMBAT_COVER_HOLD_CAP));
}

int BotCombat_GetThreats(const int nSlot, Vector3D* pOut, const int nMax, const float flRange)
{
	if (!BotCombat_SlotOk(nSlot) || !pOut || nMax <= 0 || !gpGlobals)
		return 0;
	CPlayer* const pSelf = BotCombat_Player(nSlot);
	if (!pSelf)
		return 0;

	const Vector3D& org = pSelf->Diag_AbsOrigin();
	const float flNow = gpGlobals->curTime;
	int n = 0;
	for (int t = 0; t < MAX_PLAYERS && n < nMax; ++t)
	{
		if (t == nSlot)
			continue;
		const BotContact_s& c = s_contacts[nSlot][t];
		if (!BotCombat_Remembers(c, flNow))
			continue;
		CPlayer* const pTgt = BotCombat_Player(t);
		if (!pTgt || pTgt->GetLifeState() != 0 || pTgt->GetTeamNum() == pSelf->GetTeamNum())
			continue;
		if (BotCombat_Dist3(org, c.m_vecLastSeen) > flRange)
			continue;
		pOut[n++] = c.m_vecLastSeen;
	}
	return n;
}

// Retail bots aim worse at other bots so bot fights last and humans matter.
static float BotCombat_AimSkill(CPlayer* pTarget, const float flSkill)
{
	const float flBotOnBot = s_tun_bot_bot_on_bot_difficulty.GetFloat();
	if (flBotOnBot >= 0.0f && pTarget->IsBot())
		return Clamp(flBotOnBot, 0.001f, 1.0f);
	return flSkill;
}

// Human pity: a human at half health or less gets a few seconds before this
// bot may land hits again.
static bool BotCombat_Pity(const BotCombat_s& st, BotContact_s& c, CPlayer* pTarget, const int nTarget, const float flNow)
{
	const float flPity = BotProfile_ReadKey(BOTPROFILE_HUMAN_PITY_TIMER, st.m_flSkill);
	if (flPity <= 0.0f || pTarget->IsBot())
	{
		c.m_flLowSince = 0.0f;
		return false;
	}
	const bool bFresh = s_flHealthTime[nTarget] > 0.0f && (flNow - s_flHealthTime[nTarget]) < BOTCOMBAT_HEALTH_FRESH;
	if (!bFresh || s_flHealthFrac[nTarget] > BOTCOMBAT_PITY_HEALTH)
	{
		c.m_flLowSince = 0.0f;
		return false;
	}
	if (c.m_flLowSince <= 0.0f)
		c.m_flLowSince = flNow;
	return (flNow - c.m_flLowSince) < flPity;
}

static float BotCombat_PursueTime(void)
{
	return Clamp(s_tun_bot_target_lost_pursue_duration.GetFloat(), 0.0f, 60.0f);
}

static float BotCombat_SuppressWindow(const float flSkill)
{
	return Clamp(BotProfile_ReadKey(BOTPROFILE_SUPPRESSIVE_THRESHOLD, flSkill), 0.0f, 600.0f);
}

// Suppressive fire: a bot that lost sight of a human keeps shooting at the last
// spot it saw them instead of chasing, for a while, early in the engagement.
static bool BotCombat_WantsSuppress(const BotCombat_s& st, CPlayer* pTarget, const BotContact_s& c, const float flNow)
{
	const int nMode = s_tun_bot_suppressive_fire_enabled.GetInt();
	if (nMode <= 0 || st.m_bSuppressDone || pTarget->IsBot() || !c.m_bHasLast)
		return false;
	if (nMode == 1 && BotProfile_ReadKey(BOTPROFILE_SUPPRESSIVE_FIRE, st.m_flSkill) <= 0.0f)
		return false;
	const float flTimeout = Clamp(BotProfile_ReadKey(BOTPROFILE_SUPPRESSIVE_TIMEOUT, st.m_flSkill), 0.0f, 1200.0f);
	if ((flNow - st.m_flTargetSince) >= flTimeout)
		return false;
	return (flNow - c.m_flLastSeen) < BotCombat_SuppressWindow(st.m_flSkill);
}

// A nearby mesh spot the target cannot see from where it stands, not toward it.
static bool BotCombat_FindCover(CPlayer* pTarget, const Vector3D& org, Vector3D& out)
{
	Vector3D tgtEye;
	if (!pTarget->EyePosition(&tgtEye) || !IsFinite(tgtEye.x) || !IsFinite(tgtEye.y) || !IsFinite(tgtEye.z))
		return false;
	const Vector3D& tgtOrg = pTarget->Diag_AbsOrigin();
	const float flTgtDist = BotCombat_Dist3(org, tgtOrg);

	bool bFound = false;
	float flBest = 1.0e12f;
	for (int i = 0; i < BOTCOMBAT_COVER_SAMPLES; ++i)
	{
		Vector3D pt;
		if (!BotNav_RandomPointAround(org, BOTCOMBAT_COVER_RADIUS, pt))
			continue;
		const float flStep = BotCombat_Dist3(org, pt);
		if (flStep < BOTCOMBAT_COVER_MIN_STEP || flStep > BOTCOMBAT_COVER_MAX_STEP || flStep >= flBest)
			continue;
		if (fabsf(pt.z - org.z) > BOTCOMBAT_COVER_MAX_RISE)
			continue;
		if (BotCombat_Dist3(tgtOrg, pt) < flTgtDist - BOTCOMBAT_COVER_MIN_STEP)
			continue;
		if (!BotCombat_TakeLos())
			break;
		const Vector3D head(pt.x, pt.y, pt.z + BOTCOMBAT_COVER_HEAD_Z);
		if (BotCombat_SightLineClear(tgtEye, head))
			continue;
		flBest = flStep;
		out = pt;
		bFound = true;
	}
	return bFound;
}

static bool BotCombat_WantsCover(const BotCombat_s& st, const float flDist, const float flNow)
{
	if (!s_tun_bot_use_cover_system.GetBool() || flNow < st.m_flNextCoverSearch)
		return false;
	if (flDist < BOTCOMBAT_COVER_MIN_TARGET || st.m_nWeaponClass == BOTWEAP_MELEE)
		return false;
	const bool bHurt = (flNow - st.m_flVitalsTime) < BOTCOMBAT_VITALS_FRESH
		&& st.m_flShield <= 0.0f && st.m_flHealth < BOTCOMBAT_COVER_HURT_HEALTH;
	return bHurt || flNow >= st.m_flNextCover;
}

static bool BotCombat_StartCover(CPlayer* pPlayer, const int nSlot, BotCombat_s& st, CPlayer* pTarget, const float flNow)
{
	st.m_flNextCoverSearch = flNow + Clamp(s_tun_bot_cover_refresh_time.GetFloat(), 0.0f, 600.0f);
	const Vector3D org = pPlayer->Diag_AbsOrigin();
	Vector3D spot;
	if (!BotCombat_FindCover(pTarget, org, spot))
	{
		if (flNow >= st.m_flNextCover)
			st.m_flNextCover = flNow + BotCombat_Rand(BOTCOMBAT_COVER_SWITCH_MIN, BOTCOMBAT_COVER_SWITCH_MAX);
		return false;
	}
	const BotNavPathResult_t e = BotNav_RequestPath(nSlot, org, spot, true);
	if (e != BOTNAV_OK && e != BOTNAV_PARTIAL)
		return false;

	st.m_nCover = BOTCOVER_GOING;
	st.m_vecCover = spot;
	st.m_flCoverPhaseEnd = flNow + BOTCOMBAT_COVER_GO_TIMEOUT;
	if (BotCombat_CanLog(st))
		Msg(eDLL_T::SERVER, "[BOT-COMBAT] slot=%d cover go dist=%.0f\n", nSlot, BotCombat_Dist3(org, spot));
	return true;
}

static void BotCombat_EndCover(const int nSlot, BotCombat_s& st, const float flNow, const char* const pszEvent)
{
	st.m_nCover = BOTCOVER_NONE;
	st.m_flNextCover = flNow + BotCombat_Rand(BOTCOMBAT_COVER_SWITCH_MIN, BOTCOMBAT_COVER_SWITCH_MAX);
	st.m_flNextCoverSearch = flNow + Clamp(s_tun_bot_cover_refresh_time.GetFloat(), 0.0f, 600.0f);
	// The next engaged think restarts the strafe legs.
	st.m_bInFight = false;
	BotNav_ClearPath(nSlot);
	if (pszEvent && BotCombat_CanLog(st))
		Msg(eDLL_T::SERVER, "[BOT-COMBAT] slot=%d %s\n", nSlot, pszEvent);
}

// Facing and trigger while the bot is in, or on its way to, cover: it keeps
// tracking the target and shoots whenever it shows.
static bool BotCombat_CoverAim(CPlayer* pPlayer, const int nSlot, BotCombat_s& st, const int nEdict, const bool bLos,
	const float flDist, const float flAimSkill)
{
	BotAim_SetParams(nSlot, flAimSkill, st.m_flShootRange, false);
	BotCmd_DriveFacePlayer(pPlayer, nEdict, BOTCOMBAT_AIM_DROP);
	BotCombat_FireWindow(pPlayer, st);
	BotCmd_DriveTrigger(pPlayer, bLos && flDist <= st.m_flShootRange);
	BotCmd_DriveZoom(pPlayer, false);
	st.m_bOwned = true;
	st.m_bPursuing = false;
	return true;
}

static bool BotCombat_RunCover(CPlayer* pPlayer, const int nSlot, BotCombat_s& st, const int nEdict, const bool bLos,
	const float flDist, const float flNow, const float flAimSkill)
{
	const Vector3D& org = pPlayer->Diag_AbsOrigin();
	if (st.m_nCover == BOTCOVER_GOING)
	{
		const float dx = org.x - st.m_vecCover.x;
		const float dy = org.y - st.m_vecCover.y;
		const bool bThere = (dx * dx + dy * dy) <= BOTCOMBAT_COVER_ARRIVE * BOTCOMBAT_COVER_ARRIVE || BotNav_Arrived(nSlot);
		if (!bThere)
		{
			if (flNow >= st.m_flCoverPhaseEnd || !BotNav_HasPath(nSlot))
				BotCombat_EndCover(nSlot, st, flNow, "cover abort");
			else
				BotNav_Follow(pPlayer, nSlot, BOTNAV_SPRINT_NO, false);
		}
		else
		{
			BotNav_ClearPath(nSlot);
			BotCmd_DriveStop(pPlayer);
			BotCmd_DrivePressButtons(pPlayer, BOTBTN_RELOAD);
			st.m_nCover = BOTCOVER_HOLD;
			st.m_flCoverPhaseEnd = flNow + BotCombat_Rand(BOTCOMBAT_COVER_HOLD_MIN, BOTCOMBAT_COVER_HOLD_MAX);
			if (BotCombat_CanLog(st))
				Msg(eDLL_T::SERVER, "[BOT-COMBAT] slot=%d cover hold\n", nSlot);
		}
	}
	else if (st.m_nCover == BOTCOVER_HOLD)
	{
		if (bLos && flDist < BOTCOMBAT_COVER_BREAK)
			BotCombat_EndCover(nSlot, st, flNow, "cover broken");
		else if (flNow >= st.m_flCoverPhaseEnd)
			BotCombat_EndCover(nSlot, st, flNow, "cover peek");
	}
	return BotCombat_CoverAim(pPlayer, nSlot, st, nEdict, bLos, flDist, flAimSkill);
}

bool BotCombat_Think(CPlayer* pPlayer, const bool bAllowLegs)
{
	if (!pPlayer || !gpGlobals)
		return false;

	const int nSlot = BotCombat_SlotOf(pPlayer);
	if (nSlot < 0)
		return false;

	BotCombat_s& st = s_combat[nSlot];
	if (!st.m_bEnabled)
		return false;
	const float flNow = gpGlobals->curTime;
	// One difficulty for the whole match unless per-autoplayer difficulty or
	// our spread lever is on, and a later change to it applies from the next
	// think on.
	if (!BotDifficulty_GetGranular() && !BotDifficulty_GetSpread())
		st.m_flSkill = BotDifficulty_GetRaw();
	const float flSkill = Clamp(st.m_flSkill, 0.0f, 1.0f);
	const float flReact = Clamp(s_tun_bot_lof_reaction.GetFloat(), 0.0f, 3.0f);
	const float flSight = Clamp(s_tun_bot_sight_range.GetFloat(), 500.0f, 30000.0f);
	const float flEngage = st.m_flShootRange;
	const bool bCloseOnly = st.m_nWeaponClass == BOTWEAP_MELEE;
	const float flSuppressKeep = BotCombat_SuppressWindow(flSkill) + BotCombat_PursueTime();
	const Vector3D& org = pPlayer->Diag_AbsOrigin();
	BotCombatExt_s& ext = s_ext[nSlot];

	// What the bot carries is re-read every think, and a switch or a reload is
	// decided here, before the contact scan uses the ranges.
	BotCombat_WeaponMaintain(pPlayer, nSlot, st, ext);
	BotCombat_CycleModes(ext, flNow);

	Vector3D vecEye;
	if (!pPlayer->EyePosition(&vecEye)
		|| !IsFinite(vecEye.x) || !IsFinite(vecEye.y) || !IsFinite(vecEye.z)
		|| !IsFinite(org.x) || !IsFinite(org.y) || !IsFinite(org.z))
	{
		BotCombat_Leave(pPlayer, st);
		return false;
	}

	// Enemies are rescanned on a cooldown: the sight probes are the cost, and
	// a contact keeps its last sight result between two scans.
	if (flNow >= st.m_flNextScan)
	{
		st.m_flNextScan = flNow + Clamp(s_tun_bot_target_scan_cooldown.GetFloat(), 0.0f, 5.0f);
		BotCombat_Scan(pPlayer, nSlot, st, vecEye, org, flSight, flNow);
	}

	// Unarmed: contacts stay current (safe paths, squad sharing) but no fight.
	if (st.m_bUnarmed)
	{
		if (st.m_nTarget >= 0 || st.m_bOwned)
		{
			st.m_nTarget = -1;
			BotCombat_Leave(pPlayer, st);
		}
		return false;
	}

	int nBest = -1;
	float flBest = -1.0f;
	float flCurScore = -1.0f;
	bool bCurEngage = false;
	bool bCurLos = false;
	bool bCurRemember = false;
	float flCurDist = 0.0f;

	// Only the closest candidates are tracked: a bot that can see a whole lobby
	// keeps the nearest N and the rest never reach the scorer.
	const int nTrackCap = Clamp(s_tun_bot_target_tracker_capacity.GetInt(), 8, MAX_PLAYERS);
	BotCandidate_s candidates[MAX_PLAYERS];
	int nCand = 0;
	int nSeen = 0;

	for (int t = 0; t < MAX_PLAYERS; ++t)
	{
		if (t == nSlot)
			continue;

		BotContact_s& c = s_contacts[nSlot][t];
		CPlayer* const pTgt = BotCombat_Player(t);
		if (!pTgt || pTgt->GetLifeState() != 0)
		{
			// A contact that just died to this bot's fire feeds the scaling
			// controller once.
			if (c.m_flLastDealt > 0.0f && (flNow - c.m_flLastDealt) < BOTCOMBAT_KILL_WINDOW)
			{
				c.m_flLastDealt = 0.0f;
				BotDifficulty_NotifyKill(nSlot);
			}
			continue;
		}
		if (pTgt->GetTeamNum() == pPlayer->GetTeamNum())
			continue;
		if (BotCombat_Ignored(pTgt))
		{
			if (st.m_nTarget == t)
				st.m_nTarget = -1;
			continue;
		}

		bool bRemember = BotCombat_Remembers(c, flNow);
		// A suppressed or then chased human stays the target past the usual memory.
		if (!bRemember && t == st.m_nTarget && (st.m_bSuppressing || st.m_bSuppressDone))
			bRemember = c.m_bHasLast && (flNow - c.m_flLastSeen) < flSuppressKeep;
		const bool bLos = c.m_bLos;
		const bool bSeenRecently = bLos || (c.m_bHasLast && flNow - c.m_flLastSeen <= BOTCOMBAT_LOS_GRACE);
		const bool bEngage = bSeenRecently && c.m_flSeenSince > 0.0f && (flNow - c.m_flSeenSince) >= flReact;
		if (!bEngage && !bRemember)
			continue;

		const Vector3D& tgtOrg = pTgt->Diag_AbsOrigin();
		if (!IsFinite(tgtOrg.x) || !IsFinite(tgtOrg.y) || !IsFinite(tgtOrg.z))
			continue;
		const float flDistSq = (tgtOrg - org).LengthSqr();
		if (!IsFinite(flDistSq))
			continue;

		++nSeen;
		BotCandidate_s cand;
		cand.m_nSlot = t;
		cand.m_flDistSq = flDistSq;
		cand.m_bEngage = bEngage;
		cand.m_bLos = bLos;
		cand.m_bRemember = bRemember;
		BotCombat_TrackCandidate(candidates, nCand, nTrackCap, cand);
	}

	ext.m_nTrackedContacts = nCand;
	int nTracked = 0;
	for (int i = 0; i < MAX_PLAYERS; ++i)
		nTracked += s_ext[i].m_nTrackedContacts;
	s_nGameTracked = nTracked;
	BotCombat_TrackLimit(flNow);

	if (nSeen > nCand && BotCombat_CanLog(st))
	{
		Msg(eDLL_T::SERVER, "[BOT-TARGET] slot=%d tracking=%d sorted to %d closest\n",
			nSlot, nSeen, nCand);
	}

	for (int i = 0; i < nCand; ++i)
	{
		const BotCandidate_s& cand = candidates[i];
		const int t = cand.m_nSlot;
		CPlayer* const pTgt = BotCombat_Player(t);
		if (!pTgt)
			continue;

		BotContact_s& c = s_contacts[nSlot][t];
		const float flDist = sqrtf(cand.m_flDistSq);
		const bool bShot = BotCombat_ShotMe(c, flNow);
		const bool bCurrent = (t == st.m_nTarget);
		const float flScore = BotCombat_Score(flDist, bCurrent, bShot);

		if (bCurrent)
		{
			flCurScore = flScore;
			bCurEngage = cand.m_bEngage;
			bCurLos = cand.m_bLos;
			bCurRemember = cand.m_bRemember;
			flCurDist = flDist;
		}
		if (flScore > flBest)
		{
			flBest = flScore;
			nBest = t;
		}
	}

	const bool bMaySwitch = (flNow - st.m_flTargetSince) >= Clamp(s_tun_bot_target_min_switch.GetFloat(), 0.0f, 30.0f);
	int nPick = st.m_nTarget;
	if (nPick < 0 || flCurScore < 0.0f)
		nPick = nBest;
	else if (bMaySwitch && nBest >= 0 && nBest != nPick && flBest > flCurScore * BOTCOMBAT_SWITCH_MARGIN)
		nPick = nBest;

	if (nPick < 0)
		nPick = BotCombat_SquadmateTarget(pPlayer, nSlot, flNow);

	if (nPick < 0)
	{
		if (st.m_bOwned && BotCombat_CanLog(st))
			Msg(eDLL_T::SERVER, "[BOT-COMBAT] slot=%d lost\n", nSlot);
		st.m_nTarget = -1;
		BotCombat_Leave(pPlayer, st);
		return false;
	}

	if (nPick != st.m_nTarget)
	{
		st.m_nTarget = nPick;
		st.m_flTargetSince = flNow;
		st.m_bInFight = false;
		st.m_bPursuing = false;
		st.m_bSuppressing = false;
		st.m_bSuppressDone = false;
		st.m_nCover = BOTCOVER_NONE;
		st.m_flPursueUntil = 0.0f;
		bCurEngage = false;
		bCurLos = false;
		bCurRemember = false;
		flCurDist = 0.0f;

		CPlayer* const pPick = BotCombat_Player(nPick);
		BotContact_s& c = s_contacts[nSlot][nPick];
		if (pPick)
		{
			const Vector3D& tgtOrg = pPick->Diag_AbsOrigin();
			if (IsFinite(tgtOrg.x) && IsFinite(tgtOrg.y) && IsFinite(tgtOrg.z))
				flCurDist = BotCombat_Dist3(org, tgtOrg);
			bCurLos = c.m_bLos;
			bCurRemember = BotCombat_Remembers(c, flNow);
			bCurEngage = bCurLos && c.m_flSeenSince > 0.0f && (flNow - c.m_flSeenSince) >= flReact;
		}
	}

	CPlayer* const pTarget = BotCombat_Player(nPick);
	if (!pTarget || pTarget->GetLifeState() != 0)
	{
		if (BotCombat_CanLog(st))
			Msg(eDLL_T::SERVER, "[BOT-COMBAT] slot=%d lost\n", nSlot);
		st.m_nTarget = -1;
		BotCombat_Leave(pPlayer, st);
		return false;
	}

	const int nEdict = nPick + 1;
	st.m_flLastHadTarget = flNow;
	st.m_flLastTargetDist = flCurDist;

	const float flAimSkill = BotCombat_AimSkill(pTarget, flSkill);
	BotAim_SetHoldHits(nSlot, BotCombat_Pity(st, s_contacts[nSlot][nPick], pTarget, nPick, flNow));

	if (st.m_nCover != BOTCOVER_NONE)
	{
		if (bAllowLegs)
			return BotCombat_RunCover(pPlayer, nSlot, st, nEdict, bCurLos, flCurDist, flNow, flAimSkill);
		BotCombat_EndCover(nSlot, st, flNow, nullptr);
	}

	if (bCurEngage)
	{
		if (bAllowLegs)
			BotNav_ClearPath(nSlot);
		BotAim_SetParams(nSlot, flAimSkill, flEngage, false);
		BotCmd_DriveFacePlayer(pPlayer, nEdict, BOTCOMBAT_AIM_DROP);
		const bool bInRange = bCurLos && flCurDist <= flEngage;
		const bool bWeightsOn = s_tun_bot_use_weapon_weights.GetBool();

		// Evasive manoeuvres run before the fire decision, the same order the
		// movement stack uses.
		if (bAllowLegs && BotCombat_EvadeGate(pPlayer, st, pTarget, vecEye, bCurLos))
			BotCombat_RunEvade(pPlayer, ext, flNow);
		else
			BotCombat_EvadeEnd(ext);

		BotCombat_DriveFire(pPlayer, st, ext, flNow, bInRange && (!bCloseOnly || flCurDist < st.m_flStopShoot));
		// The ability windows are the alternative to the weighted trigger, never
		// both: the two systems are mutually exclusive by configuration.
		if (bAllowLegs)
			BotCombat_AbilityWindows(pPlayer, ext, flNow, bWeightsOn);
		BotCmd_DriveZoom(pPlayer, st.m_bCanZoom && bInRange && !bCloseOnly);
		BotCombat_UpdatePose(pPlayer, nSlot, ext, flNow,
			bAllowLegs && BotCombat_WantsProne(pPlayer, ext, pTarget, vecEye, bCurLos, flNow));
		if (flCurDist < BOTCOMBAT_MELEE_DIST && flNow >= st.m_flNextMelee)
		{
			BotCmd_DrivePressButtons(pPlayer, BOTBTN_MELEE);
			st.m_flNextMelee = flNow + BOTCOMBAT_MELEE_INTERVAL;
		}
		if (!st.m_bInFight)
		{
			if (bAllowLegs)
				BotCombat_StartLegs(pPlayer, flSkill);
			st.m_bInFight = true;
			if (st.m_flNextCover <= flNow)
				st.m_flNextCover = flNow + BotCombat_Rand(BOTCOMBAT_COVER_SEEK_MIN, BOTCOMBAT_COVER_SEEK_MAX);
			if (BotCombat_CanLog(st))
			{
				Msg(eDLL_T::SERVER, "[BOT-COMBAT] slot=%d engage target=%d dist=%.0f skill=%.2f\n",
					nSlot, nPick, flCurDist, flSkill);
			}
		}
		if (bAllowLegs)
			BotCmd_DriveStrafeAdvance(pPlayer, flCurDist > Max(st.m_flStopShoot, BOTCOMBAT_OPTIMAL_DIST) ? 1.0f : 0.0f);
		st.m_bPursuing = false;
		st.m_bSuppressing = false;
		st.m_bSuppressDone = false;
		st.m_flPursueUntil = 0.0f;
		st.m_bOwned = true;
		if (bAllowLegs && BotCombat_WantsCover(st, flCurDist, flNow) && BotCombat_StartCover(pPlayer, nSlot, st, pTarget, flNow))
			return BotCombat_RunCover(pPlayer, nSlot, st, nEdict, bCurLos, flCurDist, flNow, flAimSkill);
		return true;
	}

	BotCmd_DriveZoom(pPlayer, false);
	if (bCurLos)
	{
		BotCombat_EvadeEnd(ext);
		if (st.m_bPursuing)
		{
			if (bAllowLegs)
			{
				BotNav_ClearPath(nSlot);
				BotCmd_DriveStop(pPlayer);
			}
			st.m_bPursuing = false;
		}
		st.m_bInFight = false;
		st.m_bOwned = true;
		BotAim_SetParams(nSlot, flAimSkill, flEngage, false);
		BotCmd_DriveFacePlayer(pPlayer, nEdict, BOTCOMBAT_AIM_DROP);
		BotCmd_DriveTrigger(pPlayer, BotCombat_ForcedFire(pPlayer, st, ext, flNow));
		return true;
	}

	if (!bCurRemember)
	{
		if (BotCombat_CanLog(st))
			Msg(eDLL_T::SERVER, "[BOT-COMBAT] slot=%d lost\n", nSlot);
		st.m_nTarget = -1;
		BotCombat_Leave(pPlayer, st);
		return false;
	}

	BotContact_s& chase = s_contacts[nSlot][nPick];
	if (!chase.m_bHasLast
		|| !IsFinite(chase.m_vecLastSeen.x) || !IsFinite(chase.m_vecLastSeen.y) || !IsFinite(chase.m_vecLastSeen.z))
	{
		st.m_nTarget = -1;
		BotCombat_Leave(pPlayer, st);
		return false;
	}

	if (BotCombat_WantsSuppress(st, pTarget, chase, flNow))
	{
		if (!st.m_bSuppressing)
		{
			st.m_bSuppressing = true;
			st.m_bPursuing = false;
			if (bAllowLegs)
			{
				BotCmd_DriveStop(pPlayer);
				BotNav_ClearPath(nSlot);
			}
			if (BotCombat_CanLog(st))
				Msg(eDLL_T::SERVER, "[BOT-COMBAT] slot=%d suppress\n", nSlot);
		}
		st.m_bOwned = true;
		st.m_bInFight = false;
		BotAim_SetParams(nSlot, flAimSkill, flEngage, true);
		const Vector3D aim(chase.m_vecLastSeen.x, chase.m_vecLastSeen.y, chase.m_vecLastSeen.z + BOTCOMBAT_SUPPRESS_AIM_Z);
		BotCmd_DriveFacePoint(pPlayer, aim);
		BotCombat_FireWindow(pPlayer, st);
		BotCmd_DriveTrigger(pPlayer, true);
		return true;
	}
	if (st.m_bSuppressing)
	{
		// The suppressive window ran out: resume the chase.
		st.m_bSuppressing = false;
		st.m_bSuppressDone = true;
		BotCmd_DriveTrigger(pPlayer, false);
	}

	if (!st.m_bPursuing)
	{
		st.m_bPursuing = true;
		st.m_bInFight = false;
		st.m_flPursueUntil = flNow + BotCombat_PursueTime();
		BotCmd_DriveTrigger(pPlayer, false);
		if (bAllowLegs)
		{
			BotCmd_DriveStop(pPlayer);
			BotNav_ClearPath(nSlot);
		}
		if (BotCombat_CanLog(st))
			Msg(eDLL_T::SERVER, "[BOT-COMBAT] slot=%d pursue\n", nSlot);
	}
	st.m_bOwned = true;
	BotAim_SetParams(nSlot, flAimSkill, flEngage, true);

	if (flNow >= st.m_flPursueUntil)
	{
		if (BotCombat_CanLog(st))
			Msg(eDLL_T::SERVER, "[BOT-COMBAT] slot=%d lost\n", nSlot);
		st.m_nTarget = -1;
		BotCombat_Leave(pPlayer, st);
		return false;
	}

	if (!bAllowLegs)
		return true;

	if (!BotNav_HasPath(nSlot) && !BotNav_Arrived(nSlot))
	{
		const BotNavPathResult_t e = BotNav_RequestPath(nSlot, org, chase.m_vecLastSeen, false);
		if (e == BOTNAV_FAIL)
		{
			if (BotCombat_CanLog(st))
				Msg(eDLL_T::SERVER, "[BOT-COMBAT] slot=%d lost\n", nSlot);
			st.m_nTarget = -1;
			BotCombat_Leave(pPlayer, st);
			return false;
		}
		if (e == BOTNAV_WAIT)
			return true;
	}

	if (BotNav_HasPath(nSlot))
		BotNav_Follow(pPlayer, nSlot);

	if (BotNav_Arrived(nSlot))
	{
		if (BotCombat_CanLog(st))
			Msg(eDLL_T::SERVER, "[BOT-COMBAT] slot=%d lost\n", nSlot);
		BotNav_ClearPath(nSlot);
		st.m_nTarget = -1;
		BotCombat_Leave(pPlayer, st);
		return false;
	}

	return true;
}
