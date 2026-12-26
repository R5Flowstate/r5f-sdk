#ifndef CORE_S30_PORTAL_SURFACE_S30_H
#define CORE_S30_PORTAL_SURFACE_S30_H
//=============================================================================//
//
// Purpose: portal face materials show the see-through view. Each frame the blue
// and orange face materials point their view texture at the scene view slot that
// renders through that portal; the engine's material path draws the image.
//
//=============================================================================//

// Registers the per-frame binding and its release callback with sceneview. After S30SceneView_Install.
void S30PortalSurface_Install(void);

#endif // CORE_S30_PORTAL_SURFACE_S30_H
