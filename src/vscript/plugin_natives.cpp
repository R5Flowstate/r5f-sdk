#include "core/stdafx.h"
#include "vscript/plugin_natives.h"
#include "pluginsystem/pluginhost.h"
#include "game/shared/vscript_gamedll_defs.h"
#include "vscript/languages/squirrel_re/vsquirrel.h"
#include <utility>

#if !defined(CLIENT_DLL)
#include "game/shared/sdk_entity_state.h"
#include "game/shared/weapon_script_vars.h"
#include "game/server/baseentity.h"
#include "game/server/script_error_guard.h"
#include "game/server/vscript_server_natives.h"
#endif // !CLIENT_DLL

static const int kSlots = 1024;

struct CafeNativeSlot
{
	bool used;
	bool added;
	CafePluginRec* plugin;
	int32_t fnId;
	int32_t retType;
	int argc;
	uint8_t types[CAFE_SCRIPT_ARGS_MAX];
	int registeredGen;
	char scriptName[96];
	char nativeName[96];
	char params[160];
	char retName[16];
	char help[4];
	ScriptFunctionBinding_t binding;
};

static CafeNativeSlot s_slots[3][kSlots];
static SQInteger (*s_thunk[3][kSlots])(HSQUIRRELVM);
static CafeScriptArgs* s_pActive = NULL;
static int s_gen = 0;
static CSquirrelVM* s_passVm = NULL;
static bool s_bThunks = false;
static bool s_bRegWarn = false;

static SQInteger PluginNatives_Invoke(HSQUIRRELVM v, int vm, int slot);

template<int Vm, int Slot>
struct CafeThunk
{
	static SQInteger Fn(HSQUIRRELVM v)
	{
		return PluginNatives_Invoke(v, Vm, Slot);
	}
};

template<int Vm, size_t... I>
static void FillThunks(std::index_sequence<I...>)
{
	SQInteger (*fns[])(HSQUIRRELVM) = { &CafeThunk<Vm, (int)I>::Fn... };
	for (size_t i = 0; i < sizeof...(I); ++i)
		s_thunk[Vm][i] = fns[i];
}

static void InitThunks(void)
{
	if (s_bThunks)
		return;
	s_bThunks = true;
	FillThunks<0>(std::make_index_sequence<kSlots>{});
	FillThunks<1>(std::make_index_sequence<kSlots>{});
	FillThunks<2>(std::make_index_sequence<kSlots>{});
}

static bool NameOk(const char* s, uint32_t n)
{
	if (!s || n < 1 || n > CAFE_NAME_MAX)
		return false;
	for (uint32_t i = 0; i < n; ++i)
	{
		char c = s[i];
		bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_';
		if (!ok)
			return false;
	}
	return true;
}

static const char* TypeName(int t)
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

static uint32_t EntityHandleOf(const void* pEnt)
{
	if (!pEnt)
		return 0;
	// IHandleEntity::m_RefEHandle.m_Index sits at entity+0x8.
	return *reinterpret_cast<const uint32_t*>(reinterpret_cast<const uint8_t*>(pEnt) + 0x8);
}

static void PushEntityHandle(HSQUIRRELVM v, uint32_t handle)
{
	if (handle == 0 || handle == 0xFFFFFFFFu)
	{
		sq_pushnull(v);
		return;
	}
#if defined(CLIENT_DLL)
	// No client-side entity push is resolved in this build.
	static bool s_bOnce = false;
	if (!s_bOnce)
	{
		s_bOnce = true;
		Warning(eDLL_T::ENGINE, "[PLUGIN] entity return is not available on the client\n");
	}
	(void)v;
	sq_pushnull(v);
#else
	void* pEnt = SDKEntityState_Resolve(SDKEntityHandle(handle), ESide::Server);
	if (!pEnt)
	{
		sq_pushnull(v);
		return;
	}
	if (!v_CSquirrelVM_PushEntity_Server)
	{
		static bool s_bOnce = false;
		if (!s_bOnce)
		{
			s_bOnce = true;
			Warning(eDLL_T::ENGINE, "[PLUGIN] entity return is not available on the server\n");
		}
		sq_pushnull(v);
		return;
	}
	v_CSquirrelVM_PushEntity_Server(v, pEnt);
#endif
}

static void PushDefault(HSQUIRRELVM v, int ret)
{
	switch (ret)
	{
	case CAFE_T_INT:
		sq_pushinteger(v, 0);
		break;
	case CAFE_T_FLOAT:
		sq_pushfloat(v, 0);
		break;
	case CAFE_T_BOOL:
		sq_pushbool(v, 0);
		break;
	case CAFE_T_STRING:
		sq_pushstring(v, "", 0);
		break;
	case CAFE_T_VECTOR:
	{
		SQVector3D zero(0, 0, 0);
		sq_pushvector(v, &zero);
		break;
	}
	case CAFE_T_ENT:
		sq_pushnull(v);
		break;
	default:
		break;
	}
}

static void PushRet(HSQUIRRELVM v, const CafeScriptArgs* args, int ret)
{
	if (!args || !args->hasRet)
	{
		PushDefault(v, ret);
		return;
	}
	switch (ret)
	{
	case CAFE_T_INT:
		sq_pushinteger(v, args->retInt);
		break;
	case CAFE_T_FLOAT:
		sq_pushfloat(v, args->retFlt);
		break;
	case CAFE_T_BOOL:
		sq_pushbool(v, args->retBool ? 1 : 0);
		break;
	case CAFE_T_STRING:
		sq_pushstring(v, args->retStr, (SQInteger)args->retStrLen);
		break;
	case CAFE_T_VECTOR:
	{
		SQVector3D vec(args->retVec[0], args->retVec[1], args->retVec[2]);
		sq_pushvector(v, &vec);
		break;
	}
	case CAFE_T_ENT:
		PushEntityHandle(v, args->retEnt);
		break;
	default:
		break;
	}
}

static bool Raise(HSQUIRRELVM v, const char* msg)
{
	if (v_SQVM_ScriptError)
		v_SQVM_ScriptError("%s", msg ? msg : "script error");
	else
		Warning(eDLL_T::ENGINE, "[PLUGIN] %s\n", msg ? msg : "script error");
	return false;
}

// Bad arguments from script return the type's default on the server: an
// uncaught VM error schedules a host shutdown.
static bool BadArg(HSQUIRRELVM v, const char* msg)
{
#if defined(CLIENT_DLL)
	Raise(v, msg);
#else
	(void)v;
	(void)msg;
#endif // CLIENT_DLL
	return false;
}

static bool RegisterSlot(CSquirrelVM* s, CafeNativeSlot* slot, int vm, int index)
{
	if (!s || !slot || !CSquirrelVM__RegisterFunction)
	{
		if (!s_bRegWarn)
		{
			s_bRegWarn = true;
			Warning(eDLL_T::ENGINE, "[PLUGIN] script register is not available\n");
		}
		return false;
	}
	slot->binding.Init(slot->scriptName, slot->nativeName, slot->help, slot->retName, slot->params, false, (ScriptFunctionBindingStorageType_t)s_thunk[vm][index]);
	SQRESULT rc = CSquirrelVM__RegisterFunction(s, &slot->binding, true);
	if (rc == SQ_ERROR)
	{
		Warning(eDLL_T::ENGINE, "[PLUGIN] script register failed for %s (%d)\n", slot->scriptName, (int)rc);
		return false;
	}
	return true;
}

bool PluginNatives_References(const CafePluginRec* p)
{
	if (!p)
		return false;
	for (int vm = 0; vm < 3; ++vm)
	{
		for (int i = 0; i < kSlots; ++i)
		{
			if (s_slots[vm][i].used && s_slots[vm][i].plugin == p)
				return true;
		}
	}
	return false;
}

void PluginNatives_Release(CafePluginRec* p)
{
	if (!p)
		return;
	for (int vm = 0; vm < 3; ++vm)
	{
		for (int i = 0; i < kSlots; ++i)
		{
			if (s_slots[vm][i].used && s_slots[vm][i].plugin == p)
				s_slots[vm][i].used = false;
		}
	}
}

void PluginNatives_SetActive(CafeScriptArgs* args)
{
	s_pActive = args;
}

void PluginNatives_ClearActive(void)
{
	s_pActive = NULL;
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

#if !defined(CLIENT_DLL)
static SQRESULT ModEvent_Dispatch_Native(HSQUIRRELVM v)
{
	if (sq_gettop(v) < 5)
	{
		sq_pushbool(v, false);
		SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
	}
	SQInteger eventId = 0;
	SQInteger value = 0;
	if (sq_getinteger(v, 2, &eventId) != SQ_OK || sq_getinteger(v, 5, &value) != SQ_OK
		|| eventId < CAFE_EVENT_PLAYER_SPAWNED || eventId > CAFE_EVENT_DAMAGE
		|| value < 0 || value > 0x7FFFFFFF)
	{
		sq_pushbool(v, false);
		SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
	}
	if (!PluginHost_HasEventCallback(CAFE_CB_PLAYER_SPAWNED + static_cast<int>(eventId)))
	{
		sq_pushbool(v, false);
		SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
	}
	void* const pA = ServerScript_EntityPtrFromStackIdx(v, 3);
	void* const pB = ServerScript_EntityPtrFromStackIdx(v, 4);
	if (!pA)
	{
		sq_pushbool(v, false);
		SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
	}
	PluginHost_OnScriptEvent(static_cast<int>(eventId), pA, pB, static_cast<int32_t>(value));
	sq_pushbool(v, true);
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}
#endif // !CLIENT_DLL

void PluginNatives_BeginReplayPass(CSquirrelVM* s)
{
	s_passVm = s;
	s_gen++;
	if (s_gen == 0)
		s_gen = 1;
#if !defined(CLIENT_DLL)
	if (s)
		Script_RegisterFuncNamed(s, "ModEvent_Dispatch", "ServerScript_ModEvent_Dispatch",
			"Report one observe-only plugin event (0 spawned, 1 killed, 2 damage)", "bool",
			"int eventId, entity ent, entity ornull other, int value", false, ModEvent_Dispatch_Native);
#endif // !CLIENT_DLL
}

void PluginNatives_Invalidate(int vm)
{
	if (vm < 0 || vm > 2)
		return;
	for (int i = 0; i < kSlots; ++i)
		s_slots[vm][i].registeredGen = 0;
}

int32_t PluginNatives_Register(CafePluginRec* p, int32_t vm, const char* name, uint32_t nameLen, const uint8_t* types, uint32_t argc, int32_t ret, int32_t fnId)
{
	InitThunks();
	if (!p || vm < 0 || vm > 2)
		return CAFE_BADARG;
	if (!NameOk(name, nameLen) || argc > CAFE_SCRIPT_ARGS_MAX)
		return CAFE_BADARG;
	if (argc && !types)
		return CAFE_BADARG;
	if (ret < CAFE_T_VOID || ret > CAFE_T_ENT)
		return CAFE_BADARG;
	for (uint32_t i = 0; i < argc; ++i)
	{
		if (types[i] < CAFE_T_INT || types[i] > CAFE_T_ENT)
			return CAFE_BADARG;
	}
	char visible[96];
	const int nw = sprintf_s(visible, sizeof(visible), "%s_%s_%.*s", strcmp(p->tier, "engine") == 0 ? "engine" : "plugin", p->id, (int)nameLen, name);
	if (nw <= 0)
		return CAFE_ERR;
	for (int i = 0; i < kSlots; ++i)
	{
		CafeNativeSlot* s = &s_slots[vm][i];
		if (!s->used)
			continue;
		if (strcmp(s->scriptName, visible) == 0)
			return CAFE_ERR;
		if (s->plugin == p && s->fnId == fnId)
			return CAFE_ERR;
	}
	// A reload keeps the VM's binding for a native of the same name and signature:
	// the slot is reused, so calls to it reach the new plugin. A changed signature
	// cannot be swapped in a running VM.
	for (int i = 0; i < kSlots; ++i)
	{
		CafeNativeSlot* s = &s_slots[vm][i];
		if (s->used || !s->added || strcmp(s->scriptName, visible) != 0)
			continue;
		if (s->retType != ret || s->argc != (int)argc)
			return CAFE_ERR;
		for (uint32_t t = 0; t < argc; ++t)
		{
			if (s->types[t] != types[t])
				return CAFE_ERR;
		}
		s->used = true;
		s->plugin = p;
		s->fnId = fnId;
		return CAFE_OK;
	}
	int owned = 0;
	for (int v = 0; v < 3; ++v)
	{
		for (int i = 0; i < kSlots; ++i)
		{
			if (s_slots[v][i].used && s_slots[v][i].plugin == p)
				++owned;
		}
	}
	if (owned >= CAFE_OWN_MAX)
		return CAFE_FULL;
	int index = -1;
	for (int i = 0; i < kSlots; ++i)
	{
		if (!s_slots[vm][i].used && !s_slots[vm][i].added)
		{
			index = i;
			break;
		}
	}
	if (index < 0)
		return CAFE_FULL;
	CafeNativeSlot* slot = &s_slots[vm][index];
	slot->used = true;
	slot->added = true;
	slot->plugin = p;
	slot->fnId = fnId;
	slot->retType = ret;
	slot->argc = (int)argc;
	slot->registeredGen = 0;
	memset(slot->types, 0, sizeof(slot->types));
	for (uint32_t i = 0; i < argc; ++i)
		slot->types[i] = types[i];
	strncpy_s(slot->scriptName, visible, _TRUNCATE);
	strncpy_s(slot->nativeName, visible, _TRUNCATE);
	slot->help[0] = 0;
	strncpy_s(slot->retName, TypeName(ret), _TRUNCATE);
	slot->params[0] = 0;
	uint32_t used = 0;
	for (uint32_t i = 0; i < argc; ++i)
	{
		char piece[32];
		sprintf_s(piece, "%s%s a%u", i ? ", " : "", TypeName(types[i]), i);
		uint32_t n = (uint32_t)strlen(piece);
		if (used + n >= sizeof(slot->params))
		{
			slot->used = false;
			return CAFE_ERR;
		}
		memcpy(slot->params + used, piece, n);
		used += n;
		slot->params[used] = 0;
	}
	return CAFE_OK;
}

void PluginNatives_Replay(CSquirrelVM* s, int vm)
{
	InitThunks();
	if (!s || vm < 0 || vm > 2)
		return;
	for (int i = 0; i < kSlots; ++i)
	{
		CafeNativeSlot* slot = &s_slots[vm][i];
		if (!slot->used)
			continue;
		if (vm == CAFE_VM_SERVER && s_gen != 0 && s == s_passVm && slot->registeredGen == s_gen)
			continue;
		if (RegisterSlot(s, slot, vm, i) && vm == CAFE_VM_SERVER)
			slot->registeredGen = s_gen;
	}
}

static bool ReadArgs(HSQUIRRELVM v, CafeNativeSlot* slot, CafeScriptArgs* args)
{
	SQInteger top = sq_gettop(v);
	if (top < slot->argc + 1)
	{
		BadArg(v, "wrong number of parameters");
		return false;
	}
	args->vm = 0;
	args->fnId = slot->fnId;
	args->argc = slot->argc;
	args->retType = slot->retType;
	for (int i = 0; i < slot->argc; ++i)
	{
		SQInteger idx = 2 + i;
		args->types[i] = slot->types[i];
		switch (slot->types[i])
		{
		case CAFE_T_INT:
		{
			SQInteger n = 0;
			if (sq_getinteger(v, idx, &n) != SQ_OK)
			{
				BadArg(v, "wrong type for parameter");
				return false;
			}
			args->ints[i] = (int32_t)n;
			break;
		}
		case CAFE_T_FLOAT:
		{
			SQFloat f = 0;
			if (sq_getfloat(v, idx, &f) != SQ_OK)
			{
				BadArg(v, "wrong type for parameter");
				return false;
			}
			args->flts[i] = f;
			break;
		}
		case CAFE_T_BOOL:
		{
			SQBool b = 0;
			if (sq_getbool(v, idx, &b) != SQ_OK)
			{
				BadArg(v, "wrong type for parameter");
				return false;
			}
			args->bools[i] = b ? 1 : 0;
			break;
		}
		case CAFE_T_STRING:
		{
			const SQChar* str = NULL;
			if (sq_getstring(v, idx, &str) != SQ_OK || !str)
			{
				BadArg(v, "wrong type for parameter");
				return false;
			}
			uint32_t n = 0;
			while (str[n] && n + 1 < CAFE_STRING_MAX)
				++n;
			memcpy(args->strs[i], str, n);
			args->strs[i][n] = 0;
			args->strLen[i] = n;
			break;
		}
		case CAFE_T_VECTOR:
		{
			const SQVector3D* w = NULL;
			if (sq_getvector(v, idx, &w) != SQ_OK || !w)
			{
				BadArg(v, "wrong type for parameter");
				return false;
			}
			args->vecs[i][0] = w->x;
			args->vecs[i][1] = w->y;
			args->vecs[i][2] = w->z;
			break;
		}
		case CAFE_T_ENT:
		{
			HSQOBJECT obj;
			memset(&obj, 0, sizeof(obj));
			if (sq_getstackobj(v, idx, &obj) != SQ_OK)
			{
				BadArg(v, "wrong type for parameter");
				return false;
			}
			if (sq_isnull(obj))
			{
				args->ents[i] = 0;
				break;
			}
#if !defined(CLIENT_DLL)
			args->ents[i] = EntityHandleOf(ServerScript_EntityPtrFromStackIdx(v, idx));
#else
			SQEntity ent = NULL;
			if (!v_sq_getentity || !v_sq_getentity(v, &ent))
			{
				BadArg(v, "wrong type for parameter");
				return false;
			}
			args->ents[i] = EntityHandleOf(ent);
#endif // !CLIENT_DLL
			break;
		}
		default:
			BadArg(v, "wrong type for parameter");
			return false;
		}
	}
	return true;
}

static CafeScriptArgs s_directArgs;
static int s_directBusy = 0;

static void ReleaseArgs(CafeScriptArgs* args, bool heap)
{
	if (!args)
		return;
	if (heap)
		free(args);
	else
		s_directBusy = 0;
}

static SQInteger PluginNatives_Invoke(HSQUIRRELVM v, int vm, int index)
{
	if (vm < 0 || vm > 2 || index < 0 || index >= kSlots)
		return SQ_OK;
	CafeNativeSlot* slot = &s_slots[vm][index];
	if (!slot->used || !slot->plugin || slot->plugin->disabled || !PluginHost_IsMainThread())
	{
		PushDefault(v, slot->retType);
		return SQ_OK;
	}
	const bool nested = s_directBusy != 0 || PluginHost_Depth(slot->plugin) > 0;
	CafeScriptArgs* args = NULL;
	if (!nested)
	{
		s_directBusy = 1;
		args = &s_directArgs;
	}
	else
	{
		args = (CafeScriptArgs*)malloc(sizeof(CafeScriptArgs));
		if (!args)
		{
			PushDefault(v, slot->retType);
			return SQ_OK;
		}
	}
	memset(args, 0, sizeof(*args));
	if (!ReadArgs(v, slot, args))
	{
		ReleaseArgs(args, nested);
#if defined(CLIENT_DLL)
		SCRIPT_CHECK_AND_RETURN(v, SQ_ERROR);
#else
		PushDefault(v, slot->retType);
		SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
#endif // CLIENT_DLL
	}
	args->vm = vm;
	if (PluginHost_Depth(slot->plugin) > 0)
	{
		if (!PluginHost_QueueNative(slot->plugin, vm, slot->fnId, args))
			ReleaseArgs(args, nested);
		PushDefault(v, slot->retType);
		return SQ_OK;
	}
	CafeScriptArgs* const prevActive = s_pActive;
	PluginNatives_SetActive(args);
	PluginHost_CallNoDrain(slot->plugin, CAFE_CB_NATIVE, vm, slot->fnId);
	char err[256];
	err[0] = 0;
	bool hasErr = PluginNatives_TakeError(err, sizeof(err));
	bool dead = slot->plugin->disabled != 0;
	int ret = slot->retType;
	if (dead)
	{
		PluginNatives_SetActive(prevActive);
		PushDefault(v, ret);
		ReleaseArgs(args, nested);
		PluginHost_Drain(slot->plugin);
		return SQ_OK;
	}
	if (hasErr)
	{
		PluginNatives_SetActive(prevActive);
		ReleaseArgs(args, nested);
		Raise(v, err[0] ? err : "script error");
		SCRIPT_CHECK_AND_RETURN(v, SQ_ERROR);
	}
	PushRet(v, args, ret);
	PluginNatives_SetActive(prevActive);
	ReleaseArgs(args, nested);
	PluginHost_Drain(slot->plugin);
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

#if defined(CLIENT_DLL)
bool PluginScript_ArgsSupported(int32_t vm, const uint8_t* types, int argc)
{
	(void)vm;
	(void)types;
	(void)argc;
	return false;
}

int32_t PluginScript_Call(int32_t vm, const char* name, const CafeScriptCallArg* args, int argc)
{
	(void)vm;
	(void)name;
	(void)args;
	(void)argc;
	return -12;
}
#else
bool PluginScript_ArgsSupported(int32_t vm, const uint8_t* types, int argc)
{
	if (vm != CAFE_VM_SERVER || argc < 0 || argc > CAFE_SCRIPT_ARGS_MAX || (argc && !types))
		return false;
	for (int i = 0; i < argc; ++i)
	{
		if (types[i] < CAFE_T_INT || types[i] > CAFE_T_ENT)
			return false;
	}
	return true;
}

int32_t PluginScript_Call(int32_t vm, const char* name, const CafeScriptCallArg* args, int argc)
{
	if (vm != CAFE_VM_SERVER || !name || !name[0] || argc < 0 || argc > CAFE_SCRIPT_ARGS_MAX || (argc && !args))
		return -11;
	if (!g_pServerScript)
		return -12;
	const HSCRIPT hFunc = g_pServerScript->FindFunction(name, nullptr, nullptr);
	if (!hFunc)
		return -10;

	ScriptVariant_t sv[CAFE_SCRIPT_ARGS_MAX];
	for (int i = 0; i < argc; ++i)
	{
		switch (args[i].type)
		{
		case CAFE_T_INT:
			sv[i] = args[i].i;
			break;
		case CAFE_T_FLOAT:
			sv[i] = args[i].f;
			break;
		case CAFE_T_BOOL:
			sv[i] = args[i].i != 0;
			break;
		case CAFE_T_STRING:
			sv[i] = args[i].str ? args[i].str : "";
			break;
		case CAFE_T_VECTOR:
			sv[i] = Vector3D(args[i].vec[0], args[i].vec[1], args[i].vec[2]);
			break;
		case CAFE_T_ENT:
		{
			HSCRIPT hScript = nullptr;
			if (args[i].ent != 0)
			{
				void* const pEnt = SDKEntityState_Resolve(SDKEntityHandle(args[i].ent), ESide::Server);
				if (!pEnt)
					return -11;
				if (!v_CBaseEntity__GetScriptInstance)
					return -12;
				hScript = reinterpret_cast<CBaseEntity*>(pEnt)->GetScriptInstance();
				if (!hScript)
					return -11;
			}
			sv[i].m_flags = 0;
			sv[i].m_type = FIELD_HSCRIPT;
			sv[i].m_hScript = hScript;
			break;
		}
		default:
			return -11;
		}
	}
	return ScriptErrorGuard_Execute(hFunc, sv, static_cast<unsigned int>(argc), nullptr, "PluginCallback") ? 0 : -1;
}
#endif // CLIENT_DLL
