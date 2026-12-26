//=============================================================================//
//
// Purpose: Clip a DPT_Array delta's wire element count to the RecvProp's length.
//
//=============================================================================//
#ifndef CORE_S30_ARRAY_CLAMP_H
#define CORE_S30_ARRAY_CLAMP_H

// Patches the array branch of the delta decoder. True when the site matched and
// the cave is live.
bool S30ArrayClamp_Install(void);

// Reads and clears the clamp flag. True when a wire count was cut since the
// last call, i.e. the decode's cursor no longer matches the stream.
bool S30ArrayClamp_TakeFlag(void);

#endif // CORE_S30_ARRAY_CLAMP_H
