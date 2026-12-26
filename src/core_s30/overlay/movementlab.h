#ifndef CORE_S30_MOVEMENTLAB_H
#define CORE_S30_MOVEMENTLAB_H
//=============================================================================//
//
// Purpose: Movement Lab tab of the Developer Menu: live class-var editor,
// presets and csv profiles, as on the S21 client.
//
//=============================================================================//

void S30MovementLab_OnEngineCommandsReady(void);
// Overlay render thread, inside the ImGui frame.
void S30MovementLab_Draw(void);
// Overlay render thread, every frame: sends queued edits.
void S30MovementLab_RunFrame(void);

#endif // CORE_S30_MOVEMENTLAB_H
