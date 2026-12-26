#ifndef CORE_S30_BRIDGE_WALLCLIMBDIAG_H
#define CORE_S30_BRIDGE_WALLCLIMBDIAG_H
//=============================================================================//
//
// Purpose: [WALLCLIMB-CL] diagnostic: every wall-climb setup decision on the
// client (gates, melee flag, eye, wall normal, setUp before/after), keyed on
// predicted time to join the dedi's [WALLCLIMB-SV] lines.
//
//=============================================================================//

bool S30WallClimbDiag_Install(void);

#endif // CORE_S30_BRIDGE_WALLCLIMBDIAG_H
