//=============================================================================//
//
// Purpose: Flowstate engine mod API. Engine mods are native DLLs that run as
//          programs on the player's PC with the player's permissions. There is
//          no sandbox: safety is consent, exact file pinning, review for
//          one-click installs, and attribution. Never describe it as safe
//          because a check passed.
//
//          Versioned C tables, append-only. Each table starts with size and
//          version: check size before reading past it. No C++ or CRT objects
//          cross this boundary and neither side frees the other's memory.
//
//=============================================================================//
#ifndef FLOWSTATE_ENGINE_H
#define FLOWSTATE_ENGINE_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

#define FLOWSTATE_ENGINE_API_VERSION 1u
#define FLOWSTATE_ENGINE_MOD_VERSION 1u
#define FLOWSTATE_ENGINE_MAX_DLL_BYTES (64u * 1024u * 1024u)

enum
{
	FLOWSTATE_ENGINE_PRODUCT_CLIENT = 1,
	FLOWSTATE_ENGINE_PRODUCT_SERVER = 2
};

enum
{
	FLOWSTATE_ENGINE_VM_SERVER = 0,
	FLOWSTATE_ENGINE_VM_CLIENT = 1,
	FLOWSTATE_ENGINE_VM_UI = 2
};

enum
{
	FLOWSTATE_ENGINE_LOG_INFO = 0,
	FLOWSTATE_ENGINE_LOG_WARN = 1
};

enum
{
	FLOWSTATE_ENGINE_OK = 0,
	FLOWSTATE_ENGINE_ERR = -1,
	FLOWSTATE_ENGINE_DENIED = -2,
	FLOWSTATE_ENGINE_BADARG = -3,
	FLOWSTATE_ENGINE_NOTFOUND = -4,
	FLOWSTATE_ENGINE_FULL = -5,
	FLOWSTATE_ENGINE_REFUSED = -6
};

enum
{
	FLOWSTATE_ENGINE_ARG_VOID = 0,
	FLOWSTATE_ENGINE_ARG_INT = 1,
	FLOWSTATE_ENGINE_ARG_FLOAT = 2,
	FLOWSTATE_ENGINE_ARG_BOOL = 3,
	FLOWSTATE_ENGINE_ARG_STRING = 4,
	FLOWSTATE_ENGINE_ARG_VECTOR = 5,
	FLOWSTATE_ENGINE_ARG_ENTITY = 6
};

enum
{
	FLOWSTATE_ENGINE_CVAR_ARCHIVE = 1
};

enum
{
	FLOWSTATE_ENGINE_EV_BEFORE_LEVEL_INIT = 0,
	FLOWSTATE_ENGINE_EV_AFTER_LEVEL_INIT,
	FLOWSTATE_ENGINE_EV_BEFORE_LEVEL_SHUTDOWN,
	FLOWSTATE_ENGINE_EV_AFTER_LEVEL_SHUTDOWN,
	FLOWSTATE_ENGINE_EV_BEFORE_VM_CREATE,
	FLOWSTATE_ENGINE_EV_AFTER_VM_CREATE,
	FLOWSTATE_ENGINE_EV_FRAME,
	FLOWSTATE_ENGINE_EV_CONNECT,
	FLOWSTATE_ENGINE_EV_DISCONNECT,
	FLOWSTATE_ENGINE_EV_SNAPSHOT, // server; a = client slot. Runs on several threads at once.
	FLOWSTATE_ENGINE_EV_SHUTDOWN,
	FLOWSTATE_ENGINE_EV_MESSAGE, // only the mod it was sent to; read it with messages->read
	FLOWSTATE_ENGINE_EV_COUNT
};

typedef struct FlowstateEngineMod FlowstateEngineMod;
typedef struct FlowstateEngineApi FlowstateEngineApi;
typedef struct FlowstateEngineScriptArgs FlowstateEngineScriptArgs;

typedef void (*FlowstateEngineEventFn)(void* user, int32_t eventId, void* a, void* b);
typedef int32_t (*FlowstateEngineNativeFn)(const FlowstateEngineMod* self, FlowstateEngineScriptArgs* args, void* user);
typedef void (*FlowstateEngineCommandFn)(void* user, int32_t argc, const char* const* argv);

struct FlowstateEngineMod
{
	uint32_t size;
	uint32_t version;
	int32_t product;
	int32_t abi;
	uint32_t exeTimestamp;
	const char* sdkVersion;
	const char* id;
	const char* versionString;
	const char* folder;
};

typedef struct FlowstateEngineMem
{
	uint32_t size;
	uint32_t version;
	void* (*find_pattern)(const FlowstateEngineMod* self, const void* base, uint32_t span, const char* pattern);
	int32_t (*find_all)(const FlowstateEngineMod* self, const void* base, uint32_t span, const char* pattern, void** out, int32_t max);
	void* (*rva_to_ptr)(const FlowstateEngineMod* self, const void* base, uint32_t rva);
	int32_t (*patch)(const FlowstateEngineMod* self, void* target, const uint8_t* expect, const uint8_t* bytes, uint32_t len, const char* name);
	void* (*alloc_near)(const FlowstateEngineMod* self, const void* target, uint32_t size);
} FlowstateEngineMem;

typedef struct FlowstateEngineHooks
{
	uint32_t size;
	uint32_t version;
	// next is set before the detour can run. Add hooks in Init: the first hook on a function
	// rewrites its first bytes, which is not safe while another thread runs it.
	int32_t (*add)(const FlowstateEngineMod* self, void* target, void* detour, void** next, const char* name);
	// target is the function, or the vtable or import slot for those two.
	int32_t (*remove)(const FlowstateEngineMod* self, void* target, void* detour);
	int32_t (*add_vtable)(const FlowstateEngineMod* self, void* vtable, int32_t index, void* detour, void** next, const char* name);
	int32_t (*add_import)(const FlowstateEngineMod* self, const wchar_t* module, const char* importedModule, const char* importedName, void* detour, void** next, const char* name);
} FlowstateEngineHooks;

typedef struct FlowstateEngineLookup
{
	uint32_t size;
	uint32_t version;
	void* (*find)(const FlowstateEngineMod* self, const char* name);
} FlowstateEngineLookup;

typedef struct FlowstateEngineEvents
{
	uint32_t size;
	uint32_t version;
	int32_t (*add)(const FlowstateEngineMod* self, int32_t eventId, FlowstateEngineEventFn fn, void* user);
	int32_t (*remove)(const FlowstateEngineMod* self, int32_t eventId, FlowstateEngineEventFn fn);
} FlowstateEngineEvents;

typedef struct FlowstateEngineScriptValue
{
	int32_t type;
	int32_t i;
	float f;
	int32_t b;
	uint32_t ent;
	float v[3];
	const char* s;
	uint32_t sLen;
} FlowstateEngineScriptValue;

typedef struct FlowstateEngineScripts
{
	uint32_t size;
	uint32_t version;
	int32_t (*register_native)(const FlowstateEngineMod* self, int32_t vm, const char* name, const char* arg_types, const char* ret_type, FlowstateEngineNativeFn fn, void* user);
	// The script's return value is not passed on: ret is always FLOWSTATE_ENGINE_ARG_VOID.
	int32_t (*call)(const FlowstateEngineMod* self, int32_t vm, const char* name, const FlowstateEngineScriptValue* args, int32_t argc, FlowstateEngineScriptValue* ret);
	int32_t (*argc)(FlowstateEngineScriptArgs* args);
	int32_t (*arg_type)(FlowstateEngineScriptArgs* args, int32_t index);
	int32_t (*arg_int)(FlowstateEngineScriptArgs* args, int32_t index);
	float (*arg_float)(FlowstateEngineScriptArgs* args, int32_t index);
	int32_t (*arg_bool)(FlowstateEngineScriptArgs* args, int32_t index);
	const char* (*arg_string)(FlowstateEngineScriptArgs* args, int32_t index, uint32_t* outLen);
	int32_t (*arg_vector)(FlowstateEngineScriptArgs* args, int32_t index, float out[3]);
	uint32_t (*arg_entity)(FlowstateEngineScriptArgs* args, int32_t index);
	int32_t (*ret_int)(FlowstateEngineScriptArgs* args, int32_t value);
	int32_t (*ret_float)(FlowstateEngineScriptArgs* args, float value);
	int32_t (*ret_bool)(FlowstateEngineScriptArgs* args, int32_t value);
	int32_t (*ret_string)(FlowstateEngineScriptArgs* args, const char* text, uint32_t len);
	int32_t (*ret_vector)(FlowstateEngineScriptArgs* args, float x, float y, float z);
	int32_t (*ret_entity)(FlowstateEngineScriptArgs* args, uint32_t entity);
	int32_t (*error)(FlowstateEngineScriptArgs* args, const char* text, uint32_t len);
} FlowstateEngineScripts;

typedef struct FlowstateEngineEntities
{
	uint32_t size;
	uint32_t version;
	void* (*resolve)(const FlowstateEngineMod* self, uint32_t handle);
	int32_t (*class_name)(const FlowstateEngineMod* self, void* entity, char* out, uint32_t cap);
	int32_t (*netvar_offset)(const FlowstateEngineMod* self, const char* class_name, const char* table_name, const char* prop_name);
} FlowstateEngineEntities;

typedef struct FlowstateEngineConVars
{
	uint32_t size;
	uint32_t version;
	int32_t (*register_convar)(const FlowstateEngineMod* self, const char* name, const char* defaultValue, const char* help, int32_t flags);
	int32_t (*register_command)(const FlowstateEngineMod* self, const char* name, const char* help, FlowstateEngineCommandFn fn, void* user);
	// Length, or a negative code.
	int32_t (*get_string)(const FlowstateEngineMod* self, const char* name, char* out, uint32_t cap);
	int32_t (*get_int)(const FlowstateEngineMod* self, const char* name);
	float (*get_float)(const FlowstateEngineMod* self, const char* name);
	int32_t (*set_string)(const FlowstateEngineMod* self, const char* name, const char* value);
} FlowstateEngineConVars;

typedef struct FlowstateEngineMessages
{
	uint32_t size;
	uint32_t version;
	int32_t (*send)(const FlowstateEngineMod* self, int32_t slot, const void* data, uint32_t len);
	// Length, or a negative code. Treat the bytes as hostile.
	int32_t (*read)(const FlowstateEngineMod* self, void* out, uint32_t cap);
} FlowstateEngineMessages;

struct FlowstateEngineApi
{
	uint32_t size;
	uint32_t version;
	int32_t product;
	uint32_t exeTimestamp;
	const char* sdkVersion;
	void* moduleBase;
	uint32_t moduleSize;
	const char* installDir;
	const char* modDir;
	const wchar_t* installDirW;
	const wchar_t* modDirW;
	void (*log)(const FlowstateEngineMod* self, int32_t level, const char* msg, uint32_t len);
	const FlowstateEngineMem* mem;
	const FlowstateEngineHooks* hooks;
	const FlowstateEngineLookup* lookup;
	const FlowstateEngineEvents* events;
	const FlowstateEngineScripts* scripts;
	const FlowstateEngineEntities* entities;
	const FlowstateEngineConVars* convars;
	const FlowstateEngineMessages* messages;
};

typedef bool (*FlowstateEngineInitFn)(const FlowstateEngineApi* api, FlowstateEngineMod* self);

#ifdef __cplusplus
}
#endif

#endif // !FLOWSTATE_ENGINE_H
