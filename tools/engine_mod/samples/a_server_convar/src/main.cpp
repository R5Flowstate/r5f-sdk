#include "flowstate_engine.hpp"
#include <string.h>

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

static void Fmt(char* dst, unsigned int cap, const char* a, int v)
{
	unsigned int used = 0;
	for (; a[used] && used + 1 < cap; ++used)
		dst[used] = a[used];
	char num[16];
	int n = 0;
	if (v == 0)
		num[n++] = '0';
	while (v > 0 && n < 15)
	{
		num[n++] = (char)('0' + (v % 10));
		v /= 10;
	}
	for (int i = n - 1; i >= 0 && used + 1 < cap; --i)
		dst[used++] = num[i];
	dst[used] = 0;
}

static __int64 HookGameFrame(void* thisptr, unsigned char simulating)
{
	++g_frames;
	if (g_frames <= 3 || (g_frames % 300) == 0)
	{
		char line[128];
		Fmt(line, sizeof(line), "[FSTEST] engine sample a frame=", g_frames);
		Log(line);
	}
	return g_next(thisptr, simulating);
}

static void Ping(void* user, int32_t argc, const char* const* argv)
{
	(void)user;
	(void)argc;
	(void)argv;
	char buf[128];
	int32_t v = g_api->convars->get_int(g_self, "value");
	Fmt(buf, sizeof(buf), "[FSTEST] engine sample a command value=", v);
	Log(buf);
}

extern "C" __declspec(dllexport) bool FlowstateEngine_Init(const FlowstateEngineApi* api, FlowstateEngineMod* self)
{
	if (!api || !self || api->product != FLOWSTATE_ENGINE_PRODUCT_SERVER)
		return false;
	g_api = api;
	g_self = self;
	Log("[FSTEST] engine sample a init");
	if (fse::RegisterConVar(self, api, "value", "7", "Sample counter convar.", 0) != FLOWSTATE_ENGINE_OK)
		return false;
	if (fse::RegisterCommand(self, api, "ping", "Print the sample line.", &Ping, nullptr) != FLOWSTATE_ENGINE_OK)
		return false;
	void* target = fse::FindSdk(self, api, "CServerGameDLL::GameFrame");
	if (!target)
		return false;
	if (fse::Hook(self, api, target, (void*)&HookGameFrame, (void**)&g_next, "GameFrame") != FLOWSTATE_ENGINE_OK)
		return false;
	Log("[FSTEST] engine sample a hook ok");
	return true;
}
