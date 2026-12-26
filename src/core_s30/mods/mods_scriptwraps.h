#ifndef CORE_S30_MODS_SCRIPTWRAPS_H
#define CORE_S30_MODS_SCRIPTWRAPS_H
//=============================================================================//
//
// Purpose: mod script wraps on the S30 CLIENT and UI VMs. The base definition of
// a wrapped function is renamed and a same-signature chain through the mods'
// functions is spliced onto its header line, on the source text the compiler
// reads; line numbers are kept.
//
//=============================================================================//
#include <string>

// True when an enabled mod wraps something on this VM (S30_MODWRAP_CLIENT / _UI).
bool S30ModWraps_Any(int nVmBit);
// Rewrites one script's source for a VM. False (out untouched) when the file
// defines no wrapped function.
bool S30ModWraps_Rewrite(int nVmBit, const std::string& source, const char* pszSourceName, std::string& out);
// -moddev: next rewrite reads the mod list's wraps again.
void S30ModWraps_DevReload(void);

#endif // CORE_S30_MODS_SCRIPTWRAPS_H
