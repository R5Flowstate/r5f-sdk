#ifndef CORE_S30_MODEL_FADE_SET_H
#define CORE_S30_MODEL_FADE_SET_H
//=============================================================================//
//
// Purpose: one constant buffer for both of the engine's model fade material sets.
//
// A fading or cloaking model fills the set its model flag (0x4000) names, but each
// draw picks the set its material flag (0x400) names. A mod model whose flags
// disagree reads a buffer nothing filled that frame: a fatal "Failed to find
// buffer chunk for address". Both sets take the same constants, so they share one.
//
//=============================================================================//

// Resolves the engine symbols. Logs and disables itself when it cannot.
bool S30ModelFadeSet_Init(void);
// Polled about once a second; links the sets once, when the engine has loaded them.
void S30ModelFadeSet_Pump(void);

#endif // CORE_S30_MODEL_FADE_SET_H
