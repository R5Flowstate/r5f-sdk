#ifndef CORE_S30_UI_CONFIG_H
#define CORE_S30_UI_CONFIG_H
//=============================================================================//
//
// Purpose: overlay settings shared with the S21 SDK: hotkeys (keymap.vdf),
// theme (-imgui_theme) and fonts (resource/imgui_fonts.txt), all under
// platform/ in the same formats the S21 client reads.
//
//=============================================================================//
#include <windows.h>
#include "thirdparty/imgui/misc/imgui_style.h"

enum S30UiBind_t
{
	S30_BIND_CONSOLE = 0,
	S30_BIND_BROWSER,
	S30_BIND_LOCAL,
	S30_BIND_DEVMENU,
	S30_BIND_COUNT
};

// Loads keymap.vdf (missing file = S21 defaults).
void S30Ui_LoadBinds(void);
void S30Ui_SaveBinds(void);
// ImGuiKey bound to a hotkey; nSlot 0 primary, 1 secondary.
int S30Ui_GetBind(S30UiBind_t eBind, int nSlot);
// Rebinds unless another hotkey already uses nKey; saves on success.
bool S30Ui_SetBind(S30UiBind_t eBind, int nSlot, int nKey);
// The hotkey a key-down message triggers, or S30_BIND_COUNT.
S30UiBind_t S30Ui_BindForKey(WPARAM wParam, LPARAM lParam);

// Inside an ImGui context: applies -imgui_theme and loads the configured fonts
// at flScale times their size.
void S30Ui_SetupStyle(void);
void S30Ui_LoadFonts(float flScale);
ImGuiStyle_t S30Ui_Style(void);

#endif // CORE_S30_UI_CONFIG_H
