#pragma once
//=============================================================================//
//
// Purpose: reports slow client host frames with the main thread's hottest stacks.
//
//=============================================================================//

void S30FrameWatchdog_FrameBegin(void);
void S30FrameWatchdog_FrameEnd(void);
