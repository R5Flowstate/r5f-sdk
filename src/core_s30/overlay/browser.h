#ifndef CORE_S30_BROWSER_H
#define CORE_S30_BROWSER_H
//=============================================================================//
//
// Purpose: server browser panel of the S30 SDK overlay.
//
//=============================================================================//

// Overlay render thread: the Server Browser tab, drawn inside the overlay window.
void S30Browser_DrawPanel(void);
// Starts a list refresh on a worker (no-op while one runs).
void S30Browser_Refresh(void);
void S30Browser_RegisterCommands(void);

#endif // CORE_S30_BROWSER_H
