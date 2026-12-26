#ifndef CORE_S30_DEVMENU_H
#define CORE_S30_DEVMENU_H
//=============================================================================//
//
// Purpose: developer preset commands (dev_menu_add/remove/clear), shown in the
// overlay top bar and the Developer Menu window, as on the S21 client.
//
//=============================================================================//

void S30DevMenu_RegisterCommands(void);

// Overlay render thread, inside the ImGui frame.
void S30DevMenu_DrawTopBarItems(void);
void S30DevMenu_Draw(bool* pbOpen);

#endif // CORE_S30_DEVMENU_H
