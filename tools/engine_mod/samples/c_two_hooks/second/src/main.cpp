#include "flowstate_engine.hpp"
#include <stdint.h>

static const FlowstateEngineApi* g_api;
static const FlowstateEngineMod* g_self;
static __int64 (*g_next)(void*, unsigned char);
static int g_frames;

static void Log(const char* text)
{
	uint32_t n = 0;
	while (text[n])
		++n;
	fse::Log(g_self, g_api, FLOWSTATE_ENGINE_LOG_INFO, text, n);
}

static __int64 Hook(void* thisptr, unsigned char simulating)
{
	if (++g_frames <= 2)
		Log("[FSTEST] engine sample c second");
	return g_next(thisptr, simulating);
}

extern "C" __declspec(dllexport) bool FlowstateEngine_Init(const FlowstateEngineApi* api, FlowstateEngineMod* self)
{
	if (!api || !self || api->product != FLOWSTATE_ENGINE_PRODUCT_SERVER)
		return false;
	g_api = api;
	g_self = self;
	void* target = fse::FindSdk(self, api, "CServerGameDLL::GameFrame");
	if (!target)
		return false;
	return fse::Hook(self, api, target, (void*)&Hook, (void**)&g_next, "GameFrame") == FLOWSTATE_ENGINE_OK;
}
