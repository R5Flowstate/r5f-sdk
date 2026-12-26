#ifndef CORE_S30_MODEL_OVERRIDES_H
#define CORE_S30_MODEL_OVERRIDES_H
//=============================================================================//
//
// Purpose: redirects a stock model's asset name to the mod's model on the S30
// client, after checking that the two models share the same networked layout.
//
//=============================================================================//

// Resolves the model loader and attaches the redirect hook. False (and every
// model override refused) when the pattern is missing.
bool S30ModelOverrides_Install(void);

#endif // CORE_S30_MODEL_OVERRIDES_H
