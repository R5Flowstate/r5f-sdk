#pragma once

#include <stdint.h>
#include <stddef.h>
#include <windows.h>
#include "flowstate_engine/flowstate_engine.h"

typedef void (*EngineModHooksLogFn)(int32_t level, const char* modId, const char* text);

// Brackets every guarded call into a mod; null where the crash handler lets __except run first.
extern void (*g_pfnEngineModGuard)(bool bEnter);

void EngineModHooks_Reset(void);
void EngineModHooks_SetContext(void* moduleBase, uint32_t moduleSize, EngineModHooksLogFn logFn,
	void (*faultFn)(const FlowstateEngineMod* self, const char* what));

void* EngineModHooks_FindPattern(void* base, uint32_t span, const char* pattern);
int32_t EngineModHooks_FindAll(void* base, uint32_t span, const char* pattern, void** out, int32_t max);
void* EngineModHooks_RvaToPtr(void* base, uint32_t rva);
int32_t EngineModHooks_Patch(const FlowstateEngineMod* self, void* target, const uint8_t* expect, const uint8_t* bytes, uint32_t len, const char* name);
void* EngineModHooks_AllocNear(const FlowstateEngineMod* self, const void* target, uint32_t size);

int32_t EngineModHooks_HookAdd(const FlowstateEngineMod* self, void* target, void* detour, void** next, const char* name);
int32_t EngineModHooks_HookRemove(const FlowstateEngineMod* self, void* target, void* detour);
int32_t EngineModHooks_HookVTable(const FlowstateEngineMod* self, void* vtable, int32_t index, void* detour, void** next, const char* name);
int32_t EngineModHooks_HookImport(const FlowstateEngineMod* self, const wchar_t* module, const char* importedModule, const char* importedName, void* detour, void** next, const char* name);
void EngineModHooks_RemoveOwner(const FlowstateEngineMod* self);

void EngineModHooks_NoteSdkFunction(const char* name, const void* addr);
// pfnFill runs once, at the first lookup, and calls EngineModHooks_NoteSdkFunction.
void EngineModHooks_SetNameSource(void (*pfnFill)(void));
void* EngineModHooks_FindSdkFunction(const char* name);

int32_t EngineModHooks_AddEvent(const FlowstateEngineMod* self, int32_t eventId, FlowstateEngineEventFn fn, void* user);
int32_t EngineModHooks_RemoveEvent(const FlowstateEngineMod* self, int32_t eventId, FlowstateEngineEventFn fn);
// only: deliver to that mod alone.
void EngineModHooks_DispatchEvent(int32_t eventId, void* a, void* b, const FlowstateEngineMod* only = nullptr);
void EngineModHooks_RemoveOwnerEvents(const FlowstateEngineMod* self);
