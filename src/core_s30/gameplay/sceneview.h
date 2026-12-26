#ifndef CORE_S30_SCENEVIEW_H
#define CORE_S30_SCENEVIEW_H
//=============================================================================//
//
// Purpose: extra scene views, each rendered into a render target this client
// owns, so a surface can show the world seen from another place.
//
//=============================================================================//
#include <cstdint>

static constexpr int S30SCENEVIEW_MAX_SLOTS = 4;
static constexpr int S30SCENEVIEW_MAX_ACTIVE = 2;

typedef void (*S30SceneViewRequestProvider_t)(void);
typedef void (*S30SceneViewReleaseFn_t)(int nSlot);

bool S30SceneView_Install(void);
void S30SceneView_RegisterConVars(void);
// Called once per frame from the scene setup, before the slots are drawn. Up to four.
bool S30SceneView_AddRequestProvider(S30SceneViewRequestProvider_t fn);
// Called before a slot's target is released, so a reader of that target can drop it first. Up to four.
bool S30SceneView_AddReleaseCallback(S30SceneViewReleaseFn_t fn);
// Called when the client VM starts a level; releases every slot target.
void S30SceneView_OnClientVmStart(void);
// Requests a slot for the frame in progress. False when refused (bad input or cap).
bool S30SceneView_Request(int nSlot, const float* pOrigin, const float* pAngles, float flTanHalfFovX,
	const float* pClipPlane, const float (*pPortalRect)[3], bool bFitRect);
// The slot's render target, or 0 before its first draw.
uintptr_t S30SceneView_SlotTarget(int nSlot);
// Main view camera origin and render rect as of the latest frame; false before the first one.
bool S30SceneView_MainView(float* pOrigin, int* pWidth, int* pHeight);
// Main view camera as of the latest frame: origin, forward and up basis vectors,
// horizontal tan of the half field of view, and the render rect size.
bool S30SceneView_MainCamera(float* pOrigin, float* pForward, float* pUp, float* pTanHalfFovX, int* pWidth,
	int* pHeight);

#endif // CORE_S30_SCENEVIEW_H
