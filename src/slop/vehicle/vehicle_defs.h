//=============================================================================//
//
// Purpose: parses a wheeled vehicle definition from its JSON text.
//
//=============================================================================//
#ifndef VEHICLE_DEFS_H
#define VEHICLE_DEFS_H

#include "vehicle_sim.h"
#include <cstddef>

static constexpr size_t VEH_DEF_MAX_JSON_BYTES = 256 * 1024;

// True when the text declares "framework": "wheeled".
bool VehDefs_IsWheeled(const char* pszText, size_t nTextSize);
// Fills def from text; on failure returns false with a reason in pszError.
// The result has passed VehSim_Prepare. Definitions are tuned at Earth gravity; worldGravity (m/s^2) is the
// gravity the vehicle lives in, and its force terms scale with it so it behaves as the same vehicle there.
bool VehDefs_Parse(const char* pszText, size_t nTextSize, VehicleDef& def, char* pszError, size_t nErrorSize,
	float worldGravity = 9.81f);

#endif // VEHICLE_DEFS_H
