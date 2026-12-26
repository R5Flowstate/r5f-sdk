//=============================================================================//
//
// Purpose: Cafe Plugin API. One C header for both plugin tiers: wasm modules
//          (host functions are imports from module "cafe", callbacks are
//          exports) and native DLLs (host table + CafePlugin_Init export).
//
//=============================================================================//
#ifndef CAFE_PLUGIN_H
#define CAFE_PLUGIN_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define CAFE_PLUGIN_API_VERSION 2

enum
{
	CAFE_OK       = 0,
	CAFE_ERR      = -1,
	CAFE_DENIED   = -2,
	CAFE_BADARG   = -3,
	CAFE_NOTFOUND = -4,
	CAFE_FULL     = -5,
};

enum { CAFE_REALM_CLIENT = 1, CAFE_REALM_SERVER = 2 };
enum { CAFE_VM_SERVER = 0, CAFE_VM_CLIENT = 1, CAFE_VM_UI = 2 };
enum { CAFE_LOG_INFO = 0, CAFE_LOG_WARN = 1 };
enum { CAFE_T_VOID = 0, CAFE_T_INT = 1, CAFE_T_FLOAT = 2, CAFE_T_BOOL = 3, CAFE_T_STRING = 4, CAFE_T_VECTOR = 5, CAFE_T_ENT = 6 };
enum { CAFE_CVAR_ARCHIVE = 1 };
enum
{
	CAFE_CMD_FORWARD = 0,
	CAFE_CMD_SIDE    = 1,
	CAFE_CMD_UP      = 2,
	CAFE_CMD_PITCH   = 3,
	CAFE_CMD_YAW     = 4,
	CAFE_CMD_ROLL    = 5,
};

#define CAFE_NAME_MAX          48
#define CAFE_STRING_MAX        4096
#define CAFE_SCRIPT_ARGS_MAX   8
#define CAFE_NET_MAX           1024
#define CAFE_STORAGE_KEY_MAX   64
#define CAFE_STORAGE_TOTAL_MAX (1024 * 1024)
#define CAFE_FILE_PATH_MAX     128
#define CAFE_FILES_COUNT_MAX   256
#define CAFE_FILES_TOTAL_MAX   (32 * 1024 * 1024)
#define CAFE_TIMER_MAX         16
#define CAFE_HTTP_MAX          8
#define CAFE_HTTP_URL_MAX      1024
#define CAFE_HTTP_REQ_MAX      (64 * 1024)
#define CAFE_HTTP_BODY_MAX     (1024 * 1024)
#define CAFE_HOSTS_MAX         8
#define CAFE_PLUGIN_MSG_MAX    1024
#define CAFE_PLUGIN_MSG_QUEUE  64

typedef uint32_t CafeEnt; // 0 = none; opaque, resolved by the host on every call

// X(ret, name, params, args, wasmSignature). Imported as "cafe"."<name>",
// called as cafe_<name>(...). '*~' pairs are bounds-checked by the runtime.
#define CAFE_HOST_FUNCS(X) \
	X(int32_t,  api_version,           (void), (), "()i") \
	X(int32_t,  realm,                 (void), (), "()i") \
	X(int32_t,  log,                   (int32_t level, const char* msg, uint32_t len), (level, msg, len), "(i*~)i") \
	X(double,   time,                  (void), (), "()F") \
	X(int32_t,  convar_register,       (const char* name, uint32_t nameLen, const char* def, uint32_t defLen, const char* help, uint32_t helpLen, int32_t flags), (name, nameLen, def, defLen, help, helpLen, flags), "(*~*~*~i)i") \
	X(int32_t,  convar_get_int,        (int32_t h), (h), "(i)i") \
	X(float,    convar_get_float,      (int32_t h), (h), "(i)f") \
	X(int32_t,  convar_get_string,     (int32_t h, char* buf, uint32_t cap), (h, buf, cap), "(i*~)i") \
	X(int32_t,  convar_set_string,     (int32_t h, const char* val, uint32_t len), (h, val, len), "(i*~)i") \
	X(int32_t,  concommand_register,   (const char* name, uint32_t nameLen, const char* help, uint32_t helpLen, int32_t cmdId), (name, nameLen, help, helpLen, cmdId), "(*~*~i)i") \
	X(int32_t,  cmd_argc,              (void), (), "()i") \
	X(int32_t,  cmd_arg,               (int32_t i, char* buf, uint32_t cap), (i, buf, cap), "(i*~)i") \
	X(int32_t,  script_register,       (int32_t vm, const char* name, uint32_t nameLen, const uint8_t* argTypes, uint32_t argCount, int32_t retType, int32_t fnId), (vm, name, nameLen, argTypes, argCount, retType, fnId), "(i*~*~ii)i") \
	X(int32_t,  arg_count,             (void), (), "()i") \
	X(int32_t,  arg_int,               (int32_t i), (i), "(i)i") \
	X(float,    arg_float,             (int32_t i), (i), "(i)f") \
	X(int32_t,  arg_bool,              (int32_t i), (i), "(i)i") \
	X(int32_t,  arg_string,            (int32_t i, char* buf, uint32_t cap), (i, buf, cap), "(i*~)i") \
	X(int32_t,  ret_int,               (int32_t v), (v), "(i)i") \
	X(int32_t,  ret_float,             (float v), (v), "(f)i") \
	X(int32_t,  ret_bool,              (int32_t v), (v), "(i)i") \
	X(int32_t,  ret_string,            (const char* s, uint32_t len), (s, len), "(*~)i") \
	X(int32_t,  script_error,          (const char* msg, uint32_t len), (msg, len), "(*~)i") \
	X(int32_t,  chat_text,             (char* buf, uint32_t cap), (buf, cap), "(*~)i") \
	X(float,    usercmd_get,           (int32_t field), (field), "(i)f") \
	X(int32_t,  usercmd_set,           (int32_t field, float v), (field, v), "(if)i") \
	X(int32_t,  usercmd_buttons,       (void), (), "()i") \
	X(int32_t,  usercmd_clear_buttons, (int32_t mask), (mask), "(i)i") \
	X(int32_t,  player_max,            (void), (), "()i") \
	X(int32_t,  player_connected,      (int32_t slot), (slot), "(i)i") \
	X(int32_t,  player_name,           (int32_t slot, char* buf, uint32_t cap), (slot, buf, cap), "(i*~)i") \
	X(int32_t,  player_uid,            (int32_t slot, char* buf, uint32_t cap), (slot, buf, cap), "(i*~)i") \
	X(uint32_t, player_ent,            (int32_t slot), (slot), "(i)i") \
	X(int32_t,  ent_valid,             (uint32_t ent), (ent), "(i)i") \
	X(int32_t,  ent_health,            (uint32_t ent), (ent), "(i)i") \
	X(int32_t,  ent_team,              (uint32_t ent), (ent), "(i)i") \
	X(int32_t,  ent_origin,            (uint32_t ent, float* out, uint32_t outBytes), (ent, out, outBytes), "(i*~)i") \
	X(int32_t,  ent_set_health,        (uint32_t ent, int32_t hp), (ent, hp), "(ii)i") \
	X(int32_t,  net_send,              (int32_t slot, const void* data, uint32_t len), (slot, data, len), "(i*~)i") \
	X(int32_t,  net_read,              (void* buf, uint32_t cap), (buf, cap), "(*~)i") \
	X(int32_t,  storage_get,           (const char* key, uint32_t keyLen, void* buf, uint32_t cap), (key, keyLen, buf, cap), "(*~*~)i") \
	X(int32_t,  storage_set,           (const char* key, uint32_t keyLen, const void* val, uint32_t valLen), (key, keyLen, val, valLen), "(*~*~)i") \
	X(int32_t,  storage_delete,        (const char* key, uint32_t keyLen), (key, keyLen), "(*~)i") \
	X(int32_t,  file_read,             (const char* path, uint32_t pathLen, void* buf, uint32_t cap), (path, pathLen, buf, cap), "(*~*~)i") \
	X(int32_t,  file_write,            (const char* path, uint32_t pathLen, const void* data, uint32_t len), (path, pathLen, data, len), "(*~*~)i") \
	X(int32_t,  file_delete,           (const char* path, uint32_t pathLen), (path, pathLen), "(*~)i") \
	X(int32_t,  file_list,             (const char* dir, uint32_t dirLen, char* buf, uint32_t cap), (dir, dirLen, buf, cap), "(*~*~)i") \
	X(int32_t,  file_size,             (const char* path, uint32_t pathLen), (path, pathLen), "(*~)i") \
	X(int32_t,  timer_set,             (uint32_t ms, int32_t repeat), (ms, repeat), "(ii)i") \
	X(int32_t,  timer_cancel,          (int32_t id), (id), "(i)i") \
	X(int32_t,  http_request,          (int32_t method, const char* url, uint32_t urlLen, const void* body, uint32_t bodyLen), (method, url, urlLen, body, bodyLen), "(i*~*~)i") \
	X(int32_t,  http_read,             (void* buf, uint32_t cap), (buf, cap), "(*~)i") \
	X(int32_t,  arg_vector,            (int32_t i, float* out, uint32_t outBytes), (i, out, outBytes), "(i*~)i") \
	X(int32_t,  ret_vector,            (float x, float y, float z), (x, y, z), "(fff)i") \
	X(uint32_t, arg_ent,               (int32_t i), (i), "(i)i") \
	X(int32_t,  ret_ent,               (uint32_t ent), (ent), "(i)i") \
	X(uint32_t, local_player,          (void), (), "()i") \
	X(int32_t,  http_header,            (const char* name, uint32_t nameLen, const char* value, uint32_t valueLen), (name, nameLen, value, valueLen), "(*~*~)i") \
	X(int32_t,  script_push_int,        (int32_t v), (v), "(i)i") \
	X(int32_t,  script_push_float,      (float v), (v), "(f)i") \
	X(int32_t,  script_push_bool,       (int32_t v), (v), "(i)i") \
	X(int32_t,  script_push_string,     (const char* s, uint32_t len), (s, len), "(*~)i") \
	X(int32_t,  script_push_vector,     (float x, float y, float z), (x, y, z), "(fff)i") \
	X(int32_t,  script_push_ent,        (uint32_t ent), (ent), "(i)i") \
	X(int32_t,  script_call,            (int32_t vm, const char* name, uint32_t nameLen), (vm, name, nameLen), "(i*~)i") \
	X(int32_t,  plugin_find,            (const char* id, uint32_t idLen), (id, idLen), "(*~)i") \
	X(int32_t,  plugin_send,            (const char* id, uint32_t idLen, const void* data, uint32_t len), (id, idLen, data, len), "(*~*~)i") \
	X(int32_t,  plugin_message_from,    (char* buf, uint32_t cap), (buf, cap), "(*~)i") \
	X(int32_t,  plugin_message_read,    (void* buf, uint32_t cap), (buf, cap), "(*~)i")

// X(name, params, defaultResult). cafe_plugin_init is required; every other
// callback is optional and falls back to defaultResult.
#define CAFE_CALLBACKS(X) \
	X(plugin_init,          (void), CAFE_ERR) \
	X(plugin_shutdown,      (void), CAFE_OK) \
	X(on_level_init,        (void), CAFE_OK) \
	X(on_level_shutdown,    (void), CAFE_OK) \
	X(on_frame,             (void), CAFE_OK) \
	X(on_client_connect,    (int32_t slot), 1) \
	X(on_client_disconnect, (int32_t slot), CAFE_OK) \
	X(on_chat,              (int32_t slot, int32_t teamOnly), 1) \
	X(on_usercmd,           (int32_t slot), CAFE_OK) \
	X(on_net,               (int32_t slot), CAFE_OK) \
	X(on_native,            (int32_t vm, int32_t fnId), CAFE_OK) \
	X(on_command,           (int32_t cmdId), CAFE_OK) \
	X(on_timer,             (int32_t id), CAFE_OK) \
	X(on_http,              (int32_t id, int32_t status, int32_t bodyLen), CAFE_OK) \
	X(on_player_spawned,    (int32_t slot), CAFE_OK) \
	X(on_player_killed,     (int32_t victimSlot, int32_t attackerSlot), CAFE_OK) \
	X(on_damage,            (uint32_t victimEnt, uint32_t attackerEnt, int32_t damageMilli), CAFE_OK) \
	X(on_plugin_message,    (int32_t from, int32_t len), CAFE_OK)

#define CAFE_DECLARE_CALLBACK_PROTO(name, params, def) int32_t cafe_##name params;

#if defined(__wasm__)

#define CAFE_DECLARE_IMPORT(ret, name, params, args, sig) \
	__attribute__((import_module("cafe"), import_name(#name))) ret cafe_##name params;
CAFE_HOST_FUNCS(CAFE_DECLARE_IMPORT)
#undef CAFE_DECLARE_IMPORT

#define CAFE_DECLARE_EXPORT(name, params, def) \
	__attribute__((export_name("cafe_" #name))) int32_t cafe_##name params;
CAFE_CALLBACKS(CAFE_DECLARE_EXPORT)
#undef CAFE_DECLARE_EXPORT

#define CAFE_NATIVE_ENTRY()

#else // !__wasm__

#define CAFE_DECLARE_HOST_FIELD(ret, name, params, args, sig) ret (*name) params;
typedef struct CafeHost
{
	uint32_t cbSize;
	uint32_t apiVersion;
	CAFE_HOST_FUNCS(CAFE_DECLARE_HOST_FIELD)
} CafeHost;
#undef CAFE_DECLARE_HOST_FIELD

#define CAFE_DECLARE_PLUGIN_FIELD(name, params, def) int32_t (*name) params;
typedef struct CafePlugin
{
	uint32_t cbSize;
	uint32_t apiVersion;
	CAFE_CALLBACKS(CAFE_DECLARE_PLUGIN_FIELD)
} CafePlugin;
#undef CAFE_DECLARE_PLUGIN_FIELD

typedef int32_t (*CafePluginInitFn)(const CafeHost* host, CafePlugin* out);

#ifndef CAFE_HOST_IMPLEMENTATION

extern const CafeHost* g_cafeHost;

#define CAFE_DECLARE_WRAPPER(ret, name, params, args, sig) \
	static inline ret cafe_##name params { return g_cafeHost->name args; }
CAFE_HOST_FUNCS(CAFE_DECLARE_WRAPPER)
#undef CAFE_DECLARE_WRAPPER

CAFE_CALLBACKS(CAFE_DECLARE_CALLBACK_PROTO)

// Undefined callbacks resolve to the defaults through /alternatename.
#define CAFE_DEFINE_DEFAULT(name, params, def) \
	int32_t cafe_default_##name params { return def; } \
	__pragma(comment(linker, "/alternatename:cafe_" #name "=cafe_default_" #name))
#define CAFE_ASSIGN_CALLBACK(name, params, def) out->name = cafe_##name;

// Expand in exactly one source file of a native plugin.
#define CAFE_NATIVE_ENTRY() \
	const CafeHost* g_cafeHost = 0; \
	CAFE_CALLBACKS(CAFE_DEFINE_DEFAULT) \
	__declspec(dllexport) int32_t CafePlugin_Init(const CafeHost* host, CafePlugin* out) \
	{ \
		if (!host || !out || host->cbSize < sizeof(CafeHost) || out->cbSize < sizeof(CafePlugin)) \
			return CAFE_ERR; \
		g_cafeHost = host; \
		out->apiVersion = CAFE_PLUGIN_API_VERSION; \
		CAFE_CALLBACKS(CAFE_ASSIGN_CALLBACK) \
		return CAFE_OK; \
	}

#endif // !CAFE_HOST_IMPLEMENTATION

#endif // __wasm__

#ifdef __cplusplus
}
#endif

#endif // CAFE_PLUGIN_H
