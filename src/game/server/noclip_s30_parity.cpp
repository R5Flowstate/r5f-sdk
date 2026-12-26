//=============================================================================//
//
// Purpose: S30 noclip move parity on the S3 dedi.
//
// The S30 client predicts noclip through bridge_noclip.cpp Noclip_Step (its
// retail PlayerMove has no case 9). S3 runs CGameMovement::FullNoClipMove.
// For S30 clients replace it with the shared S30NoClip_Step arithmetic (same
// expressions as S3 FullNoClipMove, driven by the same engine AngleVectors
// routine) so both sides produce the same float bits.
//
//=============================================================================//
#include "core/stdafx.h"
#include "tier1/cvar.h"
#include "public/edict.h"
#include "game/server/game_globals.h"
#include "game/shared/activity_s3_to_s21.h"
#include "game/shared/s30_noclip_step.h"
#include "noclip_s30_parity.h"

typedef float* (__fastcall* FullNoClipMove_t)(void* pCtx, float factor, float accel);
typedef void (__fastcall* AngleVectorsFn_t)(const float* ang, float* fwd, float* right, float* up);
static FullNoClipMove_t v_FullNoClipMove = nullptr;
static AngleVectorsFn_t v_AngleVectors = nullptr;

// Server half: the client twin of this function differs only in these offsets.
static const ptrdiff_t GM_OFF_PLAYER = 0x08;
static const ptrdiff_t GM_OFF_MOVEDATA = 0x10;
static const ptrdiff_t MV_OFF_ANGLES = 0x0C;
static const ptrdiff_t MV_OFF_BUTTONS = 0x24;
static const ptrdiff_t MV_OFF_FORWARD = 0x30;
static const ptrdiff_t MV_OFF_SIDE = 0x34;
static const ptrdiff_t MV_OFF_UP = 0x38;
static const ptrdiff_t MV_OFF_ORIGIN = 0x124;
static const ptrdiff_t MV_OFF_VELOCITY = 0x130;
static const ptrdiff_t PL_OFF_DEAD = 0x5E5C;
static const ptrdiff_t PL_OFF_HOVERING = 0x6968;
static const ptrdiff_t PL_OFF_SURFACEFRICTION = 0x6CE0;
static const ptrdiff_t PL_OFF_CURRENTCMD = 0x6578;
static const ptrdiff_t CMD_OFF_NUMBER = 0;
static const uintptr_t kRvaAngleVectors = 0x42C3A0;

static void NoclipS30_CheckConvars(void)
{
	static bool s_bChecked = false;
	if (s_bChecked || !g_pCVar)
		return;
	ConVar* const pMax = g_pCVar->FindVar("sv_maxspeed");
	if (!pMax)
		return;
	s_bChecked = true;
	struct Row { const char* name; float want; };
	const Row rows[] = {
		{ "sv_maxspeed", 320.0f },
		{ "sv_friction", 4.0f },
		{ "sv_noclipspeed", 5.0f },
		{ "sv_noclipspeed_fast", 30.0f },
		{ "sv_noclipspeed_slow", 0.25f },
		{ "sv_noclipaccelerate", 10000.0f },
		{ "sv_noclipaccelerate_fast", 50000.0f },
		{ "sv_noclipaccelerate_slow", 10000.0f },
	};
	for (const Row& r : rows)
	{
		ConVar* const p = g_pCVar->FindVar(r.name);
		if (!p)
			continue;
		const float got = p->GetFloat();
		if (got != r.want)
			Warning(eDLL_T::SERVER, "[NOCLIP-PARITY] %s=%.6g differs from the S30 client pin %.6g\n",
				r.name, got, r.want);
	}
}

static float* __fastcall Hook_FullNoClipMove(void* pCtx, float factor, float accel)
{
	if (!v_FullNoClipMove)
		return nullptr;
	if (!Bridge_ClientIsS30() || !pCtx || !gpGlobals)
		return v_FullNoClipMove(pCtx, factor, accel);

	__try
	{
		uint8_t* const pPlayer = *reinterpret_cast<uint8_t**>(static_cast<uint8_t*>(pCtx) + GM_OFF_PLAYER);
		uint8_t* const pMove = *reinterpret_cast<uint8_t**>(static_cast<uint8_t*>(pCtx) + GM_OFF_MOVEDATA);
		if (!pPlayer || !pMove)
			return v_FullNoClipMove(pCtx, factor, accel);

		S30NoClipState_t st;
		memset(&st, 0, sizeof(st));
		memcpy(st.ang, pMove + MV_OFF_ANGLES, 12);
		st.forwardmove = *reinterpret_cast<const float*>(pMove + MV_OFF_FORWARD);
		st.sidemove = *reinterpret_cast<const float*>(pMove + MV_OFF_SIDE);
		st.upmove = *reinterpret_cast<const float*>(pMove + MV_OFF_UP);
		memcpy(st.origin, pMove + MV_OFF_ORIGIN, 12);
		memcpy(st.velocity, pMove + MV_OFF_VELOCITY, 12);
		st.frametime = gpGlobals->frameTime;
		st.surfaceFriction = *reinterpret_cast<const float*>(pPlayer + PL_OFF_SURFACEFRICTION);
		st.dead = pPlayer[PL_OFF_DEAD] != 0;
		st.hovering = pPlayer[PL_OFF_HOVERING] != 0;

		const float preOrg[3] = { st.origin[0], st.origin[1], st.origin[2] };
		const float preVel[3] = { st.velocity[0], st.velocity[1], st.velocity[2] };
		const int nButtons = *reinterpret_cast<const int*>(pMove + MV_OFF_BUTTONS);

		S30NoClip_Step(st, factor, accel, v_AngleVectors);

		memcpy(pMove + MV_OFF_ORIGIN, st.origin, 12);
		memcpy(pMove + MV_OFF_VELOCITY, st.velocity, 12);

		static volatile LONG s_nLog = 0;
		const LONG nLog = InterlockedIncrement(&s_nLog);
		if (nLog <= 64 || (nLog % 500) == 0)
		{
			uint32_t nCmd = 0;
			const uint8_t* const pCmd = *reinterpret_cast<const uint8_t* const*>(pPlayer + PL_OFF_CURRENTCMD);
			if (pCmd)
				memcpy(&nCmd, pCmd + CMD_OFF_NUMBER, 4);
			NoclipS30_CheckConvars();
			Warning(eDLL_T::SERVER,
				"[NOCLIP-BITS] cmd=%u ft=%08X buttons=%08X sf=%08X dead=%d hover=%d"
				" preO=%08X %08X %08X preV=%08X %08X %08X postO=%08X %08X %08X postV=%08X %08X %08X\n",
				nCmd, *reinterpret_cast<const uint32_t*>(&st.frametime), nButtons,
				*reinterpret_cast<const uint32_t*>(&st.surfaceFriction), st.dead ? 1 : 0, st.hovering ? 1 : 0,
				*reinterpret_cast<const uint32_t*>(&preOrg[0]), *reinterpret_cast<const uint32_t*>(&preOrg[1]),
				*reinterpret_cast<const uint32_t*>(&preOrg[2]),
				*reinterpret_cast<const uint32_t*>(&preVel[0]), *reinterpret_cast<const uint32_t*>(&preVel[1]),
				*reinterpret_cast<const uint32_t*>(&preVel[2]),
				*reinterpret_cast<const uint32_t*>(&st.origin[0]), *reinterpret_cast<const uint32_t*>(&st.origin[1]),
				*reinterpret_cast<const uint32_t*>(&st.origin[2]),
				*reinterpret_cast<const uint32_t*>(&st.velocity[0]), *reinterpret_cast<const uint32_t*>(&st.velocity[1]),
				*reinterpret_cast<const uint32_t*>(&st.velocity[2]));
		}
		return reinterpret_cast<float*>(pMove);
	}
	__except (EXCEPTION_EXECUTE_HANDLER)
	{
		return v_FullNoClipMove(pCtx, factor, accel);
	}
}

void VNoclipS30Parity::GetFun(void) const
{
	Module_FindPattern(g_GameDll,
		"48 8B C4 48 81 EC F8 00 00 00 0F 29 70 E8 4C 8D 4C 24 40 0F 29 78 D8 "
		"4C 8D 44 24 30 44 0F 29 40 C8 48 8D 54 24 20 44 0F 29 48 B8 4C 8B D1 "
		"48 8B 49 10 44 0F 29 50 A8 48 83 C1 0C 44 0F 29 58 98 44 0F 28 D1 "
		"44 0F 29 60 88 48 8B 05 08 84 77 01").GetPtr(v_FullNoClipMove);
	if (!v_FullNoClipMove)
	{
		Warning(eDLL_T::SERVER, "[NOCLIP-PARITY] FullNoClipMove pattern unresolved -- S3 noclip step stays\n");
		return;
	}
	v_AngleVectors = reinterpret_cast<AngleVectorsFn_t>(
		static_cast<uintptr_t>(g_GameDll.GetModuleBase()) + kRvaAngleVectors);
	if (!v_AngleVectors)
	{
		Warning(eDLL_T::SERVER, "[NOCLIP-PARITY] AngleVectors address unresolved -- S3 noclip step stays\n");
		v_FullNoClipMove = nullptr;
	}
}

void VNoclipS30Parity::Detour(const bool bAttach) const
{
	if (v_FullNoClipMove)
		DetourSetup(&v_FullNoClipMove, &Hook_FullNoClipMove, bAttach);
}
