//=============================================================================//
//
// Purpose: hover vehicle trigger touch and the forces touched triggers apply --
// jump pad, gravity lift, black hole, slide gate, slip.
//
//=============================================================================//
#ifndef HOVER_VEHICLE_TRIGGERS_H
#define HOVER_VEHICLE_TRIGGERS_H

#include "mathlib/vector.h"

struct HoverVehicleState;

// Rebuilds the vehicle's touched trigger lists from the triggers its collision overlaps
// where it stands. Runs at the start of a command, before the move.
void HoverTriggers_Touch(void* pVehicle, HoverVehicleState* pState);

// Jump pad, gravity lift, black hole and slide gate, in that order, on the velocity the
// steering stage produced. forward is the vehicle's forward axis at its current angles.
void HoverTriggers_ApplyForces(void* pVehicle, HoverVehicleState* pState, void* pDriver,
	float flNow, const Vector3D& origin, const Vector3D& forward, Vector3D& vel);

// The newest touched slip trigger's direction on the ground plane and the speed along it
// the vehicle is held to. False when no slip trigger applies.
bool HoverTriggers_Slip(const HoverVehicleState* pState, const Vector3D& vel, const Vector3D& groundNormal,
	float flDt, float* pSpeed, Vector3D* pDir);

#endif // HOVER_VEHICLE_TRIGGERS_H
