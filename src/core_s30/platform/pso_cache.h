#ifndef CORE_S30_PSO_CACHE_H
#define CORE_S30_PSO_CACHE_H
//=============================================================================//
//
// Purpose: saves the DX12 pipeline library to psoCache.pso while the game runs.
//
//=============================================================================//

bool S30PsoCache_Resolve(void);
void S30PsoCache_RegisterConVars(void);
void S30PsoCache_Start(void);
// The engine's config directory: nWhich 0 = local (settings.cfg), 1 = profile
// (profile.cfg), 2 = savegames. False when unresolved or the call fails.
bool S30PsoCache_GetConfigDir(char* pszOut, int nSize, int nWhich);

#endif // CORE_S30_PSO_CACHE_H
