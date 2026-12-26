//=============================================================================//
//
// Purpose: hover vehicle effects and sounds for everyone but the driver. The
// driver's client plays them itself from its predicted move.
//
//=============================================================================//
#ifndef HOVER_VEHICLE_FX_H
#define HOVER_VEHICLE_FX_H

struct HoverVehicleState;

// ParticleEffectNames index of a precached effect, -1 when it is not precached.
int HoverFx_ParticleIndex(const char* pszEffect);

// The boost burst: every registered boost effect, once.
void HoverFx_BoostBurst(void* pVehicle, void* pDriver, const HoverVehicleState* pState);

// One registered sound, once.
void HoverFx_Sound(void* pVehicle, void* pDriver, const HoverVehicleState* pState, int nSound);

void HoverFx_LevelShutdown(void);

// Called from VHoverVehicle.
void HoverFx_GetFun(void);
void HoverFx_GetAdr(void);

#endif // HOVER_VEHICLE_FX_H
