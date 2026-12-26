#ifndef CORE_S30_MERGE_PROP_GUARD_H
#define CORE_S30_MERGE_PROP_GUARD_H
//=============================================================================//
//
// Purpose: RecvTable_Decode's delta prop loop bounds its index by the from-table
//          count, not by the destination table's prop count, so the prop array
//          read at [decoder+0x18][index*8] can pass the table. The merge walker
//          (TempEntities events, new entities) reads that index from the wire.
//
//=============================================================================//

bool S30MergePropGuard_Install(void);

#endif // CORE_S30_MERGE_PROP_GUARD_H
