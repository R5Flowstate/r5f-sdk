#ifndef CORE_S30_MILES_BANKS_H
#define CORE_S30_MILES_BANKS_H
//=============================================================================//
//
// Purpose: load the Flowstate Miles banks next to the stock one on the S30 client.
//
// The packed banks.rson lists only "general". After the engine reads it, the
// install's "custom" bank (BankIndex 1) and every enabled mod's
// audio/ship/<namespace>__*.mbnk (BankIndex 2..15) are appended. A bank loads
// through its audio.mprj BankEntries[BankIndex] slot, so the project the engine
// opens is a patched image of audio.mprj (audio/ship/audio.mprj.flowstate) whose
// table also declares every appended bank and its digest. audio.mprj itself is
// never written.
//
//=============================================================================//

// Resolves the bank-list loader and the project load. Logs and leaves stock audio
// alone when either is missing. -sdk_miles_stock skips every appended bank.
bool S30MilesBanks_Install(void);

#endif // CORE_S30_MILES_BANKS_H
