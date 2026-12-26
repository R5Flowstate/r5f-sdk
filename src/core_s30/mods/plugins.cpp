//=============================================================================//
//
// Purpose: SDK plugins on the S30 client, the shared pluginsystem host wired to the S30 engine.
//
//=============================================================================//
#include <windows.h>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <string>
#include <utility>
#include <vector>
#include "classvar.h"
#include "s30_entity.h"
#include "s30_image.h"
#include "thirdparty/detours/include/detours.h"
#include "net_guard.h"
#include "plugins_s30_compat.h"
#include "pluginsystem/pluginhost.h"
#include "vscript/plugin_natives.h"
#include "bridge_bits.h"
#include "bridge_scriptremote.h"
#include "bridge_netchan.h"
#include "concommand.h"
#include "convar_policy.h"
#include "console.h"
#include "frame_watchdog.h"
#include "plugins.h"
#include "mods.h"
#include "sceneview.h"
#include "s30_log.h"
#include "s30_pattern.h"
#include "script_natives.h"
#include "mod_script_natives.h"
#include "sdk_commands.h"
#include "pluginsystem/engine_mod_host.h"
#include "pluginsystem/engine_mod_hooks.h"

void PluginNatives_Release(CafePluginRec* p);

static DWORD s_dwMainThread = 0;
static bool s_bInstalled = false;

//-----------------------------------------------------------------------------
// Command line and crash notify
//-----------------------------------------------------------------------------
static S30PluginCommandLine s_commandLine;

S30PluginCommandLine* CommandLine(void)
{
	return &s_commandLine;
}

// The parameter as a whole token of the command line, or null.
static const char* Plugins_FindParm(const char* pszParm)
{
	const char* const pszCmd = GetCommandLineA();
	const size_t nParm = strlen(pszParm);
	if (!pszCmd || !nParm)
		return nullptr;
	for (const char* p = strstr(pszCmd, pszParm); p; p = strstr(p + 1, pszParm))
	{
		const bool bStart = p == pszCmd || p[-1] == ' ' || p[-1] == '\t' || p[-1] == '"';
		const char cEnd = p[nParm];
		if (bStart && (cEnd == '\0' || cEnd == ' ' || cEnd == '\t' || cEnd == '"'))
			return p;
	}
	return nullptr;
}

const char* S30PluginCommandLine::CheckParm(const char* pszParm, const char** ppszValue) const
{
	const char* const p = Plugins_FindParm(pszParm);
	if (ppszValue)
		*ppszValue = p ? ParmValue(pszParm, nullptr) : nullptr;
	return p;
}

const char* S30PluginCommandLine::ParmValue(const char* pszParm, const char* pszDefault) const
{
	static char s_szValues[8][MAX_PATH];
	static volatile LONG s_nNext = 0;
	const char* p = Plugins_FindParm(pszParm);
	if (!p)
		return pszDefault;
	p += strlen(pszParm);
	while (*p == ' ' || *p == '\t')
		++p;
	const bool bQuoted = *p == '"';
	if (bQuoted)
		++p;
	if (!*p || (!bQuoted && (*p == '-' || *p == '+')))
		return pszDefault;
	char* const pszOut = s_szValues[InterlockedIncrement(&s_nNext) & 7];
	size_t n = 0;
	while (p[n] && n + 1 < MAX_PATH && (bQuoted ? p[n] != '"' : (p[n] != ' ' && p[n] != '\t')))
	{
		pszOut[n] = p[n];
		++n;
	}
	pszOut[n] = '\0';
	return pszOut;
}

void CrashHandler_SetModuleNotify(CrashModuleNotify_t pfnNotify)
{
	// The S30 crash handler names the faulting module itself; plugin crash
	// attribution lines are not written on S30.
	(void)pfnNotify;
}

//-----------------------------------------------------------------------------
// ConVar and ConCommand
//-----------------------------------------------------------------------------
static ConVar* s_pPendingConVars = nullptr;
static ConCommand* s_pCommands = nullptr;
static S30PluginCvar s_cvar;
S30PluginCvar* g_pCVar = &s_cvar;

static bool Plugins_RegisterConVar(ConVar* pVar)
{
	if (pVar->m_bRegistered || !S30ConCommand_IsReady())
		return pVar->m_bRegistered;
	if (!S30ConVarPolicy_MayDefine(pVar->m_pszName))
	{
		S30Log("[PLUGIN] convar %s uses a protected name -- not registered\n", pVar->m_pszName);
		return false;
	}
	// The engine registers its own convars after plugins load; a name it took
	// stays the engine's, and the plugin's handle keeps reading its default.
	if (S30ConCommand_FindCommandBase(pVar->m_pszName) || S30Commands_Exists(pVar->m_pszName))
	{
		S30Log("[PLUGIN] convar %s already exists -- the plugin's copy is not registered\n", pVar->m_pszName);
		pVar->m_bRefused = true;
		return false;
	}
	pVar->m_bRegistered = S30ConCommand_RegisterConVarEx(pVar->m_pszName, pVar->m_pszDefault, pVar->m_pszHelp,
		(pVar->m_nFlags & (FCVAR_RELEASE | FCVAR_ARCHIVE | FCVAR_DEVELOPMENTONLY | FCVAR_HIDDEN)) | FCVAR_CLIENTDLL, false, 0.f, false, 0.f);
	if (!pVar->m_bRegistered)
		S30Log("[PLUGIN] convar %s did not register\n", pVar->m_pszName);
	return pVar->m_bRegistered;
}

static void Plugins_FlushConVars(void)
{
	if (!s_pPendingConVars || !S30ConCommand_IsReady())
		return;
	for (ConVar* p = s_pPendingConVars; p; p = p->m_pNextPending)
		Plugins_RegisterConVar(p);
	s_pPendingConVars = nullptr;
}

static bool Plugins_ConVarLive(const ConVar* pVar)
{
	return pVar->m_bRegistered && !pVar->m_bRefused;
}

ConVar::ConVar(const char* pszName, const char* pszDefault, int nFlags, const char* pszHelp)
	: m_pszName(pszName), m_pszDefault(pszDefault ? pszDefault : ""), m_pszHelp(pszHelp ? pszHelp : ""), m_nFlags(nFlags),
	m_bRegistered(false), m_bRefused(false), m_pNextPending(nullptr)
{
	if (s_bInstalled && S30ConCommand_IsReady() && Plugins_RegisterConVar(this))
		return;
	m_pNextPending = s_pPendingConVars;
	s_pPendingConVars = this;
}

const char* ConVar::GetString(void) const
{
	const char* const psz = Plugins_ConVarLive(this) ? S30ConCommand_GetString(m_pszName) : nullptr;
	return psz ? psz : m_pszDefault;
}

float ConVar::GetFloat(void) const
{
	const float* const pfl = Plugins_ConVarLive(this) ? S30ConCommand_GetFloatSlot(m_pszName) : nullptr;
	return pfl ? *pfl : static_cast<float>(atof(m_pszDefault));
}

int ConVar::GetInt(void) const
{
	return atoi(GetString());
}

void ConVar::SetValue(const char* pszValue)
{
	if (!Plugins_ConVarLive(this) || !pszValue || strpbrk(pszValue, "\";\r\n"))
		return;
	S30Console_SendToEngine((std::string(m_pszName) + " \"" + pszValue + "\"\n").c_str());
}

static SRWLOCK s_commandLock = SRWLOCK_INIT;
static std::vector<std::vector<std::string>> s_commandQueue;
static const size_t kMaxQueuedCommands = 64;

// Main thread. The name is resolved here, not when queued: a reload may have replaced the command.
static void Plugins_RunCommand(const std::vector<std::string>& args)
{
	ConCommand* pCommand = nullptr;
	for (ConCommand* p = s_pCommands; p && !pCommand; p = p->m_pNextPending)
		if (p->m_bDispatch && !_stricmp(p->m_pszName, args[0].c_str()))
			pCommand = p;
	if (!pCommand)
		return;
	std::vector<const char*> argv;
	for (const std::string& a : args)
		argv.push_back(a.c_str());
	CCommand command;
	command.m_nArgs = static_cast<int>(argv.size());
	command.m_ppszArgs = argv.data();
	if (pCommand->m_pCallback)
		pCommand->m_pCallback->CommandCallback(command);
	else if (pCommand->m_pfnCallback)
		pCommand->m_pfnCallback(command);
}

static void Plugins_CommandDispatch(int nArgs, const char* const* ppszArgs)
{
	if (nArgs < 1 || !ppszArgs || !ppszArgs[0])
		return;
	std::vector<std::string> args;
	for (int i = 0; i < nArgs && i < 64; ++i)
		args.emplace_back(ppszArgs[i] ? ppszArgs[i] : "");
	if (GetCurrentThreadId() == s_dwMainThread)
	{
		Plugins_RunCommand(args);
		return;
	}
	AcquireSRWLockExclusive(&s_commandLock);
	if (s_commandQueue.size() < kMaxQueuedCommands)
		s_commandQueue.push_back(std::move(args));
	else
		S30Log("[PLUGIN] command queue full; %s dropped\n", ppszArgs[0]);
	ReleaseSRWLockExclusive(&s_commandLock);
}

static void Plugins_RegisterCommand(ConCommand* pCommand)
{
	if (pCommand->m_bRegistered)
		return;
	pCommand->m_bRegistered = true;
	if (!S30ConVarPolicy_MayDefine(pCommand->m_pszName) || S30ConCommand_FindCommandBase(pCommand->m_pszName))
	{
		S30Log("[PLUGIN] command %s uses a protected or engine name -- not registered\n", pCommand->m_pszName);
		return;
	}
	pCommand->m_bDispatch = S30Commands_RegisterPlugin(pCommand->m_pszName, pCommand->m_pszHelp, Plugins_CommandDispatch);
}

ConCommand::ConCommand(const char* pszName, ICommandCallback* pCallback, const char* pszHelp, int nFlags)
	: m_pszName(pszName), m_pszHelp(pszHelp ? pszHelp : ""), m_pCallback(pCallback), m_pfnCallback(nullptr), m_bRegistered(false), m_bDispatch(false),
	m_pNextPending(s_pCommands)
{
	(void)nFlags;
	s_pCommands = this;
	if (s_bInstalled)
		Plugins_RegisterCommand(this);
}

ConCommand::ConCommand(const char* pszName, FnCommandCallback_t pfnCallback, const char* pszHelp, int nFlags)
	: m_pszName(pszName), m_pszHelp(pszHelp ? pszHelp : ""), m_pCallback(nullptr), m_pfnCallback(pfnCallback), m_bRegistered(false), m_bDispatch(false),
	m_pNextPending(s_pCommands)
{
	(void)nFlags;
	s_pCommands = this;
	if (s_bInstalled)
		Plugins_RegisterCommand(this);
}

bool S30Plugin_DropConVar(ConVar* pVar)
{
	if (!pVar)
		return false;
	if (pVar->m_bRegistered && !pVar->m_bRefused && pVar->m_pszName)
		S30ConCommand_Unregister(pVar->m_pszName);
	pVar->m_bRegistered = false;
	ConVar** pp = &s_pPendingConVars;
	while (*pp)
	{
		if (*pp == pVar)
		{
			*pp = pVar->m_pNextPending;
			pVar->m_pNextPending = nullptr;
			break;
		}
		pp = &(*pp)->m_pNextPending;
	}
	return true;
}

bool S30Plugin_DropConCommand(ConCommand* pCmd)
{
	if (!pCmd)
		return false;
	if (pCmd->m_bRegistered)
	{
		if (pCmd->m_bDispatch && pCmd->m_pszName)
			S30Commands_RemovePlugin(pCmd->m_pszName);
		if (pCmd->m_pszName)
			S30ConCommand_Unregister(pCmd->m_pszName);
		pCmd->m_bRegistered = false;
		pCmd->m_bDispatch = false;
	}
	ConCommand** pp = &s_pCommands;
	while (*pp)
	{
		if (*pp == pCmd)
		{
			*pp = pCmd->m_pNextPending;
			pCmd->m_pNextPending = nullptr;
			break;
		}
		pp = &(*pp)->m_pNextPending;
	}
	return true;
}

void* S30PluginCvar::FindCommandBase(const char* pszName) const
{
	if (!pszName)
		return nullptr;
	if (void* const p = S30ConCommand_FindCommandBase(pszName))
		return p;
	if (S30Commands_Exists(pszName))
		return const_cast<S30PluginCvar*>(this);
	for (ConVar* p = s_pPendingConVars; p; p = p->m_pNextPending)
		if (!_stricmp(p->m_pszName, pszName))
			return p;
	for (ConCommand* p = s_pCommands; p; p = p->m_pNextPending)
		if (!_stricmp(p->m_pszName, pszName))
			return p;
	return nullptr;
}

//-----------------------------------------------------------------------------
// Native plugins: refused on the client
//-----------------------------------------------------------------------------
bool PluginNative_Load(CafePluginRec* p, const wchar_t* path, const uint8_t* expectSha, uint32_t expectSize, char* err, uint32_t errCap)
{
	(void)p;
	(void)path;
	(void)expectSha;
	(void)expectSize;
	if (err && errCap)
		strncpy_s(err, errCap, "native plugins do not run on the S30 client", _TRUNCATE);
	return false;
}

void PluginNative_Unload(CafePluginRec* p)
{
	(void)p;
}

typedef void* (__fastcall* GetScriptInstanceFn_t)(void* pEntity);
static GetScriptInstanceFn_t v_GetScriptInstance = nullptr;

bool PluginScript_ArgsSupported(int32_t vm, const uint8_t* types, int argc)
{
	if ((vm != CAFE_VM_CLIENT && vm != CAFE_VM_UI) || argc < 0 || argc > CAFE_SCRIPT_ARGS_MAX || (argc && !types))
		return false;
	for (int i = 0; i < argc; ++i)
	{
		if (types[i] < CAFE_T_INT || types[i] > CAFE_T_ENT)
			return false;
		if (types[i] == CAFE_T_ENT && !v_GetScriptInstance)
			return false;
	}
	return true;
}

int32_t PluginScript_Call(int32_t vm, const char* name, const CafeScriptCallArg* args, int argc)
{
	if ((vm != CAFE_VM_CLIENT && vm != CAFE_VM_UI) || !name || !name[0] || argc < 0 || argc > CAFE_SCRIPT_ARGS_MAX || (argc && !args))
		return -11;
	void* const pVM = vm == CAFE_VM_UI ? S30ScriptRemote_UIVM() : S30ScriptRemote_ClientVM();
	if (!pVM)
		return -12;
	S30ScriptArg_t sv[CAFE_SCRIPT_ARGS_MAX];
	memset(sv, 0, sizeof(sv));
	for (int i = 0; i < argc; ++i)
	{
		switch (args[i].type)
		{
		case CAFE_T_INT:
			sv[i].eType = S30ScriptArg_t::INT;
			sv[i].nInt = args[i].i;
			break;
		case CAFE_T_FLOAT:
			sv[i].eType = S30ScriptArg_t::FLOAT;
			sv[i].flFloat = args[i].f;
			break;
		case CAFE_T_BOOL:
			sv[i].eType = S30ScriptArg_t::BOOL;
			sv[i].bBool = args[i].i != 0;
			break;
		case CAFE_T_STRING:
			sv[i].eType = S30ScriptArg_t::STRING;
			sv[i].pszString = args[i].str ? args[i].str : "";
			break;
		case CAFE_T_VECTOR:
			sv[i].eType = S30ScriptArg_t::VECTOR;
			sv[i].vec[0] = args[i].vec[0];
			sv[i].vec[1] = args[i].vec[1];
			sv[i].vec[2] = args[i].vec[2];
			break;
		case CAFE_T_ENT:
			sv[i].eType = S30ScriptArg_t::ENT;
			sv[i].nEnt = args[i].ent;
			break;
		default:
			return -11;
		}
	}
	return S30ScriptRemote_Call(pVM, name, sv, argc);
}

int32_t PluginNative_Call(CafePluginRec* p, int cb, int32_t a, int32_t b, int32_t c, bool* invoked)
{
	(void)p;
	(void)cb;
	(void)a;
	(void)b;
	(void)c;
	if (invoked)
		*invoked = false;
	return CAFE_ERR;
}

//-----------------------------------------------------------------------------
// Client entity ops and S30 script value support
//-----------------------------------------------------------------------------
// S30 client C_BaseEntity fields (RecvTable prop offsets 0x324 / 0x334, abs origin 0x16C).
static const uintptr_t kEntOffHandle = 0x08;
static const uintptr_t kEntOffAbsOrigin = 0x16C;
static const uintptr_t kEntOffHealth = 0x324;
static const uintptr_t kEntOffTeam = 0x334;
static const uintptr_t kS30LocalPlayerValueRva = 0x4009578;
static const uint64_t kSqObjectMask = 0x1FFFFFFFFFFFULL;
static const uint64_t kSqRefCounted = 0x4800000000000000ULL;
static const uint64_t kSqTypeNull = 2;
static const int kSqInstanceEntity = 0x50;
static const int kSqRefCount = 0x10;
static const int kSqValueSharedState = 0x14;
static const uint64_t kSqTypeVector = 9;
static const uint64_t kSqTypeVectorTag = 9ULL << 59;
static const uintptr_t kSqSharedSlabs = 0x4320;

static const char* const s_pszPatternThrowError =
	"40 53 48 83 EC 20 0F B6 41 14 48 8B D9 48 8D 0D ?? ?? ?? ?? 41 B8 FF FF FF FF";
static const char* const s_pszPatternCreateVector =
	"48 89 5C 24 08 57 48 83 EC 20 48 8D 99 20 43 00 00 48 8B FA 83 7B 10 FF";
static const char* const s_pszPatternGetScriptInstance =
	"48 89 5C 24 08 57 48 83 EC 20 80 B9 C0 00 00 00 00 48 8B F9 75 ?? 48 8B 01 FF 90 A0 04 00 00 48 8B CF 48 8B D8 E8";

typedef uint32_t (__fastcall* CreateVectorFn_t)(void* pSharedState, const float* pxyz);

static uintptr_t* const* s_ppSharedStates = nullptr;
static CreateVectorFn_t v_CreateVector = nullptr;
static bool s_bScriptSupportResolved = false;

static void Plugins_ResolveScriptSupport(void)
{
	if (s_bScriptSupportResolved)
		return;
	s_bScriptSupportResolved = true;
	int nMatches = 0;
	const uint8_t* const pThrow = S30Pattern_FindUnique(s_pszPatternThrowError, &nMatches);
	if (pThrow)
		s_ppSharedStates = reinterpret_cast<uintptr_t* const*>(pThrow + 0x14 + *reinterpret_cast<const int32_t*>(pThrow + 0x10));
	v_CreateVector = reinterpret_cast<CreateVectorFn_t>(S30Pattern_FindUnique(s_pszPatternCreateVector, &nMatches));
	v_GetScriptInstance = reinterpret_cast<GetScriptInstanceFn_t>(S30Pattern_FindUnique(s_pszPatternGetScriptInstance, &nMatches));
	if (!s_ppSharedStates || !v_CreateVector || !v_GetScriptInstance)
	{
		S30Log("[PLUGIN] script value support unresolved (states %p createvec %p scriptinst %p)\n",
			static_cast<const void*>(s_ppSharedStates), reinterpret_cast<const void*>(v_CreateVector),
			reinterpret_cast<const void*>(v_GetScriptInstance));
	}
}

static uint32_t Client_LocalPlayer(void)
{
	uint8_t* const pEnt = reinterpret_cast<uint8_t*>(S30ClassVar_LocalPlayer());
	if (!pEnt)
		return 0;
	const uint32_t nHandle = *reinterpret_cast<const uint32_t*>(pEnt + kEntOffHandle);
	if (nHandle == 0 || nHandle == 0xFFFFFFFFu)
		return 0;
	if (S30Entity_FromHandle(nHandle) != pEnt)
		return 0;
	return nHandle;
}

static int32_t Client_EntValid(uint32_t ent)
{
	return S30Entity_FromHandle(ent) ? 1 : 0;
}

static int32_t Client_EntHealth(uint32_t ent)
{
	const uint8_t* const pEnt = S30Entity_FromHandle(ent);
	if (!pEnt)
		return CAFE_NOTFOUND;
	return *reinterpret_cast<const int32_t*>(pEnt + kEntOffHealth);
}

static int32_t Client_EntTeam(uint32_t ent)
{
	const uint8_t* const pEnt = S30Entity_FromHandle(ent);
	if (!pEnt)
		return CAFE_NOTFOUND;
	return *reinterpret_cast<const int32_t*>(pEnt + kEntOffTeam);
}

static int32_t Client_EntOrigin(uint32_t ent, float* out, uint32_t outBytes)
{
	if (outBytes != 12 || !out)
		return CAFE_BADARG;
	const uint8_t* const pEnt = S30Entity_FromHandle(ent);
	if (!pEnt)
		return CAFE_NOTFOUND;
	float org[3];
	memcpy(org, pEnt + kEntOffAbsOrigin, sizeof(org));
	if (!std::isfinite(org[0]) || !std::isfinite(org[1]) || !std::isfinite(org[2]))
		return CAFE_ERR;
	memcpy(out, org, sizeof(org));
	return CAFE_OK;
}

static const CafeClientOps s_clientOps =
{
	Client_LocalPlayer,
	Client_EntValid,
	Client_EntHealth,
	Client_EntTeam,
	Client_EntOrigin
};

static bool Sq_ReadVectorArg(HSQUIRRELVM_S30 v, int nArg, float out[3])
{
	if (!v || !s_ppSharedStates)
		return false;
	const uint64_t nValue = S30Sq_RawArg(v, nArg);
	if ((nValue >> 59) != kSqTypeVector)
		return false;
	const uint8_t* const pState = reinterpret_cast<const uint8_t*>(s_ppSharedStates[(nValue >> 56) & 7]);
	if (!pState)
		return false;
	const uint8_t* const* const pSlabs = *reinterpret_cast<const uint8_t* const* const*>(pState + kSqSharedSlabs);
	if (!pSlabs)
		return false;
	const uint32_t nIndex = static_cast<uint32_t>(nValue);
	const uint8_t* const pSlab = pSlabs[nIndex >> 7];
	if (!pSlab)
		return false;
	memcpy(out, pSlab + 16 * (nIndex & 0x7F), 3 * sizeof(float));
	return true;
}

static int64_t Sq_ReturnVector(HSQUIRRELVM_S30 v, float x, float y, float z)
{
	if (!v || !s_ppSharedStates || !v_CreateVector)
		return S30Sq_ReturnRaw(v, kSqTypeNull << 59);
	const uint8_t nShared = *reinterpret_cast<const uint8_t*>(static_cast<const uint8_t*>(v) + kSqValueSharedState);
	void* const pState = s_ppSharedStates[nShared & 7];
	if (!pState)
		return S30Sq_ReturnRaw(v, kSqTypeNull << 59);
	const float xyz[3] = { x, y, z };
	const uint32_t nSlot = v_CreateVector(pState, xyz);
	const uint64_t nValue = kSqTypeVectorTag | (static_cast<uint64_t>(nShared & 7) << 56) | static_cast<uint64_t>(nSlot);
	return S30Sq_ReturnRaw(v, nValue);
}

static uint32_t Sq_ReadEntityArg(HSQUIRRELVM_S30 v, int nArg)
{
	if (!v)
		return 0;
	const uint64_t nValue = S30Sq_RawArg(v, nArg);
	if ((nValue >> 59) == kSqTypeNull)
		return 0;
	const uint64_t nLocal = *reinterpret_cast<const uint64_t*>(S30Image_Base() + kS30LocalPlayerValueRva);
	if (!nLocal || (nValue >> 59) != (nLocal >> 59))
		return 0;
	const uintptr_t pInstance = static_cast<uintptr_t>((nValue & kSqObjectMask) << 3);
	if (!pInstance)
		return 0;
	const uintptr_t pEnt = *reinterpret_cast<const uintptr_t*>(pInstance + kSqInstanceEntity);
	if (!pEnt)
		return 0;
	const uint32_t nHandle = *reinterpret_cast<const uint32_t*>(pEnt + kEntOffHandle);
	if (S30Entity_FromHandle(nHandle) != reinterpret_cast<const uint8_t*>(pEnt))
		return 0;
	return nHandle;
}

static int64_t Sq_ReturnEntity(HSQUIRRELVM_S30 v, uint32_t nHandle)
{
	if (!v || nHandle == 0 || nHandle == 0xFFFFFFFFu || !v_GetScriptInstance)
		return S30Sq_ReturnRaw(v, kSqTypeNull << 59);
	uint8_t* const pEnt = S30Entity_FromHandle(nHandle);
	if (!pEnt || !pEnt[0xC0])
	{
		static bool s_bLoggedNoScript = false;
		if (!s_bLoggedNoScript)
		{
			s_bLoggedNoScript = true;
			S30Log("[PLUGIN] ret_ent: entity has no script instance; returning null\n");
		}
		return S30Sq_ReturnRaw(v, kSqTypeNull << 59);
	}
	const uint64_t* const pValue = reinterpret_cast<const uint64_t*>(v_GetScriptInstance(pEnt));
	if (!pValue || !*pValue)
		return S30Sq_ReturnRaw(v, kSqTypeNull << 59);
	const uint64_t nTagged = *pValue;
	if (nTagged >= kSqRefCounted)
	{
		const uintptr_t pInstance = static_cast<uintptr_t>((nTagged & kSqObjectMask) << 3);
		if (pInstance)
			++*reinterpret_cast<uint32_t*>(pInstance + kSqRefCount);
	}
	return S30Sq_ReturnRaw(v, nTagged);
}

//-----------------------------------------------------------------------------
// Script natives
//-----------------------------------------------------------------------------
static const int kSlots = 1024;

struct NativeSlot_t
{
	bool used;
	bool added;
	CafePluginRec* plugin;
	int32_t fnId;
	int32_t retType;
	int argc;
	uint8_t types[CAFE_SCRIPT_ARGS_MAX];
	char scriptName[96];
	char params[160];
	char retName[16];
};

static NativeSlot_t s_slots[3][kSlots];
static S30NativeFn_t s_thunks[3][kSlots];
static CafeScriptArgs* s_pActive = nullptr;
static CafeScriptArgs s_directArgs;
static int s_nDirectBusy = 0;

static int64_t Natives_Invoke(HSQUIRRELVM_S30 v, int vm, int index);

template<int Vm, int Slot>
struct NativeThunk_t
{
	static int64_t Fn(HSQUIRRELVM_S30 v) { return Natives_Invoke(v, Vm, Slot); }
};

template<int Vm, size_t... I>
static void Natives_FillThunks(std::index_sequence<I...>)
{
	S30NativeFn_t fns[] = { &NativeThunk_t<Vm, static_cast<int>(I)>::Fn... };
	for (size_t i = 0; i < sizeof...(I); ++i)
		s_thunks[Vm][i] = fns[i];
}

static void Natives_InitThunks(void)
{
	static bool s_bDone = false;
	if (s_bDone)
		return;
	s_bDone = true;
	Natives_FillThunks<CAFE_VM_CLIENT>(std::make_index_sequence<kSlots>{});
	Natives_FillThunks<CAFE_VM_UI>(std::make_index_sequence<kSlots>{});
}

static const char* Natives_TypeName(int t)
{
	switch (t)
	{
	case CAFE_T_INT: return "int";
	case CAFE_T_FLOAT: return "float";
	case CAFE_T_BOOL: return "bool";
	case CAFE_T_STRING: return "string";
	case CAFE_T_VECTOR: return "vector";
	case CAFE_T_ENT: return "entity";
	default: return "void";
	}
}

static int64_t Natives_PushDefault(HSQUIRRELVM_S30 v, int ret)
{
	switch (ret)
	{
	case CAFE_T_INT: return S30Sq_ReturnInt(v, 0);
	case CAFE_T_FLOAT: return S30Sq_ReturnFloat(v, 0.f);
	case CAFE_T_BOOL: return S30Sq_ReturnBool(v, false);
	case CAFE_T_STRING: return S30Sq_ReturnString(v, "");
	case CAFE_T_VECTOR: return Sq_ReturnVector(v, 0.f, 0.f, 0.f);
	case CAFE_T_ENT: return S30Sq_ReturnRaw(v, kSqTypeNull << 59);
	default: return S30Sq_ReturnVoid(v);
	}
}

static int64_t Natives_PushRet(HSQUIRRELVM_S30 v, const CafeScriptArgs* args, int ret)
{
	if (!args || !args->hasRet)
		return Natives_PushDefault(v, ret);
	switch (ret)
	{
	case CAFE_T_INT: return S30Sq_ReturnInt(v, args->retInt);
	case CAFE_T_FLOAT: return S30Sq_ReturnFloat(v, args->retFlt);
	case CAFE_T_BOOL: return S30Sq_ReturnBool(v, args->retBool != 0);
	case CAFE_T_STRING:
	{
		char sz[CAFE_STRING_MAX];
		const uint32_t n = args->retStrLen < CAFE_STRING_MAX ? args->retStrLen : CAFE_STRING_MAX - 1;
		memcpy(sz, args->retStr, n);
		sz[n] = '\0';
		return S30Sq_ReturnString(v, sz);
	}
	case CAFE_T_VECTOR: return Sq_ReturnVector(v, args->retVec[0], args->retVec[1], args->retVec[2]);
	case CAFE_T_ENT: return Sq_ReturnEntity(v, args->retEnt);
	default: return S30Sq_ReturnVoid(v);
	}
}

bool PluginNatives_References(const CafePluginRec* p)
{
	if (!p)
		return false;
	for (int vm = 0; vm < 3; ++vm)
		for (int i = 0; i < kSlots; ++i)
			if (s_slots[vm][i].used && s_slots[vm][i].plugin == p)
				return true;
	return false;
}

void PluginNatives_Release(CafePluginRec* p)
{
	if (!p)
		return;
	for (int vm = 0; vm < 3; ++vm)
		for (int i = 0; i < kSlots; ++i)
			if (s_slots[vm][i].used && s_slots[vm][i].plugin == p)
			{
				s_slots[vm][i].used = false;
				s_slots[vm][i].plugin = nullptr;
			}
}

void PluginNatives_SetActive(CafeScriptArgs* args)
{
	s_pActive = args;
}

void PluginNatives_ClearActive(void)
{
	s_pActive = nullptr;
}

CafeScriptArgs* PluginNatives_Active(void)
{
	return s_pActive;
}

bool PluginNatives_TakeError(char* dst, uint32_t cap)
{
	if (!s_pActive || !s_pActive->hasError)
		return false;
	if (dst && cap)
		strncpy_s(dst, cap, s_pActive->err, _TRUNCATE);
	s_pActive->hasError = 0;
	s_pActive->err[0] = 0;
	return true;
}

// The native tables persist across VMs on S30: nothing to replay.
void PluginNatives_Replay(CSquirrelVM* s, int vm)
{
	(void)s;
	(void)vm;
}

void PluginNatives_BeginReplayPass(CSquirrelVM* s)
{
	(void)s;
}

void PluginNatives_Invalidate(int vm)
{
	(void)vm;
}

int32_t PluginNatives_Register(CafePluginRec* p, int32_t vm, const char* name, uint32_t nameLen, const uint8_t* types, uint32_t argc, int32_t ret, int32_t fnId)
{
	Natives_InitThunks();
	if (!p || vm < 0 || vm > 2 || !name || nameLen < 1 || nameLen > CAFE_NAME_MAX || argc > CAFE_SCRIPT_ARGS_MAX || (argc && !types))
		return CAFE_BADARG;
	for (uint32_t i = 0; i < nameLen; ++i)
	{
		const char c = name[i];
		if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_'))
			return CAFE_BADARG;
	}
	if (ret < CAFE_T_VOID || ret > CAFE_T_ENT)
		return CAFE_BADARG;
	for (uint32_t i = 0; i < argc; ++i)
		if (types[i] < CAFE_T_INT || types[i] > CAFE_T_ENT)
			return CAFE_BADARG;
	// The client has no SERVER VM; a server native is accepted and never runs here.
	if (vm == CAFE_VM_SERVER)
		return CAFE_OK;
	char visible[96];
	if (sprintf_s(visible, sizeof(visible), "%s_%s_%.*s", strcmp(p->tier, "engine") == 0 ? "engine" : "plugin", p->id, static_cast<int>(nameLen), name) <= 0)
		return CAFE_ERR;
	int nOwned = 0;
	for (int v = 0; v < 3; ++v)
		for (int i = 0; i < kSlots; ++i)
		{
			const NativeSlot_t& s = s_slots[v][i];
			if (v == vm && s.added && !strcmp(s.scriptName, visible) && s.used)
				return CAFE_ERR;
			if (s.used && s.plugin == p)
				++nOwned;
		}
	if (nOwned >= CAFE_OWN_MAX)
		return CAFE_FULL;
	// A name already added to the VM tables (a reload) keeps its trampoline.
	int index = -1;
	for (int i = 0; i < kSlots && index < 0; ++i)
		if (s_slots[vm][i].added && !s_slots[vm][i].used && !strcmp(s_slots[vm][i].scriptName, visible))
			index = i;
	for (int i = 0; i < kSlots && index < 0; ++i)
		if (!s_slots[vm][i].added)
			index = i;
	if (index < 0)
		return CAFE_FULL;
	NativeSlot_t& slot = s_slots[vm][index];
	char params[160] = "";
	size_t nUsed = 0;
	for (uint32_t i = 0; i < argc; ++i)
	{
		char piece[32];
		sprintf_s(piece, "%s%s a%u", i ? ", " : "", Natives_TypeName(types[i]), i);
		const size_t n = strlen(piece);
		if (nUsed + n >= sizeof(params))
			return CAFE_ERR;
		memcpy(params + nUsed, piece, n + 1);
		nUsed += n;
	}
	if (slot.added && (strcmp(slot.params, params) || slot.retType != ret))
		return CAFE_ERR;
	slot.used = true;
	slot.plugin = p;
	slot.fnId = fnId;
	slot.retType = ret;
	slot.argc = static_cast<int>(argc);
	memset(slot.types, 0, sizeof(slot.types));
	for (uint32_t i = 0; i < argc; ++i)
		slot.types[i] = types[i];
	if (!slot.added)
	{
		strncpy_s(slot.scriptName, visible, _TRUNCATE);
		strncpy_s(slot.params, params, _TRUNCATE);
		strncpy_s(slot.retName, Natives_TypeName(ret), _TRUNCATE);
		S30Natives_Add(vm == CAFE_VM_UI ? S30_VM_UI : S30_VM_CLIENT, slot.scriptName, slot.retName, slot.params, s_thunks[vm][index]);
		slot.added = true;
	}
	return CAFE_OK;
}

static bool Natives_ReadArgs(HSQUIRRELVM_S30 v, const NativeSlot_t& slot, CafeScriptArgs* args)
{
	if (S30Sq_ArgCount(v) < slot.argc)
		return false;
	args->fnId = slot.fnId;
	args->argc = slot.argc;
	args->retType = slot.retType;
	for (int i = 0; i < slot.argc; ++i)
	{
		const int nArg = i + 1;
		args->types[i] = slot.types[i];
		switch (slot.types[i])
		{
		case CAFE_T_INT:
			args->ints[i] = S30Sq_GetInt(v, nArg);
			break;
		case CAFE_T_FLOAT:
			args->flts[i] = S30Sq_GetFloat(v, nArg);
			break;
		case CAFE_T_BOOL:
			args->bools[i] = S30Sq_GetBool(v, nArg) ? 1 : 0;
			break;
		case CAFE_T_STRING:
		{
			const char* const psz = S30Sq_GetString(v, nArg);
			if (!psz)
				return false;
			uint32_t n = 0;
			while (psz[n] && n + 1 < CAFE_STRING_MAX)
				++n;
			memcpy(args->strs[i], psz, n);
			args->strs[i][n] = 0;
			args->strLen[i] = n;
			break;
		}
		case CAFE_T_VECTOR:
		{
			if (!Sq_ReadVectorArg(v, nArg, args->vecs[i]))
				return false;
			break;
		}
		case CAFE_T_ENT:
			args->ents[i] = Sq_ReadEntityArg(v, nArg);
			break;
		default:
			return false;
		}
	}
	return true;
}

static int64_t Natives_Invoke(HSQUIRRELVM_S30 v, int vm, int index)
{
	if (vm < 0 || vm > 2 || index < 0 || index >= kSlots)
		return S30Sq_ReturnVoid(v);
	NativeSlot_t& slot = s_slots[vm][index];
	if (!slot.used || !slot.plugin || slot.plugin->disabled || !PluginHost_IsMainThread())
		return Natives_PushDefault(v, slot.retType);
	const bool bNested = s_nDirectBusy != 0 || PluginHost_Depth(slot.plugin) > 0;
	CafeScriptArgs* args = bNested ? static_cast<CafeScriptArgs*>(malloc(sizeof(CafeScriptArgs))) : &s_directArgs;
	if (!args)
		return Natives_PushDefault(v, slot.retType);
	if (!bNested)
		s_nDirectBusy = 1;
	auto release = [&]() { if (bNested) free(args); else s_nDirectBusy = 0; };
	memset(args, 0, sizeof(*args));
	if (!Natives_ReadArgs(v, slot, args))
	{
		release();
		return S30Sq_Error(v, "wrong type for parameter");
	}
	args->vm = vm;
	CafePluginRec* const pPlugin = slot.plugin;
	const int ret = slot.retType;
	if (PluginHost_Depth(pPlugin) > 0)
	{
		if (!PluginHost_QueueNative(pPlugin, vm, slot.fnId, args))
			release();
		return Natives_PushDefault(v, ret);
	}
	CafeScriptArgs* const pPrevActive = PluginNatives_Active();
	PluginNatives_SetActive(args);
	PluginHost_CallNoDrain(pPlugin, CAFE_CB_NATIVE, vm, slot.fnId);
	char err[256] = "";
	const bool bErr = PluginNatives_TakeError(err, sizeof(err));
	int64_t nResult;
	if (pPlugin->disabled)
		nResult = Natives_PushDefault(v, ret);
	else if (bErr)
		nResult = S30Sq_Error(v, "%s", err[0] ? err : "script error");
	else
		nResult = Natives_PushRet(v, args, ret);
	PluginNatives_SetActive(pPrevActive);
	release();
	PluginHost_Drain(pPlugin);
	return nResult;
}

//-----------------------------------------------------------------------------
// Plugin messages to and from the dedi ('PLG1' frames on net_ScriptMessage)
//-----------------------------------------------------------------------------
static const uint32_t kNetMagic = 0x31474C50u;
static const int kNetQueue = 256;
static const double kNetRate = 64.0;
static const double kNetCap = 128.0;

struct NetFrame_t
{
	uint32_t idHash;
	uint32_t prefix;
	uint16_t len;
	uint8_t data[CAFE_NET_MAX];
};

struct NetBucket_t
{
	double tokens = 0.0;
	ULONGLONG lastMs = 0;
	bool init = false;
};

static SRWLOCK s_netLock = SRWLOCK_INIT;
static NetFrame_t* s_pNetQueue = nullptr;
static int s_nNetHead = 0;
static int s_nNetCount = 0;
static NetBucket_t s_inBucket;
static NetBucket_t s_outBucket;
static const uint8_t* s_pNetRead = nullptr;
static uint32_t s_nNetRead = 0;
static volatile LONG s_nNetDrops = 0;

static bool Net_Take(NetBucket_t& b)
{
	const ULONGLONG now = GetTickCount64();
	if (!b.init)
	{
		b.init = true;
		b.tokens = kNetCap;
		b.lastMs = now;
	}
	ULONGLONG dt = now >= b.lastMs ? now - b.lastMs : 0;
	if (dt > 10000)
		dt = 10000;
	b.lastMs = now;
	b.tokens = (std::min)(kNetCap, b.tokens + static_cast<double>(dt) / 1000.0 * kNetRate);
	if (b.tokens < 1.0)
		return false;
	b.tokens -= 1.0;
	return true;
}

static void Net_Drop(void)
{
	const LONG n = InterlockedIncrement(&s_nNetDrops);
	if (n <= 4 || n % 256 == 0)
		S30Log("[PLUGIN] net frames dropped: %ld\n", n);
}

void S30PluginNet_OnFrame(const uint8_t* pFrame, uint32_t nBytes)
{
	if (!pFrame || nBytes < 14)
		return;
	uint32_t magic = 0, idHash = 0, prefix = 0;
	uint16_t inner = 0;
	memcpy(&magic, pFrame, 4);
	if (magic != kNetMagic)
		return;
	memcpy(&idHash, pFrame + 4, 4);
	memcpy(&prefix, pFrame + 8, 4);
	memcpy(&inner, pFrame + 12, 2);
	if (static_cast<uint32_t>(inner) + 14u != nBytes || inner > CAFE_NET_MAX || !s_pNetQueue)
	{
		Net_Drop();
		return;
	}
	AcquireSRWLockExclusive(&s_netLock);
	if (!Net_Take(s_inBucket) || s_nNetCount >= kNetQueue)
	{
		ReleaseSRWLockExclusive(&s_netLock);
		Net_Drop();
		return;
	}
	NetFrame_t& f = s_pNetQueue[(s_nNetHead + s_nNetCount) % kNetQueue];
	f.idHash = idHash;
	f.prefix = prefix;
	f.len = inner;
	if (inner)
		memcpy(f.data, pFrame + 14, inner);
	++s_nNetCount;
	ReleaseSRWLockExclusive(&s_netLock);
}

static void Net_Drain(void)
{
	for (int n = 0; n < kNetQueue; ++n)
	{
		NetFrame_t local;
		AcquireSRWLockExclusive(&s_netLock);
		if (s_nNetCount <= 0)
		{
			ReleaseSRWLockExclusive(&s_netLock);
			return;
		}
		local = s_pNetQueue[s_nNetHead];
		s_nNetHead = (s_nNetHead + 1) % kNetQueue;
		--s_nNetCount;
		ReleaseSRWLockExclusive(&s_netLock);
		CafePluginRec* const p = PluginHost_FindNet(local.idHash, local.prefix);
		if (!p)
		{
			Net_Drop();
			continue;
		}
		s_pNetRead = local.data;
		s_nNetRead = local.len;
		PluginHost_Call(p, CAFE_CB_NET, -1, 0);
		s_pNetRead = nullptr;
		s_nNetRead = 0;
	}
}

static int32_t Net_Read(void* buf, uint32_t cap)
{
	if (!s_pNetRead && !s_nNetRead)
		return 0;
	if (cap == 0)
		return static_cast<int32_t>(s_nNetRead);
	if (!buf || cap < s_nNetRead)
		return CAFE_ERR;
	if (s_nNetRead)
		memcpy(buf, s_pNetRead, s_nNetRead);
	return static_cast<int32_t>(s_nNetRead);
}

static int32_t Net_Send(int32_t slot, const void* data, uint32_t len)
{
	(void)slot;
	if (len > CAFE_NET_MAX || (len && !data))
		return CAFE_BADARG;
	CafePluginRec* const p = PluginHost_Current();
	if (!p)
		return CAFE_DENIED;
	if (!Net_Take(s_outBucket))
		return CAFE_FULL;
	uint8_t frame[14 + CAFE_NET_MAX];
	const uint32_t idHash = PluginHost_Fnv1a32(p->id);
	const uint32_t prefix = PluginHost_ArtifactPrefix(p->sha);
	const uint16_t inner = static_cast<uint16_t>(len);
	memcpy(frame, &kNetMagic, 4);
	memcpy(frame + 4, &idHash, 4);
	memcpy(frame + 8, &prefix, 4);
	memcpy(frame + 12, &inner, 2);
	if (len)
		memcpy(frame + 14, data, len);
	const uint32_t nFrame = 14u + len;
	// S3 net_ScriptMessage (68), untyped: [1 0][16 byte length][frame]
	uint8_t msg[14 + CAFE_NET_MAX + 8];
	S30BitWriter_t w(msg, sizeof(msg));
	w.Write(68, 7);
	w.Write(0, 1);
	w.Write(nFrame, 16);
	for (uint32_t b = 0; b < nFrame; ++b)
		w.Write(frame[b], 8);
	if (w.m_bOverflow || !S30Netchan_QueueC2S(msg, w.m_nPos, 1, 0))
		return CAFE_FULL;
	return CAFE_OK;
}

static void Net_Reset(void)
{
	AcquireSRWLockExclusive(&s_netLock);
	s_nNetHead = 0;
	s_nNetCount = 0;
	ReleaseSRWLockExclusive(&s_netLock);
}

//-----------------------------------------------------------------------------
// Frames and levels
//-----------------------------------------------------------------------------
static const char* const s_pszPatternHostRunFrame =
	"48 8B C4 48 89 58 18 48 89 70 20 F3 0F 11 48 10 F2 0F 11 40 08 57 41 54 41 55 41 56 41 57 48 81 EC D0 05 00 00";
typedef double (*HostRunFrame_t)(double flTime, float flFrameTime);
static HostRunFrame_t v_HostRunFrame = nullptr;
static bool s_bLevelActive = false;

static double h_HostRunFrame(double flTime, float flFrameTime)
{
	if (GetCurrentThreadId() != s_dwMainThread)
		return v_HostRunFrame(flTime, flFrameTime);
	S30FrameWatchdog_FrameBegin();
	const double flResult = v_HostRunFrame(flTime, flFrameTime);
	S30FrameWatchdog_FrameEnd();
	Plugins_FlushConVars();
	std::vector<std::vector<std::string>> commands;
	AcquireSRWLockExclusive(&s_commandLock);
	commands.swap(s_commandQueue);
	ReleaseSRWLockExclusive(&s_commandLock);
	for (const std::vector<std::string>& args : commands)
		Plugins_RunCommand(args);
	ModScriptNatives_FrameTick();
	PluginHost_BeginFrame();
	Net_Drain();
	PluginHost_OnFrame();
	return flResult;
}

void S30Plugins_OnClientVmStart(void)
{
	S30SceneView_OnClientVmStart();
	if (!s_bInstalled || GetCurrentThreadId() != s_dwMainThread)
		return;
	if (s_bLevelActive)
		PluginHost_OnLevelShutdown();
	Net_Reset();
	PluginHost_OnLevelInit();
	s_bLevelActive = true;
}

bool S30Plugins_Install(void)
{
	if (s_bInstalled)
		return true;
	s_dwMainThread = GetCurrentThreadId();
	Plugins_ResolveScriptSupport();
	PluginHost_SetClientOps(&s_clientOps);
	PluginHost_SetAllowHost(S30NetGuard_AllowModHost);
	s_pNetQueue = new NetFrame_t[kNetQueue];
	PluginHost_SetNetOps(Net_Send, Net_Read, Net_Reset, nullptr);
	s_bInstalled = true;
	for (ConCommand* p = s_pCommands; p; p = p->m_pNextPending)
		Plugins_RegisterCommand(p);

	int nMatches = 0;
	v_HostRunFrame = reinterpret_cast<HostRunFrame_t>(S30Pattern_FindUnique(s_pszPatternHostRunFrame, &nMatches));
	if (v_HostRunFrame)
	{
		DetourTransactionBegin();
		DetourUpdateThread(GetCurrentThread());
		DetourAttach(&reinterpret_cast<PVOID&>(v_HostRunFrame), h_HostRunFrame);
		if (DetourTransactionCommit() != NO_ERROR)
			v_HostRunFrame = nullptr;
	}
	if (!v_HostRunFrame)
		S30Log("[PLUGIN] host frame unresolved (%d) -- plugin frame and net callbacks do not run\n", nMatches);
	PluginHost_Init(CAFE_REALM_CLIENT);
	{
		static wchar_t s_engineRoot[1024];
		const std::string& rootA = S30Mods_InstallRoot();
		s_engineRoot[0] = 0;
		MultiByteToWideChar(CP_ACP, 0, rootA.c_str(), -1, s_engineRoot, 1024);
		const uintptr_t exeBase = S30Image_Base();
		const IMAGE_DOS_HEADER* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(exeBase);
		const IMAGE_NT_HEADERS* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(exeBase + dos->e_lfanew);
		EngineModHostOps_t ops;
		ops.product = FLOWSTATE_ENGINE_PRODUCT_CLIENT;
		ops.exeTimestamp = nt->FileHeader.TimeDateStamp;
		ops.sdkVersion = "r5flowstate-s30-1";
		ops.moduleBase = reinterpret_cast<void*>(exeBase);
		ops.moduleSize = nt->OptionalHeader.SizeOfImage;
		ops.entityResolve = reinterpret_cast<void* (*)(uint32_t)>(&S30Entity_FromHandle);
		ops.installRoot = s_engineRoot;
		EngineMods_SetOps(&ops);
		if (v_HostRunFrame)
			EngineModHooks_NoteSdkFunction("Host_RunFrame", reinterpret_cast<void*>(v_HostRunFrame));
		if (v_GetScriptInstance)
			EngineModHooks_NoteSdkFunction("CBaseEntity_GetScriptInstance", reinterpret_cast<void*>(v_GetScriptInstance));
		std::vector<std::pair<std::string, std::string>> modDirs;
		S30Mods_EngineDirs(modDirs);
		std::vector<EngineModDir_t> dirs;
		for (const auto& d : modDirs)
		{
			EngineModDir_t e;
			e.modId = d.first;
			e.basePath = d.second;
			dirs.push_back(e);
		}
		EngineMods_Load(dirs.empty() ? nullptr : dirs.data(), static_cast<int>(dirs.size()));
		S30Mods_RebuildAttestation();
	}
	return true;
}

void S30Plugins_Shutdown(void)
{
	if (!s_bInstalled)
		return;
	if (s_dwMainThread && GetCurrentThreadId() != s_dwMainThread)
		return;
	s_bInstalled = false;
	PluginHost_Shutdown();
}
