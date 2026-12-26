//=============================================================================//
//
// Purpose: rider move_yaw. See rider_moveyaw_s30.h.
//
// The animstate derives move_yaw from the body's velocity heading every frame.
// A player parented to a seat moves with the vehicle, so that lean is noise and
// it overwrites the seat's own value. Parented players keep what the server and
// scripts write. The caller ignores the return value.
//
//=============================================================================//
#include <windows.h>
#include <cstdint>
#include "thirdparty/detours/include/detours.h"
#include "rider_moveyaw.h"
#include "concommand.h"
#include "s30_log.h"
#include "s30_pattern.h"

static const char* const s_pszPatternMoveYaw =
	"48 89 6C 24 20 57 48 81 EC 80 00 00 00 48 8B 81 E8 01 00 00 48 8B F9 44 0F 29 5C 24 20 49 8B E8 44 0F 28 D9 "
	"8B 88 F0 2A 00 00 83 F9 FF";
static const ptrdiff_t ANIMSTATE_PLAYER = 0x1E8;
static const ptrdiff_t ENT_MOVEPARENT = 0x138; // EHANDLE, -1 when unparented

typedef int64_t (*MoveYaw_t)(void* pAnimState, float flDt, void* pStudioHdr);
static MoveYaw_t v_MoveYaw = nullptr;
static const float* s_pflEnabled = nullptr;
static volatile LONG s_bAnnounced = 0;

static int64_t h_MoveYaw(void* pAnimState, float flDt, void* pStudioHdr)
{
	if (pAnimState && (!s_pflEnabled || *s_pflEnabled != 0.0f))
	{
		const uint8_t* const pPlayer = *reinterpret_cast<const uint8_t* const*>(static_cast<uint8_t*>(pAnimState) + ANIMSTATE_PLAYER);
		if (pPlayer && *reinterpret_cast<const uint32_t*>(pPlayer + ENT_MOVEPARENT) != 0xFFFFFFFFu)
		{
			if (!InterlockedExchange(&s_bAnnounced, 1))
				S30Log("[RIDER-MOVEYAW] parented player %p keeps its move_yaw\n", static_cast<const void*>(pPlayer));
			return 0;
		}
	}
	return v_MoveYaw(pAnimState, flDt, pStudioHdr);
}

void S30RiderMoveYaw_RegisterConVars(void)
{
	if (S30ConCommand_RegisterConVar("bridge_rider_moveyaw", "1",
		"Leave move_yaw to the server and scripts while a player is parented (vehicle seats). 0 = stock animstate."))
		s_pflEnabled = S30ConCommand_GetFloatSlot("bridge_rider_moveyaw");
}

bool S30RiderMoveYaw_Install(void)
{
	int nMatches = 0;
	v_MoveYaw = reinterpret_cast<MoveYaw_t>(S30Pattern_FindUnique(s_pszPatternMoveYaw, &nMatches));
	if (!v_MoveYaw)
	{
		S30Log("[RIDER-MOVEYAW] animstate move_yaw unresolved (%d matches) -- riders keep the velocity lean\n", nMatches);
		return false;
	}
	DetourTransactionBegin();
	DetourUpdateThread(GetCurrentThread());
	DetourAttach(&reinterpret_cast<PVOID&>(v_MoveYaw), h_MoveYaw);
	const LONG nError = DetourTransactionCommit();
	S30Log("[RIDER-MOVEYAW] %s\n", nError == NO_ERROR ? "hooked" : "FAILED");
	return nError == NO_ERROR;
}
