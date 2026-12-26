#ifndef CORE_S30_BRIDGE_FRAMETIME_H
#define CORE_S30_BRIDGE_FRAMETIME_H
//=============================================================================//
//
// Purpose: user command frame time that never drops simulation time.
//
// The dedi advances a player's clock by exactly the frame time of the commands
// it runs. Every second the engine leaves out of its commands is a second the
// player's clock falls behind server time for good. ClSendTick drops time in
// three places: the host frame time clamp (0.1 s), the hitch smoother (a spiky
// frame is replaced by the 128-frame average) and the usercmd_frametime_max
// clamp. This carries all three into the following commands, at most one
// command's worth past the current one. -s30_stockframetime keeps stock.
//
//=============================================================================//

// Resolves and hooks the hitch smoother ClSendTick feeds each frame time through.
bool S30FrameTime_Install(void);

// Script-message frames from the dedi: a CMDQ_SHED_MAGIC request drops time from the
// coming commands (engine/shared/cmdq_shed.h). Any thread.
void S30FrameTime_OnFrame(const unsigned char* pFrame, unsigned int nBytes);

#endif // CORE_S30_BRIDGE_FRAMETIME_H
