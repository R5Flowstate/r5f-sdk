//=============================================================================//
//
// Purpose: Small per-install text store for UI scripts (seen-state, view prefs).
//
//=============================================================================//
#ifndef ENGINE_CLIENT_LOCAL_STORE_H
#define ENGINE_CLIENT_LOCAL_STORE_H

class CSquirrelVM;

void LocalStore_RegisterUIFunctions(CSquirrelVM* s);

#endif // ENGINE_CLIENT_LOCAL_STORE_H
