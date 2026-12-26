#ifndef CORE_S30_RIDER_MOVEYAW_S30_H
#define CORE_S30_RIDER_MOVEYAW_S30_H
//=============================================================================//
//
// Purpose: keep the animstate's velocity move_yaw off parented riders (vehicle
// seats), so the seat's own value is not overwritten every frame.
// bridge_rider_moveyaw 0 = stock animstate.
//
//=============================================================================//

bool S30RiderMoveYaw_Install(void);
void S30RiderMoveYaw_RegisterConVars(void);

#endif // CORE_S30_RIDER_MOVEYAW_S30_H
