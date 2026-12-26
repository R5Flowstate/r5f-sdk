#ifndef CORE_S30_OVERLAY_H
#define CORE_S30_OVERLAY_H
//=============================================================================//
//
// Purpose: ImGui overlay for the S30 client (DX12).
//
//=============================================================================//

// Hooks the engine's present command and the D3D12 queue, and the game's mouse
// imports. Call from SDK_Init (not under the loader lock), before the game
// creates its own device.
bool S30Overlay_Install(void);

bool S30Overlay_IsVisible(void);
void S30Overlay_SetVisible(bool bVisible);
long long S30Overlay_PresentCount(void);
// Writes the next presented frame (overlay included) to pszPath as a BMP.
void S30Overlay_RequestScreenshot(const char* pszPath);

struct ID3D12Device;
struct ID3D12CommandQueue;
// Null until the overlay has captured them.
ID3D12Device* S30Overlay_Device(void);
ID3D12CommandQueue* S30Overlay_GameQueue(void);
// Runs once per present, after the frame's commands were submitted. Up to four.
void S30Overlay_AddPresentCallback(void (*pfnCallback)(void));
// Runs inside the ImGui frame, after the panels and before the frame renders. Up to four.
void S30Overlay_AddFrameCallback(void (*pfnCallback)(void));

// Panels (overlay_panels_s30.cpp).
enum S30OverlayTab_t
{
	S30_TAB_CONSOLE = 0,
	S30_TAB_BROWSER,
	S30_TAB_MANAGE_LOCAL,
};
// Opens the Console window on eTab, or closes it when eTab is already shown.
void S30Panels_ToggleTab(S30OverlayTab_t eTab);
void S30Panels_ToggleDevMenu(void);
void S30Panels_OnVisibilityChanged(bool bVisible);
void S30Panels_RegisterCommands(void);
// Once the engine's commands exist: its toggleconsole opens the SDK console.
void S30Panels_OnEngineCommandsReady(void);
// Inside an ImGui frame (render thread).
void S30Panels_Init(void);
void S30Panels_Draw(void);

#endif // CORE_S30_OVERLAY_H
