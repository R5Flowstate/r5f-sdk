#pragma once

#include <stdint.h>
#include <stddef.h>
#include <string>
#include "flowstate_engine/flowstate_engine.h"

struct EngineModDir_t
{
	std::string modId;
	std::string basePath;
};

struct EngineModHostOps_t
{
	int32_t product = 0;
	uint32_t exeTimestamp = 0;
	const char* sdkVersion = "";
	void* moduleBase = nullptr;
	uint32_t moduleSize = 0;
	void* (*entityResolve)(uint32_t handle) = nullptr;
	int32_t (*entityClassName)(void* entity, char* out, uint32_t cap) = nullptr;
	int32_t (*netvarOffset)(const char* className, const char* tableName, const char* propName) = nullptr;
	const wchar_t* installRoot = nullptr;
};

void EngineMods_SetOps(const EngineModHostOps_t* ops);
bool EngineMods_Load(const EngineModDir_t* dirs, int nDirs);
void EngineMods_Shutdown(void);
// The plugin host's call into an engine mod record.
int32_t EngineMods_HostCall(struct CafePluginRec* p, int cb, int32_t a, int32_t b, bool* invoked);
void EngineMods_OnFrame(void);
void EngineMods_OnEvent(int32_t eventId, void* a, void* b);
int32_t EngineMods_Count(void);
int EngineMods_CopyAttestTokens(char out[][48], int max);
bool EngineMods_HasLoaded(void);
bool EngineMods_HasToken(const char* id, const char* sha8);
void EngineMods_PrintReport(void);
bool EngineMods_CrashSuspect(const void* addr, char* outName, size_t cap);
bool EngineMods_CrashSuspectFrames(const void* addr, const void* const* frames, int nFrames, char* outName, size_t cap);
bool EngineMods_CrashModded(void);
int EngineMods_CrashLines(const void* faultAddr, char* out, size_t cap);
int EngineMods_CrashLinesFrames(const void* faultAddr, const void* const* frames, int nFrames, char* out, size_t cap);
bool EngineMods_IsQuarantined(const char* id, const char* sha8);
