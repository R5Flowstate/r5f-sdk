//=============================================================================//
//
// Purpose: dev probe -- logs every write player movement makes to the game's
// and the SDK's global data, by code site.
//
//=============================================================================//
#ifndef PMOVE_SIDEFX_PROBE_H
#define PMOVE_SIDEFX_PROBE_H

enum PMoveSideFxScope_t
{
	PMOVEFX_SCOPE_MOVEMENT = 0, // one movement step
	PMOVEFX_SCOPE_COMMAND,      // one whole player command
};

// Bracket a window of the given scope; no-ops unless the probe is armed for that scope.
void PMoveSideFx_Begin(const PMoveSideFxScope_t eScope = PMOVEFX_SCOPE_MOVEMENT);
void PMoveSideFx_End(const PMoveSideFxScope_t eScope = PMOVEFX_SCOPE_MOVEMENT);

#endif // PMOVE_SIDEFX_PROBE_H
