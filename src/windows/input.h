#pragma once

/////////////////////////////////////////////////////////////////////////////
// Internals
void Input_Init();
void Input_Shutdown();

// Remember the game HWND so clip helpers can run from Present / user32
// hooks without a caller-supplied window.
void Input_NoteGameWindow(HWND hWnd);

// Modal ImGui taking the cursor: release the window confine and show the
// OS cursor. Latches whether look had the cursor hidden so leave can
// restore it.
void Input_ReleaseCursorClip(HWND hWnd);

// Re-apply ClipCursor to the game window rect. Does NOT change
// ShowCursor visibility -- caller chooses hide vs show.
void Input_RestoreCursorClip(HWND hWnd);

// Clip to the game window. No-op on a bad HWND.
void Input_ConfineCursorToWindow(HWND hWnd);

// Foreground with a hidden cursor (look) and no clip: confine to the
// window. Foreground with a visible cursor: release our own confine.
// Another window foreground: release our clip.
void Input_MaintainCursorClip(HWND hWnd);

// Release the OS clip if it is ours (inside the game window rect); another
// app's clip is left alone.
void Input_ReleaseWindowClip(HWND hWnd);

// True if the OS cursor was hidden when the last modal took ownership.
bool Input_WasLookCursorHidden(void);

// Force OS cursor visible (ImGui / GameUI) via ShowCursor. Hide is
// SetCursor(NULL) only -- never a negative display counter.
// Never touch CInputSystem::m_bCursorVisible -- SetCursorIcon gates on it.
void Input_EnsureCursorVisible(void);
void Input_EnsureCursorHidden(void);

/////////////////////////////////////////////////////////////////////////////
// Globals
extern std::atomic_bool g_bBlockInput;

/////////////////////////////////////////////////////////////////////////////
