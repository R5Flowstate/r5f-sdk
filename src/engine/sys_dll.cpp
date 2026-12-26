//=============================================================================//
//
// Purpose: IApplication methods
//
//=============================================================================//

#include "core/stdafx.h"
#include "tier0/frametask.h"
#include "tier0/commandline.h"
#include "tier1/cvar.h"
#include "vpc/interfaces.h"
#include "common/engine_launcher_api.h"
#include "pluginsystem/pluginsystem.h"
#include "pluginsystem/modsystem.h"
#include "pluginsystem/pluginhost.h"
#include "pluginsystem/engine_mod_host.h"
#include "pluginsystem/engine_mod_hooks.h"
#include "tier0/crashhandler.h"
#include "thirdparty/detours/include/idetour.h"
#include "game/shared/sdk_entity_state.h"
#include "game/server/baseentity.h"
#include "ebisusdk/EbisuSDK.h"
#include "engine/cmodel_bsp.h"
#include "engine/sys_engine.h"
#include "engine/sys_dll.h"
#include "engine/sys_dll2.h"
#include "engine/sdk_dll.h"
#include "engine/host_cmd.h"
#include "engine/enginetrace.h"
#include "engine/debugoverlay.h"
#ifndef CLIENT_DLL
#include "engine/server/server.h"
#include "engine/server/sv_main.h"
#include "server/vengineserver_impl.h"
#include "game/server/gameinterface.h"
#include "game/server/entity_census.h"
#endif // !CLIENT_DLL
#ifndef DEDICATED
#include "game/client/cliententitylist.h"
#include "gameui/IConsole.h"
#include "windows/id3dx.h"
#include "windows/input.h"
#endif // !DEDICATED
#include "vscript/languages/squirrel_re/vsquirrel_bridge.h"
#include "vstdlib/keyvaluessystem.h"

//-----------------------------------------------------------------------------
// Purpose
//-----------------------------------------------------------------------------
bool CSourceAppSystemGroup::StaticPreInit(CSourceAppSystemGroup* pSourceAppSystemGroup)
{
	return CSourceAppSystemGroup__PreInit(pSourceAppSystemGroup);
}

//-----------------------------------------------------------------------------
// Purpose
//-----------------------------------------------------------------------------
bool CSourceAppSystemGroup::StaticCreate(CSourceAppSystemGroup* pSourceAppSystemGroup)
{
	return CSourceAppSystemGroup__Create(pSourceAppSystemGroup);
}

//-----------------------------------------------------------------------------
// Purpose
//-----------------------------------------------------------------------------
int CModAppSystemGroup::StaticMain(CModAppSystemGroup* pModAppSystemGroup)
{
	int nRunResult = RUN_OK;
	HEbisuSDK_Init(); // Bridge inits Ebisu here (stock path does not).

	g_pEngine->SetQuitting(IEngine::QUIT_NOTQUITTING);
	if (g_pEngine->Load(pModAppSystemGroup->IsServerOnly(), g_pEngineParms->baseDirectory))
	{
		if (CEngineAPI::MainLoop())
		{
			nRunResult = RUN_RESTART;
		}
		g_pEngine->Unload();

#ifndef CLIENT_DLL
		SV_ShutdownGameDLL();
#endif // !CLIENT_DLL
	}
	return nRunResult;
}

#ifndef CLIENT_DLL
static void* ServerEngineEntityResolve(uint32_t handle)
{
	return SDKEntityState_Resolve(SDKEntityHandle(handle), ESide::Server);
}

class EngineModClassNameAccess : public CBaseEntity
{
public:
	using CBaseEntity::m_iClassname;
};

static int32_t ServerEngineEntityClassName(void* entity, char* out, uint32_t cap)
{
	if (!entity || !out || cap == 0)
		return FLOWSTATE_ENGINE_BADARG;
	const EngineModClassNameAccess* const pAccess = reinterpret_cast<const EngineModClassNameAccess*>(entity);
	const char* const psz = STRING(pAccess->m_iClassname);
	if (!psz || !psz[0])
		return FLOWSTATE_ENGINE_NOTFOUND;
	strncpy_s(out, cap, psz, _TRUNCATE);
	return FLOWSTATE_ENGINE_OK;
}

extern void (*g_pfnNoteFunAdr)(const char* szFun, const void* pAdr);

static void EngineMods_NoteName(const char* const szFun, const void* const pAdr)
{
	// After the attach pass the SDK holds a trampoline or the next hook, not the function.
	EngineModHooks_NoteSdkFunction(szFun, Detour_ResolveTarget(const_cast<void*>(pAdr)));
}

static void EngineMods_CollectNames(void)
{
	g_pfnNoteFunAdr = &EngineMods_NoteName;
	for (const IDetour* const pDetour : g_DetourVec)
		pDetour->GetAdr();
	g_pfnNoteFunAdr = nullptr;
}

static void EngineMods_LoadServer(void)
{
	if (PluginHost_HostRealm() != CAFE_REALM_SERVER)
		return;
	wchar_t rootW[1024] = {};
	const DWORD n = GetModuleFileNameW(NULL, rootW, 1024);
	if (!n || n >= 1024)
		return;
	wchar_t* slash = wcsrchr(rootW, L'\\');
	if (!slash)
		return;
	slash[1] = 0;
	EngineModHostOps_t ops;
	ops.product = FLOWSTATE_ENGINE_PRODUCT_SERVER;
	ops.exeTimestamp = g_GameDll.GetNTHeaders()->FileHeader.TimeDateStamp;
	ops.sdkVersion = "r5flowstate-server";
	ops.moduleBase = reinterpret_cast<void*>(g_GameDll.GetModuleBase());
	ops.moduleSize = g_GameDll.GetModuleSize();
	ops.entityResolve = &ServerEngineEntityResolve;
	ops.entityClassName = &ServerEngineEntityClassName;
	ops.installRoot = rootW;
	EngineMods_SetOps(&ops);
	EngineModHooks_SetNameSource(&EngineMods_CollectNames);
	g_pfnEngineModGuard = &CrashHandler_GuardCall;
	g_pfnCrashModLines = &EngineMods_CrashLinesFrames;
	g_pfnCrashModSuspect = &EngineMods_CrashSuspect;
	g_pfnCrashModded = &EngineMods_CrashModded;
	std::vector<EngineModDir_t> dirs;
	ModSystem()->LockModList();
	FOR_EACH_VEC(ModSystem()->GetModList(), i)
	{
		const CModSystem::ModInstance_t* const pMod = ModSystem()->GetModList()[i];
		if (!pMod || !pMod->IsEnabled())
			continue;
		std::string base = pMod->GetBasePath().String();
		for (char& c : base)
			if (c == '/')
				c = '\\';
		char full[2048];
		char rootA[1024] = {};
		WideCharToMultiByte(CP_ACP, 0, rootW, -1, rootA, 1024, NULL, NULL);
		_snprintf_s(full, sizeof(full), _TRUNCATE, "%s%s", rootA, base.c_str());
		EngineModDir_t e;
		e.modId = pMod->id.String();
		e.basePath = full;
		dirs.push_back(e);
	}
	ModSystem()->UnlockModList();
	EngineMods_Load(dirs.empty() ? nullptr : dirs.data(), static_cast<int>(dirs.size()));
}

#endif // !CLIENT_DLL

//-----------------------------------------------------------------------------
// Purpose: Initialize plugin system
//-----------------------------------------------------------------------------
static void PluginSystem_Init(CModAppSystemGroup* const pModAppSystemGroup)
{
	(void)pModAppSystemGroup;
	PluginSystem()->Init();
	ModSystem()->Init();
	ModSystem()->SetInitDone();
#ifndef CLIENT_DLL
	EngineMods_LoadServer();
#endif // !CLIENT_DLL
}

//-----------------------------------------------------------------------------
// Purpose: Shutdown plugin system
//-----------------------------------------------------------------------------
static void PluginSystem_Shutdown(CModAppSystemGroup* const pModAppSystemGroup)
{
	(void)pModAppSystemGroup;
	ModSystem()->Shutdown();
	PluginSystem()->Shutdown();
}

//-----------------------------------------------------------------------------
// Purpose: Instantiate all main libraries
//-----------------------------------------------------------------------------
bool CModAppSystemGroup::StaticCreate(CModAppSystemGroup* pModAppSystemGroup)
{
#ifdef DEDICATED
	pModAppSystemGroup->SetServerOnly();
	*m_bIsDedicated = true;
#endif // DEDICATED

	EXPOSE_INTERFACE_FN((InstantiateInterfaceFn)EngineCVar, CCvar, CVAR_INTERFACE_VERSION);
	EXPOSE_INTERFACE_FN((InstantiateInterfaceFn)FileSystem, CFileSystem_Stdio, BASEFILESYSTEM_INTERFACE_VERSION);
	EXPOSE_INTERFACE_FN((InstantiateInterfaceFn)FileSystem, CFileSystem_Stdio, FILESYSTEM_INTERFACE_VERSION);
	EXPOSE_INTERFACE_FN((InstantiateInterfaceFn)KeyValuesSystem, CKeyValuesSystem, KEYVALUESSYSTEM_INTERFACE_VERSION);
	EXPOSE_INTERFACE_FN((InstantiateInterfaceFn)SquirrelVMBridge, CSquirrelVMBridge, SQUIRRELVM_BRIDGE_INTERFACE_VERSION);

	PluginSystem_Init(pModAppSystemGroup);

	g_pDebugOverlay = (CIVDebugOverlay*)g_FactorySystem.GetFactory(VDEBUG_OVERLAY_INTERFACE_VERSION);
#ifndef CLIENT_DLL
	g_pServerGameDLL = (CServerGameDLL*)g_FactorySystem.GetFactory(INTERFACEVERSION_SERVERGAMEDLL);
	g_pServerGameClients = (CServerGameClients*)g_FactorySystem.GetFactory(INTERFACEVERSION_SERVERGAMECLIENTS_NEW);
	if (!g_pServerGameClients)
		g_pServerGameClients = (CServerGameClients*)g_FactorySystem.GetFactory(INTERFACEVERSION_SERVERGAMECLIENTS);
	g_pServerGameEntities = (CServerGameEnts*)g_FactorySystem.GetFactory(INTERFACEVERSION_SERVERGAMEENTS);

#endif // !CLIENT_DLL
#ifndef DEDICATED
	g_pClientEntityList = (IClientEntityList*)g_FactorySystem.GetFactory(VCLIENTENTITYLIST_INTERFACE_VERSION);
	g_pEngineTraceClient = (CEngineTraceClient*)g_FactorySystem.GetFactory(INTERFACEVERSION_ENGINETRACE_CLIENT);

	g_ImGuiConfig.Load(); // Load ImGui configs.
	DirectX_Init();

#endif // !DEDICATED
	if (CommandLine()->CheckParm("-devsdk"))
	{
		cv->EnableDevCvars();
	}

	g_TaskQueueList.push_back(&g_TaskQueue);
	g_bAppSystemInit = true;

	return CModAppSystemGroup__Create(pModAppSystemGroup);
}

//-----------------------------------------------------------------------------
// Purpose: Destroy all main libraries
//-----------------------------------------------------------------------------
void CModAppSystemGroup::StaticDestroy(CModAppSystemGroup* pModAppSystemGroup)
{
	CModAppSystemGroup__Destroy(pModAppSystemGroup);
	PluginSystem_Shutdown(pModAppSystemGroup);
}

//-----------------------------------------------------------------------------
//	Sys_Error_Internal
//
//-----------------------------------------------------------------------------
int HSys_Error_Internal(char* fmt, va_list args)
{
	char buffer[2048];
	Error(eDLL_T::ENGINE, NO_ERROR, "_______________________________________________________________\n");
	Error(eDLL_T::ENGINE, NO_ERROR, "] ENGINE ERROR ################################################\n");

	const int nLen = V_vsnprintf(buffer, sizeof(buffer), fmt, args);
	bool shouldNewline = true;
	
	if (nLen > 0)
		shouldNewline = buffer[nLen - 1] != '\n';

	Error(eDLL_T::ENGINE, NO_ERROR, shouldNewline ? "%s\n" : "%s", buffer);

#ifndef CLIENT_DLL
	if (strstr(buffer, "CreateEdict failed"))
		EntityCensus_LogClasses(40);
#endif // !CLIENT_DLL

	///////////////////////////////////////////////////////////////////////////
	return Sys_Error_Internal(fmt, args);
}

#ifndef CLIENT_DLL
void VSys_Dll::Detour(const bool bAttach) const
{
	DetourSetup(&CModAppSystemGroup__Main, &CModAppSystemGroup::StaticMain, bAttach);
	DetourSetup(&CModAppSystemGroup__Create, &CModAppSystemGroup::StaticCreate, bAttach);
	DetourSetup(&CModAppSystemGroup__Destroy, &CModAppSystemGroup::StaticDestroy, bAttach);

	DetourSetup(&CSourceAppSystemGroup__PreInit, &CSourceAppSystemGroup::StaticPreInit, bAttach);
	DetourSetup(&CSourceAppSystemGroup__Create, &CSourceAppSystemGroup::StaticCreate, bAttach);

	DetourSetup(&Sys_Error_Internal, &HSys_Error_Internal, bAttach);
}
#endif // !CLIENT_DLL
