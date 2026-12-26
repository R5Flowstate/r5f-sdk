#include "engine_mod_instance.h"
#include "engine_mod_hooks.h"
#include <stdio.h>
#include <string.h>
#include <string>
#include <vector>

extern int32_t PluginScript_Call(int32_t vm, const char* name, const CafeScriptCallArg* args, int argc);

static EngineModProductOps s_ops;
static void (*s_logFn)(int32_t level, const char* modId, const char* text) = nullptr;
static void* s_moduleBase = nullptr;
static uint32_t s_moduleSize = 0;
static int32_t s_product = 0;
static uint32_t s_exeTimestamp = 0;
static const char* s_sdkVersion = "";

EngineModInstance* EngineMod_FromPub(const FlowstateEngineMod* self)
{
	return self ? reinterpret_cast<EngineModInstance*>(const_cast<FlowstateEngineMod*>(self)) : nullptr;
}

static void ApiLog(const FlowstateEngineMod* self, int32_t level, const char* msg, uint32_t len)
{
	if (!s_logFn)
		return;
	char buf[1025];
	uint32_t n = len;
	if (n > 1024)
		n = 1024;
	if (!msg)
		n = 0;
	for (uint32_t i = 0; i < n; ++i)
	{
		const unsigned char c = (unsigned char)msg[i];
		buf[i] = (c < 0x20 || c == 0x7f) ? ' ' : (char)c;
	}
	buf[n] = 0;
	s_logFn(level, self ? self->id : "", buf);
}

static void* MemFind(const FlowstateEngineMod* self, const void* base, uint32_t span, const char* pattern)
{
	(void)self;
	return EngineModHooks_FindPattern((void*)base, span, pattern);
}

static int32_t MemFindAll(const FlowstateEngineMod* self, const void* base, uint32_t span, const char* pattern, void** out, int32_t max)
{
	(void)self;
	return EngineModHooks_FindAll((void*)base, span, pattern, out, max);
}

static void* MemRva(const FlowstateEngineMod* self, const void* base, uint32_t rva)
{
	(void)self;
	return EngineModHooks_RvaToPtr((void*)base, rva);
}

static int32_t MemPatch(const FlowstateEngineMod* self, void* target, const uint8_t* expect, const uint8_t* bytes, uint32_t len, const char* name)
{
	return EngineModHooks_Patch(self, target, expect, bytes, len, name);
}

static void* MemAllocNear(const FlowstateEngineMod* self, const void* target, uint32_t size)
{
	return EngineModHooks_AllocNear(self, target, size);
}

static int32_t HookAdd(const FlowstateEngineMod* self, void* target, void* detour, void** next, const char* name)
{
	return EngineModHooks_HookAdd(self, target, detour, next, name);
}

static int32_t HookRemove(const FlowstateEngineMod* self, void* target, void* detour)
{
	return EngineModHooks_HookRemove(self, target, detour);
}

static int32_t HookVTable(const FlowstateEngineMod* self, void* vtable, int32_t index, void* detour, void** next, const char* name)
{
	return EngineModHooks_HookVTable(self, vtable, index, detour, next, name);
}

static int32_t HookImport(const FlowstateEngineMod* self, const wchar_t* module, const char* importedModule, const char* importedName, void* detour, void** next, const char* name)
{
	return EngineModHooks_HookImport(self, module, importedModule, importedName, detour, next, name);
}

static void* LookupFind(const FlowstateEngineMod* self, const char* name)
{
	(void)self;
	return EngineModHooks_FindSdkFunction(name);
}

static int32_t EventAdd(const FlowstateEngineMod* self, int32_t eventId, FlowstateEngineEventFn fn, void* user)
{
	return EngineModHooks_AddEvent(self, eventId, fn, user);
}

static int32_t EventRemove(const FlowstateEngineMod* self, int32_t eventId, FlowstateEngineEventFn fn)
{
	return EngineModHooks_RemoveEvent(self, eventId, fn);
}

//-----------------------------------------------------------------------------
// Script args
//-----------------------------------------------------------------------------
struct FlowstateEngineScriptArgs
{
	CafeScriptArgs* a;
};

static bool ArgOk(const FlowstateEngineScriptArgs* args, int32_t index, int32_t type)
{
	return args && args->a && index >= 0 && index < args->a->argc && args->a->types[index] == type;
}

static int32_t Script_Argc(FlowstateEngineScriptArgs* args)
{
	return args && args->a ? args->a->argc : 0;
}

static int32_t Script_ArgType(FlowstateEngineScriptArgs* args, int32_t index)
{
	if (!args || !args->a || index < 0 || index >= args->a->argc)
		return FLOWSTATE_ENGINE_BADARG;
	return args->a->types[index];
}

static int32_t Script_ArgInt(FlowstateEngineScriptArgs* args, int32_t index)
{
	return ArgOk(args, index, CAFE_T_INT) ? args->a->ints[index] : 0;
}

static float Script_ArgFloat(FlowstateEngineScriptArgs* args, int32_t index)
{
	return ArgOk(args, index, CAFE_T_FLOAT) ? args->a->flts[index] : 0.f;
}

static int32_t Script_ArgBool(FlowstateEngineScriptArgs* args, int32_t index)
{
	return ArgOk(args, index, CAFE_T_BOOL) ? (args->a->bools[index] ? 1 : 0) : 0;
}

static const char* Script_ArgString(FlowstateEngineScriptArgs* args, int32_t index, uint32_t* outLen)
{
	if (outLen)
		*outLen = 0;
	if (!ArgOk(args, index, CAFE_T_STRING))
		return nullptr;
	if (outLen)
		*outLen = args->a->strLen[index];
	return args->a->strs[index];
}

static int32_t Script_ArgVector(FlowstateEngineScriptArgs* args, int32_t index, float out[3])
{
	if (!out || !ArgOk(args, index, CAFE_T_VECTOR))
		return FLOWSTATE_ENGINE_BADARG;
	out[0] = args->a->vecs[index][0];
	out[1] = args->a->vecs[index][1];
	out[2] = args->a->vecs[index][2];
	return FLOWSTATE_ENGINE_OK;
}

static uint32_t Script_ArgEntity(FlowstateEngineScriptArgs* args, int32_t index)
{
	return ArgOk(args, index, CAFE_T_ENT) ? args->a->ents[index] : 0;
}

static int32_t Script_RetInt(FlowstateEngineScriptArgs* args, int32_t value)
{
	if (!args || !args->a || args->a->retType != CAFE_T_INT)
		return FLOWSTATE_ENGINE_BADARG;
	args->a->retInt = value;
	args->a->hasRet = 1;
	return FLOWSTATE_ENGINE_OK;
}

static int32_t Script_RetFloat(FlowstateEngineScriptArgs* args, float value)
{
	if (!args || !args->a || args->a->retType != CAFE_T_FLOAT)
		return FLOWSTATE_ENGINE_BADARG;
	args->a->retFlt = value;
	args->a->hasRet = 1;
	return FLOWSTATE_ENGINE_OK;
}

static int32_t Script_RetBool(FlowstateEngineScriptArgs* args, int32_t value)
{
	if (!args || !args->a || args->a->retType != CAFE_T_BOOL)
		return FLOWSTATE_ENGINE_BADARG;
	args->a->retBool = value ? 1 : 0;
	args->a->hasRet = 1;
	return FLOWSTATE_ENGINE_OK;
}

static int32_t Script_RetString(FlowstateEngineScriptArgs* args, const char* text, uint32_t len)
{
	if (!args || !args->a || args->a->retType != CAFE_T_STRING)
		return FLOWSTATE_ENGINE_BADARG;
	if (len && !text)
		return FLOWSTATE_ENGINE_BADARG;
	uint32_t n = len;
	if (n >= CAFE_STRING_MAX)
		n = CAFE_STRING_MAX - 1;
	if (n)
		memcpy(args->a->retStr, text, n);
	args->a->retStr[n] = 0;
	args->a->retStrLen = n;
	args->a->hasRet = 1;
	return FLOWSTATE_ENGINE_OK;
}

static int32_t Script_RetVector(FlowstateEngineScriptArgs* args, float x, float y, float z)
{
	if (!args || !args->a || args->a->retType != CAFE_T_VECTOR)
		return FLOWSTATE_ENGINE_BADARG;
	args->a->retVec[0] = x;
	args->a->retVec[1] = y;
	args->a->retVec[2] = z;
	args->a->hasRet = 1;
	return FLOWSTATE_ENGINE_OK;
}

static int32_t Script_RetEntity(FlowstateEngineScriptArgs* args, uint32_t entity)
{
	if (!args || !args->a || args->a->retType != CAFE_T_ENT)
		return FLOWSTATE_ENGINE_BADARG;
	args->a->retEnt = entity;
	args->a->hasRet = 1;
	return FLOWSTATE_ENGINE_OK;
}

static int32_t Script_Error(FlowstateEngineScriptArgs* args, const char* text, uint32_t len)
{
	if (!args || !args->a)
		return FLOWSTATE_ENGINE_BADARG;
	if (len && !text)
		return FLOWSTATE_ENGINE_BADARG;
	uint32_t n = len;
	if (n > 255)
		n = 255;
	for (uint32_t i = 0; i < n; ++i)
	{
		const unsigned char c = (unsigned char)text[i];
		args->a->err[i] = (c < 0x20 || c == 0x7f) ? ' ' : (char)c;
	}
	args->a->err[n] = 0;
	if (n == 0)
		strncpy_s(args->a->err, "script error", _TRUNCATE);
	args->a->hasError = 1;
	return FLOWSTATE_ENGINE_OK;
}

static bool NameOk(const char* s, size_t n)
{
	if (!s || n < 1 || n > 48)
		return false;
	for (size_t i = 0; i < n; ++i)
	{
		const char c = s[i];
		if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_'))
			return false;
	}
	return true;
}

static int TypeCode(const char* s, size_t n)
{
	if (n == 3 && memcmp(s, "int", 3) == 0)
		return CAFE_T_INT;
	if (n == 5 && memcmp(s, "float", 5) == 0)
		return CAFE_T_FLOAT;
	if (n == 4 && memcmp(s, "bool", 4) == 0)
		return CAFE_T_BOOL;
	if (n == 6 && memcmp(s, "string", 6) == 0)
		return CAFE_T_STRING;
	if (n == 6 && memcmp(s, "vector", 6) == 0)
		return CAFE_T_VECTOR;
	if (n == 6 && memcmp(s, "entity", 6) == 0)
		return CAFE_T_ENT;
	if (n == 4 && memcmp(s, "void", 4) == 0)
		return CAFE_T_VOID;
	return -1;
}

static int MapCafe(int32_t rc)
{
	switch (rc)
	{
	case CAFE_OK: return FLOWSTATE_ENGINE_OK;
	case CAFE_DENIED: return FLOWSTATE_ENGINE_DENIED;
	case CAFE_BADARG: return FLOWSTATE_ENGINE_BADARG;
	case CAFE_NOTFOUND: return FLOWSTATE_ENGINE_NOTFOUND;
	case CAFE_FULL: return FLOWSTATE_ENGINE_FULL;
	default: return FLOWSTATE_ENGINE_ERR;
	}
}

static int32_t Script_Register(const FlowstateEngineMod* self, int32_t vm, const char* name, const char* argTypes, const char* retType, FlowstateEngineNativeFn fn, void* user)
{
	EngineModInstance* inst = EngineMod_FromPub(self);
	if (!inst || !fn || vm < 0 || vm > 2)
		return FLOWSTATE_ENGINE_BADARG;
	const size_t nlen = name ? strlen(name) : 0;
	if (!NameOk(name, nlen))
		return FLOWSTATE_ENGINE_BADARG;
	char aTypes[80];
	strncpy_s(aTypes, argTypes ? argTypes : "", _TRUNCATE);
	uint8_t types[CAFE_SCRIPT_ARGS_MAX];
	int argc = 0;
	const char* p = aTypes;
	while (*p)
	{
		while (*p == ' ' || *p == ',' || *p == '\t')
			++p;
		if (!*p)
			break;
		const char* start = p;
		while (*p && *p != ',' && *p != ' ' && *p != '\t')
			++p;
		const size_t tn = (size_t)(p - start);
		const int t = TypeCode(start, tn);
		if (t <= CAFE_T_VOID || t > CAFE_T_ENT)
			return FLOWSTATE_ENGINE_BADARG;
		if (argc >= CAFE_SCRIPT_ARGS_MAX)
			return FLOWSTATE_ENGINE_BADARG;
		types[argc++] = (uint8_t)t;
	}
	char rName[16];
	strncpy_s(rName, retType && retType[0] ? retType : "void", _TRUNCATE);
	const int rt = TypeCode(rName, strlen(rName));
	if (rt < CAFE_T_VOID || rt > CAFE_T_ENT)
		return FLOWSTATE_ENGINE_BADARG;
	if (inst->nNatives >= ENGINE_MOD_MAX_NATIVES)
		return FLOWSTATE_ENGINE_FULL;
	EngineModNative_t& nat = inst->natives[inst->nNatives];
	nat.vm = vm;
	nat.fnId = inst->nNatives;
	nat.fn = fn;
	nat.user = user;
	strncpy_s(nat.name, name, _TRUNCATE);
	strncpy_s(nat.argTypes, aTypes, _TRUNCATE);
	strncpy_s(nat.retName, rName, _TRUNCATE);
	nat.argc = argc;
	memcpy(nat.types, types, sizeof(types));
	nat.retType = rt;
	const int32_t rc = PluginHost_EngineScriptRegister(&inst->rec, vm, name, (uint32_t)nlen, types, (uint32_t)argc, rt, nat.fnId);
	if (rc != CAFE_OK)
		return MapCafe(rc);
	inst->nNatives++;
	return FLOWSTATE_ENGINE_OK;
}

static int32_t Script_Call(const FlowstateEngineMod* self, int32_t vm, const char* name, const FlowstateEngineScriptValue* args, int32_t argc, FlowstateEngineScriptValue* ret)
{
	(void)self;
	if (!name || !name[0] || argc < 0 || argc > CAFE_SCRIPT_ARGS_MAX || (argc && !args))
		return FLOWSTATE_ENGINE_BADARG;
	std::string strStore[CAFE_SCRIPT_ARGS_MAX];
	CafeScriptCallArg ca[CAFE_SCRIPT_ARGS_MAX];
	memset(ca, 0, sizeof(ca));
	for (int32_t i = 0; i < argc; ++i)
	{
		const FlowstateEngineScriptValue& v = args[i];
		if (v.type < FLOWSTATE_ENGINE_ARG_INT || v.type > FLOWSTATE_ENGINE_ARG_ENTITY)
			return FLOWSTATE_ENGINE_BADARG;
		ca[i].type = (uint8_t)v.type;
		ca[i].i = v.i;
		ca[i].f = v.f;
		ca[i].ent = v.ent;
		ca[i].vec[0] = v.v[0];
		ca[i].vec[1] = v.v[1];
		ca[i].vec[2] = v.v[2];
		if (v.type == FLOWSTATE_ENGINE_ARG_STRING)
		{
			const uint32_t n = v.sLen > 4095 ? 4095 : v.sLen;
			strStore[i].assign(v.s ? v.s : "", v.s ? n : 0);
			ca[i].str = const_cast<char*>(strStore[i].c_str());
			ca[i].strLen = (uint32_t)strStore[i].size();
		}
	}
	const int32_t rc = PluginScript_Call(vm, name, ca, argc);
	if (ret)
	{
		memset(ret, 0, sizeof(*ret));
		ret->type = FLOWSTATE_ENGINE_ARG_VOID;
	}
	if (rc < 0)
		return FLOWSTATE_ENGINE_ERR;
	return FLOWSTATE_ENGINE_OK;
}

//-----------------------------------------------------------------------------
// Entities
//-----------------------------------------------------------------------------
static void* EntResolve(const FlowstateEngineMod* self, uint32_t handle)
{
	(void)self;
	return s_ops.entityResolve ? s_ops.entityResolve(handle) : nullptr;
}

static int32_t EntClassName(const FlowstateEngineMod* self, void* entity, char* out, uint32_t cap)
{
	(void)self;
	if (!out || cap == 0)
		return FLOWSTATE_ENGINE_BADARG;
	out[0] = 0;
	if (!s_ops.entityClassName)
		return FLOWSTATE_ENGINE_NOTFOUND;
	return s_ops.entityClassName(entity, out, cap);
}

static int32_t EntNetvarOffset(const FlowstateEngineMod* self, const char* cls, const char* table, const char* prop)
{
	(void)self;
	if (!cls || !table || !prop)
		return -1;
	if (!s_ops.netvarOffset)
		return -1;
	return s_ops.netvarOffset(cls, table, prop);
}

//-----------------------------------------------------------------------------
// ConVars and commands
//-----------------------------------------------------------------------------
bool EngineModApi_ValidatePublicName(const char* fullName, size_t len)
{
	if (!fullName || len < 3 || len > 64)
		return false;
	static const char* const protectedPrefix[] = {
		"sdk_", "bridge_", "spire_", "demo_", "cl_local_", "rcon_", "cl_rcon_",
		"cl_onlineauth", "curl_", "sv_"
	};
	for (const char* p : protectedPrefix)
	{
		const size_t n = strlen(p);
		if (len > n && _strnicmp(fullName, p, n) == 0)
			return false;
	}
	for (size_t i = 0; i < len; ++i)
	{
		const char c = fullName[i];
		if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_'))
			return false;
	}
	return true;
}

static int32_t ConVarRegister(const FlowstateEngineMod* self, const char* name, const char* defaultValue, const char* help, int32_t flags)
{
	EngineModInstance* inst = EngineMod_FromPub(self);
	if (!inst || !name || (flags & ~FLOWSTATE_ENGINE_CVAR_ARCHIVE) != 0)
		return FLOWSTATE_ENGINE_BADARG;
	const size_t nlen = strlen(name);
	if (!NameOk(name, nlen))
		return FLOWSTATE_ENGINE_BADARG;
	char full[96];
	if (_snprintf_s(full, sizeof(full), _TRUNCATE, "%s_%s", inst->rec.id, name) < 0 || !EngineModApi_ValidatePublicName(full, strlen(full)))
		return FLOWSTATE_ENGINE_REFUSED;
	int cflags = 0;
	if (flags & FLOWSTATE_ENGINE_CVAR_ARCHIVE)
		cflags |= CAFE_CVAR_ARCHIVE;
	const char* def = defaultValue ? defaultValue : "";
	const char* hlp = help ? help : "";
	const int32_t rc = PluginHost_EngineConVarRegister(&inst->rec, name, (uint32_t)nlen, def, (uint32_t)strlen(def), hlp, (uint32_t)strlen(hlp), cflags);
	return rc >= 0 ? FLOWSTATE_ENGINE_OK : MapCafe(rc);
}

static int32_t ConCmdRegister(const FlowstateEngineMod* self, const char* name, const char* help, FlowstateEngineCommandFn fn, void* user)
{
	EngineModInstance* inst = EngineMod_FromPub(self);
	if (!inst || !name || !fn)
		return FLOWSTATE_ENGINE_BADARG;
	const size_t nlen = strlen(name);
	if (!NameOk(name, nlen))
		return FLOWSTATE_ENGINE_BADARG;
	char full[96];
	if (_snprintf_s(full, sizeof(full), _TRUNCATE, "%s_%s", inst->rec.id, name) < 0 || !EngineModApi_ValidatePublicName(full, strlen(full)))
		return FLOWSTATE_ENGINE_REFUSED;
	if (inst->nCmds >= ENGINE_MOD_MAX_COMMANDS)
		return FLOWSTATE_ENGINE_FULL;
	const int32_t cmdId = inst->nCmds;
	const char* hlp = help ? help : "";
	const int32_t rc = PluginHost_EngineConCommandRegister(&inst->rec, name, (uint32_t)nlen, hlp, (uint32_t)strlen(hlp), cmdId);
	if (rc != CAFE_OK)
		return MapCafe(rc);
	inst->cmds[cmdId].fn = fn;
	inst->cmds[cmdId].user = user;
	inst->nCmds++;
	return FLOWSTATE_ENGINE_OK;
}

static int32_t ConVarGetString(const FlowstateEngineMod* self, const char* name, char* out, uint32_t cap)
{
	EngineModInstance* inst = EngineMod_FromPub(self);
	if (!inst || !name)
		return FLOWSTATE_ENGINE_BADARG;
	const int32_t h = PluginHost_EngineConVarFind(&inst->rec, name);
	if (h < 0)
		return FLOWSTATE_ENGINE_NOTFOUND;
	CafePluginRec* prev = PluginHost_Current();
	const int prevCtx = PluginHost_Context();
	PluginHost_Bind(&inst->rec);
	const int32_t rc = Cafe_convar_get_string(h, out, cap);
	PluginHost_Unbind(prev, prevCtx);
	return rc >= 0 ? rc : MapCafe(rc);
}

static int32_t ConVarGetInt(const FlowstateEngineMod* self, const char* name)
{
	EngineModInstance* inst = EngineMod_FromPub(self);
	if (!inst || !name)
		return 0;
	const int32_t h = PluginHost_EngineConVarFind(&inst->rec, name);
	if (h < 0)
		return 0;
	CafePluginRec* prev = PluginHost_Current();
	const int prevCtx = PluginHost_Context();
	PluginHost_Bind(&inst->rec);
	const int32_t rc = Cafe_convar_get_int(h);
	PluginHost_Unbind(prev, prevCtx);
	return rc;
}

static float ConVarGetFloat(const FlowstateEngineMod* self, const char* name)
{
	EngineModInstance* inst = EngineMod_FromPub(self);
	if (!inst || !name)
		return 0.f;
	const int32_t h = PluginHost_EngineConVarFind(&inst->rec, name);
	if (h < 0)
		return 0.f;
	CafePluginRec* prev = PluginHost_Current();
	const int prevCtx = PluginHost_Context();
	PluginHost_Bind(&inst->rec);
	const float rc = Cafe_convar_get_float(h);
	PluginHost_Unbind(prev, prevCtx);
	return rc;
}

static int32_t ConVarSetString(const FlowstateEngineMod* self, const char* name, const char* value)
{
	EngineModInstance* inst = EngineMod_FromPub(self);
	if (!inst || !name || !value)
		return FLOWSTATE_ENGINE_BADARG;
	const int32_t h = PluginHost_EngineConVarFind(&inst->rec, name);
	if (h < 0)
		return FLOWSTATE_ENGINE_NOTFOUND;
	CafePluginRec* prev = PluginHost_Current();
	const int prevCtx = PluginHost_Context();
	PluginHost_Bind(&inst->rec);
	const int32_t rc = Cafe_convar_set_string(h, value, (uint32_t)strlen(value));
	PluginHost_Unbind(prev, prevCtx);
	return MapCafe(rc);
}

//-----------------------------------------------------------------------------
// Messages
//-----------------------------------------------------------------------------
static int32_t MsgSend(const FlowstateEngineMod* self, int32_t slot, const void* data, uint32_t len)
{
	EngineModInstance* inst = EngineMod_FromPub(self);
	if (!inst || (len && !data))
		return FLOWSTATE_ENGINE_BADARG;
	CafePluginRec* prev = PluginHost_Current();
	const int prevCtx = PluginHost_Context();
	PluginHost_Bind(&inst->rec);
	const int32_t rc = Cafe_net_send(slot, data, len);
	PluginHost_Unbind(prev, prevCtx);
	return MapCafe(rc);
}

static int32_t MsgRead(const FlowstateEngineMod* self, void* out, uint32_t cap)
{
	EngineModInstance* inst = EngineMod_FromPub(self);
	if (!inst)
		return FLOWSTATE_ENGINE_BADARG;
	// Only valid inside the mod's own message event. Binding here would clear that context.
	if (PluginHost_Current() != &inst->rec)
		return FLOWSTATE_ENGINE_REFUSED;
	const int32_t rc = Cafe_net_read(out, cap);
	return rc >= 0 ? rc : MapCafe(rc);
}

//-----------------------------------------------------------------------------
// Tables
//-----------------------------------------------------------------------------
static const FlowstateEngineMem s_mem = {
	(uint32_t)sizeof(FlowstateEngineMem), 1u,
	&MemFind, &MemFindAll, &MemRva, &MemPatch, &MemAllocNear
};

static const FlowstateEngineHooks s_hooks = {
	(uint32_t)sizeof(FlowstateEngineHooks), 1u,
	&HookAdd, &HookRemove, &HookVTable, &HookImport
};

static const FlowstateEngineLookup s_lookup = {
	(uint32_t)sizeof(FlowstateEngineLookup), 1u, &LookupFind
};

static const FlowstateEngineEvents s_events = {
	(uint32_t)sizeof(FlowstateEngineEvents), 1u, &EventAdd, &EventRemove
};

static const FlowstateEngineScripts s_scripts = {
	(uint32_t)sizeof(FlowstateEngineScripts), 1u,
	&Script_Register, &Script_Call,
	&Script_Argc, &Script_ArgType, &Script_ArgInt, &Script_ArgFloat, &Script_ArgBool,
	&Script_ArgString, &Script_ArgVector, &Script_ArgEntity,
	&Script_RetInt, &Script_RetFloat, &Script_RetBool, &Script_RetString, &Script_RetVector,
	&Script_RetEntity, &Script_Error
};

static const FlowstateEngineEntities s_entities = {
	(uint32_t)sizeof(FlowstateEngineEntities), 1u,
	&EntResolve, &EntClassName, &EntNetvarOffset
};

static const FlowstateEngineConVars s_convars = {
	(uint32_t)sizeof(FlowstateEngineConVars), 1u,
	&ConVarRegister, &ConCmdRegister, &ConVarGetString, &ConVarGetInt, &ConVarGetFloat, &ConVarSetString
};

static const FlowstateEngineMessages s_messages = {
	(uint32_t)sizeof(FlowstateEngineMessages), 1u, &MsgSend, &MsgRead
};

void EngineModApi_SetProductOps(const EngineModProductOps* ops)
{
	if (ops)
		s_ops = *ops;
	else
		memset(&s_ops, 0, sizeof(s_ops));
}

void EngineModApi_SetLog(void (*logFn)(int32_t level, const char* modId, const char* text))
{
	s_logFn = logFn;
}

void EngineModApi_SetModule(void* base, uint32_t size, int32_t product, uint32_t exeTimestamp, const char* sdkVersion)
{
	s_moduleBase = base;
	s_moduleSize = size;
	s_product = product;
	s_exeTimestamp = exeTimestamp;
	s_sdkVersion = sdkVersion ? sdkVersion : "";
}

void EngineModApi_Fill(EngineModInstance& inst)
{
	memset(&inst.pub, 0, sizeof(inst.pub));
	inst.pub.size = (uint32_t)sizeof(FlowstateEngineMod);
	inst.pub.version = FLOWSTATE_ENGINE_MOD_VERSION;
	inst.pub.product = s_product;
	inst.pub.abi = (int32_t)FLOWSTATE_ENGINE_API_VERSION;
	inst.pub.exeTimestamp = s_exeTimestamp;
	inst.pub.sdkVersion = inst.sdkVersion.c_str();
	inst.pub.id = inst.id.c_str();
	inst.pub.versionString = inst.version.c_str();
	inst.pub.folder = inst.folder.c_str();
	memset(&inst.api, 0, sizeof(inst.api));
	inst.api.size = (uint32_t)sizeof(FlowstateEngineApi);
	inst.api.version = FLOWSTATE_ENGINE_API_VERSION;
	inst.api.product = s_product;
	inst.api.exeTimestamp = s_exeTimestamp;
	inst.api.sdkVersion = inst.sdkVersion.c_str();
	inst.api.moduleBase = s_moduleBase;
	inst.api.moduleSize = s_moduleSize;
	inst.api.installDir = inst.installRoot.c_str();
	inst.api.modDir = inst.modDir.c_str();
	inst.api.installDirW = inst.installRootW.c_str();
	inst.api.modDirW = inst.modDirW.c_str();
	inst.api.log = &ApiLog;
	inst.api.mem = &s_mem;
	inst.api.hooks = &s_hooks;
	inst.api.lookup = &s_lookup;
	inst.api.events = &s_events;
	inst.api.scripts = &s_scripts;
	inst.api.entities = &s_entities;
	inst.api.convars = &s_convars;
	inst.api.messages = &s_messages;
}

void EngineModApi_Free(EngineModInstance& inst)
{
	inst.nNatives = 0;
	inst.nCmds = 0;
}

int32_t EngineModApi_InvokeNative(EngineModInstance* inst, int32_t vm, int32_t fnId)
{
	if (!inst || inst->disabled || fnId < 0 || fnId >= inst->nNatives)
		return 0;
	EngineModNative_t& nat = inst->natives[fnId];
	if (nat.vm != vm || !nat.fn)
		return 0;
	CafeScriptArgs* const pa = PluginNatives_Active();
	if (!pa)
		return 0;
	FlowstateEngineScriptArgs args{ pa };
	bool faulted = false;
	if (g_pfnEngineModGuard)
		g_pfnEngineModGuard(true);
	__try
	{
		nat.fn(&inst->pub, &args, nat.user);
	}
	__except (EXCEPTION_EXECUTE_HANDLER)
	{
		faulted = true;
	}
	if (g_pfnEngineModGuard)
		g_pfnEngineModGuard(false);
	if (faulted)
	{
		inst->faulted = true;
		inst->disabled = true;
		inst->rec.disabled = 1;
		pa->hasError = 1;
		strncpy_s(pa->err, "engine mod native fault", _TRUNCATE);
		EngineModHooks_RemoveOwner(&inst->pub);
		if (s_logFn)
			s_logFn(FLOWSTATE_ENGINE_LOG_WARN, inst->id.c_str(), "native faulted; mod hooks and patches removed");
	}
	return 0;
}

int32_t EngineModApi_InvokeCommand(EngineModInstance* inst, int32_t cmdId)
{
	if (!inst || inst->disabled || cmdId < 0 || cmdId >= inst->nCmds || !inst->cmds[cmdId].fn)
		return CAFE_OK;
	int32_t argc = 0;
	if (s_ops.commandArgc)
		s_ops.commandArgc(&argc);
	if (argc < 0)
		argc = 0;
	if (argc > 32)
		argc = 32;
	char argBuf[32][256];
	const char* argv[32];
	for (int32_t i = 0; i < argc; ++i)
	{
		if (s_ops.commandArg)
			s_ops.commandArg(i, argBuf[i], sizeof(argBuf[i]));
		else
			argBuf[i][0] = 0;
		argv[i] = argBuf[i];
	}
	bool faulted = false;
	if (g_pfnEngineModGuard)
		g_pfnEngineModGuard(true);
	__try
	{
		inst->cmds[cmdId].fn(inst->cmds[cmdId].user, argc, argv);
	}
	__except (EXCEPTION_EXECUTE_HANDLER)
	{
		faulted = true;
	}
	if (g_pfnEngineModGuard)
		g_pfnEngineModGuard(false);
	if (faulted)
	{
		inst->faulted = true;
		inst->disabled = true;
		inst->rec.disabled = 1;
		EngineModHooks_RemoveOwner(&inst->pub);
		if (s_logFn)
			s_logFn(FLOWSTATE_ENGINE_LOG_WARN, inst->id.c_str(), "command faulted; mod disabled, hooks and patches removed");
	}
	return CAFE_OK;
}

int32_t EngineModApi_InitTrampoline(EngineModInstance* inst)
{
	if (!inst || !inst->mod)
		return CAFE_ERR;
	FlowstateEngineInitFn fn = (FlowstateEngineInitFn)GetProcAddress(inst->mod, "FlowstateEngine_Init");
	if (!fn)
		return CAFE_ERR;
	bool ok = false;
	bool faulted = false;
	inst->initRan = true;
	if (g_pfnEngineModGuard)
		g_pfnEngineModGuard(true);
	__try
	{
		ok = fn(&inst->api, &inst->pub);
	}
	__except (EXCEPTION_EXECUTE_HANDLER)
	{
		faulted = true;
	}
	if (g_pfnEngineModGuard)
		g_pfnEngineModGuard(false);
	if (faulted)
	{
		inst->faulted = true;
		return CAFE_ERR;
	}
	inst->initOk = ok;
	return ok ? CAFE_OK : CAFE_ERR;
}
