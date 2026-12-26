#ifndef SHARED_SMARTAMMO_H
#define SHARED_SMARTAMMO_H
#include "game/shared/predictioncopy.h"

#define SMART_AMMO_TRACKER_MAX_TARGETS 8

class SmartAmmo_WeaponData
{
	void* __vftable;
	int numTargetEntities;
	EHANDLE targetEntities[8];
	float fractions[8];
	float previousFractions[8];
	float currentFractions[8];
	int visiblePoints[8];
	float lastVisibleTimes[8];
	float lastFullLockTimes[8];
	EHANDLE storedTargets[8];
	float lastNewTargetTime;
	int trackerCount;
	EHANDLE trackerEntities[8];
	int trackerLocks[8];
	float trackerTimes[8];
	char gap_174[4];
	EHANDLE previousTargetEntities[10];
	EHANDLE previousTrackerEntities[10];
	int previousTrackerLocks[10];
};

// Client's class is identical.
typedef SmartAmmo_WeaponData SmartAmmo_WeaponData_Client;

// Per active weapon in CUserCmd; the dedi's ReadUserCmd decodes every field as a raw
// 32-bit value and lag compensation walks targetCount handles.
struct SmartAmmo_UnlagData
{
	void Reset(void)
	{
		sourceEntHandle.Term();
		targetCount = 0;

		for (int i = 0; i < SMART_AMMO_TRACKER_MAX_TARGETS; ++i)
		{
			targetEntHandles[i].Term();
			targetFlags[i] = 0;
		}
	}

	CBaseHandle sourceEntHandle;
	int targetCount;
	CBaseHandle targetEntHandles[SMART_AMMO_TRACKER_MAX_TARGETS];
	uint32_t targetFlags[SMART_AMMO_TRACKER_MAX_TARGETS];
};
static_assert(sizeof(SmartAmmo_UnlagData) == 0x48);

#endif // SHARED_SMARTAMMO_H
