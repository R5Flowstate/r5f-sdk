//=============================================================================//
//
// Purpose: the sprint_boost status effect. The client scales its predicted move
// speed by max(speed_boost, sprint_boost while sprinting); this server only knows
// speed_boost. The move scale is cached once at the start of a command, before the
// sprint flag updates: a sprint that starts or stops counts from the next command.
//
//=============================================================================//
#include "core/stdafx.h"
#include "sprint_boost.h"
#include "game/server/mantle_boost.h"        // StatusEffect_LookupTypeByName
#include "game/server/melee_lunge_probe.h"   // GetStatusEffectSeverityAndTime
#include "game/server/player.h"
#include "game/server/util_server.h"

static constexpr ptrdiff_t SB_PLAYER_OFF_MOVE_SCALE = 0x6134; // cached move scale
static constexpr ptrdiff_t SB_PLAYER_OFF_SPRINTING  = 0x6D24; // m_fIsSprinting

struct SprintBoostSlot_t
{
	float m_flPlain;   // scale as the engine computed it
	float m_flWritten; // scale left in the player
};

static SprintBoostSlot_t s_sprintBoost[MAX_PLAYERS] = {};

static void (*v_Player_SetupMove)(CPlayer* pPlayer, void* pCmd, void* pHelper, void* pMove) = nullptr;

static float SprintBoost_Factor(CPlayer* const pPlayer, const int nType)
{
	float flSeverity = 0.0f;
	float flTime = 0.0f;
	GetStatusEffectSeverityAndTime(pPlayer, nType, &flSeverity, &flTime, false);
	return isfinite(flSeverity) ? flSeverity * 2.0f + 1.0f : 1.0f;
}

static void SprintBoost_Write(CPlayer* const pPlayer, SprintBoostSlot_t& slot)
{
	static int s_nType = -1;
	if (s_nType < 0)
		s_nType = StatusEffect_LookupTypeByName("sprint_boost");

	float flScale = slot.m_flPlain;
	if (s_nType >= 0 && *(reinterpret_cast<const uint8_t*>(pPlayer) + SB_PLAYER_OFF_SPRINTING))
	{
		const float flSprint = SprintBoost_Factor(pPlayer, s_nType);
		const float flSpeed = SprintBoost_Factor(pPlayer, *g_pStatusEffectTypeIndex_SpeedBoost);
		if (flSprint > flSpeed && flSpeed > 0.0f)
			flScale = flSpeed == 1.0f ? flScale * flSprint : flScale / flSpeed * flSprint;
	}
	*reinterpret_cast<float*>(reinterpret_cast<uint8_t*>(pPlayer) + SB_PLAYER_OFF_MOVE_SCALE) = flScale;
	slot.m_flWritten = flScale;
}

static SprintBoostSlot_t* SprintBoost_Slot(const CPlayer* const pPlayer)
{
	if (!pPlayer || !GetStatusEffectSeverityAndTime || !g_pStatusEffectTypeIndex_SpeedBoost)
		return nullptr;
	const int nSlot = static_cast<int>(pPlayer->GetEdict()) - 1;
	return (nSlot >= 0 && nSlot < MAX_PLAYERS) ? &s_sprintBoost[nSlot] : nullptr;
}

static void Hook_Player_SetupMove(CPlayer* pPlayer, void* pCmd, void* pHelper, void* pMove)
{
	v_Player_SetupMove(pPlayer, pCmd, pHelper, pMove);

	SprintBoostSlot_t* const pSlot = SprintBoost_Slot(pPlayer);
	if (!pSlot)
		return;
	pSlot->m_flPlain = *reinterpret_cast<const float*>(reinterpret_cast<const uint8_t*>(pPlayer) + SB_PLAYER_OFF_MOVE_SCALE);
	SprintBoost_Write(pPlayer, *pSlot);
}

static void SprintBoost_Recheck(CPlayer* const pPlayer)
{
	SprintBoostSlot_t* const pSlot = SprintBoost_Slot(pPlayer);
	if (!pSlot)
		return;
	const float flNow = *reinterpret_cast<const float*>(reinterpret_cast<const uint8_t*>(pPlayer) + SB_PLAYER_OFF_MOVE_SCALE);
	if (flNow == pSlot->m_flWritten)
		SprintBoost_Write(pPlayer, *pSlot);
}

static void CC_SprintBoost_Check(const CCommand& args)
{
	CPlayer* const pPlayer = args.ArgC() > 1 ? UTIL_PlayerByIndex(atoi(args.Arg(1))) : nullptr;
	SprintBoostSlot_t* const pSlot = SprintBoost_Slot(pPlayer);
	if (!pSlot)
	{
		Warning(eDLL_T::SERVER, "[SPRINT-BOOST] usage: sdk_sprint_boost_check <player index>\n");
		return;
	}

	uint8_t* const pSprinting = reinterpret_cast<uint8_t*>(pPlayer) + SB_PLAYER_OFF_SPRINTING;
	const float* const pScale = reinterpret_cast<const float*>(reinterpret_cast<const uint8_t*>(pPlayer) + SB_PLAYER_OFF_MOVE_SCALE);
	const uint8_t nSaved = *pSprinting;
	float flScale[2];
	for (int i = 0; i < 2; ++i)
	{
		*pSprinting = static_cast<uint8_t>(i);
		SprintBoost_Recheck(pPlayer);
		flScale[i] = *pScale;
	}
	*pSprinting = nSaved;
	SprintBoost_Recheck(pPlayer);
	Warning(eDLL_T::SERVER, "[SPRINT-BOOST] move scale: engine %.4f, not sprinting %.4f, sprinting %.4f, restored %.4f\n",
		pSlot->m_flPlain, flScale[0], flScale[1], *pScale);
}

static ConCommand sdk_sprint_boost_check("sdk_sprint_boost_check", CC_SprintBoost_Check,
	"Print a player's move scale with and without the sprint flag. Usage: sdk_sprint_boost_check <player index>",
	FCVAR_GAMEDLL | FCVAR_CHEAT | FCVAR_DEVELOPMENTONLY | FCVAR_SERVER_FRAME_THREAD);

void VSprintBoost::GetAdr(void) const
{
	LogFunAdr("Player_SetupMove", v_Player_SetupMove);
}

void VSprintBoost::GetFun(void) const
{
	// Ends by writing the cached move scale (+0x6134). unique.
	Module_FindPattern(g_GameDll,
		"48 8B C4 48 89 58 18 48 89 68 20 56 57 41 54 41 56 41 57 48 81 EC D0 00 00 00 "
		"0F 29 70 C8 48 8B EA 0F 29 78 B8 48 8B F9 44 0F 29 40 A8")
		.GetPtr(v_Player_SetupMove);
	if (!v_Player_SetupMove)
		Warning(eDLL_T::SERVER, "[SPRINT-BOOST] move setup unresolved -- the sprint_boost status effect has no speed\n");
}

void VSprintBoost::Detour(const bool bAttach) const
{
	if (v_Player_SetupMove)
		DetourSetup(&v_Player_SetupMove, &Hook_Player_SetupMove, bAttach);
}
