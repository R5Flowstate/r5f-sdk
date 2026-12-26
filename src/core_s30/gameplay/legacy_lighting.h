#ifndef CORE_S30_LEGACY_LIGHTING_H
#define CORE_S30_LEGACY_LIGHTING_H
//=============================================================================//
//
// Purpose: run maps baked with the S21 lighting model on the S21 lighting path.
//
// S30 defaults to its newer lighting model (r_s29_lighting_mode 1): SSAO applied
// inside the world pixel shaders, direction-normalised cubemap ambient, a dimmer
// sky ambient and a LUT tonemapper. Shaders converted from S21 expect the legacy
// path, so a map whose lightmaps use an S21-era encoding (types 1 and 4..8; S30
// maps ship type 11) is switched to r_s29_lighting_mode 0 and the S21 tonemap
// curve, and a later S30-baked map gets the stock settings back.
//
//=============================================================================//

// Resolves the engine lightmap state. Logs and disables itself when it cannot.
bool S30LegacyLighting_Init(void);
// Once ICvar is up.
void S30LegacyLighting_RegisterConVars(void);
// Polled about once a second; acts only when the loaded map's lighting era changes.
void S30LegacyLighting_Pump(void);

#endif // CORE_S30_LEGACY_LIGHTING_H
