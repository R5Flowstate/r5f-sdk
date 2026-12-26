#ifndef CORE_S30_PAK_RELINK_GUARD_H
#define CORE_S30_PAK_RELINK_GUARD_H
//=============================================================================//
//
// Purpose: keeps the pak relink drain from spinning forever on a reference cycle.
//
//=============================================================================//

bool S30PakRelinkGuard_Install(void);

#endif // CORE_S30_PAK_RELINK_GUARD_H
