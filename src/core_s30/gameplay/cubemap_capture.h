#ifndef CORE_S30_CUBEMAP_CAPTURE_S30_H
#define CORE_S30_CUBEMAP_CAPTURE_S30_H
//=============================================================================//
//
// Purpose: cubemap capture. Six faces are rendered through a sceneview slot at
// the main view camera origin, read back from the GPU once each face settles,
// and written as DDS files under platform/cubemaps.
//
//=============================================================================//

bool S30Cubemap_Install(void);

#endif // CORE_S30_CUBEMAP_CAPTURE_S30_H
