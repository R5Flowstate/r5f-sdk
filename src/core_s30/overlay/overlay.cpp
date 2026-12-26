//=============================================================================//
//
// Purpose: ImGui overlay for the S30 client (DX12).
//
// S30 is DX12-only. The overlay draws from the engine's own present command,
// right before it calls IDXGISwapChain::Present, so a third-party overlay that
// hooks DXGI after us (RivaTuner, Discord) cannot route the game around it.
// The game's direct queue is captured in ID3D12CommandQueue::ExecuteCommandLists
// (vtable slot 10, read from a throwaway device/queue). ImGui initialises on the
// first present, taking the HWND, buffer count and format from the swapchain.
//
// Threads: present runs on the render thread, the window procedure on the
// window thread. Both touch ImGui only under s_imguiLock.
//
//=============================================================================//
#include <windows.h>
#include <d3d12.h>
#include <dxgi1_4.h>
#include <cstdio>
#include <cstring>
#include <intrin.h>
#include "thirdparty/detours/include/detours.h"
#include "thirdparty/imgui/imgui.h"
#include "thirdparty/imgui/imgui_internal.h"
#include "thirdparty/imgui/backends/imgui_impl_dx12.h"
#include "thirdparty/imgui/backends/imgui_impl_win32.h"
#include "s30_log.h"
#include "s30_pattern.h"
#include "overlay.h"
#include "ui_config.h"
#include "bridge_animtrace.h"

#pragma comment(lib, "d3d12.lib")

extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam);

// Render-command handler that presents: the swap-chain wrapper is the first
// field of the command, and the wrapper holds the IDXGISwapChain at +0x30.
static const char* const s_pszPatternEnginePresent =
	"48 83 EC 28 48 8B 02 44 0F B6 52 0C 4C 8B 58 30 41 0F B6 C2 F6 D8 48 8B 05 ?? ?? ?? ?? 1B C9 81 E1 00 02 00 00";
static const ptrdiff_t kSwapChainWrapperSwapChain = 0x30;

typedef __int64(*EnginePresent_t)(void* pContext, void* pCommand);
typedef void(STDMETHODCALLTYPE* ExecuteCommandLists_t)(ID3D12CommandQueue* pQueue, UINT nLists, ID3D12CommandList* const* ppLists);

typedef UINT(WINAPI* GetRawInputBuffer_t)(PRAWINPUT pData, PUINT pcbSize, UINT cbSizeHeader);
typedef BOOL(WINAPI* SetCursorPos_t)(int x, int y);
typedef BOOL(WINAPI* ClipCursor_t)(const RECT* pRect);

static EnginePresent_t v_EnginePresent = nullptr;
static ExecuteCommandLists_t v_ExecuteCommandLists = nullptr;
static GetRawInputBuffer_t v_GetRawInputBuffer = nullptr;
static SetCursorPos_t v_SetCursorPos = nullptr;
static SetCursorPos_t v_SetPhysicalCursorPos = nullptr;
static decltype(&SetForegroundWindow) v_SetForegroundWindow = nullptr;
static ClipCursor_t v_ClipCursor = nullptr;
static decltype(&SetCapture) v_SetCapture = nullptr;

static const UINT s_nMaxBuffers = 8;
static const UINT s_nSrvDescriptors = 64;

// No back-buffer reference outlives a frame: DXGI fails ResizeBuffers while any
// is held, and the engine then rebuilds its swap chain from a null buffer.
struct OverlayFrame_t
{
	ID3D12CommandAllocator* pAllocator;
	D3D12_CPU_DESCRIPTOR_HANDLE hRtv;
	UINT64 nFenceValue;
};

static CRITICAL_SECTION s_imguiLock;
static volatile LONG s_bVisible = 0;
static bool s_bImGuiReady = false;
static bool s_bFailed = false;
constexpr int kMaxPresentCallbacks = 4;
static void (*s_apfnPresentCallbacks[kMaxPresentCallbacks])(void) = {};
static int s_nPresentCallbacks = 0;
constexpr int kMaxFrameCallbacks = 4;
static void (*s_apfnFrameCallbacks[kMaxFrameCallbacks])(void) = {};
static int s_nFrameCallbacks = 0;

static ID3D12CommandQueue* volatile s_pGameQueue = nullptr;
static IDXGISwapChain3* s_pSwapChain = nullptr;
static ID3D12Device* s_pDevice = nullptr;
static ID3D12DescriptorHeap* s_pRtvHeap = nullptr;
static ID3D12DescriptorHeap* s_pSrvHeap = nullptr;
static ID3D12GraphicsCommandList* s_pCommandList = nullptr;
static ID3D12Fence* s_pFence = nullptr;
static HANDLE s_hFenceEvent = NULL;
static UINT64 s_nFenceValue = 0;
static OverlayFrame_t s_frames[s_nMaxBuffers] = {};
static UINT s_nBuffers = 0;
static DXGI_FORMAT s_eRtvFormat = DXGI_FORMAT_UNKNOWN;
static UINT s_nSrvUsed = 0;
static HWND s_hWnd = NULL;
static WNDPROC v_WndProc = nullptr;
static volatile LONG64 s_nPresents = 0;
static volatile LONG64 s_nOverlayFrames = 0;

long long S30Overlay_PresentCount(void)
{
	return s_nPresents;
}

bool S30Overlay_IsVisible(void)
{
	return s_bVisible != 0;
}

void S30Overlay_SetVisible(bool bVisible)
{
	InterlockedExchange(&s_bVisible, bVisible ? 1 : 0);
	S30Panels_OnVisibilityChanged(bVisible);
	if (bVisible)
		ClipCursor(nullptr);
	if (s_bImGuiReady)
	{
		EnterCriticalSection(&s_imguiLock);
		ImGui::GetIO().MouseDrawCursor = bVisible;
		LeaveCriticalSection(&s_imguiLock);
	}
}

//-----------------------------------------------------------------------------
// Input
//-----------------------------------------------------------------------------
// While a text field is focused only the console hotkey toggles (the others,
// like Delete, are editing keys there); while a hotkey is being rebound none do.
static bool Overlay_HotkeysAllowed(S30UiBind_t eBind)
{
	if (!s_bImGuiReady || !S30Overlay_IsVisible())
		return true;
	EnterCriticalSection(&s_imguiLock);
	const bool bTextInput = ImGui::GetIO().WantTextInput;
	const bool bWidgetActive = ImGui::GetActiveID() != 0;
	LeaveCriticalSection(&s_imguiLock);
	if (bTextInput)
		return eBind == S30_BIND_CONSOLE;
	return !bWidgetActive;
}

static void Overlay_RunHotkey(S30UiBind_t eBind)
{
	switch (eBind)
	{
	case S30_BIND_CONSOLE: S30Panels_ToggleTab(S30_TAB_CONSOLE); break;
	case S30_BIND_BROWSER: S30Panels_ToggleTab(S30_TAB_BROWSER); break;
	case S30_BIND_LOCAL:   S30Panels_ToggleTab(S30_TAB_MANAGE_LOCAL); break;
	case S30_BIND_DEVMENU: S30Panels_ToggleDevMenu(); break;
	default: break;
	}
}

// The game polls mouse look with GetRawInputBuffer and pins the cursor with
// SetCursorPos/ClipCursor; while the overlay is open its import slots drain the
// raw input and leave the cursor free.
static bool Cursor_GameHasFocus(void);
static volatile LONG s_nRawMotion = 0; // raw mouse reports with motion while the game is in the background

static void Cursor_CountRawMotion(const RAWINPUT* pInput)
{
	if (pInput->header.dwType == RIM_TYPEMOUSE && (pInput->data.mouse.lLastX || pInput->data.mouse.lLastY))
		InterlockedIncrement(&s_nRawMotion);
}

static UINT WINAPI h_GetRawInputBuffer(PRAWINPUT pData, PUINT pcbSize, UINT cbSizeHeader)
{
	const UINT nRead = v_GetRawInputBuffer(pData, pcbSize, cbSizeHeader);
	if (!pData || nRead == static_cast<UINT>(-1))
		return nRead;
	if (nRead && !Cursor_GameHasFocus())
	{
		PRAWINPUT pInput = pData;
		for (UINT i = 0; i < nRead; ++i)
		{
			Cursor_CountRawMotion(pInput);
			// NEXTRAWINPUTBLOCK: records are 8-byte aligned in a 64-bit process.
			const uintptr_t nNext = reinterpret_cast<uintptr_t>(pInput) + pInput->header.dwSize;
			pInput = reinterpret_cast<PRAWINPUT>((nNext + 7) & ~static_cast<uintptr_t>(7));
		}
	}
	if (S30Overlay_IsVisible())
		return 0;
	return nRead;
}

// The engine decides to clip from a foreground value a low priority thread polls every
// 100 ms, so a clip can land after focus is gone, with nothing left to release it: the
// desktop cursor stays inside the game window. Clips only apply while the game has focus.
static SRWLOCK s_clipLock = SRWLOCK_INIT;
static RECT s_rcDeniedClip = {};
static bool s_bClipDenied = false;
static bool s_bClipHeld = false;
static volatile LONG s_nCursorLogs = 0;
static volatile LONG s_nCursorStateLogs = 0;
static volatile LONG s_nSwallowedPos = 0;
static volatile LONG s_nSwallowedCapture = 0;

static bool Cursor_GameHasFocus(void)
{
	return !s_hWnd || GetForegroundWindow() == s_hWnd;
}

// Code that tried to move the cursor while the game was in the background, by module.
struct CursorMover_t
{
	HMODULE hModule;
	char szName[40];
	LONG nCalls;
};
static SRWLOCK s_moverLock = SRWLOCK_INIT;
static CursorMover_t s_movers[8] = {};
static int s_nMovers = 0;

static HMODULE Cursor_ModuleOf(const void* p)
{
	HMODULE hModule = nullptr;
	GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
		static_cast<LPCWSTR>(p), &hModule);
	return hModule;
}

static void Cursor_NoteMover(const char* const pszApi, const void* const pReturn, const int x, const int y)
{
	const HMODULE hModule = Cursor_ModuleOf(pReturn);
	LONG nCalls = 0;
	const char* pszName = "?";
	AcquireSRWLockExclusive(&s_moverLock);
	CursorMover_t* pMover = nullptr;
	for (int i = 0; i < s_nMovers; ++i)
	{
		if (s_movers[i].hModule == hModule)
		{
			pMover = &s_movers[i];
			break;
		}
	}
	if (!pMover && s_nMovers < static_cast<int>(_countof(s_movers)))
	{
		pMover = &s_movers[s_nMovers++];
		pMover->hModule = hModule;
		char szPath[MAX_PATH] = "";
		if (!hModule || !GetModuleFileNameA(hModule, szPath, sizeof(szPath)))
			strcpy_s(szPath, "unknown");
		const char* const pszBase = strrchr(szPath, '\\');
		strncpy_s(pMover->szName, pszBase ? pszBase + 1 : szPath, _TRUNCATE);
	}
	if (pMover)
	{
		nCalls = ++pMover->nCalls;
		pszName = pMover->szName;
	}
	ReleaseSRWLockExclusive(&s_moverLock);
	if (nCalls >= 1 && nCalls <= 3)
		S30LogFile("[CURSOR] %s(%d, %d) from %s+0x%llX without focus, held back\n", pszApi, x, y, pszName,
			static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(pReturn) - reinterpret_cast<uintptr_t>(hModule)));
}

static void Cursor_FormatMovers(char* const pszOut, const size_t nSize)
{
	pszOut[0] = '\0';
	size_t nUsed = 0;
	AcquireSRWLockShared(&s_moverLock);
	for (int i = 0; i < s_nMovers && nUsed < nSize; ++i)
	{
		const int n = snprintf(pszOut + nUsed, nSize - nUsed, " %s x%ld", s_movers[i].szName, s_movers[i].nCalls);
		if (n < 0)
			break;
		nUsed += static_cast<size_t>(n);
	}
	ReleaseSRWLockShared(&s_moverLock);
	if (!nUsed)
		strncpy_s(pszOut, nSize, " none", _TRUNCATE);
}

static void Cursor_LogEvent(const char* const pszWhat)
{
	if (InterlockedIncrement(&s_nCursorLogs) <= 256)
		S30LogFile("[CURSOR] %s\n", pszWhat);
}

static void Cursor_ReleaseHeldClip(const char* const pszWhat)
{
	AcquireSRWLockExclusive(&s_clipLock);
	const bool bRelease = s_bClipHeld && v_ClipCursor;
	if (bRelease)
	{
		s_bClipHeld = false;
		v_ClipCursor(nullptr);
	}
	ReleaseSRWLockExclusive(&s_clipLock);
	if (bRelease)
		Cursor_LogEvent(pszWhat);
}

// Whoever set it: a clip inside the game window has no owner left once focus is gone.
static void Cursor_ReleaseWindowClip(void)
{
	RECT clip = {};
	RECT wnd = {};
	if (!GetClipCursor(&clip) || !GetWindowRect(s_hWnd, &wnd))
		return;
	const int nDeskX = GetSystemMetrics(SM_XVIRTUALSCREEN);
	const int nDeskY = GetSystemMetrics(SM_YVIRTUALSCREEN);
	const RECT desk = { nDeskX, nDeskY, nDeskX + GetSystemMetrics(SM_CXVIRTUALSCREEN), nDeskY + GetSystemMetrics(SM_CYVIRTUALSCREEN) };
	if (EqualRect(&clip, &desk) || clip.left < wnd.left || clip.top < wnd.top || clip.right > wnd.right || clip.bottom > wnd.bottom)
		return;
	AcquireSRWLockExclusive(&s_clipLock);
	s_bClipHeld = false;
	v_ClipCursor(nullptr);
	ReleaseSRWLockExclusive(&s_clipLock);
	if (InterlockedIncrement(&s_nCursorStateLogs) <= 200)
		S30LogFile("[CURSOR] focus lost, released clip %ld,%ld,%ld,%ld\n", clip.left, clip.top, clip.right, clip.bottom);
}

static void Cursor_LogRawInputDevices(void)
{
	RAWINPUTDEVICE devices[8];
	UINT nDevices = 8;
	const UINT nGot = GetRegisteredRawInputDevices(devices, &nDevices, sizeof(RAWINPUTDEVICE));
	for (UINT i = 0; i < nGot && i < 8; ++i)
		S30LogFile("[CURSOR] raw input device: usage %u/%u flags 0x%lx target %p\n",
			devices[i].usUsagePage, devices[i].usUsage, devices[i].dwFlags, reinterpret_cast<void*>(devices[i].hwndTarget));
}

static void Cursor_LogState(const char* const pszWhen, const LONG nMoves)
{
	if (InterlockedIncrement(&s_nCursorStateLogs) > 200)
		return;
	POINT pos = {};
	RECT clip = {};
	GetCursorPos(&pos);
	GetClipCursor(&clip);
	GUITHREADINFO gui = {};
	gui.cbSize = sizeof(gui);
	GetGUIThreadInfo(GetWindowThreadProcessId(s_hWnd, nullptr), &gui);
	char szClass[64] = "";
	const HWND hForeground = GetForegroundWindow();
	if (hForeground)
		GetClassNameA(hForeground, szClass, sizeof(szClass));
	LASTINPUTINFO input = {};
	input.cbSize = sizeof(input);
	GetLastInputInfo(&input);
	CURSORINFO cursor = {};
	cursor.cbSize = sizeof(cursor);
	GetCursorInfo(&cursor);
	char szMovers[200];
	Cursor_FormatMovers(szMovers, sizeof(szMovers));
	S30LogFile("[CURSOR] %s: pos %ld,%ld clip %ld,%ld,%ld,%ld capture %p fg '%s' moves %ld raw motion %ld input %lu ms ago, "
		"cursor %s, swallowed pos %ld capture %ld, movers%s\n",
		pszWhen, pos.x, pos.y, clip.left, clip.top, clip.right, clip.bottom, reinterpret_cast<void*>(gui.hwndCapture), szClass,
		nMoves, s_nRawMotion, GetTickCount() - input.dwTime, (cursor.flags & CURSOR_SHOWING) && cursor.hCursor ? "shown" : "hidden",
		s_nSwallowedPos, s_nSwallowedCapture, szMovers);
}

// Runs apart from the window thread, which does not pump during a level load.
static DWORD WINAPI Cursor_FocusWatchThread(LPVOID)
{
	bool bHadFocus = true;
	bool bLoggedDevices = false;
	int nUnfocusedTicks = 0;
	int nPinnedTicks = 0;
	LONG nMoves = 0;
	LONG nLastRawMotion = 0;
	POINT lastPos = {};
	for (;;)
	{
		Sleep(100);
		if (!s_hWnd || !v_ClipCursor)
			continue;
		if (GetForegroundWindow() != s_hWnd)
		{
			if (bHadFocus)
			{
				bHadFocus = false;
				nUnfocusedTicks = 0;
				nMoves = 0;
				GetCursorPos(&lastPos);
				Cursor_LogState("focus lost", 0);
				if (!bLoggedDevices)
				{
					bLoggedDevices = true;
					Cursor_LogRawInputDevices();
				}
			}
			Cursor_ReleaseWindowClip();

			POINT pos = {};
			GetCursorPos(&pos);
			const LONG nRawMotion = s_nRawMotion;
			const bool bMoved = pos.x != lastPos.x || pos.y != lastPos.y;
			if (bMoved)
				++nMoves;
			// The mouse reports motion but the cursor stays put: something holds it.
			nPinnedTicks = !bMoved && nRawMotion != nLastRawMotion ? nPinnedTicks + 1 : 0;
			if (nPinnedTicks == 5)
				Cursor_LogState("PINNED", nMoves);
			nLastRawMotion = nRawMotion;
			lastPos = pos;
			++nUnfocusedTicks;
			if (nUnfocusedTicks == 10 || nUnfocusedTicks == 30)
				Cursor_LogState("unfocused", nMoves);
			continue;
		}
		if (!bHadFocus)
		{
			bHadFocus = true;
			Cursor_LogState("focus back", nMoves);
		}
		AcquireSRWLockExclusive(&s_clipLock);
		const bool bApply = s_bClipDenied && !S30Overlay_IsVisible();
		if (bApply)
		{
			s_bClipDenied = false;
			s_bClipHeld = v_ClipCursor(&s_rcDeniedClip) != FALSE;
		}
		ReleaseSRWLockExclusive(&s_clipLock);
		if (bApply)
			Cursor_LogEvent("focus back, applied the clip requested while unfocused");
	}
}

// Hooked at the user32 exports, so callers outside the game's import table are held too.
static BOOL WINAPI h_SetCursorPos(int x, int y)
{
	if (S30Overlay_IsVisible())
		return TRUE;
	if (!Cursor_GameHasFocus())
	{
		InterlockedIncrement(&s_nSwallowedPos);
		Cursor_NoteMover("SetCursorPos", _ReturnAddress(), x, y);
		return TRUE;
	}
	return v_SetCursorPos(x, y);
}

static BOOL WINAPI h_SetPhysicalCursorPos(int x, int y)
{
	if (S30Overlay_IsVisible())
		return TRUE;
	if (!Cursor_GameHasFocus())
	{
		InterlockedIncrement(&s_nSwallowedPos);
		Cursor_NoteMover("SetPhysicalCursorPos", _ReturnAddress(), x, y);
		return TRUE;
	}
	return v_SetPhysicalCursorPos(x, y);
}

// A background game must not pull itself back in front of the window the player switched to.
static BOOL WINAPI h_SetForegroundWindow(HWND hWnd)
{
	if (hWnd && hWnd == s_hWnd && !Cursor_GameHasFocus())
	{
		Cursor_NoteMover("SetForegroundWindow", _ReturnAddress(), 0, 0);
		return FALSE;
	}
	return v_SetForegroundWindow(hWnd);
}

static HWND WINAPI h_SetCapture(HWND hWnd)
{
	if (!Cursor_GameHasFocus())
	{
		InterlockedIncrement(&s_nSwallowedCapture);
		return nullptr;
	}
	return v_SetCapture(hWnd);
}

static BOOL WINAPI h_ClipCursor(const RECT* pRect)
{
	const bool bOverlay = S30Overlay_IsVisible();
	AcquireSRWLockExclusive(&s_clipLock);
	if (!bOverlay && pRect && !Cursor_GameHasFocus())
	{
		s_rcDeniedClip = *pRect;
		s_bClipDenied = true;
		ReleaseSRWLockExclusive(&s_clipLock);
		Cursor_LogEvent("clip requested without focus, held back");
		return TRUE;
	}
	const RECT* const pApply = bOverlay ? nullptr : pRect;
	s_bClipDenied = false;
	const BOOL bOk = v_ClipCursor(pApply);
	s_bClipHeld = pApply && bOk;
	ReleaseSRWLockExclusive(&s_clipLock);
	return bOk;
}

static volatile LONG s_nKeyMessages = 0;
static volatile LONG s_nCharMessages = 0;

// Mouse look hides the cursor with SetCursor(NULL) and the window class has no cursor, so a
// background game window keeps the cursor invisible wherever it sits over it. While inactive the
// window shows the arrow; the engine skips a SetCursor equal to its last one, so reactivation
// restores the cursor it asked for last, including one asked for while inactive.
static volatile bool s_bBackgroundArrow = false;
static HCURSOR volatile s_hEngineCursor = nullptr;
static volatile bool s_bEngineCursorKnown = false;
static HCURSOR s_hDeactivateCursor = nullptr;
static decltype(&SetCursor) v_SetCursor = nullptr;

static HCURSOR WINAPI h_SetCursor(HCURSOR hCursor)
{
	s_hEngineCursor = hCursor;
	s_bEngineCursorKnown = true;
	if (s_bBackgroundArrow)
		return GetCursor();
	return v_SetCursor(hCursor);
}

static void Cursor_OnActivate(const HWND hWnd, const bool bActive)
{
	if (!bActive)
	{
		s_hDeactivateCursor = GetCursor();
		s_bBackgroundArrow = true;
		POINT pos = {};
		if (GetCursorPos(&pos) && WindowFromPoint(pos) == hWnd)
			SetCursor(LoadCursorA(nullptr, IDC_ARROW));
		return;
	}
	if (s_bBackgroundArrow)
	{
		s_bBackgroundArrow = false;
		SetCursor(s_bEngineCursorKnown ? s_hEngineCursor : s_hDeactivateCursor);
	}
}

static LRESULT CALLBACK Overlay_WndProc(HWND hWnd, UINT nMsg, WPARAM wParam, LPARAM lParam)
{
	if (nMsg == WM_KEYDOWN || nMsg == WM_KEYUP)
		InterlockedIncrement(&s_nKeyMessages);
	else if (nMsg == WM_CHAR)
		InterlockedIncrement(&s_nCharMessages);
	else if (nMsg == WM_INPUT && !Cursor_GameHasFocus())
	{
		RAWINPUT input = {};
		UINT nSize = sizeof(input);
		if (GetRawInputData(reinterpret_cast<HRAWINPUT>(lParam), RID_INPUT, &input, &nSize, sizeof(RAWINPUTHEADER)) != static_cast<UINT>(-1))
			Cursor_CountRawMotion(&input);
	}
	else if (nMsg == WM_ACTIVATE && LOWORD(wParam) == WA_INACTIVE)
	{
		Cursor_ReleaseHeldClip("window deactivated, released the window clip");
		if (GetCapture() == hWnd)
			ReleaseCapture();
		Cursor_OnActivate(hWnd, false);
	}
	else if (nMsg == WM_ACTIVATE)
	{
		Cursor_LogEvent(LOWORD(wParam) == WA_CLICKACTIVE ? "window activated by a click" : "window activated (keyboard or program)");
		Cursor_OnActivate(hWnd, true);
	}
	else if (nMsg == WM_SETCURSOR && s_bBackgroundArrow && LOWORD(lParam) == HTCLIENT)
	{
		SetCursor(LoadCursorA(nullptr, IDC_ARROW));
		return TRUE;
	}

	// A hotkey that toggled is swallowed down and up, so the game never sees it
	// (its own toggleconsole would toggle straight back).
	static WPARAM s_nSwallowKeyUp = 0;
	const bool bKeyDown = nMsg == WM_KEYDOWN || nMsg == WM_SYSKEYDOWN; // F10 arrives as a system key
	const bool bKeyUp = nMsg == WM_KEYUP || nMsg == WM_SYSKEYUP;
	if (bKeyDown && !(lParam & (1 << 30)))
	{
		const S30UiBind_t eBind = S30Ui_BindForKey(wParam, lParam);
		if (eBind != S30_BIND_COUNT && Overlay_HotkeysAllowed(eBind))
		{
			Overlay_RunHotkey(eBind);
			s_nSwallowKeyUp = wParam;
			S30LogFile("[OVERLAY] hotkey %d -> %s (window thread %lu, key msgs %ld, char msgs %ld)\n", static_cast<int>(eBind),
				S30Overlay_IsVisible() ? "open" : "closed", GetCurrentThreadId(), s_nKeyMessages, s_nCharMessages);
			return 0;
		}
	}
	if (bKeyUp && s_nSwallowKeyUp && wParam == s_nSwallowKeyUp)
	{
		s_nSwallowKeyUp = 0;
		return 0;
	}
	if (nMsg == WM_CHAR && ((lParam >> 16) & 0xFF) == 0x29)
		return 0; // the console key never types into the game or the input box

	if (s_bImGuiReady && S30Overlay_IsVisible())
	{
		EnterCriticalSection(&s_imguiLock);
		ImGui_ImplWin32_WndProcHandler(hWnd, nMsg, wParam, lParam);
		LeaveCriticalSection(&s_imguiLock);

		switch (nMsg)
		{
		case WM_INPUT:
			// Raw input must still be released by DefWindowProc.
			return DefWindowProcW(hWnd, nMsg, wParam, lParam);
		case WM_KEYDOWN: case WM_KEYUP: case WM_SYSKEYDOWN: case WM_SYSKEYUP: case WM_CHAR:
		case WM_MOUSEMOVE: case WM_LBUTTONDOWN: case WM_LBUTTONUP: case WM_LBUTTONDBLCLK:
		case WM_RBUTTONDOWN: case WM_RBUTTONUP: case WM_RBUTTONDBLCLK: case WM_MBUTTONDOWN: case WM_MBUTTONUP:
		case WM_MOUSEWHEEL: case WM_MOUSEHWHEEL: case WM_XBUTTONDOWN: case WM_XBUTTONUP:
			return 0; // swallowed while the overlay owns input
		default:
			break;
		}
	}
	return CallWindowProcW(v_WndProc, hWnd, nMsg, wParam, lParam);
}

//-----------------------------------------------------------------------------
// Device objects
//-----------------------------------------------------------------------------
static void Overlay_SrvAlloc(ImGui_ImplDX12_InitInfo*, D3D12_CPU_DESCRIPTOR_HANDLE* pCpu, D3D12_GPU_DESCRIPTOR_HANDLE* pGpu)
{
	const UINT nIncrement = s_pDevice->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
	const UINT nIndex = s_nSrvUsed < s_nSrvDescriptors ? s_nSrvUsed++ : s_nSrvDescriptors - 1;
	pCpu->ptr = s_pSrvHeap->GetCPUDescriptorHandleForHeapStart().ptr + static_cast<SIZE_T>(nIndex) * nIncrement;
	pGpu->ptr = s_pSrvHeap->GetGPUDescriptorHandleForHeapStart().ptr + static_cast<UINT64>(nIndex) * nIncrement;
}

static void Overlay_SrvFree(ImGui_ImplDX12_InitInfo*, D3D12_CPU_DESCRIPTOR_HANDLE, D3D12_GPU_DESCRIPTOR_HANDLE)
{
}

static void Overlay_WaitForGpu(void)
{
	if (!s_pFence || !s_pGameQueue)
		return;
	++s_nFenceValue;
	if (SUCCEEDED(s_pGameQueue->Signal(s_pFence, s_nFenceValue)) && s_pFence->GetCompletedValue() < s_nFenceValue)
	{
		s_pFence->SetEventOnCompletion(s_nFenceValue, s_hFenceEvent);
		WaitForSingleObject(s_hFenceEvent, 2000);
	}
}

// The caller releases the returned buffer once its work is submitted.
static ID3D12Resource* Overlay_AcquireBackBuffer(const UINT nIndex)
{
	ID3D12Resource* pBackBuffer = nullptr;
	if (nIndex >= s_nMaxBuffers || FAILED(s_pSwapChain->GetBuffer(nIndex, IID_PPV_ARGS(&pBackBuffer))))
		return nullptr;
	D3D12_RENDER_TARGET_VIEW_DESC rtvDesc = {};
	rtvDesc.Format = s_eRtvFormat;
	rtvDesc.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
	s_pDevice->CreateRenderTargetView(pBackBuffer, &rtvDesc, s_frames[nIndex].hRtv);
	return pBackBuffer;
}

static DXGI_FORMAT Overlay_ViewFormat(DXGI_FORMAT eFormat)
{
	switch (eFormat)
	{
	case DXGI_FORMAT_R8G8B8A8_TYPELESS: return DXGI_FORMAT_R8G8B8A8_UNORM;
	case DXGI_FORMAT_B8G8R8A8_TYPELESS: return DXGI_FORMAT_B8G8R8A8_UNORM;
	case DXGI_FORMAT_R10G10B10A2_TYPELESS: return DXGI_FORMAT_R10G10B10A2_UNORM;
	case DXGI_FORMAT_R16G16B16A16_TYPELESS: return DXGI_FORMAT_R16G16B16A16_FLOAT;
	default: return eFormat;
	}
}

static bool Overlay_InitImGui(IDXGISwapChain* pSwapChain)
{
	if (FAILED(pSwapChain->QueryInterface(IID_PPV_ARGS(&s_pSwapChain))))
		return false;
	if (FAILED(s_pSwapChain->GetDevice(IID_PPV_ARGS(&s_pDevice))))
		return false;

	DXGI_SWAP_CHAIN_DESC desc = {};
	s_pSwapChain->GetDesc(&desc);
	s_hWnd = desc.OutputWindow;
	s_nBuffers = desc.BufferCount < s_nMaxBuffers ? desc.BufferCount : s_nMaxBuffers;
	s_eRtvFormat = Overlay_ViewFormat(desc.BufferDesc.Format);

	D3D12_DESCRIPTOR_HEAP_DESC rtvHeapDesc = {};
	rtvHeapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
	rtvHeapDesc.NumDescriptors = s_nMaxBuffers;
	D3D12_DESCRIPTOR_HEAP_DESC srvHeapDesc = {};
	srvHeapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
	srvHeapDesc.NumDescriptors = s_nSrvDescriptors;
	srvHeapDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
	if (FAILED(s_pDevice->CreateDescriptorHeap(&rtvHeapDesc, IID_PPV_ARGS(&s_pRtvHeap)))
		|| FAILED(s_pDevice->CreateDescriptorHeap(&srvHeapDesc, IID_PPV_ARGS(&s_pSrvHeap))))
		return false;
	// Every slot is set up so a later resize may raise the buffer count.
	const UINT nRtvIncrement = s_pDevice->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
	D3D12_CPU_DESCRIPTOR_HANDLE hRtv = s_pRtvHeap->GetCPUDescriptorHandleForHeapStart();
	for (UINT i = 0; i < s_nMaxBuffers; ++i)
	{
		if (FAILED(s_pDevice->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&s_frames[i].pAllocator))))
			return false;
		s_frames[i].hRtv = hRtv;
		hRtv.ptr += nRtvIncrement;
	}
	if (FAILED(s_pDevice->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, s_frames[0].pAllocator, nullptr, IID_PPV_ARGS(&s_pCommandList))))
		return false;
	s_pCommandList->Close();
	if (FAILED(s_pDevice->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&s_pFence))))
		return false;
	s_hFenceEvent = CreateEventW(NULL, FALSE, FALSE, NULL);

	IMGUI_CHECKVERSION();
	ImGui::CreateContext();
	ImGuiIO& io = ImGui::GetIO();
	io.IniFilename = "platform/imgui_s30.ini";
	io.ConfigFlags |= ImGuiConfigFlags_IsSRGB;
	ImGui::GetCurrentContext()->ConfigNavWindowingKeyNext = 0;
	ImGui::GetCurrentContext()->ConfigNavWindowingKeyPrev = 0;
	S30Ui_SetupStyle();

	// Scale with the window: the 13 px fonts are unreadable at 1440p+.
	const float flScale = desc.BufferDesc.Height > 1080 ? desc.BufferDesc.Height / 1080.0f : 1.0f;
	S30Ui_LoadFonts(flScale);
	ImGui::GetStyle().ScaleAllSizes(flScale);

	ImGui_ImplWin32_Init(s_hWnd);
	ImGui_ImplDX12_InitInfo initInfo;
	initInfo.Device = s_pDevice;
	initInfo.CommandQueue = s_pGameQueue;
	initInfo.NumFramesInFlight = static_cast<int>(s_nBuffers);
	initInfo.RTVFormat = s_eRtvFormat;
	initInfo.SrvDescriptorHeap = s_pSrvHeap;
	initInfo.SrvDescriptorAllocFn = Overlay_SrvAlloc;
	initInfo.SrvDescriptorFreeFn = Overlay_SrvFree;
	if (!ImGui_ImplDX12_Init(&initInfo))
		return false;

	S30Panels_Init();
	io.MouseDrawCursor = S30Overlay_IsVisible();
	v_WndProc = reinterpret_cast<WNDPROC>(SetWindowLongPtrW(s_hWnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(Overlay_WndProc)));

	char szTitle[128] = {};
	GetWindowTextA(s_hWnd, szTitle, sizeof(szTitle));
	S30Log("[OVERLAY] ImGui %s ready: window \"%s\" %ux%u, %u buffers, format %d, queue %p\n", IMGUI_VERSION, szTitle,
		desc.BufferDesc.Width, desc.BufferDesc.Height, s_nBuffers, static_cast<int>(s_eRtvFormat), static_cast<void*>(s_pGameQueue));
	S30Log("[OVERLAY] press ` or F10 to open the SDK overlay\n");
	return true;
}

//-----------------------------------------------------------------------------
// Frame
//-----------------------------------------------------------------------------
static void Overlay_RenderFrame(void)
{
	const UINT nIndex = s_pSwapChain->GetCurrentBackBufferIndex();
	ID3D12Resource* const pBackBuffer = Overlay_AcquireBackBuffer(nIndex);
	if (!pBackBuffer)
		return;
	OverlayFrame_t& frame = s_frames[nIndex];

	if (s_pFence->GetCompletedValue() < frame.nFenceValue)
	{
		s_pFence->SetEventOnCompletion(frame.nFenceValue, s_hFenceEvent);
		WaitForSingleObject(s_hFenceEvent, 1000);
	}

	ImGui_ImplDX12_NewFrame();
	ImGui_ImplWin32_NewFrame();
	ImGui::NewFrame();
	S30Panels_Draw();
	for (int i = 0; i < s_nFrameCallbacks; ++i)
		s_apfnFrameCallbacks[i]();
	ImGui::Render();

	frame.pAllocator->Reset();
	s_pCommandList->Reset(frame.pAllocator, nullptr);

	D3D12_RESOURCE_BARRIER barrier = {};
	barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
	barrier.Transition.pResource = pBackBuffer;
	barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
	barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_PRESENT;
	barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_RENDER_TARGET;
	s_pCommandList->ResourceBarrier(1, &barrier);
	s_pCommandList->OMSetRenderTargets(1, &frame.hRtv, FALSE, nullptr);
	ID3D12DescriptorHeap* ppHeaps[] = { s_pSrvHeap };
	s_pCommandList->SetDescriptorHeaps(1, ppHeaps);
	ImGui_ImplDX12_RenderDrawData(ImGui::GetDrawData(), s_pCommandList);
	barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
	barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_PRESENT;
	s_pCommandList->ResourceBarrier(1, &barrier);
	s_pCommandList->Close();

	ID3D12CommandList* ppLists[] = { s_pCommandList };
	v_ExecuteCommandLists(s_pGameQueue, 1, ppLists);
	frame.nFenceValue = ++s_nFenceValue;
	s_pGameQueue->Signal(s_pFence, frame.nFenceValue);
	pBackBuffer->Release();

	const LONG64 nRendered = InterlockedIncrement64(&s_nOverlayFrames);
	if (nRendered == 1 || nRendered % 600 == 0)
	{
		const HRESULT hrRemoved = s_pDevice->GetDeviceRemovedReason();
		S30Log("[OVERLAY] %lld overlay frames rendered, device %s (0x%08lX)\n", nRendered, hrRemoved == S_OK ? "ok" : "REMOVED", hrRemoved);
	}
}

//-----------------------------------------------------------------------------
// Screenshot: copy the current back buffer (overlay included) to a readback
// buffer on the game queue, wait for it, and write a 24-bit BMP. Development
// aid for checking what the overlay draws; 8-bit RGBA/BGRA formats only.
//-----------------------------------------------------------------------------
static volatile LONG s_bScreenshotRequested = 0;
static char s_szScreenshotPath[MAX_PATH] = {};

void S30Overlay_RequestScreenshot(const char* pszPath)
{
	strncpy_s(s_szScreenshotPath, pszPath, _TRUNCATE);
	InterlockedExchange(&s_bScreenshotRequested, 1);
}

static void Overlay_TakeScreenshot(void)
{
	const UINT nIndex = s_pSwapChain->GetCurrentBackBufferIndex();
	const bool bBgra = s_eRtvFormat == DXGI_FORMAT_B8G8R8A8_UNORM || s_eRtvFormat == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB;
	const bool bRgba = s_eRtvFormat == DXGI_FORMAT_R8G8B8A8_UNORM || s_eRtvFormat == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
	if (!bBgra && !bRgba)
	{
		S30Log("[OVERLAY] screenshot: unsupported back buffer format %d\n", static_cast<int>(s_eRtvFormat));
		return;
	}
	ID3D12Resource* const pBack = Overlay_AcquireBackBuffer(nIndex);
	if (!pBack)
		return;

	const D3D12_RESOURCE_DESC desc = pBack->GetDesc();
	D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint = {};
	UINT64 nTotalBytes = 0;
	s_pDevice->GetCopyableFootprints(&desc, 0, 1, 0, &footprint, nullptr, nullptr, &nTotalBytes);

	D3D12_HEAP_PROPERTIES heap = {};
	heap.Type = D3D12_HEAP_TYPE_READBACK;
	D3D12_RESOURCE_DESC bufDesc = {};
	bufDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
	bufDesc.Width = nTotalBytes;
	bufDesc.Height = 1;
	bufDesc.DepthOrArraySize = 1;
	bufDesc.MipLevels = 1;
	bufDesc.SampleDesc.Count = 1;
	bufDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
	ID3D12Resource* pReadback = nullptr;
	if (FAILED(s_pDevice->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &bufDesc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
		IID_PPV_ARGS(&pReadback))))
	{
		pBack->Release();
		return;
	}

	OverlayFrame_t& frame = s_frames[nIndex];
	Overlay_WaitForGpu();
	frame.pAllocator->Reset();
	s_pCommandList->Reset(frame.pAllocator, nullptr);
	D3D12_RESOURCE_BARRIER barrier = {};
	barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
	barrier.Transition.pResource = pBack;
	barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
	barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_PRESENT;
	barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
	s_pCommandList->ResourceBarrier(1, &barrier);
	D3D12_TEXTURE_COPY_LOCATION dst = {};
	dst.pResource = pReadback;
	dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
	dst.PlacedFootprint = footprint;
	D3D12_TEXTURE_COPY_LOCATION src = {};
	src.pResource = pBack;
	src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
	s_pCommandList->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
	barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
	barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_PRESENT;
	s_pCommandList->ResourceBarrier(1, &barrier);
	s_pCommandList->Close();
	ID3D12CommandList* ppLists[] = { s_pCommandList };
	v_ExecuteCommandLists(s_pGameQueue, 1, ppLists);
	Overlay_WaitForGpu();
	frame.nFenceValue = s_nFenceValue;
	pBack->Release();

	const UINT nWidth = static_cast<UINT>(desc.Width);
	const UINT nHeight = desc.Height;
	const UINT nRowOut = (nWidth * 3 + 3) & ~3u;
	uint8_t* pMapped = nullptr;
	FILE* pFile = nullptr;
	if (SUCCEEDED(pReadback->Map(0, nullptr, reinterpret_cast<void**>(&pMapped))) && !fopen_s(&pFile, s_szScreenshotPath, "wb"))
	{
		BITMAPFILEHEADER bfh = {};
		BITMAPINFOHEADER bih = {};
		bfh.bfType = 0x4D42;
		bfh.bfOffBits = sizeof(bfh) + sizeof(bih);
		bfh.bfSize = bfh.bfOffBits + nRowOut * nHeight;
		bih.biSize = sizeof(bih);
		bih.biWidth = static_cast<LONG>(nWidth);
		bih.biHeight = static_cast<LONG>(nHeight); // bottom-up
		bih.biPlanes = 1;
		bih.biBitCount = 24;
		fwrite(&bfh, sizeof(bfh), 1, pFile);
		fwrite(&bih, sizeof(bih), 1, pFile);
		static uint8_t s_row[16384 * 3 + 4];
		for (int y = static_cast<int>(nHeight) - 1; y >= 0; --y)
		{
			const uint8_t* pSrc = pMapped + footprint.Offset + static_cast<size_t>(y) * footprint.Footprint.RowPitch;
			for (UINT x = 0; x < nWidth && x < 16384; ++x)
			{
				const uint8_t* px = pSrc + x * 4;
				s_row[x * 3 + 0] = bBgra ? px[0] : px[2];
				s_row[x * 3 + 1] = px[1];
				s_row[x * 3 + 2] = bBgra ? px[2] : px[0];
			}
			fwrite(s_row, 1, nRowOut, pFile);
		}
		fclose(pFile);
		S30Log("[OVERLAY] screenshot %ux%u written: %s\n", nWidth, nHeight, s_szScreenshotPath);
	}
	if (pMapped)
		pReadback->Unmap(0, nullptr);
	pReadback->Release();
}

ID3D12Device* S30Overlay_Device(void)
{
	return s_pDevice;
}

ID3D12CommandQueue* S30Overlay_GameQueue(void)
{
	return s_pGameQueue;
}

void S30Overlay_AddPresentCallback(void (*const pfnCallback)(void))
{
	if (pfnCallback && s_nPresentCallbacks < kMaxPresentCallbacks)
		s_apfnPresentCallbacks[s_nPresentCallbacks++] = pfnCallback;
}

void S30Overlay_AddFrameCallback(void (*const pfnCallback)(void))
{
	if (pfnCallback && s_nFrameCallbacks < kMaxFrameCallbacks)
		s_apfnFrameCallbacks[s_nFrameCallbacks++] = pfnCallback;
}

static void Overlay_OnPresent(IDXGISwapChain* pSwapChain)
{
	InterlockedIncrement64(&s_nPresents);
	if (s_bFailed || !s_pGameQueue)
		return;
	for (int i = 0; i < s_nPresentCallbacks; ++i)
		s_apfnPresentCallbacks[i]();

	EnterCriticalSection(&s_imguiLock);
	if (!s_bImGuiReady)
	{
		s_bImGuiReady = Overlay_InitImGui(pSwapChain);
		if (!s_bImGuiReady)
		{
			s_bFailed = true;
			S30Log("[OVERLAY] ImGui init FAILED -- overlay disabled\n");
		}
	}
	// Draw only while open: a closed overlay costs nothing per frame.
	if (s_bImGuiReady && S30Overlay_IsVisible())
		Overlay_RenderFrame();
	if (s_bImGuiReady && InterlockedExchange(&s_bScreenshotRequested, 0))
		Overlay_TakeScreenshot();
	LeaveCriticalSection(&s_imguiLock);
}

//-----------------------------------------------------------------------------
// Hooks
//-----------------------------------------------------------------------------
static __int64 h_EnginePresent(void* pContext, void* pCommand)
{
	const uint8_t* const pWrapper = *static_cast<uint8_t* const*>(pCommand);
	IDXGISwapChain* const pSwapChain = pWrapper ? *reinterpret_cast<IDXGISwapChain* const*>(pWrapper + kSwapChainWrapperSwapChain) : nullptr;
	if (pSwapChain)
	{
		Overlay_OnPresent(pSwapChain);
		S30AnimTrace_OnFrame();
	}
	return v_EnginePresent(pContext, pCommand);
}

static void STDMETHODCALLTYPE h_ExecuteCommandLists(ID3D12CommandQueue* pQueue, UINT nLists, ID3D12CommandList* const* ppLists)
{
	if (!s_pGameQueue)
	{
		const D3D12_COMMAND_QUEUE_DESC desc = pQueue->GetDesc();
		if (desc.Type == D3D12_COMMAND_LIST_TYPE_DIRECT
			&& !InterlockedCompareExchangePointer(reinterpret_cast<PVOID volatile*>(&s_pGameQueue), pQueue, nullptr))
		{
			pQueue->AddRef();
			S30Log("[OVERLAY] captured direct command queue %p\n", static_cast<void*>(pQueue));
		}
	}
	v_ExecuteCommandLists(pQueue, nLists, ppLists);
}

typedef HRESULT (WINAPI* D3D12CreateDevice_t)(IUnknown* pAdapter, D3D_FEATURE_LEVEL nMinimumLevel, REFIID riid, void** ppDevice);
static D3D12CreateDevice_t v_D3D12CreateDevice = nullptr;
static volatile LONG s_bQueueHookTried = 0;

// The queue vtable comes from a direct queue on the engine's own device.
static HRESULT WINAPI h_D3D12CreateDevice(IUnknown* pAdapter, D3D_FEATURE_LEVEL nMinimumLevel, REFIID riid, void** ppDevice)
{
	const HRESULT hr = v_D3D12CreateDevice(pAdapter, nMinimumLevel, riid, ppDevice);
	if (FAILED(hr) || !ppDevice || !*ppDevice || InterlockedCompareExchange(&s_bQueueHookTried, 1, 0) != 0)
		return hr;

	ID3D12Device* pDevice = nullptr;
	ID3D12CommandQueue* pQueue = nullptr;
	if (SUCCEEDED(static_cast<IUnknown*>(*ppDevice)->QueryInterface(IID_PPV_ARGS(&pDevice))))
	{
		D3D12_COMMAND_QUEUE_DESC queueDesc = {};
		queueDesc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
		if (SUCCEEDED(pDevice->CreateCommandQueue(&queueDesc, IID_PPV_ARGS(&pQueue))))
			v_ExecuteCommandLists = reinterpret_cast<ExecuteCommandLists_t>((*reinterpret_cast<void***>(pQueue))[10]);
	}
	if (pQueue)
		pQueue->Release();
	if (pDevice)
		pDevice->Release();
	if (!v_ExecuteCommandLists)
	{
		S30Log("[OVERLAY] no command queue on the engine device -- overlay draws nothing\n");
		return hr;
	}

	DetourTransactionBegin();
	DetourUpdateThread(GetCurrentThread());
	DetourAttach(&reinterpret_cast<PVOID&>(v_ExecuteCommandLists), h_ExecuteCommandLists);
	const LONG nError = DetourTransactionCommit();
	S30Log("[OVERLAY] queue hook %s (commit %ld)\n", nError == NO_ERROR ? "armed" : "FAILED", nError);
	if (nError != NO_ERROR)
		v_ExecuteCommandLists = nullptr;
	return hr;
}

//-----------------------------------------------------------------------------
bool S30Overlay_Install(void)
{
	InitializeCriticalSection(&s_imguiLock);
	S30Ui_LoadBinds();
	if (strstr(GetCommandLineA(), "-s30_overlay"))
		S30Overlay_SetVisible(true); // start open

	int nMatches = 0;
	v_EnginePresent = reinterpret_cast<EnginePresent_t>(S30Pattern_FindUnique(s_pszPatternEnginePresent, &nMatches));
	if (!v_EnginePresent)
	{
		S30Log("[OVERLAY] engine present unresolved (%d matches) -- overlay disabled\n", nMatches);
		return false;
	}

	if (!S30Image_PatchImport("d3d12.dll", "D3D12CreateDevice", reinterpret_cast<void*>(h_D3D12CreateDevice),
		reinterpret_cast<void**>(&v_D3D12CreateDevice)))
	{
		S30Log("[OVERLAY] host does not import D3D12CreateDevice -- overlay disabled\n");
		return false;
	}

	const uintptr_t nPresentRva = S30Pattern_Rva(reinterpret_cast<const void*>(v_EnginePresent));
	DetourTransactionBegin();
	DetourUpdateThread(GetCurrentThread());
	DetourAttach(&reinterpret_cast<PVOID&>(v_EnginePresent), h_EnginePresent);
	const LONG nError = DetourTransactionCommit();
	S30Log("[OVERLAY] engine present @ 0x%llX %s (commit %ld); queue hook waits for the engine device\n",
		static_cast<unsigned long long>(nPresentRva), nError == NO_ERROR ? "armed" : "FAILED", nError);

	const bool bRaw = S30Image_PatchImport("user32.dll", "GetRawInputBuffer", reinterpret_cast<void*>(h_GetRawInputBuffer), reinterpret_cast<void**>(&v_GetRawInputBuffer));
	const HMODULE hUser32 = GetModuleHandleW(L"user32.dll");
	v_SetCursorPos = reinterpret_cast<SetCursorPos_t>(GetProcAddress(hUser32, "SetCursorPos"));
	v_SetPhysicalCursorPos = reinterpret_cast<SetCursorPos_t>(GetProcAddress(hUser32, "SetPhysicalCursorPos"));
	v_SetForegroundWindow = reinterpret_cast<decltype(&SetForegroundWindow)>(GetProcAddress(hUser32, "SetForegroundWindow"));
	bool bPos = false;
	if (v_SetCursorPos && v_SetPhysicalCursorPos && v_SetForegroundWindow)
	{
		DetourTransactionBegin();
		DetourUpdateThread(GetCurrentThread());
		DetourAttach(&reinterpret_cast<PVOID&>(v_SetCursorPos), h_SetCursorPos);
		DetourAttach(&reinterpret_cast<PVOID&>(v_SetPhysicalCursorPos), h_SetPhysicalCursorPos);
		DetourAttach(&reinterpret_cast<PVOID&>(v_SetForegroundWindow), h_SetForegroundWindow);
		bPos = DetourTransactionCommit() == NO_ERROR;
	}
	const bool bClip = S30Image_PatchImport("user32.dll", "ClipCursor", reinterpret_cast<void*>(h_ClipCursor), reinterpret_cast<void**>(&v_ClipCursor));
	const bool bCursor = S30Image_PatchImport("user32.dll", "SetCursor", reinterpret_cast<void*>(h_SetCursor), reinterpret_cast<void**>(&v_SetCursor));
	const bool bCapture = S30Image_PatchImport("user32.dll", "SetCapture", reinterpret_cast<void*>(h_SetCapture), reinterpret_cast<void**>(&v_SetCapture));
	S30Log("[OVERLAY] mouse release imports: GetRawInputBuffer %s, SetCursorPos %s, ClipCursor %s, SetCursor %s, SetCapture %s\n",
		bRaw ? "ok" : "MISSING", bPos ? "ok" : "MISSING", bClip ? "ok" : "MISSING", bCursor ? "ok" : "MISSING", bCapture ? "ok" : "MISSING");
	if (bClip)
	{
		const HANDLE hWatch = CreateThread(nullptr, 0, Cursor_FocusWatchThread, nullptr, 0, nullptr);
		if (hWatch)
			CloseHandle(hWatch);
		else
			S30Log("[CURSOR] focus watch thread failed (%lu) -- a clip left at alt-tab stays\n", GetLastError());
	}
	return nError == NO_ERROR;
}
