#ifndef CORE_S30_BRIDGE_NETVARS_H
#define CORE_S30_BRIDGE_NETVARS_H
//=============================================================================//
//
// Purpose: the S30 client's script netvars, renumbered to the dedi's slots by name.
//
//=============================================================================//
#include <cstdint>

bool S30NetVars_Install(void);
// One untyped net_ScriptMessage frame: the dedi's netvar table ('NVD1') or not ours.
void S30NetVars_OnFrame(const uint8_t* pFrame, uint32_t nBytes);
// A decoder was built for this S30 RecvTable: ScriptNetData tables give the entity arrays.
void S30NetVars_OnDecoder(const uint8_t* pRecvTable);
// New connection: the dedi's table is sent again.
void S30NetVars_Reset(void);

#endif // CORE_S30_BRIDGE_NETVARS_H
