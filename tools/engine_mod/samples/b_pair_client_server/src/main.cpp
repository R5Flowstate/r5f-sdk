#include "flowstate_engine.hpp"
#include <stdint.h>

static const FlowstateEngineApi* g_api;
static const FlowstateEngineMod* g_self;

static void Log(const char* text)
{
	uint32_t n = 0;
	while (text[n])
		++n;
	fse::Log(g_self, g_api, FLOWSTATE_ENGINE_LOG_INFO, text, n);
}

#if defined(FLOWSTATE_ENGINE_TARGET_SERVER)
static int32_t NativeEcho(const FlowstateEngineMod* self, FlowstateEngineScriptArgs* args, void* user)
{
	(void)self;
	(void)user;
	if (g_api->scripts->argc(args) != 1 || g_api->scripts->arg_type(args, 0) != FLOWSTATE_ENGINE_ARG_STRING)
		return g_api->scripts->ret_string(args, "", 0);
	uint32_t n = 0;
	const char* s = g_api->scripts->arg_string(args, 0, &n);
	Log("[FSTEST] engine sample b native called");
	return g_api->scripts->ret_string(args, s, n);
}

static bool g_greet[128];

static void OnConnect(void* user, int32_t ev, void* a, void* b)
{
	(void)user;
	(void)b;
	const int slot = (int)(intptr_t)a;
	if (slot >= 0 && slot < 128)
		g_greet[slot] = ev == FLOWSTATE_ENGINE_EV_CONNECT;
}

// A player who is still loading cannot get messages: send returns NOTFOUND until they are in.
static void OnFrame(void* user, int32_t ev, void* a, void* b)
{
	(void)user;
	(void)ev;
	(void)a;
	(void)b;
	const char msg[] = "hello from server engine mod";
	for (int slot = 0; slot < 128; ++slot)
	{
		if (g_greet[slot] && g_api->messages->send(g_self, slot, msg, (uint32_t)(sizeof(msg) - 1)) == FLOWSTATE_ENGINE_OK)
		{
			g_greet[slot] = false;
			Log("[FSTEST] engine sample b sent");
		}
	}
}

extern "C" __declspec(dllexport) bool FlowstateEngine_Init(const FlowstateEngineApi* api, FlowstateEngineMod* self)
{
	if (!api || !self || api->product != FLOWSTATE_ENGINE_PRODUCT_SERVER)
		return false;
	g_api = api;
	g_self = self;
	Log("[FSTEST] engine sample b server init");
	if (fse::RegisterNative(self, api, FLOWSTATE_ENGINE_VM_SERVER, "echo", "string", "string", &NativeEcho, nullptr) != FLOWSTATE_ENGINE_OK)
		return false;
	return fse::OnEvent(self, api, FLOWSTATE_ENGINE_EV_CONNECT, &OnConnect, nullptr) == FLOWSTATE_ENGINE_OK
		&& fse::OnEvent(self, api, FLOWSTATE_ENGINE_EV_DISCONNECT, &OnConnect, nullptr) == FLOWSTATE_ENGINE_OK
		&& fse::OnEvent(self, api, FLOWSTATE_ENGINE_EV_FRAME, &OnFrame, nullptr) == FLOWSTATE_ENGINE_OK;
}
#else
static int32_t NativePing(const FlowstateEngineMod* self, FlowstateEngineScriptArgs* args, void* user)
{
	(void)self;
	(void)user;
	Log("[FSTEST] engine sample b client native called");
	return g_api->scripts->ret_int(args, 42);
}

static void OnMessage(void* user, int32_t ev, void* a, void* b)
{
	(void)user;
	(void)ev;
	(void)a;
	(void)b;
	char buf[128];
	int32_t n = g_api->messages->read(g_self, buf, sizeof(buf));
	if (n > 0)
	{
		buf[n < 127 ? n : 127] = 0;
		Log("[FSTEST] engine sample b got message");
	}
}

extern "C" __declspec(dllexport) bool FlowstateEngine_Init(const FlowstateEngineApi* api, FlowstateEngineMod* self)
{
	if (!api || !self || api->product != FLOWSTATE_ENGINE_PRODUCT_CLIENT)
		return false;
	g_api = api;
	g_self = self;
	Log("[FSTEST] engine sample b client init");
	if (fse::RegisterNative(self, api, FLOWSTATE_ENGINE_VM_CLIENT, "ping", "", "int", &NativePing, nullptr) != FLOWSTATE_ENGINE_OK)
		return false;
	return fse::OnEvent(self, api, FLOWSTATE_ENGINE_EV_MESSAGE, &OnMessage, nullptr) == FLOWSTATE_ENGINE_OK;
}
#endif
