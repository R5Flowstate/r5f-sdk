//=============================================================================//
//
// Purpose: [MOVE-SCALE] diagnostic. See move_scale_diag.h.
//
//=============================================================================//
#include "core/stdafx.h"
#include "tier1/cvar.h"
#include "game/server/player.h"
#include "game/shared/usercmd.h"
#include "move_scale_diag.h"

// Server CPlayer.
static constexpr ptrdiff_t MSD_PLAYER_OFF_SETTINGS        = 0x5F08; // player settings blob
static constexpr ptrdiff_t MSD_PLAYER_OFF_ACCELSCALE      = 0x5AF0; // m_Local.m_accelScale
static constexpr ptrdiff_t MSD_PLAYER_OFF_MOVESPEEDSCALE  = 0x6130; // m_playerMoveSpeedScale (networked)
static constexpr ptrdiff_t MSD_PLAYER_OFF_CACHEDMOVESCALE = 0x6134; // scale the accel selector multiplies by
static constexpr ptrdiff_t MSD_PLAYER_OFF_GROUNDFRICTION  = 0x6678; // m_groundFrictionScale
static constexpr ptrdiff_t MSD_PLAYER_OFF_SURFACEFRICTION = 0x6CE0;

// poseSettings[0] (standing) in the settings blob; lowSpeed .. sprintDeceleration are 8 floats at +68.
static constexpr ptrdiff_t MSD_SETTINGS_OFF_POSE0        = 120;
static constexpr ptrdiff_t MSD_POSE_OFF_LOWSPEED         = 68;

static constexpr int MSD_CMD_PERIOD = 64; // the client logs the same command numbers

static ConVar sv_move_scale_diag("sv_move_scale_diag", "0", FCVAR_DEVELOPMENTONLY,
	"[MOVE-SCALE] log ground-move scales and standing pose speeds on every 64th usercmd (pairs with the S30 client).");

void MoveScaleDiag_OnRunCommand(CPlayer* pPlayer, const CUserCmd* pCmd)
{
	if (!pPlayer || !pCmd || !sv_move_scale_diag.GetBool() || pPlayer->IsBot())
		return;
	const int nCmd = pCmd->command_number;
	if (nCmd <= 0 || (nCmd % MSD_CMD_PERIOD) != 0)
		return;

	const uint8_t* const p = reinterpret_cast<const uint8_t*>(pPlayer);
	const uint8_t* const pSettings = *reinterpret_cast<const uint8_t* const*>(p + MSD_PLAYER_OFF_SETTINGS);
	float pose[8] = {};
	if (pSettings)
		memcpy(pose, pSettings + MSD_SETTINGS_OFF_POSE0 + MSD_POSE_OFF_LOWSPEED, sizeof(pose));

	const auto F = [p](ptrdiff_t off) { return *reinterpret_cast<const float*>(p + off); };
	Msg(eDLL_T::SERVER,
		"[MOVE-SCALE] cmd %d fwd %.0f side %.0f | moveScale %.4f cached %.4f accelScale %.4f surfFric %.4f groundFric %.4f"
		" | pose0 low %.1f speed %.1f sprint %.1f accel %.1f decel %.1f lowAccel %.1f sprintAccel %.1f sprintDecel %.1f"
		" | ft %.5f clock %d %.5f\n",
		nCmd, pCmd->forwardmove, pCmd->sidemove,
		F(MSD_PLAYER_OFF_MOVESPEEDSCALE), F(MSD_PLAYER_OFF_CACHEDMOVESCALE), F(MSD_PLAYER_OFF_ACCELSCALE),
		F(MSD_PLAYER_OFF_SURFACEFRICTION), F(MSD_PLAYER_OFF_GROUNDFRICTION),
		pose[0], pose[1], pose[2], pose[3], pose[4], pose[5], pose[6], pose[7],
		pCmd->frametime, pPlayer->Diag_LastSimTicks(), pPlayer->Diag_LastSimRemainder());
}
