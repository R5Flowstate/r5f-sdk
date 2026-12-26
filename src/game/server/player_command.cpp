//====== Copyright � 1996-2005, Valve Corporation, All rights reserved. =======//
//
// Purpose
//
// $NoKeywords: $
//=============================================================================//
#include "core/stdafx.h"
#include "engine/server/server_bench.h"
#include <atomic>
#include <cmath>
#include "engine/server/server.h"
#include "engine/client/client.h"

#include "player_command.h"
#include "game/shared/in_buttons.h"
#include "skydive.h"
#include "game/server/energize.h"
#include "game/server/akimbo.h"
#include "game/shared/weapon_heat.h"
#include "game/shared/weapon_script_vars.h"
#include "mantle_boost.h"
#include "bridge_cmd_chain.h"
#include "bot_cmd.h"
#include "game/shared/dt_extend.h"
#if defined(SDK_WIP)
#include "slop/vehicle_pack/vehicle_pack.h"
#endif // SDK_WIP


// Last consumed slot-0 usercmd identity for the SendSnapshot ack-trace probe.
std::atomic<int> g_bridgeLastUcmdCmdNumber{ -1 };
std::atomic<int> g_bridgeLastUcmdTickCount{ -1 };

// Per-slot command number of the last usercmd actually executed, not last received.
std::atomic<int> g_bridgeLastExecCmdNumber[MAX_PLAYERS] = {};

//-----------------------------------------------------------------------------
// Purpose
//-----------------------------------------------------------------------------
CPlayerMove::CPlayerMove(void)
{
}

//-----------------------------------------------------------------------------
// Purpose: Runs movement commands for the player
// Input: *player -
// *ucmd -
// *moveHelper -
//-----------------------------------------------------------------------------
// Wrapper skips and movement-budget drops both skip mantle/energize/exec stamp.
// g_PlayerMove data global; vtable slot 1 is RunCommand (RVA, no code to pattern).
static constexpr ptrdiff_t PMOVE_RVA_G_PLAYERMOVE = 0x23A4B38;

static ConVar bridge_pmove_diag("bridge_pmove_diag", "0", FCVAR_DEVELOPMENTONLY,
	"[PMOVE] one-shot entry probe for CPlayerMove::RunCommand plus a rate-limited "
	"report when a command is dropped by the movement-time budget. 0 = silent.");

static int s_nPlayerRunCount[MAX_PLAYERS + 1];

int PlayerMove_RunCount(const CPlayer* player)
{
	const int nEdict = player ? static_cast<int>(player->GetEdict()) : 0;
	return (nEdict >= 1 && nEdict <= MAX_PLAYERS) ? s_nPlayerRunCount[nEdict] : 0;
}

// RunCommand stores the command angles as eye angles unchecked, and script SetAngles
// raises (host shutdown) outside +/-360. Bot, demo and portal-rewritten commands
// never pass the wire clamp.
static void PlayerCmd_RepairAngles(QAngle& ang)
{
	for (int i = 0; i < 3; ++i)
	{
		const float a = ang[i];
		if (isfinite(a) && fabsf(a) <= 360.0f)
			continue;

		float fixed = isfinite(a) ? AngleNormalize(a) : 0.0f;
		if (!isfinite(fixed) || fabsf(fixed) > 180.0f)
			fixed = 0.0f;
		ang[i] = fixed;

		static uint32_t s_nRepairs = 0;
		if (++s_nRepairs <= 8)
			Warning(eDLL_T::SERVER, "[PMOVE] command angle %g repaired to %g\n", a, fixed);
	}
}

static ConVar bridge_angle_lock_diag("bridge_angle_lock_diag", "1", FCVAR_DEVELOPMENTONLY,
	"[ANG-LOCK] logs every server angle snap on a human player and each command whose "
	"view angles RunCommand discards because the snap is newer than the command's world_angle_tick.");

// Server CPlayer: snapped eye angles, the tick they were snapped at, and the flag word
// whose 0x80 bit makes RunCommand take command angles regardless.
static constexpr ptrdiff_t PLAYER_OFF_SNAP_ANGLES = 0x5E2C;
static constexpr ptrdiff_t PLAYER_OFF_SNAP_TICK   = 0x5E38;
static constexpr ptrdiff_t PLAYER_OFF_ANGLE_FLAGS = 0x234;

static void PlayerCmd_AngleLockDiag(const CPlayer* player, const CUserCmd* ucmd)
{
	if (!bridge_angle_lock_diag.GetBool() || !player || !ucmd || player->IsBot())
		return;
	const int nEdict = static_cast<int>(player->GetEdict());
	if (nEdict < 1 || nEdict > MAX_PLAYERS)
		return;

	const uint8_t* const p = reinterpret_cast<const uint8_t*>(player);
	const int nSnapTick = *reinterpret_cast<const int*>(p + PLAYER_OFF_SNAP_TICK);
	const float* const snap = reinterpret_cast<const float*>(p + PLAYER_OFF_SNAP_ANGLES);

	static int s_nLastSnapTick[MAX_PLAYERS + 1];
	static uint32_t s_nSnaps[MAX_PLAYERS + 1];
	if (nSnapTick != s_nLastSnapTick[nEdict])
	{
		const int nPrev = s_nLastSnapTick[nEdict];
		s_nLastSnapTick[nEdict] = nSnapTick;
		const uint32_t n = ++s_nSnaps[nEdict];
		if (n <= 64 || (n % 256) == 0)
			Msg(eDLL_T::SERVER, "[ANG-LOCK] snap #%u edict=%d tick=%d (+%d) angles=(%.2f %.2f) now=%d\n",
				n, nEdict, nSnapTick, nSnapTick - nPrev, snap[0], snap[1], gpGlobals->tickCount);
	}

	const bool bTakesCmd = (*reinterpret_cast<const int*>(p + PLAYER_OFF_ANGLE_FLAGS) & 0x80) != 0
		|| nSnapTick < ucmd->world_angle_tick;
	if (bTakesCmd)
		return;

	static uint32_t s_nDiscards[MAX_PLAYERS + 1];
	const uint32_t n = ++s_nDiscards[nEdict];
	if (n <= 32 || (n % 128) == 0)
		Warning(eDLL_T::SERVER, "[ANG-LOCK] discard #%u edict=%d cmd=%d worldAngleTick=%d snapTick=%d now=%d "
			"cmdYaw=%.2f snapYaw=%.2f\n",
			n, nEdict, ucmd->command_number, ucmd->world_angle_tick, nSnapTick, gpGlobals->tickCount,
			ucmd->viewangles.y, snap[1]);
}

void CPlayerMove::StaticRunCommand(CPlayerMove* thisp, CPlayer* player, CUserCmd* ucmd, IMoveHelper* moveHelper)
{
	const CBenchScope bench(BENCH_USERCMD);
	const CBenchCommandScope benchCmd;
	CmdChain_Bump(CMDCHAIN_WRAPPER_ENTERED);
	{
		const int nEdict = player ? static_cast<int>(player->GetEdict()) : 0;
		if (nEdict >= 1 && nEdict <= MAX_PLAYERS)
			++s_nPlayerRunCount[nEdict];
	}

	// Proves the detour actually reaches our body -- print before any early exit.
	if (bridge_pmove_diag.GetBool())
	{
		static bool s_bEntryLogged = false;
		if (!s_bEntryLogged)
		{
			s_bEntryLogged = true;
			Msg(eDLL_T::SERVER, "[PMOVE] StaticRunCommand entry (first call) edict=%d cmd=%d frametime=%.5f\n",
				player ? static_cast<int>(player->GetEdict()) : -1,
				ucmd ? ucmd->command_number : -1,
				ucmd ? ucmd->frametime : -1.0f);
		}
	}

	PlayerCmd_RepairAngles(ucmd->viewangles);
	PlayerCmd_RepairAngles(ucmd->pitchangles);

	CClientExtended* const cle = g_pServer->GetClientExtended(player->GetEdict() - 1);
	float playerFrameTime;

	// Non-finite wire frametime would poison the movement budget (NaN clears no
	// comparison, so the drop check never fires). Scrub to tick unconditionally.
	if (!isfinite(ucmd->frametime))
	{
		static uint32_t s_nNonFiniteFt = 0;
		if (++s_nNonFiniteFt <= 8)
			Warning(eDLL_T::SERVER, "[PMOVE] non-finite frametime -- clamped to tick\n");
		ucmd->frametime = TICK_INTERVAL;
	}
	
	// Always default to clamped UserCmd frame time if this cvar is set
	if (player_disallow_negative_frametime->GetBool())
		playerFrameTime = fmaxf(ucmd->frametime, 0.0f);
	else
	{
		if (player->m_bGamePaused)
			playerFrameTime = 0.0f;
		else
			playerFrameTime = TICK_INTERVAL;

		if (ucmd->frametime)
			playerFrameTime = ucmd->frametime;
	}

	if (sv_clampPlayerFrameTime->GetBool() && player->m_joinFrameTime > ((*g_pflServerFrameTimeBase) + playerframetimekick_margin->GetFloat()))
		playerFrameTime = 0.0f;

	const float timeAllowedForProcessing = cle->ConsumeMovementTimeForUserCmdProcessing(playerFrameTime);

	if (!player->IsBot() && (timeAllowedForProcessing < playerFrameTime))
	{
		CmdChain_Bump(CMDCHAIN_WRAPPER_BUDGET_DROP);

		// A dropped command the client already predicted (a shot, a jump) is simulated again
		// from the server's state, so its sounds play twice. Printed at most once a second.
		{
			static uint32_t s_nDropped = 0;
			static float s_flLastDropLog = 0.0f;
			const float flNow = static_cast<float>(Plat_FloatTime());

			++s_nDropped;
			if ((flNow - s_flLastDropLog) > 1.0f)
			{
				s_flLastDropLog = flNow;
				Warning(eDLL_T::SERVER,
					"[PMOVE] cmd %d dropped by movement budget (#%u): allowed=%.5f want=%.5f buttons=0x%X edict=%d\n",
					ucmd->command_number, s_nDropped, timeAllowedForProcessing, playerFrameTime,
					static_cast<unsigned>(ucmd->buttons), static_cast<int>(player->GetEdict()));
			}
		}
		return; // Don't process this command
	}

	// Author velocity before movement integrates it. After would be one command behind.
	SkydiveBridge_Think(player, ucmd, playerFrameTime);
#if defined(SDK_WIP)
	VehiclePack_OnRunCommand(player, ucmd);
#endif // SDK_WIP

	const float flFreezeScale = GameTimescale_WorldScale();
	if (flFreezeScale < 1.0f)
		ucmd->frametime *= flFreezeScale;

	PlayerCmd_AngleLockDiag(player, ucmd);
	CPlayerMove__RunCommand(thisp, player, ucmd, moveHelper);

	CmdChain_Bump(CMDCHAIN_ENGINE_RETURNED);

	if (player->IsBot())
		BotCmd_OnCommandRan(player, ucmd);

	// Energize FSM tick: per executed usercmd, not PlayerRunCommand (no callers).
	EnergizeBridge_Think(player, ucmd);
	AkimboBridge_Think(player, ucmd);

	// Sync laserSightColor userinfo into DT_Player.
	LaserSightColorBridge_Think(player);

	// Publish this consumed cmd's identity for the SendSnapshot ack-trace probe.
	if (player->GetEdict() == 1 && ucmd)
	{
		g_bridgeLastUcmdCmdNumber.store(static_cast<int>(ucmd->command_number), std::memory_order_relaxed);
		g_bridgeLastUcmdTickCount.store(static_cast<int>(ucmd->tick_count), std::memory_order_relaxed);
	}

	// [CMDTICK-EXEC] publish the executed command number for the wire stamp (all slots).
	if (ucmd)
	{
		const int nSlot = static_cast<int>(player->GetEdict()) - 1;
		if (nSlot >= 0 && nSlot < MAX_PLAYERS)
		{
			g_bridgeLastExecCmdNumber[nSlot].store(
				static_cast<int>(ucmd->command_number), std::memory_order_relaxed);
			CmdChain_Bump(CMDCHAIN_STAMP_EXEC);
		}
	}

}

void VPlayerMove::Detour(const bool bAttach) const
{
	// Print resolved target, attach result, and live vtable slot 1.
	const LONG nResult = DetourSetup(&CPlayerMove__RunCommand, &CPlayerMove::StaticRunCommand, bAttach);

	if (bAttach)
	{
		// g_PlayerMove object (dedi S21 layout): the vtable ptr IS the object's first
		// qword; slot 1 is CPlayerMove::RunCommand -- what engine helper dispatches.
		void** const ppPlayerMoveVtbl = *reinterpret_cast<void***>(
			g_GameDll.GetModuleBase() + PMOVE_RVA_G_PLAYERMOVE);

		Msg(eDLL_T::SERVER,
			"[PMOVE-ATTACH] target=%p detour=%p result=%ld vtbl=%p slot1=%p\n",
			reinterpret_cast<void*>(CPlayerMove__RunCommand),
			reinterpret_cast<void*>(&CPlayerMove::StaticRunCommand),
			static_cast<long>(nResult),
			reinterpret_cast<void*>(ppPlayerMoveVtbl),
			ppPlayerMoveVtbl ? ppPlayerMoveVtbl[1] : nullptr);
	}
}
