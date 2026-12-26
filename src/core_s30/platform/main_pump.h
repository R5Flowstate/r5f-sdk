#ifndef CORE_S30_MAIN_PUMP_H
#define CORE_S30_MAIN_PUMP_H
//=============================================================================//
//
// Purpose: a main-thread tick for the S30 client. Ticks run from the game
// window's message loop (a WM_TIMER and wake messages), so queued work lands on
// the thread that runs the scripts.
//
//=============================================================================//

typedef void (*S30MainPumpFn_t)(void);

// Before S30MainPump_Start. At most four ticks.
bool S30MainPump_Register(S30MainPumpFn_t pfnTick);
// Starts the window waiter once; the ticks begin when the game window is found.
void S30MainPump_Start(void);
// Any thread: runs the ticks on the main thread soon.
void S30MainPump_Wake(void);
HWND S30MainPump_Window(void);

#endif // CORE_S30_MAIN_PUMP_H
