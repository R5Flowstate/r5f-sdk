#ifndef CORE_S30_DELTA_HEADER_GUARD_H
#define CORE_S30_DELTA_HEADER_GUARD_H
//=============================================================================//
//
// Purpose: CL_ParseDeltaHeader and CL_CopyNewEntity compare the entity header
//          base with a signed branch, so a negative value passes the MAX_EDICTS
//          check and reaches the entity table.
//
//=============================================================================//

bool S30DeltaHeaderGuard_Install(void);

#endif // CORE_S30_DELTA_HEADER_GUARD_H
