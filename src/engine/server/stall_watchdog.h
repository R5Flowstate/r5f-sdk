//=============================================================================//
//
// Purpose: server frame stall watchdog. A thread watches the frame thread and,
// when one frame (or the gap between two) runs past sv_stall_ms, samples the
// frame thread's native stack until it moves on, then logs [STALL] with the
// hottest frames. A frame-thread check logs [TICK-HEALTH] when the tick rate
// sags.
//
//=============================================================================//
#ifndef STALL_WATCHDOG_H
#define STALL_WATCHDOG_H

void StallWatchdog_FrameBegin(void);
void StallWatchdog_FrameEnd(void);

// Stalls reported since the last call.
int StallWatchdog_TakeCount(void);

#endif // STALL_WATCHDOG_H
