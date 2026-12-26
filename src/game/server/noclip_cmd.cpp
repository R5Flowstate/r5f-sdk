//=============================================================================//
//
// Purpose: noclip requests carried on S30 usercmds.
//
// A noclip console command changes the movetype when the string command is
// processed, between usercmds, while the client only learns it from a later
// snapshot; the commands in that window run in different modes on each side.
// The S30 client instead marks the request on one usercmd and predicts the
// switch on it, and the dedi applies it right before running that command.
//
//=============================================================================//
#include "core/stdafx.h"
#include "tier1/cvar.h"
#include "common/global.h"
#include "baseentity.h"
#include "game/shared/usercmd.h"
#include "game/shared/activity_s3_to_s21.h"
#include "script_error_guard.h"
#include "game/shared/vscript_gamedll_defs.h"
#include "vscript/languages/squirrel_re/vsquirrel.h"
#include "noclip_cmd.h"

// Only non-default replicated values reach clients at connect, so this
// defaults to 0 and is switched on once the server VM is up.
static ConVar sv_bridge_noclip_cmd("sv_bridge_noclip_cmd", "0", FCVAR_RELEASE | FCVAR_REPLICATED,
	"Tell S30 clients to send noclip requests on usercmds instead of string commands.");

void NoclipCmd_Init(void)
{
	static bool s_bArmed = false;
	if (s_bArmed)
		return;
	s_bArmed = true;
	sv_bridge_noclip_cmd.SetValue(1);
}

void NoclipCmd_PreRunCommand(CPlayer* pPlayer, CUserCmd* pUserCmd)
{
	if (!pPlayer || !pUserCmd || !(pUserCmd->impulse & kNoclipCmdRequest))
		return;
	const bool bEnable = (pUserCmd->impulse & kNoclipCmdEnable) != 0;
	pUserCmd->impulse &= ~(kNoclipCmdRequest | kNoclipCmdEnable);

	// S21 clients carry a real impulse in these bits.
	if (!Bridge_ClientIsS30())
		return;

	static uint32_t s_nLog = 0;
	const bool bLog = ++s_nLog <= 64 || (s_nLog % 500) == 0;
	if (!sv_cheats || !sv_cheats->GetBool())
	{
		if (bLog)
			Warning(eDLL_T::SERVER, "[NOCLIP-CMD] cmd %d refused: sv_cheats is off\n", pUserCmd->command_number);
		return;
	}
	if (!g_pServerScript)
		return;

	const HSCRIPT hFunc = g_pServerScript->FindFunction("CodeCallback_NoclipCommand", nullptr, nullptr);
	const HSCRIPT hPlayer = reinterpret_cast<CBaseEntity*>(pPlayer)->GetScriptInstance();
	if (!hFunc || !hPlayer)
	{
		if (bLog)
			Warning(eDLL_T::SERVER, "[NOCLIP-CMD] cmd %d dropped: %s\n", pUserCmd->command_number,
				hFunc ? "player has no script instance" : "CodeCallback_NoclipCommand not in the server VM");
		return;
	}

	ScriptVariant_t args[2];
	args[0] = hPlayer;
	args[1] = bEnable;
	ScriptErrorGuard_Execute(hFunc, args, 2, nullptr, "CodeCallback_NoclipCommand");

	const int nMoveType = static_cast<uint8_t>(reinterpret_cast<const CBaseEntity*>(pPlayer)->Diag_MoveType());
	if (bLog)
		Msg(eDLL_T::SERVER, "[NOCLIP-CMD] cmd %d asks %s -> movetype %d\n", pUserCmd->command_number,
			bEnable ? "NOCLIP" : "WALK", nMoveType);
}
