//=============================================================================//
//
// Purpose: client side of the server netcode mode. The server announces its
// tick interval; a faster-than-20Hz server gets a time-windowed clock-drift
// scale, an adaptive interpolation buffer and a matching update rate. A 20Hz
// server leaves every stock value untouched.
//
//=============================================================================//
#ifndef NET_BRIDGE_RATE_H
#define NET_BRIDGE_RATE_H

struct ClockDriftView_t;

// Call after the engine consumed a server tick into the clock-drift manager.
void NetRate_OnServerTick(ClockDriftView_t* pDrift, int nServerTick);

// Call when a new server connection starts.
void NetRate_Reset(void);

bool NetRate_HighRateServer(void);

#endif // NET_BRIDGE_RATE_H
