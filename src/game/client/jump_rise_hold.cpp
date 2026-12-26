//=============================================================================//
//
// Purpose: client prediction twin of the jump rise hold. Every input is
// predicted state of the command being run, so replays hold exactly where the
// first prediction did.
//
//=============================================================================//
#include "core/stdafx.h"

#include "tier1/cvar.h"
#include "game/shared/jump_rise_hold.h"
#include "game/client/pred_authority.h"
#include "jump_rise_hold.h"

static const JumpRiseHoldLayout_t s_layout =
{
	0x324,  // m_hGroundEntity
	0x36A8, // m_bHasJumpedSinceTouchedGround
	0x3670, // m_flTimeLastJumped
	0x2AB0, // up direction
	0x124,  // CMoveData velocity
};

// m_dodgingInAir: CategorizePosition clears the ground entity without tracing while set.
static constexpr ptrdiff_t JRH_OFF_DODGINGINAIR = 0x36AA;
static constexpr ptrdiff_t JRH_OFF_CURRENTCOMMAND = 0x34B8;

static ConVar sv_jump_rise_hold("sv_jump_rise_hold", "0.1", FCVAR_RELEASE | FCVAR_REPLICATED,
	"Seconds after a jump during which a rising player cannot be re-grounded. 0 = retail (frame-rate dependent slidehop sticking).",
	true, 0.f, true, 0.5f);

static ConVar bridge_jump_rise_hold_diag("bridge_jump_rise_hold_diag", "0", FCVAR_DEVELOPMENTONLY,
	"[JUMP-RISE] log each predicted hold, replays included. Join on cmd= with the dedi.");

static void (*v_GameMovement_CategorizePosition)(void* ctx, bool bStayOnGround) = nullptr;

static void Hook_GameMovement_CategorizePosition(void* ctx, bool bStayOnGround)
{
	if (!JumpRiseHold_Decide(reinterpret_cast<uintptr_t>(ctx), s_layout, PredNative_CurTime(),
		sv_jump_rise_hold.GetFloat()))
		return v_GameMovement_CategorizePosition(ctx, bStayOnGround);

	uint8_t* const player = *reinterpret_cast<uint8_t**>(static_cast<uint8_t*>(ctx) + JUMPRISE_CTX_OFF_PLAYER);
	if (bridge_jump_rise_hold_diag.GetBool())
	{
		const __int64 pCmd = *reinterpret_cast<const __int64*>(player + JRH_OFF_CURRENTCOMMAND);
		Msg(eDLL_T::CLIENT, "[JUMP-RISE] cmd=%d hold\n", pCmd ? *reinterpret_cast<const int*>(pCmd) : -1);
	}

	uint8_t& bDodgingInAir = player[JRH_OFF_DODGINGINAIR];
	const uint8_t bSaved = bDodgingInAir;
	bDodgingInAir = 1;
	v_GameMovement_CategorizePosition(ctx, bStayOnGround);
	bDodgingInAir = bSaved;
}

void VJumpRiseHoldClient::GetAdr(void) const
{
	LogFunAdr("GameMovement_CategorizePosition", v_GameMovement_CategorizePosition);
}

void VJumpRiseHoldClient::GetFun(void) const
{
	// The surface friction reset at player+0x4060 is the unique part.
	Module_FindPattern(g_GameDll,
		"40 55 53 57 48 8D AC 24 ?? ?? ?? ?? 48 81 EC ?? ?? ?? ?? 48 8B 41 08 48 8B F9 0F B6 DA "
		"C7 80 60 40 00 00 00 00 80 3F")
		.GetPtr(v_GameMovement_CategorizePosition);

	if (!v_GameMovement_CategorizePosition)
		Warning(eDLL_T::CLIENT, "[JUMP-RISE] CategorizePosition pattern unresolved -- slidehop rise hold not predicted\n");
}

void VJumpRiseHoldClient::Detour(const bool bAttach) const
{
	if (v_GameMovement_CategorizePosition)
		DetourSetup(&v_GameMovement_CategorizePosition, &Hook_GameMovement_CategorizePosition, bAttach);
}
