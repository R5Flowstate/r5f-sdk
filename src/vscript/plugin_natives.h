#pragma once

#include <stdint.h>
#include "cafe_plugin/cafe_plugin.h"

struct CafePluginRec;
class CSquirrelVM;

struct CafeScriptArgs
{
	int32_t vm;
	int32_t fnId;
	int argc;
	uint8_t types[CAFE_SCRIPT_ARGS_MAX];
	int32_t ints[CAFE_SCRIPT_ARGS_MAX];
	float flts[CAFE_SCRIPT_ARGS_MAX];
	int32_t bools[CAFE_SCRIPT_ARGS_MAX];
	uint32_t strLen[CAFE_SCRIPT_ARGS_MAX];
	char strs[CAFE_SCRIPT_ARGS_MAX][CAFE_STRING_MAX];
	float vecs[CAFE_SCRIPT_ARGS_MAX][3];
	uint32_t ents[CAFE_SCRIPT_ARGS_MAX];
	int32_t retType;
	int32_t hasRet;
	int32_t retInt;
	float retFlt;
	int32_t retBool;
	uint32_t retStrLen;
	char retStr[CAFE_STRING_MAX];
	float retVec[3];
	uint32_t retEnt;
	int32_t hasError;
	char err[256];
};

int32_t PluginNatives_Register(CafePluginRec* p, int32_t vm, const char* name, uint32_t nameLen, const uint8_t* types, uint32_t argc, int32_t ret, int32_t fnId);
bool PluginNatives_References(const CafePluginRec* p);
void PluginNatives_Replay(CSquirrelVM* s, int vm);
void PluginNatives_BeginReplayPass(CSquirrelVM* s);
void PluginNatives_Invalidate(int vm);
void PluginNatives_SetActive(CafeScriptArgs* args);
void PluginNatives_ClearActive(void);
CafeScriptArgs* PluginNatives_Active(void);
bool PluginNatives_TakeError(char* dst, uint32_t cap);
