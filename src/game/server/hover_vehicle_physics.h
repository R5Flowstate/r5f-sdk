//=============================================================================//
//
// Purpose: hover vehicle physics hull on the server -- the same convex body the
// client builds from CodeCallback_GetVehiclePhysicsModel, and its contacts
// with the world from the engine's own collide.
//
//=============================================================================//
#ifndef HOVER_VEHICLE_PHYSICS_H
#define HOVER_VEHICLE_PHYSICS_H

#include "mathlib/vector.h"

struct HoverEngineContact
{
	Vector3D pos;
	Vector3D normal; // out of the surface, toward the vehicle
	float depth;
	bool bStatic;    // world or a static body; false = another simulated body
};

// Contacts of the vehicle's hull posed at origin/angles, up to nMax (the engine caps at 12).
// Returns -1 when the hull is unavailable for this vehicle.
int HoverPhysics_Contacts(void* pVehicle, const Vector3D& origin, const QAngle& angles,
	HoverEngineContact* pOut, int nMax);

// Poses the hull where the vehicle ended its step, so other physics objects see it there.
void HoverPhysics_Sync(void* pVehicle, const Vector3D& origin, const QAngle& angles);

// Destroys the hulls of removed vehicles. Once per server frame.
void HoverPhysics_Frame(void);

void HoverPhysics_LevelShutdown(void);

// Called from VHoverVehicle.
void HoverPhysics_GetFun(void);
void HoverPhysics_GetAdr(void);

#endif // HOVER_VEHICLE_PHYSICS_H
