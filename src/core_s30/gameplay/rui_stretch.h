#ifndef CORE_S30_RUI_STRETCH_S30_H
#define CORE_S30_RUI_STRETCH_S30_H
//=============================================================================//
//
// Purpose: lay RUI out in display space when the display scaler stretches the
// frame (a 4:3 / 5:4 mode on a 16:9 panel), so HUD shapes stay round after the
// stretch. Also gives the UI VM RuiSetResolution and both VMs
// Rui_GetStretchFitScale, so menu RUIs can fill their panel on every mode.
//
//=============================================================================//

bool S30RuiStretch_Install(void);
// Registers ui_stretch_correct. Needs the engine's ICvar.
void S30RuiStretch_RegisterConVars(void);

#endif // CORE_S30_RUI_STRETCH_S30_H
