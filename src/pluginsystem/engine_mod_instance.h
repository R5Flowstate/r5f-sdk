#pragma once

#include <windows.h>
#include "flowstate_engine/flowstate_engine.h"
#include "engine_mod_manifest.h"
#include "pluginhost.h"
#include "vscript/plugin_natives.h"
#include <string>

#define ENGINE_MOD_MAX_NATIVES 32
#define ENGINE_MOD_MAX_COMMANDS 32

struct EngineModNative_t
{
	int32_t vm = 0;
	int32_t fnId = 0;
	FlowstateEngineNativeFn fn = nullptr;
	void* user = nullptr;
	char name[64] = {};
	char argTypes[80] = {};
	char retName[16] = {};
	uint8_t types[CAFE_SCRIPT_ARGS_MAX] = {};
	int argc = 0;
	int32_t retType = CAFE_T_VOID;
};

struct EngineModCommand_t
{
	FlowstateEngineCommandFn fn = nullptr;
	void* user = nullptr;
};

struct EngineModInstance
{
	FlowstateEngineMod pub;
	EngineModManifest_t manifest;
	CafePluginRec rec;
	HMODULE mod = nullptr;
	uint8_t sha[32] = {};
	char shaHex[65] = {};
	char sha8[9] = {};
	uint64_t size = 0;
	std::string installRoot;
	std::string modDir;
	std::wstring installRootW;
	std::wstring modDirW;
	std::string sdkVersion;
	std::string id;
	std::string version;
	std::string folder;
	bool inited = false;
	bool disabled = false;
	bool dev = false;
	bool faulted = false;
	bool initRan = false;
	bool initOk = false;
	FlowstateEngineApi api;
	EngineModNative_t natives[ENGINE_MOD_MAX_NATIVES];
	int nNatives = 0;
	EngineModCommand_t cmds[ENGINE_MOD_MAX_COMMANDS];
	int nCmds = 0;
};

struct EngineModProductOps
{
	void* (*entityResolve)(uint32_t handle);
	int32_t (*entityClassName)(void* entity, char* out, uint32_t cap);
	int32_t (*netvarOffset)(const char* className, const char* tableName, const char* propName);
	void (*commandArgc)(int32_t* out);
	int32_t (*commandArg)(int32_t index, char* out, uint32_t cap);
};

EngineModInstance* EngineMod_FromPub(const FlowstateEngineMod* self);
EngineModInstance* EngineMod_FromRec(CafePluginRec* rec);

void EngineModApi_SetProductOps(const EngineModProductOps* ops);
void EngineModApi_SetLog(void (*logFn)(int32_t level, const char* modId, const char* text));
void EngineModApi_SetModule(void* base, uint32_t size, int32_t product, uint32_t exeTimestamp, const char* sdkVersion);
void EngineModApi_Fill(EngineModInstance& inst);
void EngineModApi_Free(EngineModInstance& inst);
int32_t EngineModApi_InvokeNative(EngineModInstance* inst, int32_t vm, int32_t fnId);
int32_t EngineModApi_InvokeCommand(EngineModInstance* inst, int32_t cmdId);
int32_t EngineModApi_InitTrampoline(EngineModInstance* inst);
bool EngineModApi_ValidatePublicName(const char* fullName, size_t len);
