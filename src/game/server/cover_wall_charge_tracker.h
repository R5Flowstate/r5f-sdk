//=============================================================================//
//
// Purpose: prop_cover_wall_charge_tracker on the dedi: Rampart's amped wall
// charge per squad slot (DT_CoverWallChargeTracker.m_chargeFrac[6]). State
// lives in a side table keyed by edict, so the prop_dynamic parent keeps its
// allocation and the pack never reads entity memory for it.
//
//=============================================================================//
#ifndef COVER_WALL_CHARGE_TRACKER_H
#define COVER_WALL_CHARGE_TRACKER_H

#include <cstdint>

struct ClonePool;
struct ScriptClassDescriptor_t;

constexpr int COVER_WALL_CHARGE_SLOTS = 6;

// DT_CoverWallChargeTracker -> DT_PerTeamNetworkedProp -> DT_DynamicProp, plus m_chargeFrac.
bool CoverWallChargeTracker_BuildWrapper(uint8_t* wrapperRoot, uint8_t* parentWrapper, ClonePool& pool,
	void** tables, int count, const void* pServerClass);

void CoverWallChargeTracker_RegisterScriptFunctions(ScriptClassDescriptor_t* entityStruct);
void CoverWallChargeTracker_LevelShutdown(void);

#endif // COVER_WALL_CHARGE_TRACKER_H
