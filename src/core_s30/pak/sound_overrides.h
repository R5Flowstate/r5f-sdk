#ifndef CORE_S30_SOUND_OVERRIDES_H
#define CORE_S30_SOUND_OVERRIDES_H
//=============================================================================//
//
// Purpose: maps a stock Miles event hash to a mod event hash on the S30 client,
// for events declared under Overrides/sounds.
//
//=============================================================================//

// Resolves the event hash lookup and the descriptor emit point and attaches the
// hooks. False (and every sound override refused) when a pattern is missing.
bool S30SoundOverrides_Install(void);

#endif // CORE_S30_SOUND_OVERRIDES_H
