#ifndef CORE_S30_BRIDGE_NOCLIP_H
#define CORE_S30_BRIDGE_NOCLIP_H
#include <cstdint>
//=============================================================================//
//
// Purpose: client noclip prediction (the S21 bridge's [NOCLIP-SIM] on S30).
//
//=============================================================================//

// Fills PlayerMove's empty MOVETYPE_NOCLIP case with the S3 dedi's noclip step.
bool S30Noclip_Install(void);

// Set by the dedi (sv_bridge_noclip_cmd): noclip requests ride usercmds.
void S30Noclip_SetRequestWire(bool bOn);

// True when the string command was a noclip toggle taken onto the usercmd stream.
bool S30Noclip_TakeStringCmd(const char* pszCmd);

// Impulse bits for this command's noclip request, 0 when it has none.
uint8_t S30Noclip_CmdImpulse(uint32_t nCmd);

#endif // CORE_S30_BRIDGE_NOCLIP_H
