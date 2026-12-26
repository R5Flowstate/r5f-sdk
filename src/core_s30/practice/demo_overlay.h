#ifndef CORE_S30_DEMO_OVERLAY_H
#define CORE_S30_DEMO_OVERLAY_H
//=============================================================================//
//
// Purpose: the demo panel drawn in the overlay's ImGui frame, and the switches
// the Demo_* overlay natives set.
//
//=============================================================================//

void S30DemoOverlay_Install(void);
// The demo UI started the overlay; the panel shows while a demo plays.
void S30DemoOverlay_Started(void);
void S30DemoOverlay_SetHud(int nMode);
int S30DemoOverlay_GetHud(void);
void S30DemoOverlay_SetMouseLayer(bool bOn);
bool S30DemoOverlay_MouseLayer(void);

#endif // CORE_S30_DEMO_OVERLAY_H
