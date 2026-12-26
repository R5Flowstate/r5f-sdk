#ifndef CORE_S30_VISUAL_CLUTTER_S30_H
#define CORE_S30_VISUAL_CLUTTER_S30_H
//=============================================================================//
//
// Purpose: "Visual clutter" setting. cl_visual_clutter 0 = full effects,
// 1 = minimal (default): weapon muzzle flashes are not played, first or third
// person, from script or from animation events. Impacts, tracers and shield
// hits are untouched.
//
//=============================================================================//

bool S30VisualClutter_Install(void);
// Registers cl_visual_clutter. Needs the engine's ICvar.
void S30VisualClutter_RegisterConVars(void);

#endif // CORE_S30_VISUAL_CLUTTER_S30_H
