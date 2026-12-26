//=============================================================================//
//
// Purpose: Client [HOVER-PRED] probe on the S21 hover move epilogue.
//
//=============================================================================//
#include "core/stdafx.h"
#include "tier1/cvar.h"
#include "game/client/hover_vehicle_probe.h"

static ConVar sdk_hover_pred("sdk_hover_pred", "0", FCVAR_DEVELOPMENTONLY,
	"Log [HOVER-PRED] origin/velocity after the native hover move. Default 0.");

static constexpr ptrdiff_t kS21VehOffOrigin = 392;
static constexpr ptrdiff_t kS21VehOffVelocity = 6376;

static void (__fastcall* v_HoverVehicle_Move_Client)(void* pVehicle, unsigned int* pPlayerHandle, void* pCmd) = nullptr;

static void __fastcall Hook_HoverVehicle_Move_Client(void* pVehicle, unsigned int* pPlayerHandle, void* pCmd)
{
	if (v_HoverVehicle_Move_Client)
		v_HoverVehicle_Move_Client(pVehicle, pPlayerHandle, pCmd);

	if (!sdk_hover_pred.GetBool() || !pVehicle || !pCmd)
		return;

	const int nCmd = *reinterpret_cast<const int*>(pCmd);
	const float flFt = *reinterpret_cast<const float*>(static_cast<const char*>(pCmd) + 536);
	const float* const pOrigin = reinterpret_cast<const float*>(
		static_cast<const char*>(pVehicle) + kS21VehOffOrigin);
	const float* const pVel = reinterpret_cast<const float*>(
		static_cast<const char*>(pVehicle) + kS21VehOffVelocity);
	Warning(eDLL_T::CLIENT,
		"[HOVER-PRED] cmd=%d origin=%.3f %.3f %.3f vel=%.3f %.3f %.3f ft=%.5f\n",
		nCmd,
		pOrigin[0], pOrigin[1], pOrigin[2],
		pVel[0], pVel[1], pVel[2],
		flFt);
}

void VHoverVehicleProbe::GetAdr(void) const
{
	LogFunAdr("HoverVehicle_Move", v_HoverVehicle_Move_Client);
}

void VHoverVehicleProbe::GetFun(void) const
{
	Module_FindPattern(g_GameDll,
		"40 55 53 57 41 54 41 57 48 8D AC 24 50 FC FF FF 48 81 EC B0 04 00 00 48 8B D9")
		.GetPtr(v_HoverVehicle_Move_Client);
	if (!v_HoverVehicle_Move_Client)
		Warning(eDLL_T::CLIENT, "[HOVER-PRED] hover move pattern unresolved -- probe off\n");
}

void VHoverVehicleProbe::Detour(const bool bAttach) const
{
	if (v_HoverVehicle_Move_Client)
		DetourSetup(&v_HoverVehicle_Move_Client, &Hook_HoverVehicle_Move_Client, bAttach);
}
