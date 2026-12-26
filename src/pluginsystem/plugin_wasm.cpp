#include "core/stdafx.h"
#include <bcrypt.h>

#ifdef WASM_RUNTIME_API_EXTERN
#undef WASM_RUNTIME_API_EXTERN
#endif
#define WASM_RUNTIME_API_EXTERN
#include "wasm_export.h"

#include "pluginsystem/pluginhost.h"

static int32_t Wasi_FdWrite(wasm_exec_env_t env, int32_t fd, int32_t iovs, int32_t count, int32_t nwritten)
{
	wasm_module_inst_t inst = wasm_runtime_get_module_inst(env);
	if (fd != 1 && fd != 2)
		return 8;
	if (count < 0 || count > 64)
		return 28;
	if (count > 0 && !wasm_runtime_validate_app_addr(inst, (uint64_t)iovs, (uint64_t)count * 8))
		return 28;
	uint8_t* base = count ? (uint8_t*)wasm_runtime_addr_app_to_native(inst, (uint64_t)iovs) : NULL;
	uint32_t total = 0;
	for (int32_t i = 0; i < count; ++i)
	{
		uint32_t buf = 0;
		uint32_t len = 0;
		memcpy(&buf, base + (i * 8), 4);
		memcpy(&len, base + (i * 8) + 4, 4);
		if (len > 65536)
			return 28;
		const char* text = "";
		if (len)
		{
			if (!wasm_runtime_validate_app_addr(inst, buf, len))
				return 28;
			text = (const char*)wasm_runtime_addr_app_to_native(inst, buf);
			if (!text)
				return 28;
		}
		uint32_t nlog = len > 1024 ? 1024 : len;
		Cafe_log(fd == 2 ? CAFE_LOG_WARN : CAFE_LOG_INFO, text, nlog);
		total += len;
	}
	if (nwritten)
	{
		if (!wasm_runtime_validate_app_addr(inst, (uint64_t)nwritten, 4))
			return 28;
		uint32_t* slot = (uint32_t*)wasm_runtime_addr_app_to_native(inst, (uint64_t)nwritten);
		if (!slot)
			return 28;
		*slot = total;
	}
	return 0;
}

static bool Wasi_WriteU32(wasm_exec_env_t env, int32_t addr, uint32_t value)
{
	wasm_module_inst_t inst = wasm_runtime_get_module_inst(env);
	if (!wasm_runtime_validate_app_addr(inst, (uint64_t)addr, 4))
		return false;
	uint32_t* slot = (uint32_t*)wasm_runtime_addr_app_to_native(inst, (uint64_t)addr);
	if (!slot)
		return false;
	*slot = value;
	return true;
}

static int32_t Wasi_Sizes(wasm_exec_env_t env, int32_t a, int32_t b)
{
	if (!Wasi_WriteU32(env, a, 0) || !Wasi_WriteU32(env, b, 0))
		return 28;
	return 0;
}

static int32_t Wasi_Noop(wasm_exec_env_t env, int32_t a, int32_t b)
{
	(void)env;
	(void)a;
	(void)b;
	return 0;
}

static int32_t Wasi_BadFd1(wasm_exec_env_t env, int32_t fd)
{
	(void)env;
	(void)fd;
	return 8;
}

static int32_t Wasi_BadFd2(wasm_exec_env_t env, int32_t fd, int32_t b)
{
	(void)env;
	(void)fd;
	(void)b;
	return 8;
}

static int32_t Wasi_FdSeek(wasm_exec_env_t env, int32_t fd, int64_t off, int32_t whence, int32_t result)
{
	(void)env;
	(void)fd;
	(void)off;
	(void)whence;
	(void)result;
	return 8;
}

static int32_t Wasi_Clock(wasm_exec_env_t env, int32_t clockId, int64_t precision, int32_t result)
{
	(void)precision;
	uint64_t ns = 0;
	if (clockId == 0)
	{
		FILETIME ft;
		GetSystemTimeAsFileTime(&ft);
		ULARGE_INTEGER u;
		u.LowPart = ft.dwLowDateTime;
		u.HighPart = ft.dwHighDateTime;
		const uint64_t unix100 = u.QuadPart - 11644473600ULL * 10000000ULL;
		ns = unix100 * 100ULL;
	}
	else if (clockId == 1)
	{
		LARGE_INTEGER freq;
		LARGE_INTEGER now;
		QueryPerformanceFrequency(&freq);
		QueryPerformanceCounter(&now);
		if (freq.QuadPart <= 0)
			return 28;
		ns = (uint64_t)((double)now.QuadPart * 1000000000.0 / (double)freq.QuadPart);
	}
	else
		return 28;

	wasm_module_inst_t inst = wasm_runtime_get_module_inst(env);
	if (!wasm_runtime_validate_app_addr(inst, (uint64_t)result, 8))
		return 28;
	uint8_t* slot = (uint8_t*)wasm_runtime_addr_app_to_native(inst, (uint64_t)result);
	if (!slot)
		return 28;
	memcpy(slot, &ns, 8);
	return 0;
}

static int32_t Wasi_Random(wasm_exec_env_t env, uint8_t* buf, uint32_t len)
{
	(void)env;
	if (len > 65536)
		return 28;
	if (len == 0)
		return 0;
	if (!buf)
		return 28;
	if (BCryptGenRandom(NULL, buf, len, BCRYPT_USE_SYSTEM_PREFERRED_RNG) != 0)
		return 28;
	return 0;
}

static int32_t Wasi_ProcExit(wasm_exec_env_t env, int32_t code)
{
	(void)code;
	wasm_runtime_set_exception(wasm_runtime_get_module_inst(env), "proc_exit");
	return 0;
}

static int32_t W_api_version(wasm_exec_env_t env)
{
	(void)env;
	return Cafe_api_version();
}

static int32_t W_realm(wasm_exec_env_t env)
{
	(void)env;
	return Cafe_realm();
}

static int32_t W_log(wasm_exec_env_t env, int32_t level, char* msg, uint32_t len)
{
	(void)env;
	return Cafe_log(level, msg, len);
}

static double W_time(wasm_exec_env_t env)
{
	(void)env;
	return Cafe_time();
}

static int32_t W_convar_register(wasm_exec_env_t env, char* name, uint32_t nameLen, char* def, uint32_t defLen, char* help, uint32_t helpLen, int32_t flags)
{
	(void)env;
	return Cafe_convar_register(name, nameLen, def, defLen, help, helpLen, flags);
}

static int32_t W_convar_get_int(wasm_exec_env_t env, int32_t h)
{
	(void)env;
	return Cafe_convar_get_int(h);
}

static float W_convar_get_float(wasm_exec_env_t env, int32_t h)
{
	(void)env;
	return Cafe_convar_get_float(h);
}

static int32_t W_convar_get_string(wasm_exec_env_t env, int32_t h, char* buf, uint32_t cap)
{
	(void)env;
	return Cafe_convar_get_string(h, buf, cap);
}

static int32_t W_convar_set_string(wasm_exec_env_t env, int32_t h, char* val, uint32_t len)
{
	(void)env;
	return Cafe_convar_set_string(h, val, len);
}

static int32_t W_concommand_register(wasm_exec_env_t env, char* name, uint32_t nameLen, char* help, uint32_t helpLen, int32_t cmdId)
{
	(void)env;
	return Cafe_concommand_register(name, nameLen, help, helpLen, cmdId);
}

static int32_t W_cmd_argc(wasm_exec_env_t env)
{
	(void)env;
	return Cafe_cmd_argc();
}

static int32_t W_cmd_arg(wasm_exec_env_t env, int32_t i, char* buf, uint32_t cap)
{
	(void)env;
	return Cafe_cmd_arg(i, buf, cap);
}

static int32_t W_script_register(wasm_exec_env_t env, int32_t vm, char* name, uint32_t nameLen, uint8_t* argTypes, uint32_t argCount, int32_t retType, int32_t fnId)
{
	(void)env;
	return Cafe_script_register(vm, name, nameLen, argTypes, argCount, retType, fnId);
}

static int32_t W_arg_count(wasm_exec_env_t env)
{
	(void)env;
	return Cafe_arg_count();
}

static int32_t W_arg_int(wasm_exec_env_t env, int32_t i)
{
	(void)env;
	return Cafe_arg_int(i);
}

static float W_arg_float(wasm_exec_env_t env, int32_t i)
{
	(void)env;
	return Cafe_arg_float(i);
}

static int32_t W_arg_bool(wasm_exec_env_t env, int32_t i)
{
	(void)env;
	return Cafe_arg_bool(i);
}

static int32_t W_arg_string(wasm_exec_env_t env, int32_t i, char* buf, uint32_t cap)
{
	(void)env;
	return Cafe_arg_string(i, buf, cap);
}

static int32_t W_ret_int(wasm_exec_env_t env, int32_t v)
{
	(void)env;
	return Cafe_ret_int(v);
}

static int32_t W_ret_float(wasm_exec_env_t env, float v)
{
	(void)env;
	return Cafe_ret_float(v);
}

static int32_t W_ret_bool(wasm_exec_env_t env, int32_t v)
{
	(void)env;
	return Cafe_ret_bool(v);
}

static int32_t W_ret_string(wasm_exec_env_t env, char* s, uint32_t len)
{
	(void)env;
	return Cafe_ret_string(s, len);
}

static int32_t W_script_error(wasm_exec_env_t env, char* msg, uint32_t len)
{
	(void)env;
	return Cafe_script_error(msg, len);
}

static int32_t W_chat_text(wasm_exec_env_t env, char* buf, uint32_t cap)
{
	(void)env;
	return Cafe_chat_text(buf, cap);
}

static float W_usercmd_get(wasm_exec_env_t env, int32_t field)
{
	(void)env;
	return Cafe_usercmd_get(field);
}

static int32_t W_usercmd_set(wasm_exec_env_t env, int32_t field, float v)
{
	(void)env;
	return Cafe_usercmd_set(field, v);
}

static int32_t W_usercmd_buttons(wasm_exec_env_t env)
{
	(void)env;
	return Cafe_usercmd_buttons();
}

static int32_t W_usercmd_clear_buttons(wasm_exec_env_t env, int32_t mask)
{
	(void)env;
	return Cafe_usercmd_clear_buttons(mask);
}

static int32_t W_player_max(wasm_exec_env_t env)
{
	(void)env;
	return Cafe_player_max();
}

static int32_t W_player_connected(wasm_exec_env_t env, int32_t slot)
{
	(void)env;
	return Cafe_player_connected(slot);
}

static int32_t W_player_name(wasm_exec_env_t env, int32_t slot, char* buf, uint32_t cap)
{
	(void)env;
	return Cafe_player_name(slot, buf, cap);
}

static int32_t W_player_uid(wasm_exec_env_t env, int32_t slot, char* buf, uint32_t cap)
{
	(void)env;
	return Cafe_player_uid(slot, buf, cap);
}

static uint32_t W_player_ent(wasm_exec_env_t env, int32_t slot)
{
	(void)env;
	return Cafe_player_ent(slot);
}

static int32_t W_ent_valid(wasm_exec_env_t env, uint32_t ent)
{
	(void)env;
	return Cafe_ent_valid(ent);
}

static int32_t W_ent_health(wasm_exec_env_t env, uint32_t ent)
{
	(void)env;
	return Cafe_ent_health(ent);
}

static int32_t W_ent_team(wasm_exec_env_t env, uint32_t ent)
{
	(void)env;
	return Cafe_ent_team(ent);
}

static int32_t W_ent_origin(wasm_exec_env_t env, uint32_t ent, float* out, uint32_t outBytes)
{
	(void)env;
	return Cafe_ent_origin(ent, out, outBytes);
}

static int32_t W_ent_set_health(wasm_exec_env_t env, uint32_t ent, int32_t hp)
{
	(void)env;
	return Cafe_ent_set_health(ent, hp);
}

static int32_t W_net_send(wasm_exec_env_t env, int32_t slot, void* data, uint32_t len)
{
	(void)env;
	return Cafe_net_send(slot, data, len);
}

static int32_t W_net_read(wasm_exec_env_t env, void* buf, uint32_t cap)
{
	(void)env;
	return Cafe_net_read(buf, cap);
}

static int32_t W_storage_get(wasm_exec_env_t env, char* key, uint32_t keyLen, void* buf, uint32_t cap)
{
	(void)env;
	return Cafe_storage_get(key, keyLen, buf, cap);
}

static int32_t W_storage_set(wasm_exec_env_t env, char* key, uint32_t keyLen, void* val, uint32_t valLen)
{
	(void)env;
	return Cafe_storage_set(key, keyLen, val, valLen);
}

static int32_t W_storage_delete(wasm_exec_env_t env, char* key, uint32_t keyLen)
{
	(void)env;
	return Cafe_storage_delete(key, keyLen);
}

static int32_t W_file_read(wasm_exec_env_t env, char* path, uint32_t pathLen, void* buf, uint32_t cap)
{
	(void)env;
	return Cafe_file_read(path, pathLen, buf, cap);
}

static int32_t W_file_write(wasm_exec_env_t env, char* path, uint32_t pathLen, void* data, uint32_t len)
{
	(void)env;
	return Cafe_file_write(path, pathLen, data, len);
}

static int32_t W_file_delete(wasm_exec_env_t env, char* path, uint32_t pathLen)
{
	(void)env;
	return Cafe_file_delete(path, pathLen);
}

static int32_t W_file_list(wasm_exec_env_t env, char* dir, uint32_t dirLen, char* buf, uint32_t cap)
{
	(void)env;
	return Cafe_file_list(dir, dirLen, buf, cap);
}

static int32_t W_file_size(wasm_exec_env_t env, char* path, uint32_t pathLen)
{
	(void)env;
	return Cafe_file_size(path, pathLen);
}

static int32_t W_timer_set(wasm_exec_env_t env, uint32_t ms, int32_t repeat)
{
	(void)env;
	return Cafe_timer_set(ms, repeat);
}

static int32_t W_timer_cancel(wasm_exec_env_t env, int32_t id)
{
	(void)env;
	return Cafe_timer_cancel(id);
}

static int32_t W_http_request(wasm_exec_env_t env, int32_t method, char* url, uint32_t urlLen, void* body, uint32_t bodyLen)
{
	(void)env;
	return Cafe_http_request(method, url, urlLen, body, bodyLen);
}

static int32_t W_http_read(wasm_exec_env_t env, void* buf, uint32_t cap)
{
	(void)env;
	return Cafe_http_read(buf, cap);
}

static int32_t W_http_header(wasm_exec_env_t env, char* name, uint32_t nameLen, char* value, uint32_t valueLen)
{
	(void)env;
	return Cafe_http_header(name, nameLen, value, valueLen);
}

static int32_t W_arg_vector(wasm_exec_env_t env, int32_t i, float* out, uint32_t outBytes)
{
	(void)env;
	return Cafe_arg_vector(i, out, outBytes);
}

static int32_t W_ret_vector(wasm_exec_env_t env, float x, float y, float z)
{
	(void)env;
	return Cafe_ret_vector(x, y, z);
}

static uint32_t W_arg_ent(wasm_exec_env_t env, int32_t i)
{
	(void)env;
	return Cafe_arg_ent(i);
}

static int32_t W_ret_ent(wasm_exec_env_t env, uint32_t ent)
{
	(void)env;
	return Cafe_ret_ent(ent);
}

static uint32_t W_local_player(wasm_exec_env_t env)
{
	(void)env;
	return Cafe_local_player();
}

static int32_t W_script_push_int(wasm_exec_env_t env, int32_t v)
{
	(void)env;
	return Cafe_script_push_int(v);
}

static int32_t W_script_push_float(wasm_exec_env_t env, float v)
{
	(void)env;
	return Cafe_script_push_float(v);
}

static int32_t W_script_push_bool(wasm_exec_env_t env, int32_t v)
{
	(void)env;
	return Cafe_script_push_bool(v);
}

static int32_t W_script_push_string(wasm_exec_env_t env, char* s, uint32_t len)
{
	(void)env;
	return Cafe_script_push_string(s, len);
}

static int32_t W_script_push_vector(wasm_exec_env_t env, float x, float y, float z)
{
	(void)env;
	return Cafe_script_push_vector(x, y, z);
}

static int32_t W_script_push_ent(wasm_exec_env_t env, uint32_t ent)
{
	(void)env;
	return Cafe_script_push_ent(ent);
}

static int32_t W_script_call(wasm_exec_env_t env, int32_t vm, char* name, uint32_t nameLen)
{
	(void)env;
	return Cafe_script_call(vm, name, nameLen);
}

static int32_t W_plugin_find(wasm_exec_env_t env, char* id, uint32_t idLen)
{
	(void)env;
	return Cafe_plugin_find(id, idLen);
}

static int32_t W_plugin_send(wasm_exec_env_t env, char* id, uint32_t idLen, void* data, uint32_t len)
{
	(void)env;
	return Cafe_plugin_send(id, idLen, data, len);
}

static int32_t W_plugin_message_from(wasm_exec_env_t env, char* buf, uint32_t cap)
{
	(void)env;
	return Cafe_plugin_message_from(buf, cap);
}

static int32_t W_plugin_message_read(wasm_exec_env_t env, void* buf, uint32_t cap)
{
	(void)env;
	return Cafe_plugin_message_read(buf, cap);
}

static NativeSymbol s_cafeSyms[] =
{
	{ "api_version", (void*)W_api_version, "()i", NULL },
	{ "realm", (void*)W_realm, "()i", NULL },
	{ "log", (void*)W_log, "(i*~)i", NULL },
	{ "time", (void*)W_time, "()F", NULL },
	{ "convar_register", (void*)W_convar_register, "(*~*~*~i)i", NULL },
	{ "convar_get_int", (void*)W_convar_get_int, "(i)i", NULL },
	{ "convar_get_float", (void*)W_convar_get_float, "(i)f", NULL },
	{ "convar_get_string", (void*)W_convar_get_string, "(i*~)i", NULL },
	{ "convar_set_string", (void*)W_convar_set_string, "(i*~)i", NULL },
	{ "concommand_register", (void*)W_concommand_register, "(*~*~i)i", NULL },
	{ "cmd_argc", (void*)W_cmd_argc, "()i", NULL },
	{ "cmd_arg", (void*)W_cmd_arg, "(i*~)i", NULL },
	{ "script_register", (void*)W_script_register, "(i*~*~ii)i", NULL },
	{ "arg_count", (void*)W_arg_count, "()i", NULL },
	{ "arg_int", (void*)W_arg_int, "(i)i", NULL },
	{ "arg_float", (void*)W_arg_float, "(i)f", NULL },
	{ "arg_bool", (void*)W_arg_bool, "(i)i", NULL },
	{ "arg_string", (void*)W_arg_string, "(i*~)i", NULL },
	{ "ret_int", (void*)W_ret_int, "(i)i", NULL },
	{ "ret_float", (void*)W_ret_float, "(f)i", NULL },
	{ "ret_bool", (void*)W_ret_bool, "(i)i", NULL },
	{ "ret_string", (void*)W_ret_string, "(*~)i", NULL },
	{ "script_error", (void*)W_script_error, "(*~)i", NULL },
	{ "chat_text", (void*)W_chat_text, "(*~)i", NULL },
	{ "usercmd_get", (void*)W_usercmd_get, "(i)f", NULL },
	{ "usercmd_set", (void*)W_usercmd_set, "(if)i", NULL },
	{ "usercmd_buttons", (void*)W_usercmd_buttons, "()i", NULL },
	{ "usercmd_clear_buttons", (void*)W_usercmd_clear_buttons, "(i)i", NULL },
	{ "player_max", (void*)W_player_max, "()i", NULL },
	{ "player_connected", (void*)W_player_connected, "(i)i", NULL },
	{ "player_name", (void*)W_player_name, "(i*~)i", NULL },
	{ "player_uid", (void*)W_player_uid, "(i*~)i", NULL },
	{ "player_ent", (void*)W_player_ent, "(i)i", NULL },
	{ "ent_valid", (void*)W_ent_valid, "(i)i", NULL },
	{ "ent_health", (void*)W_ent_health, "(i)i", NULL },
	{ "ent_team", (void*)W_ent_team, "(i)i", NULL },
	{ "ent_origin", (void*)W_ent_origin, "(i*~)i", NULL },
	{ "ent_set_health", (void*)W_ent_set_health, "(ii)i", NULL },
	{ "net_send", (void*)W_net_send, "(i*~)i", NULL },
	{ "net_read", (void*)W_net_read, "(*~)i", NULL },
	{ "storage_get", (void*)W_storage_get, "(*~*~)i", NULL },
	{ "storage_set", (void*)W_storage_set, "(*~*~)i", NULL },
	{ "storage_delete", (void*)W_storage_delete, "(*~)i", NULL },
	{ "file_read", (void*)W_file_read, "(*~*~)i", NULL },
	{ "file_write", (void*)W_file_write, "(*~*~)i", NULL },
	{ "file_delete", (void*)W_file_delete, "(*~)i", NULL },
	{ "file_list", (void*)W_file_list, "(*~*~)i", NULL },
	{ "file_size", (void*)W_file_size, "(*~)i", NULL },
	{ "timer_set", (void*)W_timer_set, "(ii)i", NULL },
	{ "timer_cancel", (void*)W_timer_cancel, "(i)i", NULL },
	{ "http_request", (void*)W_http_request, "(i*~*~)i", NULL },
	{ "http_read", (void*)W_http_read, "(*~)i", NULL },
	{ "http_header", (void*)W_http_header, "(*~*~)i", NULL },
	{ "arg_vector", (void*)W_arg_vector, "(i*~)i", NULL },
	{ "ret_vector", (void*)W_ret_vector, "(fff)i", NULL },
	{ "arg_ent", (void*)W_arg_ent, "(i)i", NULL },
	{ "ret_ent", (void*)W_ret_ent, "(i)i", NULL },
	{ "local_player", (void*)W_local_player, "()i", NULL },
	{ "script_push_int", (void*)W_script_push_int, "(i)i", NULL },
	{ "script_push_float", (void*)W_script_push_float, "(f)i", NULL },
	{ "script_push_bool", (void*)W_script_push_bool, "(i)i", NULL },
	{ "script_push_string", (void*)W_script_push_string, "(*~)i", NULL },
	{ "script_push_vector", (void*)W_script_push_vector, "(fff)i", NULL },
	{ "script_push_ent", (void*)W_script_push_ent, "(i)i", NULL },
	{ "script_call", (void*)W_script_call, "(i*~)i", NULL },
	{ "plugin_find", (void*)W_plugin_find, "(*~)i", NULL },
	{ "plugin_send", (void*)W_plugin_send, "(*~*~)i", NULL },
	{ "plugin_message_from", (void*)W_plugin_message_from, "(*~)i", NULL },
	{ "plugin_message_read", (void*)W_plugin_message_read, "(*~)i", NULL },
};

static NativeSymbol s_wasiSyms[] =
{
	{ "fd_write", (void*)Wasi_FdWrite, "(iiii)i", NULL },
	{ "clock_time_get", (void*)Wasi_Clock, "(iIi)i", NULL },
	{ "random_get", (void*)Wasi_Random, "(*~)i", NULL },
	{ "proc_exit", (void*)Wasi_ProcExit, "(i)i", NULL },
	{ "environ_sizes_get", (void*)Wasi_Sizes, "(ii)i", NULL },
	{ "args_sizes_get", (void*)Wasi_Sizes, "(ii)i", NULL },
	{ "environ_get", (void*)Wasi_Noop, "(ii)i", NULL },
	{ "args_get", (void*)Wasi_Noop, "(ii)i", NULL },
	{ "fd_close", (void*)Wasi_BadFd1, "(i)i", NULL },
	{ "fd_seek", (void*)Wasi_FdSeek, "(iIii)i", NULL },
	{ "fd_fdstat_get", (void*)Wasi_BadFd2, "(ii)i", NULL },
};

static bool ReadU32(const uint8_t* p, uint32_t n, uint32_t* io, uint32_t* out)
{
	uint32_t v = 0;
	for (int i = 0; i < 5; ++i)
	{
		if (*io >= n)
			return false;
		uint8_t b = p[(*io)++];
		if (i == 4 && (b & 0x80))
			return false;
		v |= (uint32_t)(b & 0x7f) << (i * 7);
		if ((b & 0x80) == 0)
		{
			*out = v;
			return true;
		}
	}
	return false;
}

bool PluginWasm_HasStart(const uint8_t* bytes, uint32_t size)
{
	if (!bytes || size < 8)
		return true;
	if (bytes[0] != 0 || bytes[1] != 'a' || bytes[2] != 's' || bytes[3] != 'm')
		return true;
	uint32_t off = 8;
	while (off < size)
	{
		uint8_t id = bytes[off++];
		uint32_t sec = 0;
		if (!ReadU32(bytes, size, &off, &sec))
			return true;
		if (sec > size - off)
			return true;
		if (id == 8)
			return true;
		off += sec;
	}
	return false;
}

static void* CafeMalloc(unsigned int size)
{
	return malloc(size);
}

static void* CafeRealloc(void* ptr, unsigned int size)
{
	return realloc(ptr, size);
}

static void CafeFree(void* ptr)
{
	free(ptr);
}

bool PluginWasm_InitRuntime(void)
{
	RuntimeInitArgs init;
	memset(&init, 0, sizeof(init));
	init.mem_alloc_type = Alloc_With_Allocator;
	init.mem_alloc_option.allocator.malloc_func = (void*)CafeMalloc;
	init.mem_alloc_option.allocator.realloc_func = (void*)CafeRealloc;
	init.mem_alloc_option.allocator.free_func = (void*)CafeFree;
	init.running_mode = Mode_Interp;
	if (!wasm_runtime_full_init(&init))
		return false;
	if (!wasm_runtime_register_natives("cafe", s_cafeSyms, (uint32_t)(sizeof(s_cafeSyms) / sizeof(s_cafeSyms[0]))))
		return false;
	if (!wasm_runtime_register_natives("wasi_snapshot_preview1", s_wasiSyms, (uint32_t)(sizeof(s_wasiSyms) / sizeof(s_wasiSyms[0]))))
		return false;
	return true;
}

void PluginWasm_DestroyRuntime(void)
{
	wasm_runtime_destroy();
}

static bool WasmExportCellsOk(wasm_module_inst_t inst, wasm_function_inst_t fn, uint32_t maxCells, const char* name, char* err, uint32_t errCap)
{
	if (!inst || !fn)
		return true;
	const uint32_t n = wasm_func_get_result_count(fn, inst);
	uint32_t cells = 0;
	if (n > maxCells)
		cells = n;
	else if (n > 0)
	{
		wasm_valkind_t kinds[2];
		wasm_func_get_result_types(fn, inst, kinds);
		for (uint32_t i = 0; i < n; ++i)
			cells += (kinds[i] == WASM_I64 || kinds[i] == WASM_F64) ? 2u : 1u;
	}
	if (cells <= maxCells)
		return true;
	Warning(eDLL_T::ENGINE, "[PLUGIN] wasm export %s result cells\n", name ? name : "?");
	if (err && errCap)
		strncpy_s(err, errCap, "result cells", _TRUNCATE);
	return false;
}

static const char* s_cbNames[CAFE_CB_COUNT] =
{
	"cafe_plugin_init",
	"cafe_plugin_shutdown",
	"cafe_on_level_init",
	"cafe_on_level_shutdown",
	"cafe_on_frame",
	"cafe_on_client_connect",
	"cafe_on_client_disconnect",
	"cafe_on_chat",
	"cafe_on_usercmd",
	"cafe_on_net",
	"cafe_on_native",
	"cafe_on_command",
	"cafe_on_timer",
	"cafe_on_http",
	"cafe_on_player_spawned",
	"cafe_on_player_killed",
	"cafe_on_damage",
	"cafe_on_plugin_message"
};

bool PluginWasm_Load(CafePluginRec* p, uint8_t* bytes, uint32_t size, char* err, uint32_t errCap)
{
	if (err && errCap)
		err[0] = 0;
	if (!p || !bytes || size == 0 || size > 8 * 1024 * 1024)
	{
		if (err && errCap)
			strncpy_s(err, errCap, "wasm size", _TRUNCATE);
		return false;
	}
	if (PluginWasm_HasStart(bytes, size))
	{
		if (err && errCap)
			strncpy_s(err, errCap, "start section", _TRUNCATE);
		return false;
	}

	char werr[128];
	werr[0] = 0;
	wasm_module_t mod = wasm_runtime_load(bytes, size, werr, sizeof(werr));
	if (!mod)
	{
		if (err && errCap)
			strncpy_s(err, errCap, werr[0] ? werr : "load", _TRUNCATE);
		return false;
	}

	InstantiationArgs args;
	memset(&args, 0, sizeof(args));
	args.default_stack_size = 64 * 1024;
	args.host_managed_heap_size = 0;
	args.max_memory_pages = (PluginHost_HostRealm() == CAFE_REALM_CLIENT) ? 256 : 1024;
	wasm_module_inst_t inst = wasm_runtime_instantiate_ex(mod, &args, werr, sizeof(werr));
	if (!inst)
	{
		wasm_runtime_unload(mod);
		if (err && errCap)
			strncpy_s(err, errCap, werr[0] ? werr : "instantiate", _TRUNCATE);
		return false;
	}

	wasm_exec_env_t exec = wasm_runtime_create_exec_env(inst, 64 * 1024);
	if (!exec)
	{
		wasm_runtime_deinstantiate(inst);
		wasm_runtime_unload(mod);
		if (err && errCap)
			strncpy_s(err, errCap, "exec env", _TRUNCATE);
		return false;
	}

	wasm_function_inst_t initFn = wasm_runtime_lookup_function(inst, "cafe_plugin_init");
	if (!wasm_runtime_lookup_memory(inst, "memory") || !initFn)
	{
		wasm_runtime_destroy_exec_env(exec);
		wasm_runtime_deinstantiate(inst);
		wasm_runtime_unload(mod);
		if (err && errCap)
			strncpy_s(err, errCap, "missing export", _TRUNCATE);
		return false;
	}

	wasm_function_inst_t fns[CAFE_CB_COUNT];
	for (int i = 0; i < CAFE_CB_COUNT; ++i)
		fns[i] = (i == CAFE_CB_INIT) ? initFn : wasm_runtime_lookup_function(inst, s_cbNames[i]);
	wasm_function_inst_t initz = wasm_runtime_lookup_function(inst, "_initialize");

	if (!WasmExportCellsOk(inst, initFn, 2, "cafe_plugin_init", err, errCap))
	{
		wasm_runtime_destroy_exec_env(exec);
		wasm_runtime_deinstantiate(inst);
		wasm_runtime_unload(mod);
		return false;
	}
	for (int i = 0; i < CAFE_CB_COUNT; ++i)
	{
		if (i == CAFE_CB_INIT || !fns[i])
			continue;
		if (!WasmExportCellsOk(inst, fns[i], 2, s_cbNames[i], err, errCap))
		{
			wasm_runtime_destroy_exec_env(exec);
			wasm_runtime_deinstantiate(inst);
			wasm_runtime_unload(mod);
			return false;
		}
	}
	if (initz && !WasmExportCellsOk(inst, initz, 1, "_initialize", err, errCap))
	{
		wasm_runtime_destroy_exec_env(exec);
		wasm_runtime_deinstantiate(inst);
		wasm_runtime_unload(mod);
		return false;
	}

	p->wasmBytes = bytes;
	p->wasmSize = size;
	p->wasmMod = mod;
	p->wasmInst = inst;
	p->wasmEnv = exec;
	for (int i = 0; i < CAFE_CB_COUNT; ++i)
		p->wasmFn[i] = fns[i];
	p->wasmInitialize = initz;
	wasm_runtime_set_custom_data(inst, p);
	return true;
}

void PluginWasm_Unload(CafePluginRec* p)
{
	if (!p)
		return;
	if (p->wasmEnv)
		wasm_runtime_destroy_exec_env((wasm_exec_env_t)p->wasmEnv);
	if (p->wasmInst)
		wasm_runtime_deinstantiate((wasm_module_inst_t)p->wasmInst);
	if (p->wasmMod)
		wasm_runtime_unload((wasm_module_t)p->wasmMod);
	free(p->wasmBytes);
	p->wasmEnv = NULL;
	p->wasmInst = NULL;
	p->wasmMod = NULL;
	p->wasmBytes = NULL;
	p->wasmInitialize = NULL;
	for (int i = 0; i < CAFE_CB_COUNT; ++i)
		p->wasmFn[i] = NULL;
}

static int CbArgs(int cb)
{
	switch (cb)
	{
	case CAFE_CB_CONNECT:
	case CAFE_CB_DISCONNECT:
	case CAFE_CB_USERCMD:
	case CAFE_CB_NET:
	case CAFE_CB_COMMAND:
	case CAFE_CB_TIMER:
		return 1;
	case CAFE_CB_CHAT:
	case CAFE_CB_NATIVE:
	case CAFE_CB_PLUGIN_MSG:
		return 2;
	case CAFE_CB_HTTP:
	case CAFE_CB_DAMAGE:
		return 3;
	case CAFE_CB_PLAYER_SPAWNED:
		return 1;
	case CAFE_CB_PLAYER_KILLED:
		return 2;
	default:
		return 0;
	}
}

static bool CallFn(CafePluginRec* p, wasm_function_inst_t fn, int argc, uint32_t* argv, int limit, char* trap, uint32_t trapCap)
{
	wasm_module_inst_t inst = (wasm_module_inst_t)p->wasmInst;
	wasm_exec_env_t env = (wasm_exec_env_t)p->wasmEnv;
	wasm_runtime_set_instruction_count_limit(env, limit);
	wasm_runtime_clear_exception(inst);
	bool ok = wasm_runtime_call_wasm(env, fn, (uint32_t)argc, argv);
	if (ok)
		return true;
	const char* ex = wasm_runtime_get_exception(inst);
	if (!ex || !ex[0])
		ex = "trap";
	if (trap && trapCap)
		strncpy_s(trap, trapCap, ex, _TRUNCATE);
	return false;
}

bool PluginWasm_Call(CafePluginRec* p, int cb, int32_t a, int32_t b, int32_t c, int limit, int32_t* outRc, char* trap, uint32_t trapCap)
{
	if (outRc)
		*outRc = 0;
	if (!p || cb < 0 || cb >= CAFE_CB_COUNT)
		return false;
	wasm_function_inst_t fn = (wasm_function_inst_t)p->wasmFn[cb];
	if (!fn)
		return false;
	uint32_t argv[3];
	argv[0] = (uint32_t)a;
	argv[1] = (uint32_t)b;
	argv[2] = (uint32_t)c;
	int argc = CbArgs(cb);
	if (!CallFn(p, fn, argc, argv, limit, trap, trapCap))
		return false;
	if (outRc)
		*outRc = (int32_t)argv[0];
	return true;
}

bool PluginWasm_CallExport(CafePluginRec* p, int limit, char* trap, uint32_t trapCap)
{
	if (!p || !p->wasmInitialize)
		return true;
	uint32_t argv[1];
	argv[0] = 0;
	return CallFn(p, (wasm_function_inst_t)p->wasmInitialize, 0, argv, limit, trap, trapCap);
}
