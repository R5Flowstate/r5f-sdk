//=============================================================================//
//
// Purpose: One-shot main-menu update check against the channel document.
//
//=============================================================================//
#ifndef ENGINE_CLIENT_UPDATE_CHECK_H
#define ENGINE_CLIENT_UPDATE_CHECK_H

#ifndef DEDICATED

class CSquirrelVM;

void Update_RegisterUIFunctions(CSquirrelVM* s);

#endif // !DEDICATED

#endif // !ENGINE_CLIENT_UPDATE_CHECK_H
