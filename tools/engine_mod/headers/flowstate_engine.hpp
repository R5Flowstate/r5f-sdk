//=============================================================================//
//
// Purpose: Header-only C++ helper for the Flowstate engine mod API. Header-only
//          and C++17, no exceptions, no RTTI, no allocation: it only wraps the
//          versioned C tables.
//
//=============================================================================//
#ifndef FLOWSTATE_ENGINE_HPP
#define FLOWSTATE_ENGINE_HPP

#include "flowstate_engine.h"

namespace fse
{
	inline uint32_t Size(const void* table)
	{
		return table ? *reinterpret_cast<const uint32_t*>(table) : 0;
	}

	template <typename T>
	inline const T* Table(const T* pTable, uint32_t needSize, uint32_t needVersion)
	{
		if (!pTable || pTable->size < needSize || pTable->version < needVersion)
			return nullptr;
		return pTable;
	}

	inline void Log(const FlowstateEngineMod* self, const FlowstateEngineApi* api, int32_t level, const char* msg, uint32_t len)
	{
		if (api && api->log && self && msg)
			api->log(self, level, msg, len);
	}

	inline void LogText(const FlowstateEngineMod* self, const FlowstateEngineApi* api, const char* msg)
	{
		if (!msg)
			return;
		uint32_t n = 0;
		while (msg[n] && n < 4096)
			++n;
		Log(self, api, FLOWSTATE_ENGINE_LOG_INFO, msg, n);
	}

	inline bool Pattern(const FlowstateEngineMod* self, const FlowstateEngineApi* api, const void* base, uint32_t span, const char* pattern, void** out)
	{
		if (!out || !api || !api->mem || api->mem->size < sizeof(FlowstateEngineMem))
			return false;
		*out = api->mem->find_pattern(self, base, span, pattern);
		return *out != nullptr;
	}

	inline void* PatternAt(const FlowstateEngineMod* self, const FlowstateEngineApi* api, const void* base, uint32_t span, const char* pattern, uint32_t offset, uint32_t len)
	{
		void* p = nullptr;
		if (!Pattern(self, api, base, span, pattern, &p))
			return nullptr;
		return reinterpret_cast<uint8_t*>(p) + offset;
	}

	inline void* Rva(const FlowstateEngineMod* self, const FlowstateEngineApi* api, const void* base, uint32_t rva)
	{
		if (!api || !api->mem || api->mem->size < sizeof(FlowstateEngineMem))
			return nullptr;
		return api->mem->rva_to_ptr(self, base, rva);
	}

	inline int32_t Patch(const FlowstateEngineMod* self, const FlowstateEngineApi* api, void* target, const uint8_t* expect, const uint8_t* bytes, uint32_t len, const char* name)
	{
		if (!api || !api->mem || api->mem->size < sizeof(FlowstateEngineMem))
			return FLOWSTATE_ENGINE_DENIED;
		return api->mem->patch(self, target, expect, bytes, len, name);
	}

	inline int32_t Hook(const FlowstateEngineMod* self, const FlowstateEngineApi* api, void* target, void* detour, void** next, const char* name)
	{
		if (!api || !api->hooks || api->hooks->size < sizeof(FlowstateEngineHooks))
			return FLOWSTATE_ENGINE_DENIED;
		return api->hooks->add(self, target, detour, next, name);
	}

	inline int32_t HookRemove(const FlowstateEngineMod* self, const FlowstateEngineApi* api, void* target, void* detour)
	{
		if (!api || !api->hooks || api->hooks->size < sizeof(FlowstateEngineHooks))
			return FLOWSTATE_ENGINE_DENIED;
		return api->hooks->remove(self, target, detour);
	}

	inline int32_t HookVTable(const FlowstateEngineMod* self, const FlowstateEngineApi* api, void* vtable, int32_t index, void* detour, void** next, const char* name)
	{
		if (!api || !api->hooks || api->hooks->size < sizeof(FlowstateEngineHooks) || !api->hooks->add_vtable)
			return FLOWSTATE_ENGINE_DENIED;
		return api->hooks->add_vtable(self, vtable, index, detour, next, name);
	}

	inline int32_t HookImport(const FlowstateEngineMod* self, const FlowstateEngineApi* api, const wchar_t* module, const char* importedModule, const char* importedName, void* detour, void** next, const char* name)
	{
		if (!api || !api->hooks || api->hooks->size < sizeof(FlowstateEngineHooks) || !api->hooks->add_import)
			return FLOWSTATE_ENGINE_DENIED;
		return api->hooks->add_import(self, module, importedModule, importedName, detour, next, name);
	}

	inline void* FindSdk(const FlowstateEngineMod* self, const FlowstateEngineApi* api, const char* name)
	{
		if (!api || !api->lookup || api->lookup->size < sizeof(FlowstateEngineLookup))
			return nullptr;
		return api->lookup->find(self, name);
	}

	inline int32_t OnEvent(const FlowstateEngineMod* self, const FlowstateEngineApi* api, int32_t eventId, FlowstateEngineEventFn fn, void* user)
	{
		if (!api || !api->events || api->events->size < sizeof(FlowstateEngineEvents))
			return FLOWSTATE_ENGINE_DENIED;
		return api->events->add(self, eventId, fn, user);
	}

	inline int32_t RegisterNative(const FlowstateEngineMod* self, const FlowstateEngineApi* api, int32_t vm, const char* name, const char* argTypes, const char* retType, FlowstateEngineNativeFn fn, void* user)
	{
		if (!api || !api->scripts || api->scripts->size < sizeof(FlowstateEngineScripts))
			return FLOWSTATE_ENGINE_DENIED;
		return api->scripts->register_native(self, vm, name, argTypes, retType, fn, user);
	}

	inline int32_t RegisterConVar(const FlowstateEngineMod* self, const FlowstateEngineApi* api, const char* name, const char* defaultValue, const char* help, int32_t flags)
	{
		if (!api || !api->convars || api->convars->size < sizeof(FlowstateEngineConVars))
			return FLOWSTATE_ENGINE_DENIED;
		return api->convars->register_convar(self, name, defaultValue, help, flags);
	}

	inline int32_t RegisterCommand(const FlowstateEngineMod* self, const FlowstateEngineApi* api, const char* name, const char* help, FlowstateEngineCommandFn fn, void* user)
	{
		if (!api || !api->convars || api->convars->size < sizeof(FlowstateEngineConVars))
			return FLOWSTATE_ENGINE_DENIED;
		return api->convars->register_command(self, name, help, fn, user);
	}

	inline int32_t MessageSend(const FlowstateEngineMod* self, const FlowstateEngineApi* api, int32_t slot, const void* data, uint32_t len)
	{
		if (!api || !api->messages || api->messages->size < sizeof(FlowstateEngineMessages))
			return FLOWSTATE_ENGINE_DENIED;
		return api->messages->send(self, slot, data, len);
	}

	inline int32_t MessageRead(const FlowstateEngineMod* self, const FlowstateEngineApi* api, void* out, uint32_t cap)
	{
		if (!api || !api->messages || api->messages->size < sizeof(FlowstateEngineMessages))
			return FLOWSTATE_ENGINE_DENIED;
		return api->messages->read(self, out, cap);
	}
}

#endif // !FLOWSTATE_ENGINE_HPP
