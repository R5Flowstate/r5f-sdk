#ifndef CORE_S30_BSPCOLL_DEBUG_S30_H
#define CORE_S30_BSPCOLL_DEBUG_S30_H
//=============================================================================//
//
// Purpose: wireframe of the world collision BVH around the local player, added
// to the engine debug overlay list from the overlay paint each frame.
//
//=============================================================================//

bool S30BspCollDebug_Install(void);
void S30BspCollDebug_RegisterConVars(void);

#endif // CORE_S30_BSPCOLL_DEBUG_S30_H
