//=============================================================================//
//
// Purpose: gameplay feature registration. See gameplay_s30.h.
//
//=============================================================================//
#include "gameplay.h"
#include "move_twins.h"
#include "visual_clutter.h"
#include "bodygroup_probe.h"
#include "weap_cycle_kbm.h"
#include "rui_stretch.h"
#include "discord.h"
#include "movement_compat.h"
#include "dodge_rules.h"
#include "trigger_cannon.h"
#include "rider_moveyaw.h"
#include "pso_cache.h"
#include "aimassist_tune.h"

void S30Gameplay_Install(void)
{
	S30MoveTwins_Install();
	S30VisualClutter_Install();
	S30BodygroupProbe_Install();
	S30WeapCycleKbm_Install();
	S30RuiStretch_Install();
	S30MovementCompat_Register();
	S30DodgeRules_Install();
	S30TriggerCannon_Install();
	S30RiderMoveYaw_Install();
	S30PsoCache_Resolve();
	S30AimAssistTune_Install();
}

void S30Gameplay_RegisterConVars(void)
{
	S30MoveTwins_RegisterConVars();
	S30VisualClutter_RegisterConVars();
	S30WeapCycleKbm_RegisterConVars();
	S30RuiStretch_RegisterConVars();
	S30Discord_RegisterConVars();
	S30DodgeRules_RegisterConVars();
	S30TriggerCannon_RegisterConVars();
	S30RiderMoveYaw_RegisterConVars();
	S30PsoCache_RegisterConVars();
	S30AimAssistTune_RegisterConVars();
}

void S30Gameplay_Start(void)
{
	S30Discord_Start();
	S30PsoCache_Start();
}
