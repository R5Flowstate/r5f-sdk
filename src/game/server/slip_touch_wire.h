//=============================================================================//
//
// Purpose: DT_LocalPlayerExclusive.m_touchingSlipTriggers* for the S30 client,
// derived from the dedi player's own slip trigger list.
//
//=============================================================================//
#ifndef SLIP_TOUCH_WIRE_H
#define SLIP_TOUCH_WIRE_H

// Appends the five props to DT_LocalPlayerExclusive. Runs before SendTable_Init.
void SlipTouchWire_Build(void** tables, int count);

// Dirties the player while its slip list is non-empty or just changed.
void SlipTouchWire_AfterFullWalkMove(void* ctx);

// A slip trigger of either shape (server half).
bool SlipTouchWire_IsSlipTriggerEntity(const void* pEnt);

#endif // SLIP_TOUCH_WIRE_H
