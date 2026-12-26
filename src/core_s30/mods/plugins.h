#ifndef CORE_S30_PLUGINS_H
#define CORE_S30_PLUGINS_H
//=============================================================================//
//
// Purpose: SDK plugins (wasm) on the S30 client, run by the shared plugin host.
//
//=============================================================================//
#include <cstdint>

// SDK_Init (the game's main thread): loads the signed and -plugin_dev plugins
// and hooks the host frame. Off with -pluginsystem_disable.
bool S30Plugins_Install(void);
// The ExitProcess hook calls this once on the main thread; DLL detach only
// closes the log.
void S30Plugins_Shutdown(void);
// The CLIENT VM started (ModSystem_RunCallbacks): level init for plugins.
void S30Plugins_OnClientVmStart(void);
// A "PLG1" frame from the dedi's net_ScriptMessage lane (netchan thread).
void S30PluginNet_OnFrame(const uint8_t* pFrame, uint32_t nBytes);

#endif // CORE_S30_PLUGINS_H
