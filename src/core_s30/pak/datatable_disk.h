#ifndef CORE_S30_DATATABLE_DISK_H
#define CORE_S30_DATATABLE_DISK_H
//=============================================================================//
//
// Purpose: datatable CSVs from platform/datatable and mods over the packed
// datatable assets on the S30 client.
//
//=============================================================================//
#include <cstdint>

// Early init (after S30Mods_Init): builds every disk table once and hooks the
// asset lookup. Off with -s30_nodatatables.
bool S30DatatableDisk_Install(void);
// The session mask turned mods off or back on: serve the tables of the mods that are on now.
void S30DatatableDisk_OnModSetChanged(void);
// The engine's asset name hash ("datatable/x.rpak" -> GUID); 0 when unresolved.
uint64_t S30DatatableDisk_HashName(const char* pszName);
// Disk asset sources share the one asset lookup hook: a resolver is asked after the
// packed lookup misses and returns a header or null. Register before Install.
typedef void* (*S30DiskAssetResolve_t)(uint64_t guid);
void S30DatatableDisk_AddResolver(S30DiskAssetResolve_t pfnResolve);
// Asked before the packed lookup (declared overrides win over the packed asset).
void S30DatatableDisk_AddPreResolver(S30DiskAssetResolve_t pfnResolve);
// The packed asset for a GUID, bypassing the disk overlay; null when unresolved.
void* S30DatatableDisk_FindPacked(uint64_t guid);

#endif // CORE_S30_DATATABLE_DISK_H
