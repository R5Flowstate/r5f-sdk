#ifndef CORE_S30_PAK_UNSIGNED_H
#define CORE_S30_PAK_UNSIGNED_H
//=============================================================================//
//
// Purpose: let the S30 client load unsigned rpaks (custom maps and mod paks).
//
//=============================================================================//

// Makes the "signatures required" policy answer no; signed paks are still verified.
bool S30PakUnsigned_Install(void);

#endif // CORE_S30_PAK_UNSIGNED_H
