#ifndef CORE_S30_FX_PREVIEW_H
#define CORE_S30_FX_PREVIEW_H
//=============================================================================//
//
// Purpose: particle editor preview -- swaps particle system definitions by name
// in the live dictionary and restores the originals.
//
//=============================================================================//

// Resolves the dictionary entry points and registers the fxpet_* commands.
// Call after S30FxBind_Install and S30Commands_RegisterBuiltins.
bool S30FxPreview_Install(void);

#endif // CORE_S30_FX_PREVIEW_H
