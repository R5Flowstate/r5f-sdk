#ifndef CORE_S30_DEMO_VIEW_H
#define CORE_S30_DEMO_VIEW_H
//=============================================================================//
//
// Purpose: the demo camera on the S30 client. Two slots of the view class table
// hand the main view's origin and angles to this module while a demo camera
// mode is on. Other views, and the main view in first person, keep the engine's
// values.
//
//=============================================================================//

// Camera modes, numbered as the scripts use them.
enum S30DemoCam_t
{
	S30_DEMO_CAM_FIRST = 0,
	S30_DEMO_CAM_THIRD,
	S30_DEMO_CAM_FREE,
	S30_DEMO_CAM_COUNT,
};

bool S30DemoView_Install(void);
void S30DemoView_RegisterConVars(void);
// Demo start or stop: the next view call restores the engine's view state.
void S30DemoView_OnDemoChange(void);

bool S30DemoView_SetCamera(int nMode);
int S30DemoView_GetCamera(void);
// Entity index the main view follows; -1 is the recorded player's own view.
bool S30DemoView_SetView(int nEntityIndex);
int S30DemoView_GetView(void);
// S30 demos record one pov, id 0; that selects the own view.
bool S30DemoView_SetPov(int nPov);
// The origin, pitch and yaw the camera shows now; the camera key stores them.
void S30DemoView_CurrentPose(float* pOrigin, float* pPitch, float* pYaw);
// Plays the demo's camera path through the view. False without a demo or a path.
bool S30DemoView_SetPathPlaying(bool bOn);
bool S30DemoView_IsPathPlaying(void);

#endif // CORE_S30_DEMO_VIEW_H
