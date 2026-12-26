#ifndef CORE_S30_STRINGTABLE_GUARD_H
#define CORE_S30_STRINGTABLE_GUARD_H
//=============================================================================//
//
// Purpose: stop string table user-data reads from dereferencing a bad entry.
//
//=============================================================================//

bool S30StringTableGuard_Install(void);

#endif // CORE_S30_STRINGTABLE_GUARD_H
