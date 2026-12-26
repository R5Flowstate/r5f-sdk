//=============================================================================//
//
// Purpose: drivable vehicles on the dedicated server: registry, seats, driver
//          input and the 30 Hz simulation that drives each vehicle prop.
//
//=============================================================================//
#ifndef VEHICLE_PACK_H
#define VEHICLE_PACK_H

#include "thirdparty/detours/include/idetour.h"

class CPlayer;
class CSquirrelVM;
class CUserCmd;

enum VehicleSeat_t
{
	VEHICLE_SEAT_DRIVER = 0,
	VEHICLE_SEAT_GUNNER,
	VEHICLE_SEAT_PASSENGER,
	VEHICLE_SEAT_COUNT
};

void VehiclePack_Frame(void);
// Captures a seated driver's input and keeps every seated player from walking.
void VehiclePack_OnRunCommand(CPlayer* pPlayer, CUserCmd* pCmd);
void VehiclePack_LevelShutdown(void);
// Body lean of a seated rider in [-1, 1], right positive; 0 for non-drivers. False when not seated.
bool VehiclePack_GetRiderLean(const void* pPlayer, float* pLean);
void VehiclePack_RegisterServerNatives(CSquirrelVM* s);

// Server pusher: script SetPusher and the push of everything a moved pusher displaces.
inline void (*v_CBaseEntity_SetPusher)(void* pEntity, bool bPusher);
inline void (*v_CBaseEntity_SimplePushOtherEntities)(void* pPusher, const void* pOldTransform, const void* pNewTransform);

///////////////////////////////////////////////////////////////////////////////
class VVehiclePack : public IDetour
{
	virtual void GetAdr(void) const
	{
		LogFunAdr("CBaseEntity::SetPusher", v_CBaseEntity_SetPusher);
		LogFunAdr("CBaseEntity::SimplePushOtherEntities", v_CBaseEntity_SimplePushOtherEntities);
	}
	virtual void GetFun(void) const;
	virtual void GetVar(void) const { }
	virtual void GetCon(void) const { }
	virtual void Detour(const bool bAttach) const { }
};
///////////////////////////////////////////////////////////////////////////////

#endif // VEHICLE_PACK_H
