#ifndef CORE_S30_RUNTIME_PATCHES_H
#define CORE_S30_RUNTIME_PATCHES_H
//=============================================================================//
//
// Purpose: code patches applied once at boot, before the engine reads its video
// settings: stretched resolutions and non-fatal script compile errors.
//
//=============================================================================//

void S30RuntimePatches_Install(void);

#endif // CORE_S30_RUNTIME_PATCHES_H
