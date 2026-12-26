//=============================================================================//
//
// Purpose: main-thread tick for the S30 client. The game window is subclassed
// (the overlay chains the same way) and the ticks run on its WM_TIMER and on
// wake messages posted from other threads.
//
//=============================================================================//
#include <windows.h>
#include "main_pump.h"
#include "s30_log.h"

namespace
{
	constexpr UINT_PTR kTimerId = 0x5A30;
	constexpr UINT kMsgInstall = WM_APP + 0x3F20;
	constexpr UINT kMsgWake = WM_APP + 0x3F21;
	constexpr UINT kTimerMs = 50;
	constexpr int kTickMax = 4;
	constexpr int kWaitTries = 6000;
	constexpr DWORD kWaitMs = 100;

	S30MainPumpFn_t s_pfnTicks[kTickMax];
	volatile LONG s_nTicks = 0;
	volatile LONG s_bStarted = 0;
	volatile LONG s_bRunning = 0;
	volatile HWND s_hWnd = nullptr;
	volatile LONG_PTR s_nPrevProc = 0;

	BOOL CALLBACK FindMainWindow(HWND hWnd, LPARAM lParam)
	{
		DWORD nPid = 0;
		GetWindowThreadProcessId(hWnd, &nPid);
		// The console counts as ours but lives in conhost, which refuses the subclass.
		if (nPid == GetCurrentProcessId() && IsWindowVisible(hWnd) && !GetWindow(hWnd, GW_OWNER) && hWnd != GetConsoleWindow())
		{
			*reinterpret_cast<HWND*>(lParam) = hWnd;
			return FALSE;
		}
		return TRUE;
	}

	void RunTicks(void)
	{
		if (InterlockedExchange(&s_bRunning, 1))
			return;
		for (LONG i = 0; i < s_nTicks; ++i)
			s_pfnTicks[i]();
		InterlockedExchange(&s_bRunning, 0);
	}

	LRESULT CALLBACK Pump_WndProc(HWND hWnd, UINT nMsg, WPARAM wParam, LPARAM lParam)
	{
		if (nMsg == kMsgInstall)
		{
			SetTimer(hWnd, kTimerId, kTimerMs, nullptr);
			return 0;
		}
		if (nMsg == kMsgWake || (nMsg == WM_TIMER && wParam == kTimerId))
		{
			RunTicks();
			return 0;
		}
		LONG_PTR nPrev = s_nPrevProc;
		for (int i = 0; !nPrev && i < 100; ++i)
		{
			Sleep(0);
			nPrev = s_nPrevProc;
		}
		if (!nPrev)
			return DefWindowProcW(hWnd, nMsg, wParam, lParam);
		return CallWindowProcW(reinterpret_cast<WNDPROC>(nPrev), hWnd, nMsg, wParam, lParam);
	}

	DWORD WINAPI Pump_WaitThread(LPVOID)
	{
		for (int i = 0; i < kWaitTries; ++i)
		{
			HWND hOwner = nullptr;
			EnumWindows(FindMainWindow, reinterpret_cast<LPARAM>(&hOwner));
			if (hOwner)
			{
				const LONG_PTR nPrev = SetWindowLongPtrW(hOwner, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(Pump_WndProc));
				if (!nPrev)
				{
					S30Log("[PUMP] window subclass refused -- mod manager and agent link stay idle\n");
					return 0;
				}
				s_nPrevProc = nPrev;
				s_hWnd = hOwner;
				PostMessageW(hOwner, kMsgInstall, 0, 0);
				S30Log("[PUMP] main-thread tick armed on the game window\n");
				return 0;
			}
			Sleep(kWaitMs);
		}
		S30Log("[PUMP] no game window in 10 minutes -- mod manager and agent link stay idle\n");
		return 0;
	}
}

bool S30MainPump_Register(S30MainPumpFn_t pfnTick)
{
	if (!pfnTick || s_nTicks >= kTickMax)
		return false;
	s_pfnTicks[s_nTicks] = pfnTick;
	InterlockedIncrement(&s_nTicks);
	return true;
}

void S30MainPump_Start(void)
{
	if (InterlockedExchange(&s_bStarted, 1))
		return;

	const HANDLE hThread = CreateThread(nullptr, 0, Pump_WaitThread, nullptr, 0, nullptr);
	if (!hThread)
	{
		S30Log("[PUMP] waiter thread failed -- mod manager and agent link stay idle\n");
		return;
	}
	CloseHandle(hThread);
}

void S30MainPump_Wake(void)
{
	const HWND hWnd = s_hWnd;
	if (hWnd)
		PostMessageW(hWnd, kMsgWake, 0, 0);
}

HWND S30MainPump_Window(void)
{
	return s_hWnd;
}
