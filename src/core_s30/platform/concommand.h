#ifndef CORE_S30_CONCOMMAND_H
#define CORE_S30_CONCOMMAND_H
//=============================================================================//
//
// Purpose: S30 ICvar access and engine ConCommand registration.
//
//=============================================================================//
#include <string>

// Resolves g_pCVar and the ConCommand template. Call once (early init).
bool S30ConCommand_Init(void);
// True once the engine's static commands are registered (ICvar usable).
bool S30ConCommand_IsReady(void);
// Registers every SDK command (sdk_commands_s30) as an engine ConCommand, so
// binds, cfg files and the engine console see them. Idempotent; returns the
// number registered by this call.
int S30ConCommand_RegisterSdkCommands(void);
// S30 FCVAR_* bits, read off the engine's own static convars: "developer"
// (DEVELOPMENTONLY), "mouse_sensitivity" (0x80, ARCHIVE), "cl_fovScale"
// (0x41000200, ARCHIVE_PLAYERPROFILE 1 << 24).
enum S30ConVarFlags_e : int
{
	S30_FCVAR_DEVELOPMENTONLY = 1 << 1,
	S30_FCVAR_CLIENTDLL = 1 << 3,
	S30_FCVAR_HIDDEN = 1 << 4,
	S30_FCVAR_ARCHIVE = 1 << 7,
	S30_FCVAR_RELEASE = 1 << 19,
	S30_FCVAR_ARCHIVE_PLAYERPROFILE = 1 << 24,
};

// Unregisters one command or convar the SDK registered; false when not found.
bool S30ConCommand_Unregister(const char* pszName);
// Registers a client ConVar the engine lacks (FCVAR_RELEASE | FCVAR_CLIENTDLL), built
// like the engine's static ones. The strings must outlive the process. False when the
// name exists or the layout is unresolved.
bool S30ConCommand_RegisterConVar(const char* pszName, const char* pszDefault, const char* pszHelp);
// Routes the engine's `connect <host[:port]>` through the S3 bridge handshake.
bool S30ConCommand_WrapConnect(void);
// Points an engine ConCommand at pfnCallback (called with the CCommand); the
// engine's own handler no longer runs. False when the command is not found.
bool S30ConCommand_ReplaceCallback(const char* pszName, void (*pfnCallback)(const unsigned char* pCommand));

struct S30ConCommandInfo_t
{
	const char* pszName;
	const char* pszHelp;
	const char* pszUsage;
	int nFlags;
	bool bConVar;
	const char* pszValue;   // ConVars only
	const char* pszDefault; // ConVars only
};
// Visits every registered command and convar until pfnVisit returns false.
// Returns the number visited (0 when ICvar is not ready).
typedef bool (*S30ConCommandVisit_t)(const S30ConCommandInfo_t& info, void* pUser);
int S30ConCommand_VisitAll(S30ConCommandVisit_t pfnVisit, void* pUser);
bool S30ConCommand_GetInfo(const char* pszName, S30ConCommandInfo_t& info);

// ICvar lookups (null when not found or not ready).
void* S30ConCommand_FindCommandBase(const char* pszName);
// A convar's current string value; null when not found or not ready.
const char* S30ConCommand_GetString(const char* pszName);
// Points a convar's default at pszDefault (must outlive the process); the value is unchanged.
bool S30ConCommand_SetDefault(const char* pszName, const char* pszDefault);
// A convar's float value slot, the one engine code reads; null when not found or not ready.
float* S30ConCommand_GetFloatSlot(const char* pszName);
// Flags of a command/convar, -1 if not found.
int S30ConCommand_GetFlags(const char* pszName);
// Sets one command/convar's flags to nFlags; returns the old flags, -1 if not found.
// Engine thread, or before the engine reads that var's flags.
int S30ConCommand_SetFlags(const char* pszName, int nFlags);
// Clears nClear in one command/convar's flags; returns the old flags, -1 if not found.
int S30ConCommand_ClearFlags(const char* pszName, int nClear);
// Clears FCVAR_DEVELOPMENTONLY and FCVAR_HIDDEN on every registered command and
// convar (the S21 SDK does this under -devsdk). Returns the number changed.
int S30ConCommand_UnlockDevelopmentOnly(void);

// Sets an existing convar's min/max; the engine clamps every later set. False when not found.
bool S30ConCommand_SetBounds(const char* pszName, float flMin, float flMax);

// Like S30ConCommand_RegisterConVar with caller flags and bounds; heap owned, so no
// fixed slot count. The name/default/help strings must outlive the process.
bool S30ConCommand_RegisterConVarEx(const char* pszName, const char* pszDefault, const char* pszHelp, int nFlags,
	bool bHasMin, float flMin, bool bHasMax, float flMax);

// The engine executes settings.cfg/profile.cfg near the end of Host_Init; a late
// registered archive convar can miss that pass. These read the saved files once and
// re-apply saved values for exactly the convars registered while tracking was on.
void S30ConCommand_LoadSavedConfig(void);
bool S30ConCommand_GetSavedValue(const char* pszName, bool bProfile, std::string& out);
void S30ConCommand_BeginLateTracking(void);
void S30ConCommand_RestoreLateArchiveValues(void);

#endif // CORE_S30_CONCOMMAND_H
