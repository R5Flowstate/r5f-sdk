#ifndef CORE_S30_STATICPROP_PROBE_H
#define CORE_S30_STATICPROP_PROBE_H

// Registers mat_staticprop and mat_crosshair.
void S30StaticPropProbe_Install(void);
// Points the engine's own mat_crosshair at the SDK handler.
void S30StaticPropProbe_OnEngineCommandsReady(void);

#endif // CORE_S30_STATICPROP_PROBE_H
