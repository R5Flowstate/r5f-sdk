#ifndef CORE_S30_PERSISTENCE_DEF_GUARD_H
#define CORE_S30_PERSISTENCE_DEF_GUARD_H

// Bounds the server-sent persistence definition (SVC_PersistenceDefFile) to the
// parser's fixed item and enum-name pools, and each struct's size to the datadef cap.
bool S30PersistenceGuard_Install(void);

#endif // CORE_S30_PERSISTENCE_DEF_GUARD_H
