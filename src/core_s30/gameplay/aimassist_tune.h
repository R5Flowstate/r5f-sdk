#ifndef CORE_S30_AIMASSIST_TUNE_H
#define CORE_S30_AIMASSIST_TUNE_H
//=============================================================================//
//
// Purpose: player aim assist strength sliders (gamepad_custom_assist_strength,
// gamepad_custom_assist_strength_ads), applied where the playlist sets
// aimassist_player_tune_allowed and clamped to its tune min/max, or freely in
// local play; and local-play aim assist tuning (aimassist_local_override plus the
// aimassist_local_* values) that replaces the playlist's aim assist settings.
//
//=============================================================================//

void S30AimAssistTune_RegisterConVars(void);
bool S30AimAssistTune_Install(void);
// Connected to a server on this machine (local lobby, local match, own dedi).
bool S30LocalPlay_IsActive(void);

#endif // CORE_S30_AIMASSIST_TUNE_H
