//=============================================================================//
//
// Purpose: slide super-jump twin for the dedicated server.
//
// The client's Jump grants a second jump when the player's settings carry
// player_slideSuperJumpEnabled (the "boosted_slide_jump" mod): after a jump
// taken from a slide, a press within slideSuperJumpActivationWindow seconds of
// the last ground touch, at most once per slideSuperJumpCooldown, zeroes the
// vertical velocity and sets it to sqrt(2 * gravity * slideSuperJumpHeight).
// The dedi Jump returns 0 for any airborne press, so the twin evaluates the same
// gates around the native and applies the same velocity. Until the next jump,
// slideSuperJumpAdditionalMaxClimbHeight / VerticalGainCutoff raise the climb
// and wallrun height limits (applied by the caves in slide_physics.cpp).
//
//=============================================================================//
#include "core/stdafx.h"

#include "slide_super_jump.h"
#include "player.h"
#include "engine/server/snapshot_diag.h"
#include "game/shared/in_buttons.h"
#include "game/shared/sdk_entity_state.h"
#include "game/shared/titan_gate.h"

// CGameMovement ctx / CMoveData (same layout mantle_boost.cpp established).
static constexpr ptrdiff_t SSJ_CTX_OFF_PLAYER         = 8;
static constexpr ptrdiff_t SSJ_CTX_OFF_MOVEDATA       = 16;
static constexpr ptrdiff_t SSJ_MV_OFF_BUTTONS_PRESSED = 44;   // m_nButtonsPressed
static constexpr ptrdiff_t SSJ_MV_OFF_VELOCITY        = 304;  // float[3]
static constexpr ptrdiff_t SSJ_PLAYER_OFF_GROUNDENT   = 964;  // EHANDLE, -1 = airborne
static constexpr ptrdiff_t SSJ_PLAYER_OFF_SETTINGS    = 0x5F08;
static constexpr ptrdiff_t SSJ_PLAYER_OFF_TOUCHEDGROUND = 0x6214; // m_flTimeLastTouchedGround
static constexpr ptrdiff_t SSJ_PLAYER_OFF_JUMPEDSINCEGROUND = 0x6230; // m_bHasJumpedSinceTouchedGround

static constexpr uint32_t SSJ_FIELD_MISSING = 0xFFFFFFFFu;
static constexpr uint16_t SSJ_SDT_BOOL  = 0;
static constexpr uint16_t SSJ_SDT_FLOAT = 2;

enum SsjField_e
{
	SSJF_ENABLED,
	SSJF_HEIGHT,
	SSJF_COOLDOWN,
	SSJF_WINDOW,
	SSJF_REQUIRED_COUNT,
	SSJF_MAX_CLIMB = SSJF_REQUIRED_COUNT,
	SSJF_VERT_CUTOFF,
	SSJF_COUNT
};

static const char* const s_ssjFieldNames[SSJF_COUNT] =
{
	"player_slideSuperJumpEnabled",
	"slideSuperJumpHeight",
	"slideSuperJumpCooldown",
	"slideSuperJumpActivationWindow",
	"slideSuperJumpAdditionalMaxClimbHeight",
	"slideSuperJumpAdditionalVerticalGainCutoff",
};
static const uint16_t s_ssjFieldTypes[SSJF_COUNT] =
	{ SSJ_SDT_BOOL, SSJ_SDT_FLOAT, SSJ_SDT_FLOAT, SSJ_SDT_FLOAT, SSJ_SDT_FLOAT, SSJ_SDT_FLOAT };

static uint32_t s_nSsjOff[SSJF_COUNT];
static bool s_bSsjResolved = false;
static bool s_bSsjUsable = false;

static char (*v_CGameMovement__Jump)(void* ctx) = nullptr;

struct SlideSuperJumpState
{
	float m_flLastSuperJumpTime = -1000.0f;
	bool  m_bLastJumpFromSlide = false;
	bool  m_bSuperJumped = false;   // set by a super-jump, cleared by the next jump; raises climb and wallrun height
};
static SDKEntityMap<SlideSuperJumpState> s_states(ESide::Server, "ssj.srv");

static ConVar bridge_slide_super_jump("bridge_slide_super_jump", "1", FCVAR_RELEASE,
	"[SSJ] Server twin of the client slide super-jump (player_slideSuperJumpEnabled). 0 = off.");
static ConVar bridge_slide_super_jump_trace("bridge_slide_super_jump_trace", "0", FCVAR_DEVELOPMENTONLY,
	"[SSJ] Log every accepted super-jump and every rejected airborne press with its reason.");

static bool SlideSuperJump_Resolve(void)
{
	if (s_bSsjResolved)
		return s_bSsjUsable;
	if (!Bridge_HasPlayerSettingsLayout())
		return false;

	s_bSsjResolved = true;
	int nMissing = 0;
	int nMissingRequired = 0;
	for (int i = 0; i < SSJF_COUNT; ++i)
	{
		s_nSsjOff[i] = Bridge_LookupPlayerSettingsFieldOffsetTyped(s_ssjFieldNames[i], s_ssjFieldTypes[i]);
		if (s_nSsjOff[i] == SSJ_FIELD_MISSING)
		{
			++nMissing;
			if (i < SSJF_REQUIRED_COUNT)
				++nMissingRequired;
			Warning(eDLL_T::SERVER, "[SSJ] settings field '%s' missing or mistyped in the player layout\n", s_ssjFieldNames[i]);
		}
	}
	s_bSsjUsable = (nMissingRequired == 0);
	Msg(eDLL_T::SERVER, "[SSJ] %d/%d settings fields resolved%s\n", SSJF_COUNT - nMissing, SSJF_COUNT,
		s_bSsjUsable ? "" : " -- slide super-jump twin off");
	return s_bSsjUsable;
}

static inline float SlideSuperJump_F(const uint8_t* pSettings, const SsjField_e f)
{
	return *reinterpret_cast<const float*>(pSettings + s_nSsjOff[f]);
}

static float SlideSuperJump_Gravity(void)
{
	static ConVar* s_pGravity = nullptr;
	if (!s_pGravity && g_pCVar)
		s_pGravity = g_pCVar->FindVar("sv_gravity");
	const float flGravity = s_pGravity ? s_pGravity->GetFloat() : 750.0f;
	return (isfinite(flGravity) && flGravity > 0.0f) ? flGravity : 750.0f;
}

static char __fastcall Hook_CGameMovement_Jump(void* ctx)
{
	CPlayer* const player = *reinterpret_cast<CPlayer**>(reinterpret_cast<uintptr_t>(ctx) + SSJ_CTX_OFF_PLAYER);
	const uintptr_t mv = *reinterpret_cast<uintptr_t*>(reinterpret_cast<uintptr_t>(ctx) + SSJ_CTX_OFF_MOVEDATA);
	if (!player || !mv || TitanGate_IsTitanPlayer(player))
		return v_CGameMovement__Jump(ctx);

	const uint8_t* const p = reinterpret_cast<const uint8_t*>(player);
	const bool bOnGround = *reinterpret_cast<const int*>(p + SSJ_PLAYER_OFF_GROUNDENT) != -1;
	const bool bSliding = player->IsSliding();
	const float flCurTime = gpGlobals ? gpGlobals->curTime : 0.0f;

	const char result = v_CGameMovement__Jump(ctx);

	SlideSuperJumpState& st = s_states[player];
	if (result)
	{
		st.m_bLastJumpFromSlide = bSliding;
		st.m_bSuperJumped = false;
		if (bridge_slide_super_jump_trace.GetBool())
			Msg(eDLL_T::SERVER, "[SSJ] jump t=%.3f fromSlide=%d onGround=%d\n", flCurTime, bSliding ? 1 : 0, bOnGround ? 1 : 0);
		return result;
	}
	if (bOnGround || !bridge_slide_super_jump.GetBool() || !SlideSuperJump_Resolve())
		return result;

	// The client reaches the super-jump branch on the movement press, which jump also raises.
	const uint32_t nPressed = *reinterpret_cast<const uint32_t*>(mv + SSJ_MV_OFF_BUTTONS_PRESSED);
	if (!(nPressed & (IN_JUMP | IN_DODGE)))
		return result;

	const uint8_t* const pSet = *reinterpret_cast<const uint8_t* const*>(p + SSJ_PLAYER_OFF_SETTINGS);
	if (!pSet)
		return result;

	const float flTouched = *reinterpret_cast<const float*>(p + SSJ_PLAYER_OFF_TOUCHEDGROUND);
	const char* pszReject = nullptr;
	if (!pSet[s_nSsjOff[SSJF_ENABLED]])
		pszReject = "player_slideSuperJumpEnabled off";
	else if (!p[SSJ_PLAYER_OFF_JUMPEDSINCEGROUND])
		pszReject = "no jump since ground";
	else if (!st.m_bLastJumpFromSlide)
		pszReject = "last jump not from a slide";
	else if (flCurTime - flTouched > SlideSuperJump_F(pSet, SSJF_WINDOW))
		pszReject = "activation window expired";
	else if (flCurTime - st.m_flLastSuperJumpTime < SlideSuperJump_F(pSet, SSJF_COOLDOWN))
		pszReject = "cooldown";
	if (pszReject)
	{
		if (bridge_slide_super_jump_trace.GetBool())
			Msg(eDLL_T::SERVER, "[SSJ] airborne jump press rejected: %s\n", pszReject);
		return result;
	}

	const float flGravity = SlideSuperJump_Gravity();
	const float flHeight = SlideSuperJump_F(pSet, SSJF_HEIGHT);
	const float flImpulse = sqrtf((flGravity + flGravity) * flHeight);
	float* const vel = reinterpret_cast<float*>(mv + SSJ_MV_OFF_VELOCITY);
	vel[2] = flImpulse;

	st.m_flLastSuperJumpTime = flCurTime;
	st.m_bLastJumpFromSlide = false;   // the client clears its slide-jump latch on every jump
	st.m_bSuperJumped = true;

	static bool s_bFirst = true;
	if (s_bFirst || bridge_slide_super_jump_trace.GetBool())
	{
		s_bFirst = false;
		Msg(eDLL_T::SERVER, "[SSJ] super-jump height=%.1f impulse=%.1f vel=(%.1f %.1f %.1f) t=%.3f\n",
			flHeight, flImpulse, vel[0], vel[1], vel[2], flCurTime);
	}
	return 1;
}

float SlideSuperJump_ClimbBonus(const void* pPlayer, const int nKind)
{
	if (!pPlayer || !s_bSsjUsable)
		return 0.0f;
	const SsjField_e f = (nKind == SSJ_BONUS_MAX_CLIMB) ? SSJF_MAX_CLIMB : SSJF_VERT_CUTOFF;
	if (s_nSsjOff[f] == SSJ_FIELD_MISSING)
		return 0.0f;
	const SlideSuperJumpState* const st = s_states.Find(pPlayer);
	if (!st || !st->m_bSuperJumped)
		return 0.0f;
	const uint8_t* const pSet = *reinterpret_cast<const uint8_t* const*>(
		reinterpret_cast<const uint8_t*>(pPlayer) + SSJ_PLAYER_OFF_SETTINGS);
	return pSet ? SlideSuperJump_F(pSet, f) : 0.0f;
}

void VSlideSuperJumpBridge::GetAdr(void) const
{
	LogFunAdr("CGameMovement::Jump", v_CGameMovement__Jump);
}

void VSlideSuperJumpBridge::GetFun(void) const
{
	Module_FindPattern(g_GameDll, "40 55 57 48 8D AC 24 ?? ?? ?? ?? 48 81 EC ?? ?? ?? ?? 48 8B 51")
		.GetPtr(v_CGameMovement__Jump);
	if (!v_CGameMovement__Jump)
		Warning(eDLL_T::SERVER, "[SSJ] CGameMovement::Jump pattern unresolved -- slide super-jump twin disabled\n");
}

void VSlideSuperJumpBridge::Detour(const bool bAttach) const
{
	if (v_CGameMovement__Jump)
		DetourSetup(&v_CGameMovement__Jump, &Hook_CGameMovement_Jump, bAttach);
}
