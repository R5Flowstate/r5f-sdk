#ifndef CORE_S30_RECOIL_PRACTICE_H
#define CORE_S30_RECOIL_PRACTICE_H
//=============================================================================//
//
// Purpose: recoil practice capture and RP_* script natives on the S30 client.
//
// The capture hooks the weapon viewkick apply, the writer of the player's punch
// angle and aim drift. Each shot records its pattern row, the punch and drift it
// added, the engine view angles its command was built from, and the spray it belongs to. The bullet
// angles are the view angles plus the punch the apply found (spread excluded).
//
//=============================================================================//

// Resolves the viewkick apply and its helpers, and hooks the apply.
bool S30Recoil_Install(void);
// Registers the RP_* natives on the CLIENT VM.
void S30Recoil_RegisterNatives(void);

#endif // CORE_S30_RECOIL_PRACTICE_H
