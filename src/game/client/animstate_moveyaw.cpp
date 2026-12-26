//=============================================================================//
//
// Purpose: keep the animstate's velocity move_yaw off parented riders.
//
// The animstate derives move_yaw from the body's velocity heading and skips
// it only for a hover-vehicle driver. A player parented to a seat moves with
// the vehicle, so that lean is noise and it overwrites the seat's own value
// every frame. Parented players keep what the server and scripts write.
//
//=============================================================================//
#include "core/stdafx.h"
#include "tier1/cvar.h"
#include "game/client/animstate_moveyaw.h"

static ConVar bridge_rider_moveyaw("bridge_rider_moveyaw", "1", FCVAR_RELEASE,
	"Leave move_yaw to the server and scripts while a player is parented (vehicle seats). 0 = stock animstate.");

static constexpr ptrdiff_t ANIMSTATE_OFF_PLAYER = 0x1D0;   // C_MultiPlayerAnimState::m_player
static constexpr ptrdiff_t ENT_OFF_MOVEPARENT   = 0x148;   // C_BaseEntity move-parent EHANDLE, -1 when unparented

static void (*v_AnimState_ComputeMoveYaw)(void* pAnimState, float flDt, void* pStudioHdr) = nullptr;

static bool s_bAnnounced = false;

static void Hook_AnimState_ComputeMoveYaw(void* pAnimState, const float flDt, void* pStudioHdr)
{
	if (bridge_rider_moveyaw.GetBool() && pAnimState)
	{
		const uint8_t* const pPlayer = *reinterpret_cast<uint8_t* const*>(
			reinterpret_cast<const uint8_t*>(pAnimState) + ANIMSTATE_OFF_PLAYER);
		if (pPlayer && *reinterpret_cast<const uint32_t*>(pPlayer + ENT_OFF_MOVEPARENT) != 0xFFFFFFFFu)
		{
			if (!s_bAnnounced)
			{
				s_bAnnounced = true;
				Msg(eDLL_T::CLIENT, "[RIDER-MOVEYAW] parented player %p keeps its move_yaw\n",
					static_cast<const void*>(pPlayer));
			}
			return;
		}
	}
	v_AnimState_ComputeMoveYaw(pAnimState, flDt, pStudioHdr);
}

void VAnimStateMoveYaw::GetAdr(void) const
{
	LogFunAdr("AnimState_ComputeMoveYaw", v_AnimState_ComputeMoveYaw);
}

void VAnimStateMoveYaw::GetFun(void) const
{
	// Prologue through the driven-vehicle handle read (player+0x2A68) that
	// gates the hover-driver skip.
	Module_FindPattern(g_GameDll,
		"48 89 6C 24 20 57 48 81 EC 80 00 00 00 48 8B 81 D0 01 00 00 48 8B F9 "
		"44 0F 29 5C 24 20 49 8B E8 44 0F 28 D9 8B 88 68 2A 00 00 83 F9 FF")
		.GetPtr(v_AnimState_ComputeMoveYaw);

	if (!v_AnimState_ComputeMoveYaw)
		Warning(eDLL_T::CLIENT, "[RIDER-MOVEYAW] animstate move_yaw pattern unresolved -- riders keep the velocity lean\n");
}

void VAnimStateMoveYaw::Detour(const bool bAttach) const
{
	if (v_AnimState_ComputeMoveYaw)
		DetourSetup(&v_AnimState_ComputeMoveYaw, &Hook_AnimState_ComputeMoveYaw, bAttach);
}
