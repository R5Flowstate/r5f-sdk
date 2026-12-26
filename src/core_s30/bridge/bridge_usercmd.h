#ifndef CORE_S30_BRIDGE_USERCMD_H
#define CORE_S30_BRIDGE_USERCMD_H
#include <cstdint>
//=============================================================================//
//
// Purpose: the engine's clc_Move to the S3 dedi.
//
// The engine's own C2S datagrams are dropped (bridge_signon); its clc_Move is
// caught in CNetChan::SendNetMsg before it is written, each user command is
// parsed in S30's format and emitted in the dedi's (the S21 bridge's
// S21Bridge_ParseS21Cmd / S21Bridge_EmitS3Cmd), and the S3 clc_Move rides in
// the bridge's next C2S packet.
//
//=============================================================================//

// Resolves and hooks CNetChan::SendNetMsg and the clc_Move vtable.
bool S30Usercmd_Install(void);
// The newest command sent to the dedi, its buttons, and the OR of the buttons of
// the last 16 commands.
void S30Usercmd_Recent(uint32_t* pLastCmd, uint32_t* pLastButtons, uint32_t* pButtonsSeen);
// The newest command's view angles (pitch, yaw, roll), as the engine sent them. False before the first command.
bool S30Usercmd_RecentViewAngles(float* pOut);
// The newest command's movement (forward, side, up). False before the first command.
bool S30Usercmd_RecentMove(float* pOut);
// Set by the dedi (sv_bridge_opl_pose_wire): every command carries the held
// object-placement hologram's pose after its body.
void S30Usercmd_SetOplPoseWire(bool bOn);
// Registers bridge_usercmd_opl_log (FCVAR_DEVELOPMENTONLY), the placement hologram probe.
void S30Usercmd_RegisterConVars(void);

#endif // CORE_S30_BRIDGE_USERCMD_H
