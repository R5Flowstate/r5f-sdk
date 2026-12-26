//=============================================================================//
//
// Purpose: Sparrow's double-jump power on the dedicated server
// (game/shared/double_jump_power.h). The client twin is
// game/client/double_jump_power.cpp.
//
//=============================================================================//
#include "core/stdafx.h"
#include <cmath>
#include "game/server/parallel_movement.h"

#include "tier1/cvar.h"
#include "double_jump_power.h"
#include "game/server/gameinterface.h"
#include "game/shared/dt_extend.h"
#include "game/shared/sdk_entity_state.h"
#include "game/shared/vscript_gamedll_defs.h"
#include "game/shared/double_jump_power.h"
#include "game/shared/titan_gate.h"
#include "engine/server/snapshot_diag.h"
#include "vscript/languages/squirrel_re/include/sqvm.h"
#include "vscript/languages/squirrel_re/vsquirrel.h"
#include "vscript/languages/squirrel_re/include/squirrel.h"

// CGameMovement ctx -- server half.
static constexpr ptrdiff_t DJP_CTX_OFF_PLAYER   = 0x08;
static constexpr ptrdiff_t DJP_CTX_OFF_MOVEDATA = 0x10;

// CMoveData -- server half.
static constexpr ptrdiff_t DJP_MV_OFF_FORWARD    = 0x60; // float[3] view forward
static constexpr ptrdiff_t DJP_MV_OFF_VELOCITY    = 0x130; // float[3]
static constexpr ptrdiff_t DJP_MV_OFF_MOVEDIR2D   = 0x78; // float[3] wish dir AirMove reads

// CPlayer -- server half.
static constexpr ptrdiff_t DJP_OFF_GROUNDENT   = 0x3C4;
static constexpr ptrdiff_t DJP_OFF_LOCAL       = 0x5A90; // m_Local; its first slot is the state-changed notifier
static constexpr ptrdiff_t DJP_OFF_SUPERJUMPS  = 0x5AB4; // m_Local.m_superJumpsUsed, +1 on every double jump
static constexpr ptrdiff_t DJP_OFF_JUMPPOWER   = 0x5ACC; // m_Local.m_flSuitJumpPower
static constexpr ptrdiff_t DJP_OFF_REGENSCALE  = 0x5AF4; // m_Local.m_powerRegenRateScale
static constexpr ptrdiff_t DJP_OFF_SETTINGS    = 0x5F08; // class settings data
static constexpr ptrdiff_t DJP_OFF_WALLNORMAL  = 0x662C; // wall normal while on a wall, else +Z

// dedi ConVar: m_pParent at +0x48, value float/int at parent +0x68/+0x6C.
static constexpr ptrdiff_t DJP_CVAR_OFF_PARENT = 0x48;
static constexpr ptrdiff_t DJP_CVAR_OFF_FLOAT  = 0x68;

static ConVar bridge_double_jump_power("bridge_double_jump_power", "1", FCVAR_RELEASE,
	"Double-jump power (drain, no ground reset, timed refill) for players whose script enabled it. Must match the client.");

static ConVar bridge_double_jump_power_diag("bridge_double_jump_power_diag", "0", FCVAR_DEVELOPMENTONLY,
	"[DJ-POWER] log each jump that changes an enabled player's double-jump power.");

static ConVar bridge_double_jump_damp_diag("bridge_double_jump_damp_diag", "1", FCVAR_DEVELOPMENTONLY,
	"[DJ-DAMP] log the first double jumps that apply superJumpHorzSpeedDampFrac.");

static ConVar bridge_doublejump_aircontrol("bridge_doublejump_aircontrol", "1", FCVAR_RELEASE,
	"Pad double-jump air-control redirect (S30 player_doubleJumpAirControl on the enable_doublejump_aircontrol mod). Must match the client.");

static ConVar bridge_doublejump_redirect_fraction("bridge_doublejump_redirect_fraction", "0.6", FCVAR_RELEASE,
	"S30 super_jump_redirect_fraction: fraction of the double-jump carry speed steered toward move input. Must match the client.");

static ConVar bridge_doublejump_aircontrol_diag("bridge_doublejump_aircontrol_diag", "0", FCVAR_DEVELOPMENTONLY,
	"[DJ-AIRCTRL] log the redirect inputs and applied delta on each double jump of a pad-mod player.");

static char (*v_GameMovement_Jump)(void* ctx) = nullptr;
static void (*v_Player_SuitPowerUpdate)(void* player) = nullptr;

static SDKEntityMap<bool> s_enabledMap(ESide::Server, "doubleJumpPower.srv");
static ConVar* s_pMinPowerUse = nullptr;

static uint8_t* DoubleJumpPower_CvarParent(ConVar*& pVar, const char* const pszName)
{
	if (!pVar && g_pCVar)
		pVar = g_pCVar->FindVar(pszName);
	return pVar ? *reinterpret_cast<uint8_t**>(reinterpret_cast<uint8_t*>(pVar) + DJP_CVAR_OFF_PARENT) : nullptr;
}

static bool DoubleJumpPower_IsEnabled(void* const player)
{
	if (!player || !bridge_double_jump_power.GetBool() || TitanGate_IsTitanPlayer(player))
		return false;
	const bool* const pEnabled = s_enabledMap.Find(player);
	return pEnabled && *pEnabled;
}

static void DoubleJumpPower_SetPower(uint8_t* const player, const float flPower)
{
	float* const pPower = reinterpret_cast<float*>(player + DJP_OFF_JUMPPOWER);
	if (*pPower == flPower)
		return;

	// Same notify the engine issues before every m_Local write.
	void* const pLocal = player + DJP_OFF_LOCAL;
	(**reinterpret_cast<void(__fastcall***)(void*, void*)>(pLocal))(pLocal, pPower);
	*pPower = flPower;
}

// The S30 setfiles grant the air jump through innateDoubleJump (Sparrow's
// enable_sparrow_double_jump); the client accepts doubleJump || innateDoubleJump,
// the dedi Jump reads doubleJump alone. Fold innate into doubleJump on the
// player's settings blob so both engines take the same branch.
static void DoubleJumpPower_FoldInnateDoubleJump(const uint8_t* const player)
{
	static uint32_t s_nDoubleJump = 0xFFFFFFFFu;
	static uint32_t s_nInnate = 0xFFFFFFFFu;
	static bool s_bResolved = false;
	if (!s_bResolved)
	{
		if (!Bridge_HasPlayerSettingsLayout())
			return;
		s_nDoubleJump = Bridge_LookupPlayerSettingsFieldOffset("doubleJump");
		s_nInnate = Bridge_LookupPlayerSettingsFieldOffset("innateDoubleJump");
		s_bResolved = true;
		if (s_nDoubleJump == 0xFFFFFFFFu || s_nInnate == 0xFFFFFFFFu)
			Warning(eDLL_T::SERVER, "[DJ-INNATE] doubleJump +0x%X / innateDoubleJump +0x%X not both in the player layout; "
				"innate double jumps stay client-only\n", s_nDoubleJump, s_nInnate);
		else
			Msg(eDLL_T::SERVER, "[DJ-INNATE] doubleJump at settings +0x%X, innateDoubleJump at +0x%X\n", s_nDoubleJump, s_nInnate);
	}
	if (s_nDoubleJump == 0xFFFFFFFFu || s_nInnate == 0xFFFFFFFFu)
		return;

	uint8_t* const pSettings = *reinterpret_cast<uint8_t* const*>(player + DJP_OFF_SETTINGS);
	if (!pSettings || !pSettings[s_nInnate] || pSettings[s_nDoubleJump])
		return;

	pSettings[s_nDoubleJump] = 1;

	static int s_nLogged = 0;
	if (s_nLogged < 16)
	{
		++s_nLogged;
		Msg(eDLL_T::SERVER, "[DJ-INNATE] player=%p settings=%p: innateDoubleJump folded into doubleJump\n", player, pSettings);
	}
}

static uint32_t DoubleJumpPower_HorzDampOffset(void)
{
	static uint32_t s_nOff = 0xFFFFFFFFu;
	static bool s_bResolved = false;
	if (s_bResolved)
		return s_nOff;
	if (!Bridge_HasPlayerSettingsLayout())
		return 0xFFFFFFFFu;

	s_nOff = Bridge_LookupPlayerSettingsFieldOffset("superJumpHorzSpeedDampFrac");
	s_bResolved = true;
	if (s_nOff == 0xFFFFFFFFu)
		Warning(eDLL_T::SERVER, "[DJ-DAMP] superJumpHorzSpeedDampFrac is not in the player layout; double jumps keep the undamped speed\n");
	else
		Msg(eDLL_T::SERVER, "[DJ-DAMP] superJumpHorzSpeedDampFrac at settings +0x%X\n", s_nOff);
	return s_nOff;
}

// A double jump off the ground path (not a wall jump) scales the final horizontal
// velocity by the class superJumpHorzSpeedDampFrac.
static void DoubleJumpPower_ApplyHorzDamp(void* const ctx, const uint8_t* const player, const int nUsedBefore, const bool bOnWall)
{
	if (bOnWall || *reinterpret_cast<const int*>(player + DJP_OFF_SUPERJUMPS) != nUsedBefore + 1)
		return;

	const uint32_t nOff = DoubleJumpPower_HorzDampOffset();
	const uint8_t* const pSettings = *reinterpret_cast<const uint8_t* const*>(player + DJP_OFF_SETTINGS);
	uint8_t* const mv = *reinterpret_cast<uint8_t**>(reinterpret_cast<uint8_t*>(ctx) + DJP_CTX_OFF_MOVEDATA);
	if (nOff == 0xFFFFFFFFu || !pSettings || !mv)
		return;

	const float flDamp = *reinterpret_cast<const float*>(pSettings + nOff);
	float* const vel = reinterpret_cast<float*>(mv + DJP_MV_OFF_VELOCITY);
	const float x0 = vel[0];
	const float y0 = vel[1];
	vel[0] = x0 * flDamp;
	vel[1] = y0 * flDamp;

	static int s_nLogged = 0;
	if (bridge_double_jump_damp_diag.GetBool() && s_nLogged < 64)
	{
		++s_nLogged;
		Msg(eDLL_T::SERVER, "[DJ-DAMP] player=%p used=%d damp=%.3f vel (%.2f %.2f) -> (%.2f %.2f)\n",
			player, nUsedBefore + 1, flDamp, x0, y0, vel[0], vel[1]);
	}
}

static uint32_t DoubleJumpAirControl_BoolOffset(void)
{
	static uint32_t s_nOff = 0xFFFFFFFFu;
	static bool s_bResolved = false;
	if (s_bResolved)
		return s_nOff;
	if (!Bridge_HasPlayerSettingsLayout())
		return 0xFFFFFFFFu;
	s_nOff = Bridge_LookupPlayerSettingsFieldOffsetTyped("player_doubleJumpAirControl", 0);
	s_bResolved = true;
	if (s_nOff == 0xFFFFFFFFu)
		Warning(eDLL_T::SERVER, "[DJ-AIRCTRL] player_doubleJumpAirControl not in the player layout; pad double-jump redirect off\n");
	else
		Msg(eDLL_T::SERVER, "[DJ-AIRCTRL] player_doubleJumpAirControl at settings +0x%X\n", s_nOff);
	return s_nOff;
}

static uint32_t DoubleJumpHorzSpeedOffset(void)
{
	static uint32_t s_nOff = 0xFFFFFFFFu;
	static bool s_bResolved = false;
	if (s_bResolved)
		return s_nOff;
	if (!Bridge_HasPlayerSettingsLayout())
		return 0xFFFFFFFFu;
	s_nOff = Bridge_LookupPlayerSettingsFieldOffsetTyped("superjumpHorzSpeed", 2);
	s_bResolved = true;
	if (s_nOff == 0xFFFFFFFFu)
		Warning(eDLL_T::SERVER, "[DJ-AIRCTRL] superjumpHorzSpeed not in the player layout; pad double-jump redirect off\n");
	return s_nOff;
}

// S30 player_doubleJumpAirControl. The client steers the old velocity by
// k = frac * dot(dirN, view forward) and then runs the same blend S3 runs on the
// unsteered one: vel = ((carry - 1) * old + wish) + old. The result is recomputed
// in the client's operation order, so it is equal to the last bit.
// Runs before ApplyHorzDamp so the damp multiply lands last, as on the client.
#pragma float_control(precise, on, push)
static void DoubleJumpAirControl_ApplyRedirect(void* const ctx, const uint8_t* const player, const int nUsedBefore, const bool bOnWall, const float* const vPre)
{
	if (!bridge_doublejump_aircontrol.GetBool() || !player || !vPre)
		return;
	if (bOnWall || *reinterpret_cast<const int*>(player + DJP_OFF_SUPERJUMPS) != nUsedBefore + 1)
		return;

	const uint32_t nAirOff = DoubleJumpAirControl_BoolOffset();
	const uint32_t nHorzOff = DoubleJumpHorzSpeedOffset();
	const uint8_t* const pSettings = *reinterpret_cast<const uint8_t* const*>(player + DJP_OFF_SETTINGS);
	if (nAirOff == 0xFFFFFFFFu || nHorzOff == 0xFFFFFFFFu || !pSettings)
		return;
	const bool bMod = pSettings[nAirOff] != 0;
	if (!bMod)
		return;

	uint8_t* const pMv = *reinterpret_cast<uint8_t**>(reinterpret_cast<uint8_t*>(ctx) + DJP_CTX_OFF_MOVEDATA);
	if (!pMv)
		return;
	float* const pVel = reinterpret_cast<float*>(pMv + DJP_MV_OFF_VELOCITY);
	const float* const pDir = reinterpret_cast<const float*>(pMv + DJP_MV_OFF_MOVEDIR2D);

	const float* const pFwd = reinterpret_cast<const float*>(pMv + DJP_MV_OFF_FORWARD);
	const float flHorzSpeed = *reinterpret_cast<const float*>(pSettings + nHorzOff);
	const float flOldX = vPre[0];
	const float flOldY = vPre[1];
	const float flWishX = pDir[0] * flHorzSpeed;
	const float flWishY = pDir[1] * flHorzSpeed;
	const float flOldSpeed = sqrtf(flOldY * flOldY + flOldX * flOldX);
	const float flWishSpeed = sqrtf(flWishY * flWishY + flWishX * flWishX);
	if (!(flOldSpeed > 0.0f) || !(flWishSpeed > 0.0f))
		return;

	const float flInvLen = 1.0f / sqrtf((pDir[0] * pDir[0] + pDir[1] * pDir[1]) + pDir[2] * pDir[2]);
	const float flDirNx = pDir[0] * flInvLen;
	const float flDirNy = pDir[1] * flInvLen;
	const float flDirNz = pDir[2] * flInvLen;
	const float flFwdDot = (flDirNy * pFwd[1] + flDirNx * pFwd[0]) + flDirNz * pFwd[2];
	const float flK = fmaxf(flFwdDot * bridge_doublejump_redirect_fraction.GetFloat(), 0.0f);
	const float flKeep = static_cast<float>(1.0 - static_cast<double>(flK));
	const float flCarry = flOldSpeed > flWishSpeed ? (1.0f - flWishSpeed / flOldSpeed) : 0.0f;
	const float flBlend = flCarry - 1.0f;

	const float flInvOld = 1.0f / flOldSpeed;
	const float flResX = ((flInvOld * flOldX) * flOldSpeed) * flKeep + (flDirNx * flOldSpeed) * flK;
	const float flResY = ((flInvOld * flOldY) * flOldSpeed) * flKeep + (flDirNy * flOldSpeed) * flK;

	const float flPreX = pVel[0];
	const float flPreY = pVel[1];
	if (flPreX == flOldX + (flOldX * flBlend + flWishX) && flPreY == flOldY + (flOldY * flBlend + flWishY))
	{
		pVel[0] = (flBlend * flResX + flWishX) + flResX;
		pVel[1] = (flBlend * flResY + flWishY) + flResY;
	}
	else
	{
		// Jump changed the velocity before its blend; steer what it wrote.
		pVel[0] += (flResX - flOldX) * flCarry;
		pVel[1] += (flResY - flOldY) * flCarry;
		static int s_nOdd = 0;
		if (s_nOdd++ < 8)
			Warning(eDLL_T::SERVER, "[DJ-AIRCTRL] jump result (%.4f %.4f) is not the plain blend of (%.4f %.4f); steering it by the difference\n",
				flPreX, flPreY, flOldX, flOldY);
	}

	static int s_nLogs = 0;
	if (bridge_doublejump_aircontrol_diag.GetBool() && s_nLogs < 64)
	{
		++s_nLogs;
		Msg(eDLL_T::SERVER, "[DJ-AIRCTRL] player=%p mod=1 k=%.3f fwdDot=%.3f carry=%.3f old=(%.1f %.1f) wishSpd=%.1f pre=(%.1f %.1f) post=(%.1f %.1f)\n",
			player, flK, flFwdDot, flCarry, flOldX, flOldY, flWishSpeed, flPreX, flPreY, pVel[0], pVel[1]);
	}
}
#pragma float_control(pop)

static char __fastcall Hook_GameMovement_Jump(void* ctx)
{
	uint8_t* const player = ctx ? *reinterpret_cast<uint8_t**>(reinterpret_cast<uint8_t*>(ctx) + DJP_CTX_OFF_PLAYER) : nullptr;
	if (!player)
		return v_GameMovement_Jump(ctx);

	// Jump takes the wall-jump path instead of the ground blend when on a wall.
	DoubleJumpPower_FoldInnateDoubleJump(player);

	const int nUsedBefore = *reinterpret_cast<const int*>(player + DJP_OFF_SUPERJUMPS);
	const bool bOnWall = reinterpret_cast<const float*>(player + DJP_OFF_WALLNORMAL)[2] < 0.999f;

	uint8_t* const pMvPre = *reinterpret_cast<uint8_t**>(reinterpret_cast<uint8_t*>(ctx) + DJP_CTX_OFF_MOVEDATA);
	float vPreVel[3] = { 0.0f, 0.0f, 0.0f };
	if (pMvPre)
	{
		const float* const pV = reinterpret_cast<const float*>(pMvPre + DJP_MV_OFF_VELOCITY);
		vPreVel[0] = pV[0];
		vPreVel[1] = pV[1];
		vPreVel[2] = pV[2];
	}

	uint8_t* const pParent = DoubleJumpPower_CvarParent(s_pMinPowerUse, "superjump_min_power_use");
	if (!pParent || !DoubleJumpPower_IsEnabled(player))
	{
		const char result = v_GameMovement_Jump(ctx);
		DoubleJumpAirControl_ApplyRedirect(ctx, player, nUsedBefore, bOnWall, vPreVel);
		DoubleJumpPower_ApplyHorzDamp(ctx, player, nUsedBefore, bOnWall);
		return result;
	}

	// Jump gates on, and drains, superjump_min_power_use.
	float* const pMin = reinterpret_cast<float*>(pParent + DJP_CVAR_OFF_FLOAT);
	const float flBefore = *reinterpret_cast<const float*>(player + DJP_OFF_JUMPPOWER);
	ParallelMove_LockEnter();
	const float flSaved = *pMin;
	*pMin = DOUBLE_JUMP_POWER_DRAIN;
	const char result = v_GameMovement_Jump(ctx);
	*pMin = flSaved;
	ParallelMove_LockLeave();
	DoubleJumpAirControl_ApplyRedirect(ctx, player, nUsedBefore, bOnWall, vPreVel);
	DoubleJumpPower_ApplyHorzDamp(ctx, player, nUsedBefore, bOnWall);

	const float flAfter = *reinterpret_cast<const float*>(player + DJP_OFF_JUMPPOWER);
	if (bridge_double_jump_power_diag.GetBool() && flBefore != flAfter)
		Msg(eDLL_T::SERVER, "[DJ-POWER] jump player=%p power %.1f -> %.1f\n", player, flBefore, flAfter);
	return result;
}

// No ground-touch hook: the native touch refills the meter (superjump_powerreset_onground,
// replicated, "1" on both engines), exactly as the client predicts it.
static void __fastcall Hook_Player_SuitPowerUpdate(void* player)
{
	v_Player_SuitPowerUpdate(player);
	if (!DoubleJumpPower_IsEnabled(player) || !gpGlobals)
		return;

	uint8_t* const p = reinterpret_cast<uint8_t*>(player);
	const bool bOnGround = *reinterpret_cast<const int*>(p + DJP_OFF_GROUNDENT) != -1;
	const bool bOnWall = reinterpret_cast<const float*>(p + DJP_OFF_WALLNORMAL)[2] < 0.999f;
	const float flPower = *reinterpret_cast<const float*>(p + DJP_OFF_JUMPPOWER);
	DoubleJumpPower_SetPower(p, DoubleJumpPower_Recharge(flPower, bOnGround, bOnWall,
		*reinterpret_cast<const float*>(p + DJP_OFF_REGENSCALE), gpGlobals->frameTime));
}

//-----------------------------------------------------------------------------
// Purpose: player.SetDoubleJumpPowerEnabled( bool )
//-----------------------------------------------------------------------------
static SQRESULT Script_SetDoubleJumpPowerEnabled(HSQUIRRELVM v)
{
	void* pPlayer = nullptr;
	if (!v_sq_getentity(v, reinterpret_cast<SQEntity*>(&pPlayer)) || !pPlayer)
		return SQ_ERROR;

	SQBool bEnabled = SQFalse;
	if (SQ_FAILED(sq_getbool(v, 2, &bEnabled)))
		return SQ_ERROR;

	if (!DTExtend_EntityHasSendTable(pPlayer, "DT_Player"))
		SCRIPT_CHECK_AND_RETURN(v, SQ_OK);

	s_enabledMap[pPlayer] = bEnabled != SQFalse;
	if (bEnabled)
		DoubleJumpPower_SetPower(reinterpret_cast<uint8_t*>(pPlayer), DOUBLE_JUMP_POWER_MAX);

	if (bridge_double_jump_power_diag.GetBool())
		Msg(eDLL_T::SERVER, "[DJ-POWER] enabled player=%p %d\n", pPlayer, bEnabled ? 1 : 0);

	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

void DoubleJumpPower_RegisterScriptFunctions(ScriptClassDescriptor_t* playerStruct)
{
	if (!playerStruct)
		return;

	playerStruct->AddFunction(
		"SetDoubleJumpPowerEnabled",
		"Script_SetDoubleJumpPowerEnabled",
		"Double jumps drain a full meter; landing or the recharge refills it",
		"void",
		"bool enabled",
		false,
		Script_SetDoubleJumpPowerEnabled);
}

void VDoubleJumpPower::GetAdr(void) const
{
	LogFunAdr("GameMovement_Jump", v_GameMovement_Jump);
	LogFunAdr("Player_SuitPowerUpdate", v_Player_SuitPowerUpdate);
}

void VDoubleJumpPower::GetFun(void) const
{
	// Server-half Jump (same resolve as the dodge rules).
	Module_FindPattern(g_GameDll, "40 55 57 48 8D AC 24 ?? ?? ?? ?? 48 81 EC ?? ?? ?? ?? 48 8B 51")
		.GetPtr(v_GameMovement_Jump);

	// Per-tick suit power update.
	Module_FindPattern(g_GameDll,
		"48 89 5C 24 18 57 48 81 EC 80 00 00 00 8B 91 C4 03 00 00 48 8B D9 0F 29 74 24 70 0F 57 F6")
		.GetPtr(v_Player_SuitPowerUpdate);

	if (!v_GameMovement_Jump || !v_Player_SuitPowerUpdate)
		Warning(eDLL_T::SERVER, "[DJ-POWER] pattern unresolved (jump=%p power=%p); double-jump power disabled\n",
			reinterpret_cast<void*>(v_GameMovement_Jump), reinterpret_cast<void*>(v_Player_SuitPowerUpdate));
}

void VDoubleJumpPower::Detour(const bool bAttach) const
{
	if (!v_GameMovement_Jump || !v_Player_SuitPowerUpdate)
		return;

	DetourSetup(&v_GameMovement_Jump, &Hook_GameMovement_Jump, bAttach);
	DetourSetup(&v_Player_SuitPowerUpdate, &Hook_Player_SuitPowerUpdate, bAttach);
}
