#ifndef CORE_S30_BRIDGE_NETRATE_H
#define CORE_S30_BRIDGE_NETRATE_H
//=============================================================================//
//
// Purpose: client side of the server netcode mode.
//
// The stock clock-drift scale averages 24 samples timed with a 1 ms clock and can
// only slow the client down; at 120Hz that is +-12% noise per sample. The stock
// interpolation delay is one snapshot interval plus clock_bias_mp. Against a
// faster-than-25Hz server this replaces the scale with a QPC estimate over a
// fixed time window and sizes the bias from measured snapshot arrival jitter.
//
//=============================================================================//

// Hooks the clock drift manager's server tick feed.
bool S30NetRate_Install(void);
// Once ICvar is up.
void S30NetRate_RegisterConVars(void);
// A new connection or tick space: drop every sample.
void S30NetRate_Reset(void);
bool S30NetRate_HighRateServer(void);

#endif // CORE_S30_BRIDGE_NETRATE_H
