#include "core/stdafx.h"
#include "pluginsystem.h"
#include "pluginhost.h"

CPluginSystem g_PluginSystem;

void CPluginSystem::Init(void)
{
#if defined(CLIENT_DLL)
	PluginHost_Init(CAFE_REALM_CLIENT);
#else
	PluginHost_Init(CAFE_REALM_SERVER);
#endif
}

void CPluginSystem::Shutdown(void)
{
	PluginHost_Shutdown();
}
