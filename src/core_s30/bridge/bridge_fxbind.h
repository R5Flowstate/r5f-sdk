#ifndef CORE_S30_BRIDGE_FXBIND_H
#define CORE_S30_BRIDGE_FXBIND_H
//=============================================================================//
//
// Purpose: logs every networked particle effect name the client cannot bind.
//
//=============================================================================//

bool S30FxBind_Install(void);
// Index of a particle system in the definition dictionary; 0xFFFF when unknown or not installed.
unsigned short S30FxBind_FindEffectIndex(const char* pszName);

#endif // CORE_S30_BRIDGE_FXBIND_H
