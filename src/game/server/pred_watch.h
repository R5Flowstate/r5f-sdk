//=============================================================================//
//
// Purpose: server state edges for prediction error triage. Compares player and
// held weapon fields once per executed command and logs each change with the
// command number, so a client [PRED-EVENT] can be joined to what the server did
// on that command.
//
//=============================================================================//
#ifndef PRED_WATCH_H
#define PRED_WATCH_H

#include <cstdint>

// Shared line budget for every prediction probe.
bool PredWatch_ShouldLog(void);

void PredWatch_OnPlayerCommand(void* pPlayer, void* const* ppWeapons, int nHands, uint32_t nCmd, float flCmdTime);

#endif // PRED_WATCH_H
