#pragma once

#include <stdint.h>
#include "cafe_plugin/cafe_plugin.h"

enum
{
	CAFE_CAP_LOG      = 1 << 0,
	CAFE_CAP_CONVARS  = 1 << 1,
	CAFE_CAP_SCRIPT   = 1 << 2,
	CAFE_CAP_EVENTS   = 1 << 3,
	CAFE_CAP_USERCMD  = 1 << 4,
	CAFE_CAP_ENTITIES = 1 << 5,
	CAFE_CAP_NET      = 1 << 6,
	CAFE_CAP_STORAGE  = 1 << 7,
	CAFE_CAP_FILES    = 1 << 8,
	CAFE_CAP_TIMERS   = 1 << 9,
	CAFE_CAP_HTTP     = 1 << 10
};

#define CAFE_HTTP_TIMES_MAX 30
#define CAFE_HTTP_WINDOW_SEC 60.0

enum
{
	CAFE_CB_INIT = 0,
	CAFE_CB_SHUTDOWN,
	CAFE_CB_LEVEL_INIT,
	CAFE_CB_LEVEL_SHUTDOWN,
	CAFE_CB_FRAME,
	CAFE_CB_CONNECT,
	CAFE_CB_DISCONNECT,
	CAFE_CB_CHAT,
	CAFE_CB_USERCMD,
	CAFE_CB_NET,
	CAFE_CB_NATIVE,
	CAFE_CB_COMMAND,
	CAFE_CB_TIMER,
	CAFE_CB_HTTP,
	CAFE_CB_PLAYER_SPAWNED,
	CAFE_CB_PLAYER_KILLED,
	CAFE_CB_DAMAGE,
	CAFE_CB_PLUGIN_MSG,
	CAFE_CB_COUNT
};

enum
{
	CAFE_SRC_SIGNED = 0,
	CAFE_SRC_DEV,
	CAFE_SRC_OPERATOR,
	CAFE_SRC_COMMUNITY
};

enum
{
	CAFE_CTX_NONE = 0,
	CAFE_CTX_INIT,
	CAFE_CTX_NATIVE,
	CAFE_CTX_COMMAND,
	CAFE_CTX_CHAT,
	CAFE_CTX_USERCMD,
	CAFE_CTX_NET,
	CAFE_CTX_HTTP,
	CAFE_CTX_PLUGIN_MSG
};

#define CAFE_PLUGIN_MAX 64
#define CAFE_OWN_MAX    32
#define CAFE_QUEUE_MAX  8
#define CAFE_SCRIPT_QUEUE_MAX 64
#define CAFE_SCRIPT_CALL_NAME_MAX 128

// Script event ids, in CAFE_CB_PLAYER_SPAWNED.. order.
enum
{
	CAFE_EVENT_PLAYER_SPAWNED = 0,
	CAFE_EVENT_PLAYER_KILLED,
	CAFE_EVENT_DAMAGE
};

class ConVar;
class ConCommand;
class ICommandCallback;

struct CafeQueueSlot
{
	uint8_t cb;
	int32_t a;
	int32_t b;
	int32_t c;
	uint16_t textLen;
	char text[1024];
	void* blob;
};

struct CafeScriptCallArg
{
	uint8_t type;
	int32_t i;
	float f;
	uint32_t ent;
	float vec[3];
	char* str;
	uint32_t strLen;
};

struct CafeScriptCall
{
	int32_t vm;
	char name[CAFE_SCRIPT_CALL_NAME_MAX];
	int argc;
	CafeScriptCallArg args[CAFE_SCRIPT_ARGS_MAX];
};

struct CafePluginMsg
{
	char from[33];
	int32_t fromHandle;
	uint32_t len;
	uint8_t data[CAFE_PLUGIN_MSG_MAX];
};

struct CafePluginRec
{
	char id[33];
	char version[24];
	char tier[8];
	char realm[8];
	char shaHex[65];
	char sha8[9];
	uint8_t sha[32];
	uint32_t artifactSize;
	uint32_t caps;
	uint8_t source;
	uint8_t firstParty;
	uint8_t disabled;
	uint8_t inited;
	int32_t api;
	int depth;
	uint8_t draining;
	uint64_t calls;
	uint64_t instructions;
	double ms;
	int64_t frameTicks;
	int64_t callStart;
	uint8_t budgetCall;
	double logWindow;
	int logCount;
	uint32_t storageUsed;
	uint32_t filesUsed;
	uint32_t filesCount;

	char hosts[CAFE_HOSTS_MAX][64];
	int nHosts;

	char headerName[CAFE_HTTP_MAX][65];
	char headerValue[CAFE_HTTP_MAX][1025];
	int nHeaders;

	uint64_t fileBudgetLastMs;
	double fileBudgetBytes;

	double timerDue[CAFE_TIMER_MAX];
	uint8_t timerArmed[CAFE_TIMER_MAX];
	uint8_t timerRepeat[CAFE_TIMER_MAX];
	int32_t timerMs[CAFE_TIMER_MAX];
	uint32_t timerGen[CAFE_TIMER_MAX];

	uint8_t httpState[CAFE_HTTP_MAX];
	int32_t httpStatus[CAFE_HTTP_MAX];
	uint8_t* httpBody[CAFE_HTTP_MAX];
	uint32_t httpBodyLen[CAFE_HTTP_MAX];
	double httpTimes[CAFE_HTTP_TIMES_MAX];
	int httpTimeHead;
	int httpTimeCount;

	int nConvars;
	ConVar* convars[CAFE_OWN_MAX];
	char* cvarName[CAFE_OWN_MAX];
	char* cvarDef[CAFE_OWN_MAX];
	char* cvarHelp[CAFE_OWN_MAX];

	int nCmds;
	ConCommand* cmds[CAFE_OWN_MAX];
	ICommandCallback* cmdObj[CAFE_OWN_MAX];
	int32_t cmdId[CAFE_OWN_MAX];
	char* cmdName[CAFE_OWN_MAX];
	char* cmdHelp[CAFE_OWN_MAX];

	void* nativeMod;
	CafePlugin native;
	char crashLine[48];
	uint32_t crashLineLen;

	uint8_t* wasmBytes;
	uint32_t wasmSize;
	void* wasmMod;
	void* wasmInst;
	void* wasmEnv;
	void* wasmFn[CAFE_CB_COUNT];
	void* wasmInitialize;

	int qHead;
	int qCount;
	CafeQueueSlot q[CAFE_QUEUE_MAX];

	int scriptStaged;
	CafeScriptCallArg scriptArgs[CAFE_SCRIPT_ARGS_MAX];
	CafeScriptCall* scriptCalls[CAFE_SCRIPT_QUEUE_MAX];
	int scriptCallHead;
	int scriptCallCount;
	uint8_t cbCounted;

	uint32_t epoch;
	int msgHead;
	int msgCount;
	CafePluginMsg msgs[CAFE_PLUGIN_MSG_QUEUE];
};

void PluginHost_Init(int32_t realm);
void PluginHost_Shutdown(void);
void PluginHost_OnLevelInit(void);
void PluginHost_OnLevelShutdown(void);
void PluginHost_OnFrame(void);
void PluginHost_BeginFrame(void);
bool PluginHost_OnClientConnect(int32_t slot);
void PluginHost_OnClientDisconnect(int32_t slot);
bool PluginHost_OnChat(int32_t slot, int32_t teamOnly, const char* text);
void PluginHost_OnUserCmd(void* pPlayer, void* pUserCmd);
void PluginHost_Dispatch(int cb, int32_t a, int32_t b);
void PluginHost_Dispatch3(int cb, int32_t a, int32_t b, int32_t c);
bool PluginHost_HasEventCallback(int cb);
void PluginHost_OnScriptEvent(int eventId, void* pA, void* pB, int32_t value);
void PluginHost_PrintReport(void);

// Implemented by each product: runs one queued script callback at a safe point.
// Returns S30ScriptRemote-style status: -10 missing, -11 bad args, -12 unavailable, -13 fault, else script status.
int32_t PluginScript_Call(int32_t vm, const char* name, const CafeScriptCallArg* args, int argc);
bool PluginScript_ArgsSupported(int32_t vm, const uint8_t* types, int argc);

struct CafeServerOps
{
	float (*usercmdGet)(int32_t field);
	int32_t (*usercmdSet)(int32_t field, float v);
	int32_t (*usercmdButtons)(void);
	int32_t (*usercmdClear)(int32_t mask);
	int32_t (*playerMax)(void);
	int32_t (*playerConnected)(int32_t slot);
	int32_t (*playerName)(int32_t slot, char* buf, uint32_t cap);
	int32_t (*playerUid)(int32_t slot, char* buf, uint32_t cap);
	uint32_t (*playerEnt)(int32_t slot);
	int32_t (*entValid)(uint32_t ent);
	int32_t (*entHealth)(uint32_t ent);
	int32_t (*entTeam)(uint32_t ent);
	int32_t (*entOrigin)(uint32_t ent, float* out, uint32_t outBytes);
	int32_t (*entSetHealth)(uint32_t ent, int32_t hp);
	// True while a connected client's string command is running.
	bool (*commandFromClient)(void);
};

void PluginHost_SetServerOps(const CafeServerOps* ops);
void PluginHost_SetAllowHost(void (*fn)(const char* host));

struct CafeClientOps
{
	uint32_t (*localPlayer)(void);
	int32_t (*entValid)(uint32_t ent);
	int32_t (*entHealth)(uint32_t ent);
	int32_t (*entTeam)(uint32_t ent);
	int32_t (*entOrigin)(uint32_t ent, float* out, uint32_t outBytes);
};

void PluginHost_SetClientOps(const CafeClientOps* ops);

typedef int32_t (*CafeNetSendFn)(int32_t slot, const void* data, uint32_t len);
typedef int32_t (*CafeNetReadFn)(void* buf, uint32_t cap);
// Drops a slot's queued plugin messages when that client leaves.
void PluginHost_SetNetDropSlot(void (*dropSlot)(int32_t slot));
void PluginHost_SetNetOps(CafeNetSendFn send, CafeNetReadFn read, void (*reset)(void), void (*drain)(void));
void PluginHost_SetFrameTick(void (*fn)(void));

uint32_t PluginHost_Fnv1a32(const char* s);
uint32_t PluginHost_ArtifactPrefix(const uint8_t sha[32]);
CafePluginRec* PluginHost_FindNet(uint32_t idHash, uint32_t prefix);
int PluginHost_CopyAttestTokens(char out[][48], int max);
bool PluginHost_AttestDev(void);
int PluginHost_CopyRequiredPlugins(char out[][64], int max);
bool PluginHost_HasUnverifiedPlugins(void);
// A convar or command a loaded plugin registered; net clients may not run these.
bool PluginHost_OwnsCommandName(const char* name);
// A plugin with that id completed init and is not disabled.
bool PluginHost_IsLoaded(const char* id);
// Changes whenever the set of loaded plugins changes (for per-file caches).
uint32_t PluginHost_Generation(void);
// Product hook: drops a plugin's ConVar/ConCommand from the console tables. True when the
// product's strings may be freed with the object.
bool PluginHost_DropConVar(ConVar* pVar);
bool PluginHost_DropConCommand(ConCommand* pCmd);

// Engine mod records reuse the plugin host without being in the plugin list.
void PluginHost_AddNetPeer(CafePluginRec* p);
void PluginHost_RemoveNetPeer(CafePluginRec* p);
int32_t PluginHost_EngineConVarRegister(CafePluginRec* p, const char* name, uint32_t nameLen, const char* def, uint32_t defLen, const char* help, uint32_t helpLen, int32_t flags);
int32_t PluginHost_EngineConCommandRegister(CafePluginRec* p, const char* name, uint32_t nameLen, const char* help, uint32_t helpLen, int32_t cmdId);
int32_t PluginHost_EngineConVarFind(CafePluginRec* p, const char* name);
int32_t PluginHost_EngineScriptRegister(CafePluginRec* p, int32_t vm, const char* name, uint32_t nameLen, const uint8_t* argTypes, uint32_t argCount, int32_t retType, int32_t fnId);

const wchar_t* PluginHost_Root(void);
int32_t PluginHost_HostRealm(void);
int PluginHost_Depth(const CafePluginRec* p);
CafePluginRec* PluginHost_Current(void);
int PluginHost_Context(void);
bool PluginHost_IsMainThread(void);
const CafeHost* PluginHost_Table(void);
void PluginHost_Bind(CafePluginRec* p);
void PluginHost_Unbind(CafePluginRec* prev, int prevCtx);

int32_t PluginHost_Call(CafePluginRec* p, int cb, int32_t a, int32_t b);
int32_t PluginHost_Call3(CafePluginRec* p, int cb, int32_t a, int32_t b, int32_t c);
int32_t PluginHost_CallNoDrain(CafePluginRec* p, int cb, int32_t a, int32_t b);
void PluginHost_Drain(CafePluginRec* p);
bool PluginHost_QueueNative(CafePluginRec* p, int32_t vm, int32_t fnId, void* blob);
void PluginHost_Disable(CafePluginRec* p, const char* why);

void PluginHost_CrashWatch(void* mod, const char* line, uint32_t len);
void PluginHost_CrashUnwatch(void* mod);
bool PluginHost_Quarantined(const char* id, const char* sha8);

#define CAFE_DECL_HOST(ret, name, params, args, sig) ret Cafe_##name params;
CAFE_HOST_FUNCS(CAFE_DECL_HOST)
#undef CAFE_DECL_HOST

uint32_t PluginStorage_Measure(const char* id);
int32_t PluginStorage_Get(CafePluginRec* p, const char* key, uint32_t keyLen, void* buf, uint32_t cap);
int32_t PluginStorage_Set(CafePluginRec* p, const char* key, uint32_t keyLen, const void* val, uint32_t valLen);
int32_t PluginStorage_Delete(CafePluginRec* p, const char* key, uint32_t keyLen);

void PluginFiles_Measure(const char* id, uint32_t* used, uint32_t* count);
int32_t PluginFiles_Read(CafePluginRec* p, const char* path, uint32_t pathLen, void* buf, uint32_t cap);
int32_t PluginFiles_Write(CafePluginRec* p, const char* path, uint32_t pathLen, const void* data, uint32_t len);
int32_t PluginFiles_Delete(CafePluginRec* p, const char* path, uint32_t pathLen);
int32_t PluginFiles_List(CafePluginRec* p, const char* dir, uint32_t dirLen, char* buf, uint32_t cap);
int32_t PluginFiles_Size(CafePluginRec* p, const char* path, uint32_t pathLen);

// Shared HTTP for the mod script natives: one slot set per owner key, the same
// worker, host match, private-address refusal, 8 in flight and 30 per minute.
// Method is 0 GET or 1 POST; headers is "Name: value" lines. Returns 1..8 or <0.
int32_t PluginHost_ModHttpRequest(const char* pszKey, const char* const* ppHosts, int nHosts, int nMethod,
	const char* pszUrl, uint32_t nUrlLen, const void* pBody, uint32_t nBodyLen,
	const char* pszHeaders, uint32_t nHeadersLen);
// -1 pending, 0 failed or no such request, else the HTTP status once done.
int32_t PluginHost_ModHttpStatus(const char* pszKey, int32_t nRequest);
// Body pointer for a finished request (null until done); valid until Free/reset.
const uint8_t* PluginHost_ModHttpBody(const char* pszKey, int32_t nRequest, uint32_t* pLen);
void PluginHost_ModHttpFree(const char* pszKey, int32_t nRequest);
// Drops every result and pending request whose key starts with pszPrefix.
void PluginHost_ModHttpResetPrefix(const char* pszPrefix);

bool PluginWasm_InitRuntime(void);
void PluginWasm_DestroyRuntime(void);
bool PluginWasm_Load(CafePluginRec* p, uint8_t* bytes, uint32_t size, char* err, uint32_t errCap);
void PluginWasm_Unload(CafePluginRec* p);
bool PluginWasm_Call(CafePluginRec* p, int cb, int32_t a, int32_t b, int32_t c, int limit, int32_t* outRc, char* trap, uint32_t trapCap);
bool PluginWasm_CallExport(CafePluginRec* p, int limit, char* trap, uint32_t trapCap);
bool PluginWasm_HasStart(const uint8_t* bytes, uint32_t size);

bool PluginNative_Load(CafePluginRec* p, const wchar_t* path, const uint8_t* expectSha, uint32_t expectSize, char* err, uint32_t errCap);
void PluginNative_Unload(CafePluginRec* p);
int32_t PluginNative_Call(CafePluginRec* p, int cb, int32_t a, int32_t b, int32_t c, bool* invoked);
