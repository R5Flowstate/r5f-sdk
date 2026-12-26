#if defined(CLIENT_DLL)
//====== Copyright (c) 1996-2005, Valve Corporation, All rights reserved. =======//
//
// Purpose
//
// $NoKeywords: $
//
//=============================================================================//
#include "usercmd.h"
#include "tier1/utlbuffer.h"
#include "game/shared/in_buttons.h"
#include "game/shared/weapon_types.h"
#include "game/shared/shared_activity.h"
#include "game/shared/activity_s3_to_s21.h"

ConVar usercmd_frametime_max("usercmd_frametime_max", "0.100"   , FCVAR_REPLICATED | FCVAR_DEVELOPMENTONLY, "The largest amount of simulation seconds a UserCmd can have." );
ConVar usercmd_frametime_min("usercmd_frametime_min", "0.002857", FCVAR_REPLICATED | FCVAR_DEVELOPMENTONLY, "The smallest amount of simulation seconds a UserCmd can have.");

ConVar usercmd_dualwield_enable("usercmd_dualwield_enable", "0", FCVAR_REPLICATED | FCVAR_RELEASE, "Allows setting dual wield cycle slots, and activating multiple inventory weapons from UserCmd.");

static void UserCmd_ClampSmartAmmoTargets(CUserCmd* const ucmd)
{
	for (int i = 0; i < MAX_ACTIVE_WEAPONS; ++i)
	{
		SmartAmmo_UnlagData& data = ucmd->smartAmmoUnlag[i];

		if (data.targetCount < 0 || data.targetCount > SMART_AMMO_TRACKER_MAX_TARGETS)
			data.Reset();
	}
}

//-----------------------------------------------------------------------------
// Purpose: Clamp untrusted usercommand.
// Input: *ucmd -
//-----------------------------------------------------------------------------
void ClampUserCmd(CUserCmd* ucmd)
{
	UserCmd_ClampSmartAmmoTargets(ucmd);

	// Initialize the camera position as <0,0,0>, this should at least avoid
	// crash and meme behaviors.
	if (!ucmd->camerapos.IsValid())
		ucmd->camerapos.Init();

	// Viewangles must be normalized; applying invalid angles on the client
	// will result in undefined behavior.
	ucmd->viewangles.Normalize();
	ucmd->pitchangles.Normalize();

	// Some players abused a feature of the engine which allows you to perform
	// custom weapon activities. After some research, it appears that only the
	// 'ACT_VM_WEAPON_INSPECT' was supposed to work for standard games, all the
	// other activities appears to be for development or testing, therefore, we
	// should only allow 'ACT_VM_WEAPON_INSPECT' if cheats are disabled.
	if (!sv_cheats->GetBool() && ucmd->weaponactivity != ACT_VM_WEAPON_INSPECT)
		ucmd->weaponactivity = ACT_NONE;

	// On the client, the frame time must be within 'usercmd_frametime_min'
	// and 'usercmd_frametime_max'. Testing revealed that speed hacking could
	// be achieved by sending bogus frame times. Clamp the networked frame
	// time to the exact values that the client should be using to make sure
	// it couldn't be circumvented by busting out the client side clamps.
	if (host_timescale->GetFloat() == 1.0f)
		ucmd->frametime = Clamp(ucmd->frametime,
			usercmd_frametime_min.GetFloat(),
			usercmd_frametime_max.GetFloat());

	// Checks are only required if cycleslot is valid; see 'CPlayer::UpdateWeaponSlots'.
	// weaponindex folds below regardless: a HOLSTERED/ANY marker must never
	// smuggle a raw wire hand past this gate into UpdateWeaponSlots.
	const bool dualWieldEnabled = usercmd_dualwield_enable.GetBool();

	if (ucmd->cycleslot != WEAPON_INVENTORY_SLOT_INVALID
		&& ucmd->cycleslot != WEAPON_INVENTORY_SLOT_HOLSTERED
		&& ucmd->cycleslot != WEAPON_INVENTORY_SLOT_ANY)
	{
		// Dual-wield cycle slots stay blocked unless explicitly enabled.
		// Bound is the S21 gadget slot (5=ordnance, 6=survival), not dedi anti-titan. Dual wield starts at 7.
		if (!dualWieldEnabled && ucmd->cycleslot > WEAPON_INVENTORY_SLOT_S21_GADGET)
			ucmd->cycleslot = WEAPON_INVENTORY_SLOT_S21_GADGET;

		// m_selectedWeapons is size 2; clamp so it never reads OOB.
		// weaponindex INVALID is 0xFF -- invalidate the slot, do not fold it to a hand.
		if (ucmd->weaponindex == WEAPON_INVENTORY_SLOT_INVALID)
			ucmd->cycleslot = WEAPON_INVENTORY_SLOT_INVALID;
	}

	// HOLSTERED/ANY skip the block above. Native UpdateWeaponSlots movsx-indexes
	// activeWeapons[2] from weaponindex; pin INVALID to PRIMARY_0. Leave 0xFD/0xFE.
	if ((ucmd->cycleslot == WEAPON_INVENTORY_SLOT_HOLSTERED
		|| ucmd->cycleslot == WEAPON_INVENTORY_SLOT_ANY)
		&& ucmd->weaponindex == WEAPON_INVENTORY_SLOT_INVALID)
		ucmd->weaponindex = WEAPON_INVENTORY_SLOT_PRIMARY_0;

	// Fold the hand unconditionally. Weapon_UpdateSelection indexes unchecked.
	if (ucmd->weaponindex != WEAPON_INVENTORY_SLOT_INVALID
		&& ucmd->weaponindex >= WEAPON_INVENTORY_SLOT_PRIMARY_1)
		dualWieldEnabled
		? ucmd->weaponindex = WEAPON_INVENTORY_SLOT_PRIMARY_1
		: ucmd->weaponindex = WEAPON_INVENTORY_SLOT_PRIMARY_0;
}

 //-----------------------------------------------------------------------------
// Purpose: Read in a delta compressed usercommand.
// Input: *buf -
// *move -
// *from -
// Output: random seed
//-----------------------------------------------------------------------------
int ReadUserCmd(bf_read* buf, CUserCmd* move, CUserCmd* from)
{
	const int seed = v_ReadUserCmd(buf, move, from);
	ClampUserCmd(move);

	return seed;
}
int ReadUserCmdExtended(bf_read* buf, CUserCmdExtended* move, CUserCmdExtended* from)
{
	const int seed = v_ReadUserCmdExtended(buf, move, from);
	ClampUserCmd(move);

	return seed;
}

//-----------------------------------------------------------------------------
void VUserCmd::Detour(const bool bAttach) const
{
	DetourSetup(&v_ReadUserCmd, &ReadUserCmd, bAttach);
	DetourSetup(&v_ReadUserCmdExtended, &ReadUserCmdExtended, bAttach);
}
#else // !CLIENT_DLL
//====== Copyright (c) 1996-2005, Valve Corporation, All rights reserved. =======//
//
// Purpose
//
// $NoKeywords: $
//
//=============================================================================//
#include "usercmd.h"
#include "tier1/utlbuffer.h"
#include "game/shared/in_buttons.h"
#include "game/shared/weapon_types.h"
#include "game/shared/shared_activity.h"
#include "game/server/hover_vehicle.h"
#include "game/shared/activity_s3_to_s21.h"

ConVar usercmd_frametime_max("usercmd_frametime_max", "0.100"   , FCVAR_REPLICATED | FCVAR_DEVELOPMENTONLY, "The largest amount of simulation seconds a UserCmd can have." );
ConVar usercmd_frametime_min("usercmd_frametime_min", "0.002857", FCVAR_REPLICATED | FCVAR_DEVELOPMENTONLY, "The smallest amount of simulation seconds a UserCmd can have.");

ConVar usercmd_dualwield_enable("usercmd_dualwield_enable", "0", FCVAR_REPLICATED | FCVAR_RELEASE, "Allows setting dual wield cycle slots, and activating multiple inventory weapons from UserCmd.");

// Lag compensation walks targetCount handles out of the fixed 8-entry array with
// no bound of its own.
static void UserCmd_ClampSmartAmmoTargets(CUserCmd* const ucmd)
{
	for (int i = 0; i < MAX_ACTIVE_WEAPONS; ++i)
	{
		SmartAmmo_UnlagData& data = ucmd->smartAmmoUnlag[i];

		if (data.targetCount >= 0 && data.targetCount <= SMART_AMMO_TRACKER_MAX_TARGETS)
			continue;

		static volatile LONG s_nCaught = 0;
		const LONG nCaught = InterlockedIncrement(&s_nCaught);
		if (nCaught <= 16 || (nCaught % 500) == 0)
			Warning(eDLL_T::SERVER, "[SEC][USERCMD] smart ammo targetCount %d reset (weapon %d, #%ld)\n",
				data.targetCount, i, nCaught);

		data.Reset();
	}
}

//-----------------------------------------------------------------------------
// Purpose: Clamp untrusted usercommand.
// Input: *ucmd -
//-----------------------------------------------------------------------------
void ClampUserCmd(CUserCmd* ucmd)
{
	if (ucmd)
		HoverVehicle_RecordCmdFrametime(ucmd);

	UserCmd_ClampSmartAmmoTargets(ucmd);

	// commandType selects a script callback; anything outside the enum is dropped.
	for (int i = 0; i < NUM_PING_COMMANDS; ++i)
	{
		PingCommand_s& ping = ucmd->m_pingCommands[i];
		if (ping.commandType < PING_INVALID || ping.commandType > LAST_PING_COMMAND ||
			!ping.pingOrigin.IsValid())
			ping.Reset();
	}

	// Initialize the camera position as <0,0,0>, this should at least avoid
	// crash and meme behaviors.
	if (!ucmd->camerapos.IsValid())
		ucmd->camerapos.Init();

	if (!ucmd->viewangles.IsValid())
		ucmd->viewangles.Init();
	if (!ucmd->pitchangles.IsValid())
		ucmd->pitchangles.Init();

	// Viewangles must be normalized; applying invalid angles on the client
	// will result in undefined behavior.
	ucmd->viewangles.Normalize();
	ucmd->pitchangles.Normalize();

	// Only the client's inspect passes when cheats are off: in the numbering of the
	// client build served (S21 564, S30.1 562; c2s xlat runs after this clamp).
	static const int s_nClientInspect = Bridge_ClientActivityByName("ACT_VM_WEAPON_INSPECT");
	if (!sv_cheats->GetBool() && ucmd->weaponactivity != s_nClientInspect)
		ucmd->weaponactivity = ACT_NONE;

	// On the client, the frame time must be within 'usercmd_frametime_min'
	// and 'usercmd_frametime_max'. Testing revealed that speed hacking could
	// be achieved by sending bogus frame times. Clamp the networked frame
	// time to the exact values that the client should be using to make sure
	// it couldn't be circumvented by busting out the client side clamps.
	if (host_timescale->GetFloat() == 1.0f)
		ucmd->frametime = Clamp(ucmd->frametime,
			usercmd_frametime_min.GetFloat(),
			usercmd_frametime_max.GetFloat());

	// NaN survives Clamp untouched (both comparisons are false); scrub it so no
	// non-finite value leaves intake.
	if (ucmd->frametime != ucmd->frametime)
		ucmd->frametime = usercmd_frametime_min.GetFloat();

	if (ucmd->forwardmove != ucmd->forwardmove)
		ucmd->forwardmove = 0.f;
	else
		ucmd->forwardmove = Clamp(ucmd->forwardmove, -1.0e9f, 1.0e9f);
	if (ucmd->sidemove != ucmd->sidemove)
		ucmd->sidemove = 0.f;
	else
		ucmd->sidemove = Clamp(ucmd->sidemove, -1.0e9f, 1.0e9f);
	if (ucmd->upmove != ucmd->upmove)
		ucmd->upmove = 0.f;
	else
		ucmd->upmove = Clamp(ucmd->upmove, -1.0e9f, 1.0e9f);

	// Checks are only required if cycleslot is valid; see 'CPlayer::UpdateWeaponSlots'.
	// weaponindex folds below regardless: a HOLSTERED/ANY marker must never
	// smuggle a raw wire hand past this gate into UpdateWeaponSlots.
	const bool dualWieldEnabled = usercmd_dualwield_enable.GetBool();

	// Wire-decoded originals: weaponindex is a 3-bit signed field [-4,3] and
	// cycleslot a 5-bit signed field [-16,15], both stored unsigned. Weapon_Update-
	// Selection indexes player arrays by these with no bound of its own, so any value
	// outside [PRIMARY_0, S21_GADGET] is a self-scoped OOB write the fold below neutralizes.
	const byte origWeaponIndex = ucmd->weaponindex;
	const byte origCycleSlot = ucmd->cycleslot;

	if (ucmd->cycleslot != WEAPON_INVENTORY_SLOT_INVALID
		&& ucmd->cycleslot != WEAPON_INVENTORY_SLOT_HOLSTERED
		&& ucmd->cycleslot != WEAPON_INVENTORY_SLOT_ANY)
	{
		// Dual-wield cycle slots stay blocked unless explicitly enabled.
		// Bound is the S21 gadget slot (5=ordnance, 6=survival), not dedi anti-titan. Dual wield starts at 7.
		if (!dualWieldEnabled && ucmd->cycleslot > WEAPON_INVENTORY_SLOT_S21_GADGET)
			ucmd->cycleslot = WEAPON_INVENTORY_SLOT_S21_GADGET;

		// m_selectedWeapons is size 2; clamp so it never reads OOB.
		// weaponindex INVALID is 0xFF -- invalidate the slot, do not fold it to a hand.
		if (ucmd->weaponindex == WEAPON_INVENTORY_SLOT_INVALID)
			ucmd->cycleslot = WEAPON_INVENTORY_SLOT_INVALID;
	}

	// HOLSTERED/ANY skip the block above. Native UpdateWeaponSlots movsx-indexes
	// activeWeapons[2] from weaponindex; pin INVALID to PRIMARY_0. Leave 0xFD/0xFE.
	if ((ucmd->cycleslot == WEAPON_INVENTORY_SLOT_HOLSTERED
		|| ucmd->cycleslot == WEAPON_INVENTORY_SLOT_ANY)
		&& ucmd->weaponindex == WEAPON_INVENTORY_SLOT_INVALID)
		ucmd->weaponindex = WEAPON_INVENTORY_SLOT_PRIMARY_0;

	// Fold the hand unconditionally. Weapon_UpdateSelection indexes unchecked.
	if (ucmd->weaponindex != WEAPON_INVENTORY_SLOT_INVALID
		&& ucmd->weaponindex >= WEAPON_INVENTORY_SLOT_PRIMARY_1)
		dualWieldEnabled
		? ucmd->weaponindex = WEAPON_INVENTORY_SLOT_PRIMARY_1
		: ucmd->weaponindex = WEAPON_INVENTORY_SLOT_PRIMARY_0;

	// A guard nobody can see is a guard nobody trusts: announce when intake had to
	// rewrite a hostile weapon selection so repeated OOB attempts are visible in logs.
	if (ucmd->weaponindex != origWeaponIndex || ucmd->cycleslot != origCycleSlot)
	{
		static long long s_oobSelCaught = 0;
		if (++s_oobSelCaught <= 16 || (s_oobSelCaught % 500) == 0)
			Warning(eDLL_T::SERVER,
				"[SEC][USERCMD] clamped out-of-range weapon selection: cycleslot 0x%02X->0x%02X "
				"weaponindex 0x%02X->0x%02X (#%lld)\n",
				origCycleSlot, ucmd->cycleslot, origWeaponIndex, ucmd->weaponindex, s_oobSelCaught);
	}
}

//-----------------------------------------------------------------------------
// Purpose: Read in a delta compressed usercommand.
// Input: *buf -
// *move -
// *from -
// Output: random seed
//-----------------------------------------------------------------------------
int ReadUserCmd(bf_read* buf, CUserCmd* move, CUserCmd* from)
{
	const int seed = v_ReadUserCmd(buf, move, from);
	ClampUserCmd(move);

	return seed;
}
int ReadUserCmdExtended(bf_read* buf, CUserCmdExtended* move, CUserCmdExtended* from)
{
	const int seed = v_ReadUserCmdExtended(buf, move, from);
	ClampUserCmd(move);

	return seed;
}

//-----------------------------------------------------------------------------
void VUserCmd::Detour(const bool bAttach) const
{
	DetourSetup(&v_ReadUserCmd, &ReadUserCmd, bAttach);
	DetourSetup(&v_ReadUserCmdExtended, &ReadUserCmdExtended, bAttach);
}
#endif // CLIENT_DLL
