#include <winsock2.h>
#include <ws2tcpip.h>
#include "core/stdafx.h"
#include "pluginhost.h"
#include "mod_script_api.h"
#include "plugin_verify.h"
#include "vscript/plugin_natives.h"
#include "engine_mod_host.h"
#include "tier0/commandline.h"
#include "tier0/crashhandler.h"
#include "tier1/cvar.h"
#include "tier1/cmd.h"
#include "thirdparty/curl/include/curl/curl.h"
#include <new>
#include <cmath>

void PluginNatives_Release(CafePluginRec* p);

static ConVar plugin_budget_scale("plugin_budget_scale", "1", FCVAR_DEVELOPMENTONLY, "Scales the per-call instruction budget.");

static DWORD s_dwMain = 0;
static int32_t s_nRealm = 0;
static bool s_bInit = false;
static bool s_bShut = false;
static bool s_bDisabled = false;
static bool s_bWasm = false;
static bool s_bDev = false;
static bool s_bOffThread = false;
static bool s_bQueueFull = false;
static LARGE_INTEGER s_qpcFreq;
static LARGE_INTEGER s_qpcStart;
static wchar_t s_root[MAX_PATH];
static CafePluginRec s_plugins[CAFE_PLUGIN_MAX];
static int s_nPlugins = 0;
static CafePluginRec* s_pReloadSlot = NULL;
static volatile LONG s_nPluginGen = 0;
static int s_nRefused = 0;
static int s_refuse[CAFE_REF_COUNT];
static CafePluginRec* s_pCurrent = NULL;
static int s_nContext = CAFE_CTX_NONE;
static const char* s_pChat = NULL;
static HANDLE s_hCrash = INVALID_HANDLE_VALUE;
static char* s_ledger = NULL;
static uint32_t s_ledgerLen = 0;
static bool s_bLedgerBad = false;
static CafeHost s_cafeHost;
static bool s_bHostFilled = false;
static void (*s_pfnAllowHost)(const char* host) = NULL;

void PluginHost_SetAllowHost(void (*fn)(const char* host))
{
	s_pfnAllowHost = fn;
}

struct CafeCrashWatch
{
	void* mod;
	const char* line;
	uint32_t len;
};

static CafeCrashWatch s_watch[CAFE_PLUGIN_MAX];
static int s_nWatch = 0;

struct CafeCmdSnap
{
	int argc;
	char args[64][256];
};

static CafeCmdSnap* s_pCmd = NULL;

static CafeCurated s_list;
static bool s_bList = false;

static bool Enqueue(CafePluginRec* p, int cb, int32_t a, int32_t b, int32_t c, void* blob, const char* text);
static void ClearScriptCalls(CafePluginRec* p);
static void CountEventCallbacks(CafePluginRec* p, int delta);
static int32_t CallNow(CafePluginRec* p, int cb, int32_t a, int32_t b, int32_t c, bool force);
static void Deliver(CafePluginRec* p, const CafeQueueSlot* slot);
static const CafePluginMsg* s_pPluginMsg = NULL;
static bool s_bLevelActive = false;
static void ClearMsgs(CafePluginRec* p);
static void LoadDevOne(const wchar_t* root, const wchar_t* folder);

static void FireTimers(void);
static void FetchHttp(void);
static void HttpShutdown(void);
static bool HttpSubmit(CafePluginRec* p, int slot, int method, const char* url, const uint8_t* body, uint32_t bodyLen, struct curl_slist* headers);
static const char* HttpCurrentBody(uint32_t* lenOut);

const wchar_t* PluginHost_Root(void)
{
	return s_root;
}

int32_t PluginHost_HostRealm(void)
{
	return s_nRealm;
}

int PluginHost_Depth(const CafePluginRec* p)
{
	return p ? p->depth : 0;
}

CafePluginRec* PluginHost_Current(void)
{
	return s_pCurrent;
}

int PluginHost_Context(void)
{
	return s_nContext;
}

bool PluginHost_IsMainThread(void)
{
	return s_dwMain != 0 && GetCurrentThreadId() == s_dwMain;
}

void PluginHost_Bind(CafePluginRec* p)
{
	s_pCurrent = p;
	s_nContext = CAFE_CTX_NONE;
}

void PluginHost_Unbind(CafePluginRec* prev, int prevCtx)
{
	s_pCurrent = prev;
	s_nContext = prevCtx;
}

static void FillHost(void)
{
	if (s_bHostFilled)
		return;
	// S30_PLUGIN_COMPAT marks the client build whose ConVar/ConCommand are the
	// S30 compatibility classes; the server and S21 client use the real ICvar.
	memset(&s_cafeHost, 0, sizeof(s_cafeHost));
	s_cafeHost.cbSize = (uint32_t)sizeof(s_cafeHost);
	s_cafeHost.apiVersion = CAFE_PLUGIN_API_VERSION;
#define CAFE_ASSIGN(ret, name, params, args, sig) s_cafeHost.name = Cafe_##name;
	CAFE_HOST_FUNCS(CAFE_ASSIGN)
#undef CAFE_ASSIGN
	s_bHostFilled = true;
}

const CafeHost* PluginHost_Table(void)
{
	FillHost();
	return &s_cafeHost;
}

void PluginHost_Disable(CafePluginRec* p, const char* why)
{
	if (!p || p->disabled)
		return;
	p->disabled = 1;
	InterlockedIncrement(&s_nPluginGen);
	Warning(eDLL_T::ENGINE, "[PLUGIN] %s@%s disabled: %s\n", p->id, p->version, (why && why[0]) ? why : "error");
	if (p->cbCounted)
	{
		CountEventCallbacks(p, -1);
		p->cbCounted = 0;
	}
	ClearScriptCalls(p);
	ClearMsgs(p);
}

static void AddRefuse(int bucket)
{
	if (bucket < 0 || bucket >= CAFE_REF_COUNT)
		bucket = CAFE_REF_OTHER;
	s_refuse[bucket] += 1;
	s_nRefused += 1;
}

static void WarnRefuse(int bucket, const char* id, const char* ver, const char* why)
{
	AddRefuse(bucket);
	if (id && id[0])
		Warning(eDLL_T::ENGINE, "[PLUGIN] refused %s@%s: %s\n", id, ver ? ver : "", why ? why : "other");
	else
		Warning(eDLL_T::ENGINE, "[PLUGIN] refused plugin: %s\n", why ? why : "other");
}

static int BucketOf(const char* err)
{
	if (!err || !err[0])
		return CAFE_REF_OTHER;
	if (strcmp(err, "sig") == 0)
		return CAFE_REF_SIG;
	if (strcmp(err, "hash") == 0)
		return CAFE_REF_HASH;
	if (strcmp(err, "revoked") == 0)
		return CAFE_REF_REVOKED;
	if (strcmp(err, "realm") == 0)
		return CAFE_REF_REALM;
	if (strcmp(err, "expired") == 0)
		return CAFE_REF_EXPIRED;
	if (strcmp(err, "quarantine") == 0)
		return CAFE_REF_QUARANTINE;
	return CAFE_REF_OTHER;
}

static bool ShaEq(const uint8_t* a, const uint8_t* b)
{
	uint8_t d = 0;
	for (int i = 0; i < 32; ++i)
		d = (uint8_t)(d | (a[i] ^ b[i]));
	return d == 0;
}

static int Budget(void)
{
	double scale = 1.0;
	float raw = plugin_budget_scale.GetFloat();
	if (raw > 0.f)
		scale = (double)raw;
	if (scale > 1000.0)
		scale = 1000.0;
	double base = (s_nRealm == CAFE_REALM_CLIENT) ? 5000000.0 : 20000000.0;
	double v = base * scale;
	if (v < 1.0)
		v = 1.0;
	if (v > 2147483646.0)
		v = 2147483646.0;
	return (int)v;
}

static double NowSec(void)
{
	LARGE_INTEGER now;
	QueryPerformanceCounter(&now);
	if (s_qpcFreq.QuadPart == 0)
		return 0;
	return (double)(now.QuadPart - s_qpcStart.QuadPart) / (double)s_qpcFreq.QuadPart;
}

static int DefaultResult(int cb)
{
	switch (cb)
	{
	case CAFE_CB_INIT:
		return CAFE_ERR;
	case CAFE_CB_CONNECT:
	case CAFE_CB_CHAT:
		return 1;
	default:
		return CAFE_OK;
	}
}

static int CtxFor(int cb)
{
	switch (cb)
	{
	case CAFE_CB_INIT:
		return CAFE_CTX_INIT;
	case CAFE_CB_COMMAND:
		return CAFE_CTX_COMMAND;
	case CAFE_CB_CHAT:
		return CAFE_CTX_CHAT;
	case CAFE_CB_NATIVE:
		return CAFE_CTX_NATIVE;
	case CAFE_CB_USERCMD:
		return CAFE_CTX_USERCMD;
	case CAFE_CB_NET:
		return CAFE_CTX_NET;
	case CAFE_CB_HTTP:
		return CAFE_CTX_HTTP;
	case CAFE_CB_PLUGIN_MSG:
		return CAFE_CTX_PLUGIN_MSG;
	default:
		return CAFE_CTX_NONE;
	}
}

static bool CapAllows(const CafePluginRec* p, int cb)
{
	switch (cb)
	{
	case CAFE_CB_LEVEL_INIT:
	case CAFE_CB_LEVEL_SHUTDOWN:
	case CAFE_CB_FRAME:
	case CAFE_CB_CONNECT:
	case CAFE_CB_DISCONNECT:
	case CAFE_CB_CHAT:
	case CAFE_CB_PLAYER_SPAWNED:
	case CAFE_CB_PLAYER_KILLED:
	case CAFE_CB_DAMAGE:
		return (p->caps & CAFE_CAP_EVENTS) != 0;
	case CAFE_CB_USERCMD:
		return (p->caps & CAFE_CAP_USERCMD) != 0;
	case CAFE_CB_NET:
		return (p->caps & CAFE_CAP_NET) != 0;
	case CAFE_CB_TIMER:
		return (p->caps & CAFE_CAP_TIMERS) != 0;
	case CAFE_CB_HTTP:
		return (p->caps & CAFE_CAP_HTTP) != 0;
	default:
		return true;
	}
}

static int s_nEventCb[CAFE_CB_COUNT];

static bool EventCallbackPresent(const CafePluginRec* p, int cb)
{
	if (!p || (p->caps & CAFE_CAP_EVENTS) == 0)
		return false;
	if (strcmp(p->tier, "wasm") == 0)
		return cb >= 0 && cb < CAFE_CB_COUNT && p->wasmFn[cb] != NULL;
	switch (cb)
	{
	case CAFE_CB_PLAYER_SPAWNED: return p->native.on_player_spawned != NULL;
	case CAFE_CB_PLAYER_KILLED: return p->native.on_player_killed != NULL;
	case CAFE_CB_DAMAGE: return p->native.on_damage != NULL;
	default: return false;
	}
}

static void CountEventCallbacks(CafePluginRec* p, int delta)
{
	if (!p)
		return;
	for (int cb = CAFE_CB_PLAYER_SPAWNED; cb <= CAFE_CB_DAMAGE; ++cb)
	{
		if (!EventCallbackPresent(p, cb))
			continue;
		s_nEventCb[cb] += delta;
		if (s_nEventCb[cb] < 0)
			s_nEventCb[cb] = 0;
	}
}

bool PluginHost_HasEventCallback(int cb)
{
	return cb >= 0 && cb < CAFE_CB_COUNT && s_nEventCb[cb] > 0;
}

static void FreeQueue(CafePluginRec* p)
{
	if (!p)
		return;
	while (p->qCount > 0)
	{
		CafeQueueSlot* s = &p->q[p->qHead];
		free(s->blob);
		s->blob = NULL;
		p->qHead = (p->qHead + 1) % CAFE_QUEUE_MAX;
		p->qCount--;
	}
}

static void ClearMsgs(CafePluginRec* p)
{
	if (!p)
		return;
	p->msgHead = 0;
	p->msgCount = 0;
}

static void FreeScriptCallArg(CafeScriptCallArg& a)
{
	free(a.str);
	a.str = NULL;
	a.strLen = 0;
}

static void FreeScriptCall(CafeScriptCall* call)
{
	if (!call)
		return;
	for (int i = 0; i < call->argc && i < CAFE_SCRIPT_ARGS_MAX; ++i)
		FreeScriptCallArg(call->args[i]);
	free(call);
}

static void ClearScriptStaged(CafePluginRec* p)
{
	if (!p)
		return;
	for (int i = 0; i < p->scriptStaged && i < CAFE_SCRIPT_ARGS_MAX; ++i)
		FreeScriptCallArg(p->scriptArgs[i]);
	p->scriptStaged = 0;
}

static void ClearScriptCalls(CafePluginRec* p)
{
	if (!p)
		return;
	while (p->scriptCallCount > 0)
	{
		FreeScriptCall(p->scriptCalls[p->scriptCallHead]);
		p->scriptCalls[p->scriptCallHead] = NULL;
		p->scriptCallHead = (p->scriptCallHead + 1) % CAFE_SCRIPT_QUEUE_MAX;
		p->scriptCallCount--;
	}
	ClearScriptStaged(p);
}

static bool Enqueue(CafePluginRec* p, int cb, int32_t a, int32_t b, int32_t c, void* blob, const char* text)
{
	if (!p || p->qCount >= CAFE_QUEUE_MAX)
	{
		if (!s_bQueueFull)
		{
			s_bQueueFull = true;
			Warning(eDLL_T::ENGINE, "[PLUGIN] event queue full\n");
		}
		return false;
	}
	int i = (p->qHead + p->qCount) % CAFE_QUEUE_MAX;
	CafeQueueSlot* s = &p->q[i];
	memset(s, 0, sizeof(*s));
	s->cb = (uint8_t)cb;
	s->a = a;
	s->b = b;
	s->c = c;
	s->blob = blob;
	if (text)
	{
		uint32_t n = 0;
		while (text[n] && n + 1 < sizeof(s->text))
		{
			s->text[n] = text[n];
			++n;
		}
		s->text[n] = 0;
		s->textLen = (uint16_t)n;
	}
	p->qCount++;
	return true;
}

bool PluginHost_QueueNative(CafePluginRec* p, int32_t vm, int32_t fnId, void* blob)
{
	if (!Enqueue(p, CAFE_CB_NATIVE, vm, fnId, 0, blob, NULL))
		return false;
	return true;
}

static void Deliver(CafePluginRec* p, const CafeQueueSlot* slot)
{
	if (!p || !slot)
		return;
	if (!p->inited || p->disabled)
	{
		free(slot->blob);
		return;
	}
	const char* prevChat = s_pChat;
	CafeCmdSnap* prevCmd = s_pCmd;
	const CafePluginMsg* prevMsg = s_pPluginMsg;
	if (slot->cb == CAFE_CB_CHAT)
		s_pChat = slot->text;
	if (slot->cb == CAFE_CB_COMMAND)
		s_pCmd = (CafeCmdSnap*)slot->blob;
	if (slot->cb == CAFE_CB_PLUGIN_MSG)
		s_pPluginMsg = (const CafePluginMsg*)slot->blob;
	CafeScriptArgs* const prevArgs = PluginNatives_Active();
	if (slot->cb == CAFE_CB_NATIVE && slot->blob)
		PluginNatives_SetActive((CafeScriptArgs*)slot->blob);
	CallNow(p, slot->cb, slot->a, slot->b, slot->c, false);
	if (slot->cb == CAFE_CB_NATIVE && slot->blob)
	{
		char err[256];
		if (PluginNatives_TakeError(err, sizeof(err)))
			Warning(eDLL_T::ENGINE, "[PLUGIN] %s@%s dropped deferred script error\n", p->id, p->version);
		PluginNatives_SetActive(prevArgs);
	}
	s_pChat = prevChat;
	s_pCmd = prevCmd;
	s_pPluginMsg = prevMsg;
	free(slot->blob);
}

void PluginHost_Drain(CafePluginRec* p)
{
	if (!p || p->draining)
		return;
	p->draining = 1;
	int n = 0;
	while ((p->qCount > 0 || p->msgCount > 0) && n < 32)
	{
		if (p->qCount > 0)
		{
			CafeQueueSlot slot = p->q[p->qHead];
			memset(&p->q[p->qHead], 0, sizeof(slot));
			p->qHead = (p->qHead + 1) % CAFE_QUEUE_MAX;
			p->qCount--;
			++n;
			Deliver(p, &slot);
			continue;
		}
		CafePluginMsg* msg = (CafePluginMsg*)malloc(sizeof(CafePluginMsg));
		if (!msg)
			break;
		*msg = p->msgs[p->msgHead];
		p->msgHead = (p->msgHead + 1) % CAFE_PLUGIN_MSG_QUEUE;
		p->msgCount--;
		++n;
		CafeQueueSlot slot;
		memset(&slot, 0, sizeof(slot));
		slot.cb = CAFE_CB_PLUGIN_MSG;
		slot.a = msg->fromHandle;
		slot.b = (int32_t)msg->len;
		slot.blob = msg;
		Deliver(p, &slot);
	}
	p->draining = 0;
}

static bool BudgetedCb(int cb)
{
	return cb != CAFE_CB_INIT && cb != CAFE_CB_SHUTDOWN;
}

static int64_t FrameBudgetTicks(void)
{
	if (s_qpcFreq.QuadPart <= 0)
		return 0;
	const double ms = (s_nRealm == CAFE_REALM_CLIENT) ? 2.0 : 4.0;
	return (int64_t)((ms / 1000.0) * (double)s_qpcFreq.QuadPart);
}

static void ChargeFrame(CafePluginRec* p, int64_t dt)
{
	if (!p)
		return;
	if (dt < 0)
		dt = 0;
	if (dt > 0 && p->frameTicks > INT64_MAX - dt)
		p->frameTicks = INT64_MAX;
	else
		p->frameTicks += dt;
	const int64_t budget = FrameBudgetTicks();
	if (budget > 0 && p->frameTicks > budget)
		PluginHost_Disable(p, "frame budget");
}

static bool FrameOver(const CafePluginRec* p)
{
	if (!p)
		return false;
	const int64_t budget = FrameBudgetTicks();
	if (budget <= 0)
		return false;
	int64_t spent = p->frameTicks;
	if (p->budgetCall && p->callStart > 0)
	{
		LARGE_INTEGER now;
		QueryPerformanceCounter(&now);
		const int64_t dt = now.QuadPart - p->callStart;
		if (dt > 0)
			spent += dt;
	}
	return spent > budget;
}

static int32_t CallNow(CafePluginRec* p, int cb, int32_t a, int32_t b, int32_t c, bool force)
{
	int32_t def = DefaultResult(cb);
	if (!p)
		return def;
	if (!PluginHost_IsMainThread())
	{
		if (!s_bOffThread)
		{
			s_bOffThread = true;
			Warning(eDLL_T::ENGINE, "[PLUGIN] callback off main thread\n");
		}
		return def;
	}
	if (p->disabled && !force)
		return def;
	if (!CapAllows(p, cb))
		return def;
	const bool budgeted = strcmp(p->tier, "engine") != 0 && BudgetedCb(cb);
	if (budgeted && FrameOver(p))
	{
		PluginHost_Disable(p, "frame budget");
		return def;
	}
	if (p->depth > 0 && !force)
	{
		const char* text = (cb == CAFE_CB_CHAT) ? s_pChat : NULL;
		Enqueue(p, cb, a, b, c, NULL, text);
		return def;
	}
	CafePluginRec* prev = s_pCurrent;
	int prevCtx = s_nContext;
	s_pCurrent = p;
	s_nContext = CtxFor(cb);
	p->depth++;
	// Arguments an earlier callback staged and never sent must not leak into this one.
	if (p->depth == 1)
		ClearScriptStaged(p);
	p->budgetCall = budgeted ? 1 : 0;
	bool ran = false;
	int32_t rc = def;
	LARGE_INTEGER t0;
	LARGE_INTEGER t1;
	QueryPerformanceCounter(&t0);
	p->callStart = t0.QuadPart;
	if (strcmp(p->tier, "wasm") == 0)
	{
		if (p->wasmFn[cb])
		{
			char trap[256];
			trap[0] = 0;
			int32_t out = def;
			int limit = Budget();
			ran = true;
			if (!PluginWasm_Call(p, cb, a, b, c, limit, &out, trap, sizeof(trap)))
			{
				if (strstr(trap, "instruction limit exceeded"))
					p->instructions += (uint64_t)limit;
				PluginHost_Disable(p, trap[0] ? trap : "trap");
				rc = def;
			}
			else
				rc = out;
		}
	}
	else
	{
		bool invoked = false;
		int32_t out = strcmp(p->tier, "engine") == 0 ? EngineMods_HostCall(p, cb, a, b, &invoked)
			: PluginNative_Call(p, cb, a, b, c, &invoked);
		if (invoked)
		{
			ran = true;
			rc = out;
		}
	}
	QueryPerformanceCounter(&t1);
	if (ran)
	{
		p->calls++;
		if (s_qpcFreq.QuadPart)
			p->ms += (double)(t1.QuadPart - t0.QuadPart) * 1000.0 / (double)s_qpcFreq.QuadPart;
	}
	const int64_t spent = t1.QuadPart - t0.QuadPart;
	p->callStart = 0;
	p->budgetCall = 0;
	if (budgeted)
		ChargeFrame(p, spent);
	p->depth--;
	s_nContext = prevCtx;
	s_pCurrent = prev;
	return rc;
}

int32_t PluginHost_Call(CafePluginRec* p, int cb, int32_t a, int32_t b)
{
	int depthBefore = p ? p->depth : 0;
	int32_t rc = CallNow(p, cb, a, b, 0, false);
	if (p && depthBefore == 0)
		PluginHost_Drain(p);
	return rc;
}

int32_t PluginHost_Call3(CafePluginRec* p, int cb, int32_t a, int32_t b, int32_t c)
{
	int depthBefore = p ? p->depth : 0;
	int32_t rc = CallNow(p, cb, a, b, c, false);
	if (p && depthBefore == 0)
		PluginHost_Drain(p);
	return rc;
}

int32_t PluginHost_CallNoDrain(CafePluginRec* p, int cb, int32_t a, int32_t b)
{
	return CallNow(p, cb, a, b, 0, false);
}

static int32_t CallForce(CafePluginRec* p, int cb, int32_t a, int32_t b)
{
	int depthBefore = p ? p->depth : 0;
	int32_t rc = CallNow(p, cb, a, b, 0, true);
	if (p && depthBefore == 0)
		PluginHost_Drain(p);
	return rc;
}

void PluginHost_CrashWatch(void* mod, const char* line, uint32_t len)
{
	if (!mod || !line || len == 0 || s_nWatch >= CAFE_PLUGIN_MAX)
		return;
	s_watch[s_nWatch].mod = mod;
	s_watch[s_nWatch].line = line;
	s_watch[s_nWatch].len = len;
	s_nWatch++;
}

void PluginHost_CrashUnwatch(void* mod)
{
	for (int i = 0; i < s_nWatch; ++i)
	{
		if (s_watch[i].mod != mod)
			continue;
		s_watch[i] = s_watch[s_nWatch - 1];
		s_watch[s_nWatch - 1].mod = NULL;
		s_watch[s_nWatch - 1].line = NULL;
		s_watch[s_nWatch - 1].len = 0;
		s_nWatch--;
		return;
	}
}

static void OnCrashModule(HMODULE mod)
{
	if (!mod || s_hCrash == INVALID_HANDLE_VALUE)
		return;
	for (int i = 0; i < s_nWatch; ++i)
	{
		if (s_watch[i].mod != (void*)mod)
			continue;
		DWORD wrote = 0;
		WriteFile(s_hCrash, s_watch[i].line, s_watch[i].len, &wrote, NULL);
		return;
	}
}

bool PluginHost_Quarantined(const char* id, const char* sha8)
{
	if (s_bLedgerBad)
		return true;
	if (!s_ledger || !id || !sha8 || !id[0] || !sha8[0])
		return false;
	char key[48];
	sprintf_s(key, sizeof(key), "%s@%s", id, sha8);
	uint32_t keyLen = (uint32_t)strlen(key);
	int hits = 0;
	uint32_t i = 0;
	while (i < s_ledgerLen)
	{
		uint32_t start = i;
		while (i < s_ledgerLen && s_ledger[i] != '\n')
			++i;
		uint32_t end = i;
		if (i < s_ledgerLen && s_ledger[i] == '\n')
			++i;
		while (end > start && (s_ledger[end - 1] == '\r' || s_ledger[end - 1] == '\n'))
			--end;
		if (end - start == keyLen && memcmp(s_ledger + start, key, keyLen) == 0)
			++hits;
	}
	return hits >= 2;
}

// Dedi and client share one install root; each keeps its own ledger and list floor.
static const wchar_t* RealmTag(void)
{
	return s_nRealm == CAFE_REALM_CLIENT ? L"client" : L"server";
}

static void LoadLedger(void)
{
	wchar_t path[MAX_PATH];
	_snwprintf_s(path, MAX_PATH, _TRUNCATE, L"%s\\platform\\plugin_data\\_crashes_%s.txt", s_root, RealmTag());
	if (CommandLine()->CheckParm("-plugin_quarantine_reset"))
	{
		HANDLE h = CreateFileW(path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
		if (h != INVALID_HANDLE_VALUE)
			CloseHandle(h);
	}
	HANDLE h = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
	if (h == INVALID_HANDLE_VALUE)
	{
		s_ledger = NULL;
		s_ledgerLen = 0;
		s_bLedgerBad = false;
	}
	else
	{
		LARGE_INTEGER sz;
		if (!GetFileSizeEx(h, &sz) || sz.QuadPart < 0 || sz.QuadPart > 1024 * 1024)
		{
			CloseHandle(h);
			s_bLedgerBad = true;
			Warning(eDLL_T::ENGINE, "[PLUGIN] crash ledger unreadable\n");
		}
		else if (sz.QuadPart == 0)
		{
			CloseHandle(h);
		}
		else
		{
			uint32_t n = (uint32_t)sz.QuadPart;
			char* buf = (char*)malloc((size_t)n + 1);
			if (!buf)
			{
				CloseHandle(h);
				s_bLedgerBad = true;
			}
			else
			{
				DWORD got = 0;
				BOOL ok = ReadFile(h, buf, n, &got, NULL);
				CloseHandle(h);
				if (!ok || got != n)
				{
					free(buf);
					s_bLedgerBad = true;
					Warning(eDLL_T::ENGINE, "[PLUGIN] crash ledger unreadable\n");
				}
				else
				{
					buf[n] = 0;
					s_ledger = buf;
					s_ledgerLen = n;
				}
			}
		}
	}
	s_hCrash = CreateFileW(path, FILE_APPEND_DATA, FILE_SHARE_READ, NULL, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
	if (s_hCrash == INVALID_HANDLE_VALUE)
		Warning(eDLL_T::ENGINE, "[PLUGIN] crash ledger will not record\n");
}

static void WarnLegacy(void)
{
	wchar_t pat[MAX_PATH];
	if (_snwprintf_s(pat, MAX_PATH, _TRUNCATE, L"%s\\bin\\x64_retail\\plugins\\*.dll", s_root) < 0)
		return;
	WIN32_FIND_DATAW fd;
	HANDLE h = FindFirstFileW(pat, &fd);
	if (h == INVALID_HANDLE_VALUE)
		return;
	int n = 0;
	do
	{
		if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
			continue;
		++n;
		if (n > 10000)
			break;
	} while (FindNextFileW(h, &fd));
	FindClose(h);
	if (n > 0)
		Warning(eDLL_T::ENGINE, "[PLUGIN] ignoring %d file(s) in bin\\x64_retail\\plugins (unsigned legacy lane removed)\n", n);
}

static CafePluginRec* Need(uint32_t cap)
{
	if (!s_pCurrent || !PluginHost_IsMainThread())
		return NULL;
	if (s_pCurrent->disabled)
		return NULL;
	if (s_pCurrent->budgetCall && FrameOver(s_pCurrent))
	{
		PluginHost_Disable(s_pCurrent, "frame budget");
		return NULL;
	}
	if (cap && (s_pCurrent->caps & cap) == 0)
	{
		PluginHost_Disable(s_pCurrent, "missing capability");
		return NULL;
	}
	return s_pCurrent;
}

static CafeServerOps s_serverOps;
static bool s_bServerOps = false;
static CafeClientOps s_clientOps;
static bool s_bClientOps = false;
static CafeNetSendFn s_pfnNetSend = NULL;
static CafeNetReadFn s_pfnNetRead = NULL;
static void (*s_pfnNetReset)(void) = NULL;
static void (*s_pfnNetDrain)(void) = NULL;
static void (*s_pfnNetDropSlot)(int32_t slot) = NULL;
static void (*s_pfnFrameTick)(void) = NULL;

static const CafeServerOps* ServerOps(void)
{
	if (s_nRealm != CAFE_REALM_SERVER)
		return NULL;
	if (!s_bServerOps)
	{
		static bool s_bOnce = false;
		if (!s_bOnce)
		{
			s_bOnce = true;
			Warning(eDLL_T::ENGINE, "[PLUGIN] server gameplay ops are not available\n");
		}
		return NULL;
	}
	return &s_serverOps;
}

void PluginHost_SetServerOps(const CafeServerOps* ops)
{
	if (!ops)
		return;
	s_serverOps = *ops;
	s_bServerOps = true;
}

void PluginHost_SetClientOps(const CafeClientOps* ops)
{
	if (!ops)
		return;
	s_clientOps = *ops;
	s_bClientOps = true;
}

static const CafeClientOps* ClientOps(void)
{
	if (s_nRealm != CAFE_REALM_CLIENT)
		return NULL;
	if (!s_bClientOps)
		return NULL;
	return &s_clientOps;
}

static void ClientEntMissing(void)
{
	static bool s_bOnce = false;
	if (s_bOnce)
		return;
	s_bOnce = true;
	Warning(eDLL_T::ENGINE, "[PLUGIN] client entity reads are not available\n");
}

void PluginHost_SetNetDropSlot(void (*dropSlot)(int32_t slot))
{
	s_pfnNetDropSlot = dropSlot;
}

void PluginHost_SetFrameTick(void (*fn)(void))
{
	s_pfnFrameTick = fn;
}

void PluginHost_SetNetOps(CafeNetSendFn send, CafeNetReadFn read, void (*reset)(void), void (*drain)(void))
{
	s_pfnNetSend = send;
	s_pfnNetRead = read;
	s_pfnNetReset = reset;
	s_pfnNetDrain = drain;
}

uint32_t PluginHost_Fnv1a32(const char* s)
{
	uint32_t h = 2166136261u;
	if (!s)
		return h;
	for (uint32_t i = 0; s[i] && i < 32; ++i)
	{
		h ^= (unsigned char)s[i];
		h *= 16777619u;
	}
	return h;
}

uint32_t PluginHost_ArtifactPrefix(const uint8_t sha[32])
{
	uint32_t n = 0;
	if (!sha)
		return 0;
	memcpy(&n, sha, 4);
	return n;
}

static CafePluginRec* s_netPeers[32];
static int s_nNetPeers = 0;

void PluginHost_AddNetPeer(CafePluginRec* p)
{
	if (!p)
		return;
	for (int i = 0; i < s_nNetPeers; ++i)
		if (s_netPeers[i] == p)
			return;
	if (s_nNetPeers < 32)
		s_netPeers[s_nNetPeers++] = p;
}

void PluginHost_RemoveNetPeer(CafePluginRec* p)
{
	for (int i = 0; i < s_nNetPeers; ++i)
	{
		if (s_netPeers[i] != p)
			continue;
		s_netPeers[i] = s_netPeers[s_nNetPeers - 1];
		s_netPeers[--s_nNetPeers] = NULL;
		return;
	}
}

CafePluginRec* PluginHost_FindNet(uint32_t idHash, uint32_t prefix)
{
	for (int i = 0; i < s_nPlugins; ++i)
	{
		CafePluginRec* p = &s_plugins[i];
		if (!p->inited || p->disabled)
			continue;
		if ((p->caps & CAFE_CAP_NET) == 0)
			continue;
		if (PluginHost_Fnv1a32(p->id) != idHash)
			continue;
		if (PluginHost_ArtifactPrefix(p->sha) != prefix)
			continue;
		return p;
	}
	for (int i = 0; i < s_nNetPeers; ++i)
	{
		CafePluginRec* p = s_netPeers[i];
		if (!p || !p->inited || p->disabled || (p->caps & CAFE_CAP_NET) == 0)
			continue;
		if (PluginHost_Fnv1a32(p->id) != idHash)
			continue;
		if (PluginHost_ArtifactPrefix(p->sha) != prefix)
			continue;
		return p;
	}
	return NULL;
}

int32_t PluginHost_EngineConVarRegister(CafePluginRec* p, const char* name, uint32_t nameLen, const char* def, uint32_t defLen, const char* help, uint32_t helpLen, int32_t flags)
{
	if (!p)
		return CAFE_BADARG;
	CafePluginRec* prev = s_pCurrent;
	int prevCtx = s_nContext;
	s_pCurrent = p;
	s_nContext = CAFE_CTX_INIT;
	const int32_t rc = Cafe_convar_register(name, nameLen, def, defLen, help, helpLen, flags);
	s_pCurrent = prev;
	s_nContext = prevCtx;
	return rc;
}

int32_t PluginHost_EngineConCommandRegister(CafePluginRec* p, const char* name, uint32_t nameLen, const char* help, uint32_t helpLen, int32_t cmdId)
{
	if (!p)
		return CAFE_BADARG;
	CafePluginRec* prev = s_pCurrent;
	int prevCtx = s_nContext;
	s_pCurrent = p;
	s_nContext = CAFE_CTX_INIT;
	const int32_t rc = Cafe_concommand_register(name, nameLen, help, helpLen, cmdId);
	s_pCurrent = prev;
	s_nContext = prevCtx;
	return rc;
}

int32_t PluginHost_EngineConVarFind(CafePluginRec* p, const char* name)
{
	if (!p || !name || !name[0])
		return -1;
	char full[96];
	if (_snprintf_s(full, sizeof(full), _TRUNCATE, "%s_%s", p->id, name) < 0)
		return -1;
	for (int i = 0; i < p->nConvars; ++i)
	{
		if (p->cvarName[i] && strcmp(p->cvarName[i], full) == 0)
			return i;
	}
	return -1;
}

int32_t PluginHost_EngineScriptRegister(CafePluginRec* p, int32_t vm, const char* name, uint32_t nameLen, const uint8_t* argTypes, uint32_t argCount, int32_t retType, int32_t fnId)
{
	if (!p)
		return CAFE_BADARG;
	CafePluginRec* prev = s_pCurrent;
	int prevCtx = s_nContext;
	s_pCurrent = p;
	s_nContext = CAFE_CTX_INIT;
	const int32_t rc = PluginNatives_Register(p, vm, name, nameLen, argTypes, argCount, retType, fnId);
	s_pCurrent = prev;
	s_nContext = prevCtx;
	return rc;
}

int32_t Cafe_api_version(void)
{
	if (!Need(0))
		return CAFE_DENIED;
	return CAFE_PLUGIN_API_VERSION;
}

int32_t Cafe_realm(void)
{
	if (!Need(0))
		return CAFE_DENIED;
	return s_nRealm;
}

int32_t Cafe_log(int32_t level, const char* msg, uint32_t len)
{
	CafePluginRec* p = Need(0);
	if (!p)
		return CAFE_DENIED;
	double now = NowSec();
	if (now - p->logWindow >= 1.0)
	{
		p->logWindow = now;
		p->logCount = 0;
	}
	if (p->logCount >= 50)
		return CAFE_OK;
	p->logCount++;
	char text[1025];
	uint32_t n = len;
	if (n > 1024)
		n = 1024;
	if (!msg)
		n = 0;
	for (uint32_t i = 0; i < n; ++i)
	{
		unsigned char c = (unsigned char)msg[i];
		if (c < 0x20 || c == 0x7f)
			text[i] = ' ';
		else
			text[i] = (char)c;
	}
	text[n] = 0;
	char line[1100];
	sprintf_s(line, sizeof(line), "[plugin:%s] %s", p->id, text);
	if (level == CAFE_LOG_WARN)
		Warning(eDLL_T::ENGINE, "%s\n", line);
	else
		Msg(eDLL_T::ENGINE, "%s\n", line);
	return CAFE_OK;
}

double Cafe_time(void)
{
	if (!Need(0))
		return 0;
	return NowSec();
}

static bool PlainText(const char* s, uint32_t n, uint32_t maxN)
{
	if (n > maxN)
		return false;
	if (n && !s)
		return false;
	for (uint32_t i = 0; i < n; ++i)
	{
		unsigned char c = (unsigned char)s[i];
		if (c < 0x20 || c == '"' || c == ';' || c == 0x7f)
			return false;
	}
	return true;
}

static bool NamePiece(const char* s, uint32_t n)
{
	if (!s || n < 1 || n > CAFE_NAME_MAX)
		return false;
	for (uint32_t i = 0; i < n; ++i)
	{
		char c = s[i];
		bool ok = (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_';
		if (!ok)
			return false;
	}
	return true;
}

static char* CopyStr(const char* s, uint32_t n)
{
	char* d = (char*)malloc((size_t)n + 1);
	if (!d)
		return NULL;
	if (n)
		memcpy(d, s, n);
	d[n] = 0;
	return d;
}

int32_t Cafe_convar_register(const char* name, uint32_t nameLen, const char* def, uint32_t defLen, const char* help, uint32_t helpLen, int32_t flags)
{
	CafePluginRec* p = Need(CAFE_CAP_CONVARS);
	if (!p)
		return CAFE_DENIED;
	if (PluginHost_Context() != CAFE_CTX_INIT)
		return CAFE_DENIED;
	if (!NamePiece(name, nameLen) || !PlainText(def, defLen, 256) || !PlainText(help, helpLen, 256))
		return CAFE_BADARG;
	if ((flags & ~CAFE_CVAR_ARCHIVE) != 0)
		return CAFE_BADARG;
	if (p->nConvars >= CAFE_OWN_MAX)
		return CAFE_FULL;
	char full[96];
	if (sprintf_s(full, sizeof(full), "%s_%.*s", p->id, (int)nameLen, name) <= 0)
		return CAFE_ERR;
	if (!g_pCVar || g_pCVar->FindCommandBase(full) != NULL)
		return CAFE_ERR;
	char* ownedName = CopyStr(full, (uint32_t)strlen(full));
	char* ownedDef = CopyStr(def ? def : "", defLen);
	char* ownedHelp = CopyStr(help ? help : "", helpLen);
	if (!ownedName || !ownedDef || !ownedHelp)
	{
		free(ownedName);
		free(ownedDef);
		free(ownedHelp);
		return CAFE_ERR;
	}
	int cflags = FCVAR_RELEASE;
	if (flags & CAFE_CVAR_ARCHIVE)
		cflags |= FCVAR_ARCHIVE;
	ConVar* pVar = new (std::nothrow) ConVar(ownedName, ownedDef, cflags, ownedHelp);
	if (!pVar)
	{
		free(ownedName);
		free(ownedDef);
		free(ownedHelp);
		return CAFE_ERR;
	}
	int h = p->nConvars++;
	p->convars[h] = pVar;
	p->cvarName[h] = ownedName;
	p->cvarDef[h] = ownedDef;
	p->cvarHelp[h] = ownedHelp;
	return h;
}

int32_t Cafe_convar_get_int(int32_t h)
{
	CafePluginRec* p = Need(CAFE_CAP_CONVARS);
	if (!p)
		return CAFE_DENIED;
	if (h < 0 || h >= p->nConvars || !p->convars[h])
		return CAFE_BADARG;
	return p->convars[h]->GetInt();
}

float Cafe_convar_get_float(int32_t h)
{
	CafePluginRec* p = Need(CAFE_CAP_CONVARS);
	if (!p)
		return 0.f;
	if (h < 0 || h >= p->nConvars || !p->convars[h])
		return 0.f;
	return p->convars[h]->GetFloat();
}

int32_t Cafe_convar_get_string(int32_t h, char* buf, uint32_t cap)
{
	CafePluginRec* p = Need(CAFE_CAP_CONVARS);
	if (!p)
		return CAFE_DENIED;
	if (h < 0 || h >= p->nConvars || !p->convars[h])
		return CAFE_BADARG;
	const char* v = p->convars[h]->GetString();
	if (!v)
		v = "";
	uint32_t n = (uint32_t)strlen(v);
	if (n > 1024)
		n = 1024;
	if (cap == 0)
		return (int32_t)n;
	if (!buf || cap < n + 1)
		return CAFE_ERR;
	memcpy(buf, v, n);
	buf[n] = 0;
	return (int32_t)n;
}

int32_t Cafe_convar_set_string(int32_t h, const char* val, uint32_t len)
{
	CafePluginRec* p = Need(CAFE_CAP_CONVARS);
	if (!p)
		return CAFE_DENIED;
	if (h < 0 || h >= p->nConvars || !p->convars[h])
		return CAFE_BADARG;
	if (!PlainText(val, len, 1024))
		return CAFE_BADARG;
	char tmp[1025];
	if (len)
		memcpy(tmp, val, len);
	tmp[len] = 0;
	p->convars[h]->SetValue(tmp);
	return CAFE_OK;
}

class CafeCmdThunk : public ICommandCallback
{
public:
	CafePluginRec* m_pPlugin;
	int32_t m_nCmdId;
	virtual void CommandCallback(const CCommand& command);
};

void CafeCmdThunk::CommandCallback(const CCommand& command)
{
	if (!m_pPlugin)
		return;
	if (!PluginHost_IsMainThread())
	{
		if (!s_bOffThread)
		{
			s_bOffThread = true;
			Warning(eDLL_T::ENGINE, "[PLUGIN] callback off main thread\n");
		}
		return;
	}
	if (s_nRealm == CAFE_REALM_SERVER)
	{
		const CafeServerOps* ops = ServerOps();
		if (!ops || !ops->commandFromClient || ops->commandFromClient())
		{
			static int s_nClientDenied = 0;
			if (++s_nClientDenied <= 8)
				Warning(eDLL_T::ENGINE, "[PLUGIN] %s@%s command refused: not from the server console\n", m_pPlugin->id, m_pPlugin->version);
			return;
		}
	}
	CafeCmdSnap* snap = (CafeCmdSnap*)malloc(sizeof(CafeCmdSnap));
	if (!snap)
		return;
	memset(snap, 0, sizeof(*snap));
	int argc = command.ArgC();
	if (argc < 0)
		argc = 0;
	if (argc > 64)
		argc = 64;
	snap->argc = argc;
	for (int i = 0; i < argc; ++i)
	{
		const char* arg = command.Arg(i);
		if (!arg)
			arg = "";
		strncpy_s(snap->args[i], arg, _TRUNCATE);
	}
	if (PluginHost_Depth(m_pPlugin) > 0)
	{
		if (!Enqueue(m_pPlugin, CAFE_CB_COMMAND, m_nCmdId, 0, 0, snap, NULL))
			free(snap);
		return;
	}
	CafeCmdSnap* prev = s_pCmd;
	s_pCmd = snap;
	PluginHost_Call(m_pPlugin, CAFE_CB_COMMAND, m_nCmdId, 0);
	s_pCmd = prev;
	free(snap);
}

int32_t Cafe_concommand_register(const char* name, uint32_t nameLen, const char* help, uint32_t helpLen, int32_t cmdId)
{
	CafePluginRec* p = Need(CAFE_CAP_CONVARS);
	if (!p)
		return CAFE_DENIED;
	if (PluginHost_Context() != CAFE_CTX_INIT)
		return CAFE_DENIED;
	if (!NamePiece(name, nameLen) || !PlainText(help, helpLen, 256))
		return CAFE_BADARG;
	if (p->nCmds >= CAFE_OWN_MAX)
		return CAFE_FULL;
	char full[96];
	if (sprintf_s(full, sizeof(full), "%s_%.*s", p->id, (int)nameLen, name) <= 0)
		return CAFE_ERR;
	if (!g_pCVar || g_pCVar->FindCommandBase(full) != NULL)
		return CAFE_ERR;
	char* ownedName = CopyStr(full, (uint32_t)strlen(full));
	char* ownedHelp = CopyStr(help ? help : "", helpLen);
	if (!ownedName || !ownedHelp)
	{
		free(ownedName);
		free(ownedHelp);
		return CAFE_ERR;
	}
	CafeCmdThunk* thunk = new (std::nothrow) CafeCmdThunk();
	if (!thunk)
	{
		free(ownedName);
		free(ownedHelp);
		return CAFE_ERR;
	}
	thunk->m_pPlugin = p;
	thunk->m_nCmdId = cmdId;
	ConCommand* cmd = new (std::nothrow) ConCommand(ownedName, thunk, ownedHelp, FCVAR_RELEASE);
	if (!cmd)
	{
		delete thunk;
		free(ownedName);
		free(ownedHelp);
		return CAFE_ERR;
	}
	int h = p->nCmds++;
	p->cmds[h] = cmd;
	p->cmdObj[h] = thunk;
	p->cmdId[h] = cmdId;
	p->cmdName[h] = ownedName;
	p->cmdHelp[h] = ownedHelp;
	return CAFE_OK;
}

int32_t Cafe_cmd_argc(void)
{
	if (!Need(CAFE_CAP_CONVARS))
		return CAFE_DENIED;
	if (PluginHost_Context() != CAFE_CTX_COMMAND)
		return CAFE_DENIED;
	if (!s_pCmd)
		return 0;
	return s_pCmd->argc;
}

int32_t Cafe_cmd_arg(int32_t i, char* buf, uint32_t cap)
{
	if (!Need(CAFE_CAP_CONVARS))
		return CAFE_DENIED;
	if (PluginHost_Context() != CAFE_CTX_COMMAND)
		return CAFE_DENIED;
	if (!s_pCmd || i < 0 || i >= s_pCmd->argc)
		return CAFE_BADARG;
	uint32_t n = (uint32_t)strlen(s_pCmd->args[i]);
	if (cap == 0)
		return (int32_t)n;
	if (!buf || cap < n + 1)
		return CAFE_ERR;
	memcpy(buf, s_pCmd->args[i], n);
	buf[n] = 0;
	return (int32_t)n;
}

int32_t Cafe_script_register(int32_t vm, const char* name, uint32_t nameLen, const uint8_t* argTypes, uint32_t argCount, int32_t retType, int32_t fnId)
{
	CafePluginRec* p = Need(CAFE_CAP_SCRIPT);
	if (!p)
		return CAFE_DENIED;
	if (PluginHost_Context() != CAFE_CTX_INIT)
		return CAFE_DENIED;
	return PluginNatives_Register(p, vm, name, nameLen, argTypes, argCount, retType, fnId);
}

int32_t Cafe_arg_count(void)
{
	if (!Need(CAFE_CAP_SCRIPT))
		return CAFE_DENIED;
	if (PluginHost_Context() != CAFE_CTX_NATIVE)
		return CAFE_DENIED;
	CafeScriptArgs* a = PluginNatives_Active();
	if (!a)
		return CAFE_BADARG;
	return a->argc;
}

int32_t Cafe_arg_int(int32_t i)
{
	if (!Need(CAFE_CAP_SCRIPT))
		return CAFE_DENIED;
	if (PluginHost_Context() != CAFE_CTX_NATIVE)
		return CAFE_DENIED;
	CafeScriptArgs* a = PluginNatives_Active();
	if (!a || i < 0 || i >= a->argc || a->types[i] != CAFE_T_INT)
		return CAFE_BADARG;
	return a->ints[i];
}

float Cafe_arg_float(int32_t i)
{
	if (!Need(CAFE_CAP_SCRIPT))
		return 0.f;
	if (PluginHost_Context() != CAFE_CTX_NATIVE)
		return 0.f;
	CafeScriptArgs* a = PluginNatives_Active();
	if (!a || i < 0 || i >= a->argc || a->types[i] != CAFE_T_FLOAT)
		return 0.f;
	return a->flts[i];
}

int32_t Cafe_arg_bool(int32_t i)
{
	if (!Need(CAFE_CAP_SCRIPT))
		return CAFE_DENIED;
	if (PluginHost_Context() != CAFE_CTX_NATIVE)
		return CAFE_DENIED;
	CafeScriptArgs* a = PluginNatives_Active();
	if (!a || i < 0 || i >= a->argc || a->types[i] != CAFE_T_BOOL)
		return CAFE_BADARG;
	return a->bools[i] ? 1 : 0;
}

int32_t Cafe_arg_string(int32_t i, char* buf, uint32_t cap)
{
	if (!Need(CAFE_CAP_SCRIPT))
		return CAFE_DENIED;
	if (PluginHost_Context() != CAFE_CTX_NATIVE)
		return CAFE_DENIED;
	CafeScriptArgs* a = PluginNatives_Active();
	if (!a || i < 0 || i >= a->argc || a->types[i] != CAFE_T_STRING)
		return CAFE_BADARG;
	uint32_t n = a->strLen[i];
	if (cap == 0)
		return (int32_t)n;
	if (!buf || cap < n + 1)
		return CAFE_ERR;
	memcpy(buf, a->strs[i], n);
	buf[n] = 0;
	return (int32_t)n;
}

int32_t Cafe_ret_int(int32_t v)
{
	if (!Need(CAFE_CAP_SCRIPT))
		return CAFE_DENIED;
	if (PluginHost_Context() != CAFE_CTX_NATIVE)
		return CAFE_DENIED;
	CafeScriptArgs* a = PluginNatives_Active();
	if (!a || a->retType != CAFE_T_INT)
		return CAFE_BADARG;
	a->retInt = v;
	a->hasRet = 1;
	return CAFE_OK;
}

int32_t Cafe_ret_float(float v)
{
	if (!Need(CAFE_CAP_SCRIPT))
		return CAFE_DENIED;
	if (PluginHost_Context() != CAFE_CTX_NATIVE)
		return CAFE_DENIED;
	CafeScriptArgs* a = PluginNatives_Active();
	if (!a || a->retType != CAFE_T_FLOAT)
		return CAFE_BADARG;
	a->retFlt = v;
	a->hasRet = 1;
	return CAFE_OK;
}

int32_t Cafe_ret_bool(int32_t v)
{
	if (!Need(CAFE_CAP_SCRIPT))
		return CAFE_DENIED;
	if (PluginHost_Context() != CAFE_CTX_NATIVE)
		return CAFE_DENIED;
	CafeScriptArgs* a = PluginNatives_Active();
	if (!a || a->retType != CAFE_T_BOOL)
		return CAFE_BADARG;
	a->retBool = v ? 1 : 0;
	a->hasRet = 1;
	return CAFE_OK;
}

int32_t Cafe_ret_string(const char* s, uint32_t len)
{
	if (!Need(CAFE_CAP_SCRIPT))
		return CAFE_DENIED;
	if (PluginHost_Context() != CAFE_CTX_NATIVE)
		return CAFE_DENIED;
	CafeScriptArgs* a = PluginNatives_Active();
	if (!a || a->retType != CAFE_T_STRING)
		return CAFE_BADARG;
	if (len && !s)
		return CAFE_BADARG;
	uint32_t n = len;
	if (n >= CAFE_STRING_MAX)
		n = CAFE_STRING_MAX - 1;
	if (n)
		memcpy(a->retStr, s, n);
	a->retStr[n] = 0;
	a->retStrLen = n;
	a->hasRet = 1;
	return CAFE_OK;
}

int32_t Cafe_script_error(const char* msg, uint32_t len)
{
	if (!Need(CAFE_CAP_SCRIPT))
		return CAFE_DENIED;
	if (PluginHost_Context() != CAFE_CTX_NATIVE)
		return CAFE_DENIED;
	CafeScriptArgs* a = PluginNatives_Active();
	if (!a)
		return CAFE_BADARG;
	if (len && !msg)
		return CAFE_BADARG;
	uint32_t n = len;
	if (n > 255)
		n = 255;
	for (uint32_t i = 0; i < n; ++i)
	{
		unsigned char c = (unsigned char)msg[i];
		a->err[i] = (c < 0x20 || c == 0x7f) ? ' ' : (char)c;
	}
	a->err[n] = 0;
	if (n == 0)
		strncpy_s(a->err, "script error", _TRUNCATE);
	a->hasError = 1;
	return CAFE_OK;
}

int32_t Cafe_chat_text(char* buf, uint32_t cap)
{
	if (s_nRealm != CAFE_REALM_SERVER)
		return CAFE_DENIED;
	if (!Need(CAFE_CAP_EVENTS))
		return CAFE_DENIED;
	if (PluginHost_Context() != CAFE_CTX_CHAT)
		return CAFE_DENIED;
	if (!s_pChat)
	{
		if (buf && cap)
			buf[0] = 0;
		return 0;
	}
	uint32_t n = 0;
	while (s_pChat[n] && n < 4096)
		++n;
	if (cap == 0)
		return (int32_t)n;
	if (!buf || cap < n + 1)
		return CAFE_ERR;
	memcpy(buf, s_pChat, n);
	buf[n] = 0;
	return (int32_t)n;
}

float Cafe_usercmd_get(int32_t field)
{
	if (s_nRealm != CAFE_REALM_SERVER)
		return 0.f;
	if (!Need(CAFE_CAP_USERCMD))
		return 0.f;
	if (PluginHost_Context() != CAFE_CTX_USERCMD)
		return 0.f;
	const CafeServerOps* ops = ServerOps();
	if (!ops || !ops->usercmdGet)
		return 0.f;
	return ops->usercmdGet(field);
}

int32_t Cafe_usercmd_set(int32_t field, float v)
{
	if (s_nRealm != CAFE_REALM_SERVER)
		return CAFE_DENIED;
	if (!Need(CAFE_CAP_USERCMD))
		return CAFE_DENIED;
	if (PluginHost_Context() != CAFE_CTX_USERCMD)
		return CAFE_DENIED;
	const CafeServerOps* ops = ServerOps();
	if (!ops || !ops->usercmdSet)
		return CAFE_DENIED;
	return ops->usercmdSet(field, v);
}

int32_t Cafe_usercmd_buttons(void)
{
	if (s_nRealm != CAFE_REALM_SERVER)
		return CAFE_DENIED;
	if (!Need(CAFE_CAP_USERCMD))
		return CAFE_DENIED;
	if (PluginHost_Context() != CAFE_CTX_USERCMD)
		return CAFE_DENIED;
	const CafeServerOps* ops = ServerOps();
	if (!ops || !ops->usercmdButtons)
		return CAFE_DENIED;
	return ops->usercmdButtons();
}

int32_t Cafe_usercmd_clear_buttons(int32_t mask)
{
	if (s_nRealm != CAFE_REALM_SERVER)
		return CAFE_DENIED;
	if (!Need(CAFE_CAP_USERCMD))
		return CAFE_DENIED;
	if (PluginHost_Context() != CAFE_CTX_USERCMD)
		return CAFE_DENIED;
	const CafeServerOps* ops = ServerOps();
	if (!ops || !ops->usercmdClear)
		return CAFE_DENIED;
	return ops->usercmdClear(mask);
}

int32_t Cafe_player_max(void)
{
	if (s_nRealm != CAFE_REALM_SERVER)
		return CAFE_DENIED;
	if (!Need(CAFE_CAP_ENTITIES))
		return CAFE_DENIED;
	const CafeServerOps* ops = ServerOps();
	if (!ops || !ops->playerMax)
		return CAFE_DENIED;
	return ops->playerMax();
}

int32_t Cafe_player_connected(int32_t slot)
{
	if (s_nRealm != CAFE_REALM_SERVER)
		return CAFE_DENIED;
	if (!Need(CAFE_CAP_ENTITIES))
		return CAFE_DENIED;
	const CafeServerOps* ops = ServerOps();
	if (!ops || !ops->playerConnected)
		return CAFE_DENIED;
	return ops->playerConnected(slot);
}

int32_t Cafe_player_name(int32_t slot, char* buf, uint32_t cap)
{
	if (s_nRealm != CAFE_REALM_SERVER)
		return CAFE_DENIED;
	if (!Need(CAFE_CAP_ENTITIES))
		return CAFE_DENIED;
	const CafeServerOps* ops = ServerOps();
	if (!ops || !ops->playerName)
		return CAFE_DENIED;
	return ops->playerName(slot, buf, cap);
}

int32_t Cafe_player_uid(int32_t slot, char* buf, uint32_t cap)
{
	if (s_nRealm != CAFE_REALM_SERVER)
		return CAFE_DENIED;
	if (!Need(CAFE_CAP_ENTITIES))
		return CAFE_DENIED;
	const CafeServerOps* ops = ServerOps();
	if (!ops || !ops->playerUid)
		return CAFE_DENIED;
	return ops->playerUid(slot, buf, cap);
}

uint32_t Cafe_player_ent(int32_t slot)
{
	if (s_nRealm != CAFE_REALM_SERVER)
		return 0;
	if (!Need(CAFE_CAP_ENTITIES))
		return 0;
	const CafeServerOps* ops = ServerOps();
	if (!ops || !ops->playerEnt)
		return 0;
	return ops->playerEnt(slot);
}

uint32_t Cafe_local_player(void)
{
	if (!Need(CAFE_CAP_ENTITIES))
		return 0;
	if (s_nRealm == CAFE_REALM_SERVER)
		return 0;
	const CafeClientOps* ops = ClientOps();
	if (!ops || !ops->localPlayer)
	{
		static bool s_bOnce = false;
		if (!s_bOnce)
		{
			s_bOnce = true;
			Warning(eDLL_T::ENGINE, "[PLUGIN] local_player is not available on the client\n");
		}
		return 0;
	}
	return ops->localPlayer();
}

int32_t Cafe_ent_valid(uint32_t ent)
{
	if (!Need(CAFE_CAP_ENTITIES))
		return CAFE_DENIED;
	if (s_nRealm == CAFE_REALM_SERVER)
	{
		const CafeServerOps* ops = ServerOps();
		if (!ops || !ops->entValid)
			return CAFE_DENIED;
		return ops->entValid(ent);
	}
	const CafeClientOps* ops = ClientOps();
	if (!ops || !ops->entValid)
	{
		ClientEntMissing();
		return CAFE_DENIED;
	}
	return ops->entValid(ent);
}

int32_t Cafe_ent_health(uint32_t ent)
{
	if (!Need(CAFE_CAP_ENTITIES))
		return CAFE_DENIED;
	if (s_nRealm == CAFE_REALM_SERVER)
	{
		const CafeServerOps* ops = ServerOps();
		if (!ops || !ops->entHealth)
			return CAFE_DENIED;
		return ops->entHealth(ent);
	}
	const CafeClientOps* ops = ClientOps();
	if (!ops || !ops->entHealth)
	{
		ClientEntMissing();
		return CAFE_DENIED;
	}
	return ops->entHealth(ent);
}

int32_t Cafe_ent_team(uint32_t ent)
{
	if (!Need(CAFE_CAP_ENTITIES))
		return CAFE_DENIED;
	if (s_nRealm == CAFE_REALM_SERVER)
	{
		const CafeServerOps* ops = ServerOps();
		if (!ops || !ops->entTeam)
			return CAFE_DENIED;
		return ops->entTeam(ent);
	}
	const CafeClientOps* ops = ClientOps();
	if (!ops || !ops->entTeam)
	{
		ClientEntMissing();
		return CAFE_DENIED;
	}
	return ops->entTeam(ent);
}

int32_t Cafe_ent_origin(uint32_t ent, float* out, uint32_t outBytes)
{
	if (!Need(CAFE_CAP_ENTITIES))
		return CAFE_DENIED;
	if (s_nRealm == CAFE_REALM_SERVER)
	{
		const CafeServerOps* ops = ServerOps();
		if (!ops || !ops->entOrigin)
			return CAFE_DENIED;
		return ops->entOrigin(ent, out, outBytes);
	}
	const CafeClientOps* ops = ClientOps();
	if (!ops || !ops->entOrigin)
	{
		ClientEntMissing();
		return CAFE_DENIED;
	}
	return ops->entOrigin(ent, out, outBytes);
}

int32_t Cafe_ent_set_health(uint32_t ent, int32_t hp)
{
	if (s_nRealm != CAFE_REALM_SERVER)
		return CAFE_DENIED;
	if (!Need(CAFE_CAP_ENTITIES))
		return CAFE_DENIED;
	const CafeServerOps* ops = ServerOps();
	if (!ops || !ops->entSetHealth)
		return CAFE_DENIED;
	return ops->entSetHealth(ent, hp);
}

int32_t Cafe_net_send(int32_t slot, const void* data, uint32_t len)
{
	if (!Need(CAFE_CAP_NET))
		return CAFE_DENIED;
	if (!s_pfnNetSend)
	{
		static bool s_bOnce = false;
		if (!s_bOnce)
		{
			s_bOnce = true;
			Warning(eDLL_T::ENGINE, "[PLUGIN] net_send is not available\n");
		}
		return CAFE_NOTFOUND;
	}
	return s_pfnNetSend(slot, data, len);
}

int32_t Cafe_net_read(void* buf, uint32_t cap)
{
	if (!Need(CAFE_CAP_NET))
		return CAFE_DENIED;
	if (PluginHost_Context() != CAFE_CTX_NET)
		return CAFE_DENIED;
	if (!s_pfnNetRead)
	{
		static bool s_bOnce = false;
		if (!s_bOnce)
		{
			s_bOnce = true;
			Warning(eDLL_T::ENGINE, "[PLUGIN] net_read is not available\n");
		}
		return CAFE_NOTFOUND;
	}
	return s_pfnNetRead(buf, cap);
}

int32_t Cafe_storage_get(const char* key, uint32_t keyLen, void* buf, uint32_t cap)
{
	CafePluginRec* p = Need(CAFE_CAP_STORAGE);
	if (!p)
		return CAFE_DENIED;
	return PluginStorage_Get(p, key, keyLen, buf, cap);
}

int32_t Cafe_storage_set(const char* key, uint32_t keyLen, const void* val, uint32_t valLen)
{
	CafePluginRec* p = Need(CAFE_CAP_STORAGE);
	if (!p)
		return CAFE_DENIED;
	return PluginStorage_Set(p, key, keyLen, val, valLen);
}

int32_t Cafe_storage_delete(const char* key, uint32_t keyLen)
{
	CafePluginRec* p = Need(CAFE_CAP_STORAGE);
	if (!p)
		return CAFE_DENIED;
	return PluginStorage_Delete(p, key, keyLen);
}

int32_t Cafe_file_read(const char* path, uint32_t pathLen, void* buf, uint32_t cap)
{
	CafePluginRec* p = Need(CAFE_CAP_FILES);
	if (!p)
		return CAFE_DENIED;
	return PluginFiles_Read(p, path, pathLen, buf, cap);
}

int32_t Cafe_file_write(const char* path, uint32_t pathLen, const void* data, uint32_t len)
{
	CafePluginRec* p = Need(CAFE_CAP_FILES);
	if (!p)
		return CAFE_DENIED;
	return PluginFiles_Write(p, path, pathLen, data, len);
}

int32_t Cafe_file_delete(const char* path, uint32_t pathLen)
{
	CafePluginRec* p = Need(CAFE_CAP_FILES);
	if (!p)
		return CAFE_DENIED;
	return PluginFiles_Delete(p, path, pathLen);
}

int32_t Cafe_file_list(const char* dir, uint32_t dirLen, char* buf, uint32_t cap)
{
	CafePluginRec* p = Need(CAFE_CAP_FILES);
	if (!p)
		return CAFE_DENIED;
	return PluginFiles_List(p, dir, dirLen, buf, cap);
}

int32_t Cafe_file_size(const char* path, uint32_t pathLen)
{
	CafePluginRec* p = Need(CAFE_CAP_FILES);
	if (!p)
		return CAFE_DENIED;
	return PluginFiles_Size(p, path, pathLen);
}

//-----------------------------------------------------------------------------
// Timers
//-----------------------------------------------------------------------------

int32_t Cafe_timer_set(uint32_t ms, int32_t repeat)
{
	CafePluginRec* p = Need(CAFE_CAP_TIMERS);
	if (!p)
		return CAFE_DENIED;
	if (ms < 10 || ms > 3600000 || (repeat != 0 && repeat != 1))
		return CAFE_BADARG;
	for (int i = 0; i < CAFE_TIMER_MAX; ++i)
	{
		if (p->timerArmed[i])
			continue;
		p->timerArmed[i] = 1;
		p->timerRepeat[i] = (uint8_t)repeat;
		p->timerMs[i] = (int32_t)ms;
		p->timerDue[i] = NowSec() + (double)ms / 1000.0;
		p->timerGen[i] += 1;
		return i + 1;
	}
	return CAFE_FULL;
}

int32_t Cafe_timer_cancel(int32_t id)
{
	CafePluginRec* p = Need(CAFE_CAP_TIMERS);
	if (!p)
		return CAFE_DENIED;
	if (id < 1 || id > CAFE_TIMER_MAX)
		return CAFE_BADARG;
	if (!p->timerArmed[id - 1])
		return CAFE_NOTFOUND;
	p->timerArmed[id - 1] = 0;
	p->timerGen[id - 1] += 1;
	return CAFE_OK;
}

static void FireTimers(void)
{
	if (!PluginHost_IsMainThread())
		return;
	const double now = NowSec();
	for (int i = 0; i < s_nPlugins; ++i)
	{
		CafePluginRec* p = &s_plugins[i];
		if (!p->inited || p->disabled || (p->caps & CAFE_CAP_TIMERS) == 0)
			continue;
		for (int t = 0; t < CAFE_TIMER_MAX; ++t)
		{
			if (!p->timerArmed[t] || p->timerDue[t] > now)
				continue;
			const int32_t id = t + 1;
			const bool repeat = p->timerRepeat[t] != 0;
			const uint32_t gen = p->timerGen[t];
			if (!repeat)
				p->timerArmed[t] = 0;
			PluginHost_Call(p, CAFE_CB_TIMER, id, 0);
			if (!p->inited || p->disabled)
				break;
			if (repeat && p->timerArmed[t] && p->timerGen[t] == gen)
				p->timerDue[t] = NowSec() + (double)p->timerMs[t] / 1000.0;
		}
	}
}

//-----------------------------------------------------------------------------
// HTTP (one worker thread owns a curl multi handle)
//-----------------------------------------------------------------------------

struct CafeModHttp;

struct CafeHttpJob
{
	CafePluginRec* plugin;
	uint32_t pluginEpoch;
	CafeModHttp* mod;
	uint32_t modSeq;
	int slot;
	int method;
	char* url;
	uint8_t* body;
	uint32_t bodyLen;
	CURL* easy;
	struct curl_slist* headers;
	CafeHttpJob* next;
	CafeHttpJob* nextActive;
	bool overflow;
	int32_t status;
	uint8_t* resp;
	uint32_t respLen;
};

static CRITICAL_SECTION s_httpLock;
static bool s_bHttpLock = false;
static HANDLE s_hHttpEvent = NULL;
static HANDLE s_hHttpThread = NULL;
static bool s_bHttpQuit = false;
static bool s_bHttpCurl = false;
static CafeHttpJob* s_pHttpSubmitHead = NULL;
static CafeHttpJob* s_pHttpSubmitTail = NULL;
static CafeHttpJob* s_pHttpDoneHead = NULL;
static CafeHttpJob* s_pHttpDoneTail = NULL;
static const char* s_pHttpCurBody = NULL;
static uint32_t s_nHttpCurBody = 0;
static uint32_t s_nHttpCurId = 0;

struct CafeModHttp
{
	char key[160];
	uint8_t state[CAFE_HTTP_MAX];
	int32_t status[CAFE_HTTP_MAX];
	uint8_t* body[CAFE_HTTP_MAX];
	uint32_t bodyLen[CAFE_HTTP_MAX];
	double times[CAFE_HTTP_TIMES_MAX];
	int timeHead;
	int timeCount;
	uint32_t seq[CAFE_HTTP_MAX]; // bumped per request; part of the request id
	CafeModHttp* next;
};

static CafeModHttp* s_pModHttp = NULL;
static int s_nModHttp = 0;
static const int kModHttpClients = 128;
static const uint32_t kModHttpSeqMask = 0xFFFFFF;

// A mod's request id is slot + 1 + seq * CAFE_HTTP_MAX, so an id kept after a free never names a
// newer request, and a late answer to a freed request is dropped.
static int ModHttpSlot(const CafeModHttp* m, int32_t nRequest)
{
	if (!m || nRequest < 1)
		return -1;
	const int slot = (nRequest - 1) % CAFE_HTTP_MAX;
	return m->seq[slot] == static_cast<uint32_t>((nRequest - 1) / CAFE_HTTP_MAX) ? slot : -1;
}

static size_t HttpWriteCb(char* ptr, size_t size, size_t nmemb, void* userdata)
{
	CafeHttpJob* job = (CafeHttpJob*)userdata;
	if (!job || !ptr)
		return 0;
	if (size && nmemb > ((size_t)-1) / size)
		return 0;
	const size_t n = size * nmemb;
	if (n > CAFE_HTTP_BODY_MAX - job->respLen)
	{
		job->overflow = true;
		return 0;
	}
	uint8_t* grown = (uint8_t*)realloc(job->resp, job->respLen + n);
	if (!grown && n)
		return 0;
	job->resp = grown;
	if (n)
		memcpy(job->resp + job->respLen, ptr, n);
	job->respLen += (uint32_t)n;
	return n;
}

static bool HttpV4Blocked(const uint8_t* b)
{
	if (b[0] == 0 || b[0] == 10 || b[0] == 127)
		return true;
	if (b[0] == 100 && (b[1] & 0xC0) == 64)
		return true;
	if (b[0] == 169 && b[1] == 254)
		return true;
	if (b[0] == 172 && (b[1] & 0xF0) == 16)
		return true;
	if (b[0] == 192 && b[1] == 168)
		return true;
	if ((b[0] & 0xF0) == 224 || (b[0] & 0xF0) == 240)
		return true;
	return false;
}

static bool HttpV6Blocked(const uint8_t* b)
{
	bool bZero = true;
	for (int i = 0; i < 16; ++i)
		bZero = bZero && b[i] == 0;
	if (bZero)
		return true;
	bool bLoop = true;
	for (int i = 0; i < 15; ++i)
		bLoop = bLoop && b[i] == 0;
	if (bLoop && b[15] == 1)
		return true;
	if ((b[0] & 0xFE) == 0xFC)
		return true;
	if (b[0] == 0xFE && (b[1] & 0xC0) == 0x80)
		return true;
	if (b[0] == 0xFF)
		return true;
	bool bMapped = true;
	for (int i = 0; i < 10; ++i)
		bMapped = bMapped && b[i] == 0;
	if (bMapped && b[10] == 0xFF && b[11] == 0xFF)
		return HttpV4Blocked(b + 12);
	bool bCompat = true;
	for (int i = 0; i < 12; ++i)
		bCompat = bCompat && b[i] == 0;
	return bCompat;
}

static bool HttpSockAddrBlocked(const struct sockaddr* sa)
{
	if (!sa)
		return true;
	if (sa->sa_family == AF_INET)
		return HttpV4Blocked(reinterpret_cast<const uint8_t*>(&reinterpret_cast<const sockaddr_in*>(sa)->sin_addr));
	if (sa->sa_family == AF_INET6)
		return HttpV6Blocked(reinterpret_cast<const uint8_t*>(&reinterpret_cast<const sockaddr_in6*>(sa)->sin6_addr));
	return true;
}

static curl_socket_t HttpOpenSocketCb(void* clientp, curlsocktype purpose, struct curl_sockaddr* address)
{
	(void)clientp;
	(void)purpose;
	if (!address || HttpSockAddrBlocked(&address->addr))
		return CURL_SOCKET_BAD;
	return static_cast<curl_socket_t>(socket(address->family, address->socktype, address->protocol));
}

static bool HttpStartJob(CafeHttpJob* job, CURLM* multi)
{
	CURL* easy = job->easy;
	curl_easy_setopt(easy, CURLOPT_URL, job->url);
	curl_easy_setopt(easy, CURLOPT_NOSIGNAL, 1L);
	curl_easy_setopt(easy, CURLOPT_TIMEOUT_MS, 10000L);
	curl_easy_setopt(easy, CURLOPT_CONNECTTIMEOUT_MS, 10000L);
	curl_easy_setopt(easy, CURLOPT_FOLLOWLOCATION, 0L);
	curl_easy_setopt(easy, CURLOPT_MAXREDIRS, 0L);
	curl_easy_setopt(easy, CURLOPT_PROTOCOLS, (long)CURLPROTO_HTTPS);
	curl_easy_setopt(easy, CURLOPT_REDIR_PROTOCOLS, (long)CURLPROTO_HTTPS);
	curl_easy_setopt(easy, CURLOPT_SSL_VERIFYPEER, 1L);
	curl_easy_setopt(easy, CURLOPT_SSL_VERIFYHOST, 2L);
	curl_easy_setopt(easy, CURLOPT_PROXY, "");
	curl_easy_setopt(easy, CURLOPT_USERAGENT, "R5Flowstate-Plugin/2");
	curl_easy_setopt(easy, CURLOPT_OPENSOCKETFUNCTION, HttpOpenSocketCb);
	curl_easy_setopt(easy, CURLOPT_WRITEFUNCTION, HttpWriteCb);
	curl_easy_setopt(easy, CURLOPT_WRITEDATA, job);
	curl_easy_setopt(easy, CURLOPT_PRIVATE, job);
	if (job->headers)
		curl_easy_setopt(easy, CURLOPT_HTTPHEADER, job->headers);
	if (job->method == 1)
	{
		curl_easy_setopt(easy, CURLOPT_POST, 1L);
		curl_easy_setopt(easy, CURLOPT_POSTFIELDSIZE, (long)job->bodyLen);
		curl_easy_setopt(easy, CURLOPT_POSTFIELDS, job->bodyLen ? (const char*)job->body : "");
	}
	else
	{
		curl_easy_setopt(easy, CURLOPT_HTTPGET, 1L);
	}
	return curl_multi_add_handle(multi, easy) == CURLM_OK;
}

static void HttpFreePayload(CafeHttpJob* job)
{
	if (!job)
		return;
	free(job->url);
	job->url = NULL;
	free(job->body);
	job->body = NULL;
	if (job->headers)
	{
		curl_slist_free_all(job->headers);
		job->headers = NULL;
	}
}

static void HttpCompleteJob(CafeHttpJob* job)
{
	EnterCriticalSection(&s_httpLock);
	job->next = NULL;
	if (s_pHttpDoneTail)
		s_pHttpDoneTail->next = job;
	else
		s_pHttpDoneHead = job;
	s_pHttpDoneTail = job;
	LeaveCriticalSection(&s_httpLock);
}

static void HttpFreeJob(CafeHttpJob* job)
{
	if (!job)
		return;
	HttpFreePayload(job);
	free(job->resp);
	free(job);
}

static DWORD WINAPI HttpWorkerProc(LPVOID)
{
	CURLM* multi = curl_multi_init();
	if (!multi)
	{
		for (;;)
		{
			EnterCriticalSection(&s_httpLock);
			CafeHttpJob* jobs = s_pHttpSubmitHead;
			s_pHttpSubmitHead = s_pHttpSubmitTail = NULL;
			const bool quit = s_bHttpQuit;
			LeaveCriticalSection(&s_httpLock);
			while (jobs)
			{
				CafeHttpJob* job = jobs;
				jobs = job->next;
				job->next = NULL;
				job->status = 0;
				job->respLen = 0;
				HttpFreePayload(job);
				HttpCompleteJob(job);
			}
			if (quit)
				break;
			if (s_hHttpEvent)
				WaitForSingleObject(s_hHttpEvent, INFINITE);
			else
				Sleep(20);
		}
		return 0;
	}
	CafeHttpJob* active = NULL;
	for (;;)
	{
		EnterCriticalSection(&s_httpLock);
		CafeHttpJob* jobs = s_pHttpSubmitHead;
		s_pHttpSubmitHead = s_pHttpSubmitTail = NULL;
		const bool quit = s_bHttpQuit;
		LeaveCriticalSection(&s_httpLock);
		if (quit)
		{
			while (jobs)
			{
				CafeHttpJob* next = jobs->next;
				HttpFreeJob(jobs);
				jobs = next;
			}
			while (active)
			{
				CafeHttpJob* next = active->nextActive;
				if (active->easy)
				{
					curl_multi_remove_handle(multi, active->easy);
					curl_easy_cleanup(active->easy);
					active->easy = NULL;
				}
				HttpFreeJob(active);
				active = next;
			}
			break;
		}
		while (jobs)
		{
			CafeHttpJob* job = jobs;
			jobs = job->next;
			job->next = NULL;
			job->easy = curl_easy_init();
			if (!job->easy || !HttpStartJob(job, multi))
			{
				if (job->easy)
				{
					curl_easy_cleanup(job->easy);
					job->easy = NULL;
				}
				job->status = 0;
				HttpFreePayload(job);
				HttpCompleteJob(job);
				continue;
			}
			job->nextActive = active;
			active = job;
		}
		if (active)
		{
			int running = 0;
			curl_multi_perform(multi, &running);
			int msgs = 0;
			CURLMsg* msg = NULL;
			while ((msg = curl_multi_info_read(multi, &msgs)) != NULL)
			{
				if (msg->msg != CURLMSG_DONE)
					continue;
				CURL* easy = msg->easy_handle;
				const CURLcode msgResult = msg->data.result;
				CafeHttpJob* job = NULL;
				curl_easy_getinfo(easy, CURLINFO_PRIVATE, (char**)&job);
				long code = 0;
				if (job && msgResult == CURLE_OK && !job->overflow)
					curl_easy_getinfo(easy, CURLINFO_RESPONSE_CODE, &code);
				curl_multi_remove_handle(multi, easy);
				curl_easy_cleanup(easy);
				if (!job)
					continue;
				CafeHttpJob* prev = NULL;
				for (CafeHttpJob* it = active; it; prev = it, it = it->nextActive)
				{
					if (it == job)
					{
						if (prev)
							prev->nextActive = it->nextActive;
						else
							active = it->nextActive;
						break;
					}
				}
				job->nextActive = NULL;
				job->easy = NULL;
				if (msgResult != CURLE_OK || job->overflow)
					code = 0;
				if (code < 0 || code > 999)
					code = 0;
				job->status = (int32_t)code;
				if (job->status == 0)
				{
					free(job->resp);
					job->resp = NULL;
					job->respLen = 0;
				}
				HttpFreePayload(job);
				HttpCompleteJob(job);
			}
			if (active)
				curl_multi_wait(multi, NULL, 0, 20, NULL);
		}
		else
		{
			if (s_hHttpEvent)
				WaitForSingleObject(s_hHttpEvent, INFINITE);
			else
				Sleep(20);
		}
	}
	curl_multi_cleanup(multi);
	return 0;
}

static bool HttpEnsureWorker(void)
{
	if (s_hHttpThread)
		return true;
	if (!s_bHttpLock)
	{
		InitializeCriticalSection(&s_httpLock);
		s_bHttpLock = true;
	}
	if (!s_hHttpEvent)
		s_hHttpEvent = CreateEventW(NULL, FALSE, FALSE, NULL);
	if (!s_bHttpCurl)
	{
		if (curl_global_init(CURL_GLOBAL_DEFAULT) != CURLE_OK)
			return false;
		s_bHttpCurl = true;
	}
	s_bHttpQuit = false;
	s_hHttpThread = CreateThread(NULL, 0, HttpWorkerProc, NULL, 0, NULL);
	if (!s_hHttpThread)
		return false;
	return true;
}

static bool HttpSubmit(CafeHttpJob* job, const char* url, const void* body, uint32_t bodyLen, struct curl_slist* headers)
{
	if (!HttpEnsureWorker())
	{
		if (headers)
			curl_slist_free_all(headers);
		free(job);
		return false;
	}
	job->headers = headers;
	const size_t urlLen = strlen(url);
	job->url = (char*)malloc(urlLen + 1);
	job->bodyLen = bodyLen;
	if (bodyLen)
	{
		job->body = (uint8_t*)malloc(bodyLen);
		if (job->body && body)
			memcpy(job->body, body, bodyLen);
	}
	if (!job->url || (bodyLen && !job->body))
	{
		HttpFreeJob(job);
		return false;
	}
	memcpy(job->url, url, urlLen + 1);
	EnterCriticalSection(&s_httpLock);
	if (s_pHttpSubmitTail)
		s_pHttpSubmitTail->next = job;
	else
		s_pHttpSubmitHead = job;
	s_pHttpSubmitTail = job;
	LeaveCriticalSection(&s_httpLock);
	if (s_hHttpEvent)
		SetEvent(s_hHttpEvent);
	return true;
}

static void FetchHttp(void)
{
	if (!s_bHttpLock || !PluginHost_IsMainThread())
		return;
	CafeHttpJob* done = NULL;
	EnterCriticalSection(&s_httpLock);
	done = s_pHttpDoneHead;
	s_pHttpDoneHead = s_pHttpDoneTail = NULL;
	LeaveCriticalSection(&s_httpLock);
	while (done)
	{
		CafeHttpJob* job = done;
		done = job->next;
		CafePluginRec* p = job->plugin;
		CafeModHttp* m = job->mod;
		const int slot = job->slot;
		if (p && slot >= 0 && slot < CAFE_HTTP_MAX && p->httpState[slot] == 1 && p->inited && !p->disabled
			&& job->pluginEpoch == p->epoch)
		{
			free(p->httpBody[slot]);
			p->httpBody[slot] = job->resp;
			p->httpBodyLen[slot] = job->respLen;
			p->httpStatus[slot] = job->status;
			p->httpState[slot] = 2;
			job->resp = NULL;
		}
		else if (m && slot >= 0 && slot < CAFE_HTTP_MAX && m->seq[slot] == job->modSeq && m->state[slot] == 1)
		{
			free(m->body[slot]);
			m->body[slot] = job->resp;
			m->bodyLen[slot] = job->respLen;
			m->status[slot] = job->status;
			m->state[slot] = 2;
			job->resp = NULL;
		}
		else
		{
			if (p && slot >= 0 && slot < CAFE_HTTP_MAX && p->httpState[slot] == 1)
				p->httpState[slot] = 0;
			free(job->resp);
		}
		free(job->url);
		free(job->body);
		free(job);
	}
	for (int i = 0; i < s_nPlugins; ++i)
	{
		CafePluginRec* p = &s_plugins[i];
		if (!p->inited || p->disabled)
		{
			for (int slot = 0; slot < CAFE_HTTP_MAX; ++slot)
			{
				free(p->httpBody[slot]);
				p->httpBody[slot] = NULL;
				p->httpBodyLen[slot] = 0;
				p->httpStatus[slot] = 0;
				p->httpState[slot] = 0;
			}
			continue;
		}
		if (p->depth > 0)
			continue;
		for (int slot = 0; slot < CAFE_HTTP_MAX; ++slot)
		{
			if (p->httpState[slot] != 2)
				continue;
			const int32_t id = slot + 1;
			const int32_t status = p->httpStatus[slot];
			uint8_t* body = p->httpBody[slot];
			const uint32_t bodyLen = p->httpBodyLen[slot];
			p->httpBody[slot] = NULL;
			p->httpBodyLen[slot] = 0;
			const char* prevBody = s_pHttpCurBody;
			const uint32_t prevLen = s_nHttpCurBody;
			const uint32_t prevId = s_nHttpCurId;
			s_pHttpCurBody = (const char*)body;
			s_nHttpCurBody = bodyLen;
			s_nHttpCurId = (uint32_t)id;
			const int depthBefore = p->depth;
			CallNow(p, CAFE_CB_HTTP, id, status, (int32_t)bodyLen, false);
			if (depthBefore == 0)
				PluginHost_Drain(p);
			s_pHttpCurBody = prevBody;
			s_nHttpCurBody = prevLen;
			s_nHttpCurId = prevId;
			free(body);
			p->httpState[slot] = 0;
		}
	}
}

static void HttpShutdown(void)
{
	if (s_hHttpThread)
	{
		EnterCriticalSection(&s_httpLock);
		s_bHttpQuit = true;
		LeaveCriticalSection(&s_httpLock);
		if (s_hHttpEvent)
			SetEvent(s_hHttpEvent);
		if (WaitForSingleObject(s_hHttpThread, 2000) != WAIT_OBJECT_0)
		{
			Warning(eDLL_T::ENGINE, "[PLUGIN] http worker did not stop in 2 s -- its jobs are left alone\n");
			return;
		}
		CloseHandle(s_hHttpThread);
		s_hHttpThread = NULL;
	}
	if (s_bHttpCurl)
	{
		curl_global_cleanup();
		s_bHttpCurl = false;
	}
	if (s_bHttpLock)
	{
		EnterCriticalSection(&s_httpLock);
		CafeHttpJob* done = s_pHttpDoneHead;
		s_pHttpDoneHead = s_pHttpDoneTail = NULL;
		CafeHttpJob* sub = s_pHttpSubmitHead;
		s_pHttpSubmitHead = s_pHttpSubmitTail = NULL;
		LeaveCriticalSection(&s_httpLock);
		while (done)
		{
			CafeHttpJob* next = done->next;
			HttpFreeJob(done);
			done = next;
		}
		while (sub)
		{
			CafeHttpJob* next = sub->next;
			HttpFreeJob(sub);
			sub = next;
		}
	}
	for (int i = 0; i < s_nPlugins; ++i)
	{
		CafePluginRec* p = &s_plugins[i];
		for (int slot = 0; slot < CAFE_HTTP_MAX; ++slot)
		{
			free(p->httpBody[slot]);
			p->httpBody[slot] = NULL;
			p->httpBodyLen[slot] = 0;
			p->httpStatus[slot] = 0;
			p->httpState[slot] = 0;
		}
	}
	while (s_pModHttp)
	{
		CafeModHttp* m = s_pModHttp;
		s_pModHttp = m->next;
		for (int slot = 0; slot < CAFE_HTTP_MAX; ++slot)
			free(m->body[slot]);
		free(m);
	}
	s_nModHttp = 0;
	if (s_hHttpEvent)
	{
		CloseHandle(s_hHttpEvent);
		s_hHttpEvent = NULL;
	}
	if (s_bHttpLock)
	{
		DeleteCriticalSection(&s_httpLock);
		s_bHttpLock = false;
	}
}

static const char* HttpCurrentBody(uint32_t* lenOut)
{
	if (lenOut)
		*lenOut = s_nHttpCurBody;
	return s_pHttpCurBody;
}

struct HttpOwner_t
{
	CafePluginRec* p;
	CafeModHttp* m;
	const char* const* hosts;
	int nHosts;
	uint8_t* state;
	int32_t* status;
	uint8_t** bodies;
	uint32_t* bodyLens;
	double* times;
	int* head;
	int* count;
};

static int32_t HttpIssue(const HttpOwner_t& o, int method, const char* url, uint32_t urlLen,
	const void* body, uint32_t bodyLen, struct curl_slist* headers)
{
	if (method != 0 && method != 1)
	{
		if (headers)
			curl_slist_free_all(headers);
		return CAFE_BADARG;
	}
	if (method == 0 && bodyLen != 0)
	{
		if (headers)
			curl_slist_free_all(headers);
		return CAFE_BADARG;
	}
	if (bodyLen > CAFE_HTTP_REQ_MAX)
	{
		if (headers)
			curl_slist_free_all(headers);
		return CAFE_FULL;
	}
	if (bodyLen && !body)
	{
		if (headers)
			curl_slist_free_all(headers);
		return CAFE_BADARG;
	}
	if (!ModScript_UrlOk(url, urlLen, o.hosts, o.nHosts))
	{
		if (headers)
			curl_slist_free_all(headers);
		return CAFE_BADARG;
	}
	const double now = NowSec();
	int recent = 0;
	for (int i = 0; i < *o.count; ++i)
	{
		if (now - o.times[i] < CAFE_HTTP_WINDOW_SEC)
			++recent;
	}
	if (recent >= CAFE_HTTP_TIMES_MAX)
	{
		if (headers)
			curl_slist_free_all(headers);
		return CAFE_FULL;
	}
	int slot = -1;
	for (int i = 0; i < CAFE_HTTP_MAX; ++i)
	{
		if (o.state[i] == 0)
		{
			slot = i;
			break;
		}
	}
	if (slot < 0)
	{
		if (headers)
			curl_slist_free_all(headers);
		return CAFE_FULL;
	}
	char urlCopy[CAFE_HTTP_URL_MAX + 1];
	memcpy(urlCopy, url, urlLen);
	urlCopy[urlLen] = 0;
	o.state[slot] = 1;
	o.status[slot] = 0;
	o.bodyLens[slot] = 0;
	CafeHttpJob* job = (CafeHttpJob*)calloc(1, sizeof(CafeHttpJob));
	if (!job)
	{
		o.state[slot] = 0;
		if (headers)
			curl_slist_free_all(headers);
		return CAFE_ERR;
	}
	job->plugin = o.p;
	job->pluginEpoch = o.p ? o.p->epoch : 0;
	job->mod = o.m;
	if (o.m)
	{
		o.m->seq[slot] = (o.m->seq[slot] + 1) & kModHttpSeqMask;
		job->modSeq = o.m->seq[slot];
	}
	job->slot = slot;
	job->method = method;
	if (!HttpSubmit(job, urlCopy, body, bodyLen, headers))
	{
		o.state[slot] = 0;
		return CAFE_ERR;
	}
	o.times[*o.head] = now;
	*o.head = (*o.head + 1) % CAFE_HTTP_TIMES_MAX;
	if (*o.count < CAFE_HTTP_TIMES_MAX)
		(*o.count)++;
	return slot + 1;
}

int32_t Cafe_http_header(const char* name, uint32_t nameLen, const char* value, uint32_t valueLen)
{
	CafePluginRec* p = Need(CAFE_CAP_HTTP);
	if (!p)
		return CAFE_DENIED;
	if (!ModScript_HeaderNameOk(name, nameLen) || !ModScript_HeaderValueOk(value, valueLen))
		return CAFE_BADARG;
	if (p->nHeaders >= CAFE_HTTP_MAX)
		return CAFE_FULL;
	const int slot = p->nHeaders;
	memcpy(p->headerName[slot], name, nameLen);
	p->headerName[slot][nameLen] = 0;
	memcpy(p->headerValue[slot], value, valueLen);
	p->headerValue[slot][valueLen] = 0;
	p->nHeaders = slot + 1;
	return CAFE_OK;
}

static struct curl_slist* HttpBuildSlist(const std::vector<std::pair<std::string, std::string>>& headers)
{
	struct curl_slist* list = NULL;
	for (const auto& h : headers)
	{
		std::string line = h.first;
		line += ": ";
		line += h.second;
		struct curl_slist* const next = curl_slist_append(list, line.c_str());
		if (!next)
		{
			if (list)
				curl_slist_free_all(list);
			return NULL;
		}
		list = next;
	}
	return list;
}

int32_t Cafe_http_request(int32_t method, const char* url, uint32_t urlLen, const void* body, uint32_t bodyLen)
{
	CafePluginRec* p = Need(CAFE_CAP_HTTP);
	if (!p)
		return CAFE_DENIED;
	std::vector<std::pair<std::string, std::string>> staged;
	for (int i = 0; i < p->nHeaders; ++i)
		staged.emplace_back(p->headerName[i], p->headerValue[i]);
	p->nHeaders = 0;
	struct curl_slist* headers = HttpBuildSlist(staged);
	if (!staged.empty() && !headers)
		return CAFE_ERR;
	const char* hosts[CAFE_HOSTS_MAX];
	for (int i = 0; i < p->nHosts && i < CAFE_HOSTS_MAX; ++i)
		hosts[i] = p->hosts[i];
	HttpOwner_t o = {};
	o.p = p;
	o.hosts = hosts;
	o.nHosts = p->nHosts;
	o.state = p->httpState;
	o.status = p->httpStatus;
	o.bodies = p->httpBody;
	o.bodyLens = p->httpBodyLen;
	o.times = p->httpTimes;
	o.head = &p->httpTimeHead;
	o.count = &p->httpTimeCount;
	return HttpIssue(o, method, url, urlLen, body, bodyLen, headers);
}

static CafeModHttp* ModHttpFind(const char* key, bool create)
{
	if (!key || !key[0] || strlen(key) >= sizeof(((CafeModHttp*)0)->key))
		return NULL;
	for (CafeModHttp* m = s_pModHttp; m; m = m->next)
	{
		if (strcmp(m->key, key) == 0)
			return m;
	}
	if (!create || s_nModHttp >= kModHttpClients)
		return NULL;
	CafeModHttp* m = (CafeModHttp*)calloc(1, sizeof(CafeModHttp));
	if (!m)
		return NULL;
	strncpy_s(m->key, key, _TRUNCATE);
	m->next = s_pModHttp;
	s_pModHttp = m;
	s_nModHttp++;
	return m;
}

int32_t PluginHost_ModHttpRequest(const char* pszKey, const char* const* ppHosts, int nHosts, int nMethod,
	const char* pszUrl, uint32_t nUrlLen, const void* pBody, uint32_t nBodyLen,
	const char* pszHeaders, uint32_t nHeadersLen)
{
	if (!PluginHost_IsMainThread() || !pszKey || !ppHosts || nHosts < 1 || nHosts > CAFE_HOSTS_MAX)
		return CAFE_BADARG;
	const char* hosts[CAFE_HOSTS_MAX];
	for (int i = 0; i < nHosts; ++i)
	{
		if (!ppHosts[i] || strlen(ppHosts[i]) > 64 || !ModScript_HostOk(ppHosts[i], strlen(ppHosts[i])))
			return CAFE_BADARG;
		hosts[i] = ppHosts[i];
	}
	std::vector<std::pair<std::string, std::string>> headerList;
	if (!ModScript_ParseHeaders(pszHeaders, nHeadersLen, headerList, MODSCRIPT_HTTP_HEADERS_MAX))
		return CAFE_BADARG;
	CafeModHttp* m = ModHttpFind(pszKey, true);
	if (!m)
		return CAFE_FULL;
	struct curl_slist* headers = HttpBuildSlist(headerList);
	if (!headerList.empty() && !headers)
		return CAFE_ERR;
	HttpOwner_t o = {};
	o.m = m;
	o.hosts = hosts;
	o.nHosts = nHosts;
	o.state = m->state;
	o.status = m->status;
	o.bodies = m->body;
	o.bodyLens = m->bodyLen;
	o.times = m->times;
	o.head = &m->timeHead;
	o.count = &m->timeCount;
	const int32_t nSlot = HttpIssue(o, nMethod, pszUrl, nUrlLen, pBody, nBodyLen, headers);
	return nSlot > 0 ? nSlot + static_cast<int32_t>(m->seq[nSlot - 1]) * CAFE_HTTP_MAX : nSlot;
}

int32_t PluginHost_ModHttpStatus(const char* pszKey, int32_t nRequest)
{
	if (!PluginHost_IsMainThread() )
		return 0;
	CafeModHttp* m = ModHttpFind(pszKey, false);
	const int slot = ModHttpSlot(m, nRequest);
	if (slot < 0)
		return 0;
	if (m->state[slot] == 1)
		return -1;
	if (m->state[slot] == 2)
		return m->status[slot];
	return 0;
}

const uint8_t* PluginHost_ModHttpBody(const char* pszKey, int32_t nRequest, uint32_t* pLen)
{
	if (pLen)
		*pLen = 0;
	if (!PluginHost_IsMainThread() )
		return NULL;
	CafeModHttp* m = ModHttpFind(pszKey, false);
	const int slot = ModHttpSlot(m, nRequest);
	if (slot < 0)
		return NULL;
	if (m->state[slot] != 2)
		return NULL;
	if (pLen)
		*pLen = m->bodyLen[slot];
	return m->body[slot];
}

void PluginHost_ModHttpFree(const char* pszKey, int32_t nRequest)
{
	if (!PluginHost_IsMainThread() )
		return;
	CafeModHttp* m = ModHttpFind(pszKey, false);
	const int slot = ModHttpSlot(m, nRequest);
	if (slot < 0)
		return;
	free(m->body[slot]);
	m->body[slot] = NULL;
	m->bodyLen[slot] = 0;
	m->status[slot] = 0;
	m->state[slot] = 0;
}

void PluginHost_ModHttpResetPrefix(const char* pszPrefix)
{
	if (!PluginHost_IsMainThread() || !pszPrefix)
		return;
	const size_t n = strlen(pszPrefix);
	for (CafeModHttp* m = s_pModHttp; m; m = m->next)
	{
		if (strncmp(m->key, pszPrefix, n) != 0)
			continue;
		for (int slot = 0; slot < CAFE_HTTP_MAX; ++slot)
		{
			free(m->body[slot]);
			m->body[slot] = NULL;
			m->bodyLen[slot] = 0;
			m->status[slot] = 0;
			m->state[slot] = 0;
		}
	}
}

int32_t Cafe_http_read(void* buf, uint32_t cap)
{
	if (!Need(CAFE_CAP_HTTP))
		return CAFE_DENIED;
	if (PluginHost_Context() != CAFE_CTX_HTTP)
		return CAFE_DENIED;
	uint32_t len = 0;
	const char* body = HttpCurrentBody(&len);
	if (cap == 0)
		return (int32_t)len;
	if (!buf)
		return CAFE_ERR;
	if (cap < len)
		return CAFE_ERR;
	if (len && body)
		memcpy(buf, body, len);
	return (int32_t)len;
}

int32_t Cafe_arg_vector(int32_t i, float* out, uint32_t outBytes)
{
	if (!Need(CAFE_CAP_SCRIPT))
		return CAFE_DENIED;
	if (PluginHost_Context() != CAFE_CTX_NATIVE)
		return CAFE_DENIED;
	CafeScriptArgs* a = PluginNatives_Active();
	if (!a || !out || outBytes != 12)
		return CAFE_BADARG;
	if (i < 0 || i >= a->argc || a->types[i] != CAFE_T_VECTOR)
		return CAFE_BADARG;
	out[0] = a->vecs[i][0];
	out[1] = a->vecs[i][1];
	out[2] = a->vecs[i][2];
	return CAFE_OK;
}

int32_t Cafe_ret_vector(float x, float y, float z)
{
	if (!Need(CAFE_CAP_SCRIPT))
		return CAFE_DENIED;
	if (PluginHost_Context() != CAFE_CTX_NATIVE)
		return CAFE_DENIED;
	CafeScriptArgs* a = PluginNatives_Active();
	if (!a || a->retType != CAFE_T_VECTOR)
		return CAFE_BADARG;
	a->retVec[0] = x;
	a->retVec[1] = y;
	a->retVec[2] = z;
	a->hasRet = 1;
	return CAFE_OK;
}

uint32_t Cafe_arg_ent(int32_t i)
{
	if (!Need(CAFE_CAP_SCRIPT))
		return 0;
	if (PluginHost_Context() != CAFE_CTX_NATIVE)
		return 0;
	CafeScriptArgs* a = PluginNatives_Active();
	if (!a || i < 0 || i >= a->argc || a->types[i] != CAFE_T_ENT)
		return 0;
	return a->ents[i];
}

int32_t Cafe_ret_ent(uint32_t ent)
{
	if (!Need(CAFE_CAP_SCRIPT))
		return CAFE_DENIED;
	if (PluginHost_Context() != CAFE_CTX_NATIVE)
		return CAFE_DENIED;
	CafeScriptArgs* a = PluginNatives_Active();
	if (!a || a->retType != CAFE_T_ENT)
		return CAFE_BADARG;
	a->retEnt = ent;
	a->hasRet = 1;
	return CAFE_OK;
}

static CafeScriptCallArg* ScriptPushArg(CafePluginRec* p, uint8_t type)
{
	if (!p)
		return NULL;
	if (p->scriptStaged >= CAFE_SCRIPT_ARGS_MAX)
		return NULL;
	CafeScriptCallArg* a = &p->scriptArgs[p->scriptStaged];
	memset(a, 0, sizeof(*a));
	a->type = type;
	return a;
}

int32_t Cafe_script_push_int(int32_t v)
{
	CafePluginRec* p = Need(CAFE_CAP_SCRIPT);
	if (!p)
		return CAFE_DENIED;
	CafeScriptCallArg* a = ScriptPushArg(p, CAFE_T_INT);
	if (!a)
		return CAFE_FULL;
	a->i = v;
	p->scriptStaged++;
	return CAFE_OK;
}

int32_t Cafe_script_push_float(float v)
{
	CafePluginRec* p = Need(CAFE_CAP_SCRIPT);
	if (!p)
		return CAFE_DENIED;
	if (!std::isfinite(v))
		return CAFE_BADARG;
	CafeScriptCallArg* a = ScriptPushArg(p, CAFE_T_FLOAT);
	if (!a)
		return CAFE_FULL;
	a->f = v;
	p->scriptStaged++;
	return CAFE_OK;
}

int32_t Cafe_script_push_bool(int32_t v)
{
	CafePluginRec* p = Need(CAFE_CAP_SCRIPT);
	if (!p)
		return CAFE_DENIED;
	CafeScriptCallArg* a = ScriptPushArg(p, CAFE_T_BOOL);
	if (!a)
		return CAFE_FULL;
	a->i = v ? 1 : 0;
	p->scriptStaged++;
	return CAFE_OK;
}

int32_t Cafe_script_push_string(const char* s, uint32_t len)
{
	CafePluginRec* p = Need(CAFE_CAP_SCRIPT);
	if (!p)
		return CAFE_DENIED;
	if ((len && !s) || len > CAFE_STRING_MAX)
		return CAFE_BADARG;
	for (uint32_t i = 0; i < len; ++i)
	{
		if (s[i] == '\0')
			return CAFE_BADARG;
	}
	if (p->scriptStaged >= CAFE_SCRIPT_ARGS_MAX)
		return CAFE_FULL;
	char* copy = (char*)malloc((size_t)len + 1);
	if (!copy)
		return CAFE_ERR;
	if (len)
		memcpy(copy, s, len);
	copy[len] = '\0';
	CafeScriptCallArg* a = ScriptPushArg(p, CAFE_T_STRING);
	if (!a)
	{
		free(copy);
		return CAFE_FULL;
	}
	a->str = copy;
	a->strLen = len;
	p->scriptStaged++;
	return CAFE_OK;
}

int32_t Cafe_script_push_vector(float x, float y, float z)
{
	CafePluginRec* p = Need(CAFE_CAP_SCRIPT);
	if (!p)
		return CAFE_DENIED;
	if (!std::isfinite(x) || !std::isfinite(y) || !std::isfinite(z))
		return CAFE_BADARG;
	CafeScriptCallArg* a = ScriptPushArg(p, CAFE_T_VECTOR);
	if (!a)
		return CAFE_FULL;
	a->vec[0] = x;
	a->vec[1] = y;
	a->vec[2] = z;
	p->scriptStaged++;
	return CAFE_OK;
}

int32_t Cafe_script_push_ent(uint32_t ent)
{
	CafePluginRec* p = Need(CAFE_CAP_SCRIPT);
	if (!p)
		return CAFE_DENIED;
	CafeScriptCallArg* a = ScriptPushArg(p, CAFE_T_ENT);
	if (!a)
		return CAFE_FULL;
	a->ent = ent;
	p->scriptStaged++;
	return CAFE_OK;
}

int32_t Cafe_script_call(int32_t vm, const char* name, uint32_t nameLen)
{
	CafePluginRec* p = Need(CAFE_CAP_SCRIPT);
	if (!p)
		return CAFE_DENIED;
	if (s_nRealm == CAFE_REALM_SERVER)
	{
		if (vm != CAFE_VM_SERVER)
		{
			ClearScriptStaged(p);
			return CAFE_BADARG;
		}
	}
	else if (vm != CAFE_VM_CLIENT && vm != CAFE_VM_UI)
	{
		ClearScriptStaged(p);
		return CAFE_BADARG;
	}
	char prefix[64];
	if (sprintf_s(prefix, sizeof(prefix), "PluginCallback_%s_", p->id) <= 0)
	{
		ClearScriptStaged(p);
		return CAFE_ERR;
	}
	const uint32_t nPrefix = (uint32_t)strlen(prefix);
	bool nameOk = name != NULL && nameLen > nPrefix && nameLen < CAFE_SCRIPT_CALL_NAME_MAX;
	if (nameOk && memcmp(name, prefix, nPrefix) != 0)
		nameOk = false;
	for (uint32_t i = 0; nameOk && i < nameLen; ++i)
	{
		const char c = name[i];
		if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_'))
			nameOk = false;
	}
	if (!nameOk)
	{
		ClearScriptStaged(p);
		return CAFE_BADARG;
	}
	uint8_t types[CAFE_SCRIPT_ARGS_MAX];
	for (int i = 0; i < p->scriptStaged; ++i)
		types[i] = p->scriptArgs[i].type;
	if (!PluginScript_ArgsSupported(vm, types, p->scriptStaged))
	{
		ClearScriptStaged(p);
		return CAFE_BADARG;
	}
	if (p->scriptCallCount >= CAFE_SCRIPT_QUEUE_MAX)
	{
		ClearScriptStaged(p);
		return CAFE_FULL;
	}
	CafeScriptCall* call = (CafeScriptCall*)malloc(sizeof(CafeScriptCall));
	if (!call)
	{
		ClearScriptStaged(p);
		return CAFE_ERR;
	}
	memset(call, 0, sizeof(*call));
	call->vm = vm;
	memcpy(call->name, name, nameLen);
	call->name[nameLen] = '\0';
	call->argc = p->scriptStaged;
	for (int i = 0; i < p->scriptStaged; ++i)
		call->args[i] = p->scriptArgs[i];
	p->scriptStaged = 0;
	const int tail = (p->scriptCallHead + p->scriptCallCount) % CAFE_SCRIPT_QUEUE_MAX;
	p->scriptCalls[tail] = call;
	p->scriptCallCount++;
	return CAFE_OK;
}

//-----------------------------------------------------------------------------
// Plugin to plugin messages: same process, queued on the receiver and delivered
// through PluginHost_Drain. The sender is always the calling plugin record.
//-----------------------------------------------------------------------------
static bool PluginIdText(const char* id, uint32_t idLen)
{
	if (!id || idLen < 3 || idLen > 32)
		return false;
	if (id[0] == '_')
		return false;
	for (uint32_t i = 0; i < idLen; ++i)
	{
		const char c = id[i];
		if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_'))
			return false;
	}
	return true;
}

static int32_t PluginIndexOfId(const char* id, uint32_t idLen)
{
	for (int i = 0; i < s_nPlugins; ++i)
	{
		const CafePluginRec* p = &s_plugins[i];
		if (!p->inited || p->disabled || !p->id[0])
			continue;
		if (strlen(p->id) == idLen && memcmp(p->id, id, idLen) == 0)
			return i;
	}
	return -1;
}

int32_t Cafe_plugin_find(const char* id, uint32_t idLen)
{
	if (!Need(0))
		return CAFE_DENIED;
	if (!PluginIdText(id, idLen))
		return CAFE_BADARG;
	const int32_t index = PluginIndexOfId(id, idLen);
	return index < 0 ? CAFE_NOTFOUND : index + 1;
}

int32_t Cafe_plugin_send(const char* id, uint32_t idLen, const void* data, uint32_t len)
{
	CafePluginRec* const sender = Need(0);
	if (!sender)
		return CAFE_DENIED;
	if (!PluginIdText(id, idLen) || len > CAFE_PLUGIN_MSG_MAX || (len && !data))
		return CAFE_BADARG;
	const int32_t index = PluginIndexOfId(id, idLen);
	if (index < 0 || s_plugins[index].disabled || !s_plugins[index].inited)
		return CAFE_NOTFOUND;
	CafePluginRec* const receiver = &s_plugins[index];
	if (receiver->msgCount >= CAFE_PLUGIN_MSG_QUEUE)
		return CAFE_FULL;
	CafePluginMsg& msg = receiver->msgs[(receiver->msgHead + receiver->msgCount) % CAFE_PLUGIN_MSG_QUEUE];
	memset(&msg, 0, sizeof(msg));
	strncpy_s(msg.from, sender->id, _TRUNCATE);
	msg.fromHandle = (int32_t)(sender - s_plugins) + 1;
	msg.len = len;
	if (len)
		memcpy(msg.data, data, len);
	receiver->msgCount++;
	return CAFE_OK;
}

int32_t Cafe_plugin_message_from(char* buf, uint32_t cap)
{
	if (!Need(0))
		return CAFE_DENIED;
	if (PluginHost_Context() != CAFE_CTX_PLUGIN_MSG || !s_pPluginMsg)
		return CAFE_DENIED;
	const uint32_t n = (uint32_t)strlen(s_pPluginMsg->from);
	if (cap == 0)
		return (int32_t)n;
	if (!buf || cap < n + 1)
		return CAFE_ERR;
	memcpy(buf, s_pPluginMsg->from, n);
	buf[n] = 0;
	return (int32_t)n;
}

int32_t Cafe_plugin_message_read(void* buf, uint32_t cap)
{
	if (!Need(0))
		return CAFE_DENIED;
	if (PluginHost_Context() != CAFE_CTX_PLUGIN_MSG || !s_pPluginMsg)
		return CAFE_DENIED;
	const uint32_t n = s_pPluginMsg->len;
	if (cap == 0)
		return (int32_t)n;
	if (!buf || cap < n)
		return CAFE_ERR;
	if (n)
		memcpy(buf, s_pPluginMsg->data, n);
	return (int32_t)n;
}

static void FormatCaps(uint32_t caps, char* dst, uint32_t cap)
{
	dst[0] = 0;
	uint32_t pos = 0;
	const int nCaps = PluginVerify_CapCount();
	for (int i = 0; i < nCaps; ++i)
	{
		if ((caps & (1u << i)) == 0)
			continue;
		const char* name = PluginVerify_CapName(i);
		uint32_t n = (uint32_t)strlen(name);
		if (pos && pos + 1 < cap)
			dst[pos++] = ',';
		if (pos + n >= cap)
			break;
		memcpy(dst + pos, name, n);
		pos += n;
		dst[pos] = 0;
	}
}

int PluginHost_CopyAttestTokens(char out[][48], int max)
{
	if (!out || max <= 0)
		return 0;
	int n = 0;
	for (int i = 0; i < s_nPlugins && n < max; ++i)
	{
		CafePluginRec* p = &s_plugins[i];
		if (!p->inited || p->disabled || !p->id[0] || !p->sha8[0])
			continue;
		if (sprintf_s(out[n], 48, "p:%s@%s", p->id, p->sha8) < 0)
			continue;
		++n;
	}
	return n;
}

bool PluginHost_AttestDev(void)
{
	for (int i = 0; i < s_nPlugins; ++i)
	{
		if (s_plugins[i].source == CAFE_SRC_DEV)
			return true;
	}
	return false;
}

int PluginHost_CopyRequiredPlugins(char out[][64], int max)
{
	if (!out || max <= 0)
		return 0;
	int n = 0;
	for (int i = 0; i < s_nPlugins && n < max; ++i)
	{
		CafePluginRec* p = &s_plugins[i];
		if (!p->inited || p->disabled)
			continue;
		if (p->source != CAFE_SRC_SIGNED)
			continue;
		if (strcmp(p->realm, "both") != 0)
			continue;
		if (sprintf_s(out[n], 64, "%s@%s", p->id, p->version) < 0)
			continue;
		++n;
	}
	return n;
}

bool PluginHost_OwnsCommandName(const char* name)
{
	if (!name || !name[0])
		return false;
	for (int i = 0; i < s_nPlugins; ++i)
	{
		const CafePluginRec* p = &s_plugins[i];
		for (int j = 0; j < p->nConvars; ++j)
			if (p->cvarName[j] && _stricmp(p->cvarName[j], name) == 0)
				return true;
		for (int j = 0; j < p->nCmds; ++j)
			if (p->cmdName[j] && _stricmp(p->cmdName[j], name) == 0)
				return true;
	}
	return false;
}

bool PluginHost_IsLoaded(const char* id)
{
	if (!id || !id[0])
		return false;
	for (int i = 0; i < s_nPlugins; ++i)
	{
		const CafePluginRec* p = &s_plugins[i];
		if (p->inited && !p->disabled && _stricmp(p->id, id) == 0)
			return true;
	}
	return false;
}

uint32_t PluginHost_Generation(void)
{
	return static_cast<uint32_t>(InterlockedCompareExchange(&s_nPluginGen, 0, 0));
}

bool PluginHost_HasUnverifiedPlugins(void)
{
	for (int i = 0; i < s_nPlugins; ++i)
	{
		const uint8_t src = s_plugins[i].source;
		if (src == CAFE_SRC_DEV || src == CAFE_SRC_OPERATOR || src == CAFE_SRC_COMMUNITY)
			return true;
	}
	return false;
}

void PluginHost_PrintReport(void)
{
	Msg(eDLL_T::ENGINE, "[PLUGIN] loaded=%d refused=%d (sig=%d hash=%d revoked=%d realm=%d expired=%d quarantine=%d other=%d)\n",
		s_nPlugins, s_nRefused,
		s_refuse[CAFE_REF_SIG], s_refuse[CAFE_REF_HASH], s_refuse[CAFE_REF_REVOKED],
		s_refuse[CAFE_REF_REALM], s_refuse[CAFE_REF_EXPIRED], s_refuse[CAFE_REF_QUARANTINE],
		s_refuse[CAFE_REF_OTHER]);
	for (int i = 0; i < s_nPlugins; ++i)
	{
		CafePluginRec* p = &s_plugins[i];
		char caps[128];
		FormatCaps(p->caps, caps, sizeof(caps));
		const char* src = "signed";
		if (p->source == CAFE_SRC_DEV)
			src = "dev";
		else if (p->source == CAFE_SRC_OPERATOR)
			src = "operator";
		else if (p->source == CAFE_SRC_COMMUNITY)
			src = "community";
		Msg(eDLL_T::ENGINE, "[PLUGIN] %s@%s %s %s caps=%s src=%s\n", p->id, p->version, p->tier, p->sha8, caps, src);
	}
}

static void Dispatch(int cb, int32_t a, int32_t b)
{
	for (int i = 0; i < s_nPlugins; ++i)
		PluginHost_Call(&s_plugins[i], cb, a, b);
}

static char s_callWarn[256][160];
static int s_nCallWarn = 0;

static bool CallWarnOnce(const char* id, const char* name, const char* why)
{
	char key[160];
	sprintf_s(key, sizeof(key), "%s|%s|%s", id ? id : "", name ? name : "", why ? why : "");
	for (int i = 0; i < s_nCallWarn; ++i)
	{
		if (strcmp(s_callWarn[i], key) == 0)
			return false;
	}
	if (s_nCallWarn >= 256)
		return false;
	strncpy_s(s_callWarn[s_nCallWarn++], key, _TRUNCATE);
	return true;
}

static void DrainScriptCalls(CafePluginRec* p)
{
	if (!p || !PluginHost_IsMainThread())
		return;
	int n = 0;
	while (p->scriptCallCount > 0 && n < CAFE_SCRIPT_QUEUE_MAX)
	{
		CafeScriptCall* call = p->scriptCalls[p->scriptCallHead];
		p->scriptCalls[p->scriptCallHead] = NULL;
		p->scriptCallHead = (p->scriptCallHead + 1) % CAFE_SCRIPT_QUEUE_MAX;
		p->scriptCallCount--;
		++n;
		if (!call)
			continue;
		if (!p->inited || p->disabled)
		{
			FreeScriptCall(call);
			continue;
		}
		const int32_t status = PluginScript_Call(call->vm, call->name, call->args, call->argc);
		if (status == -10)
		{
			if (CallWarnOnce(p->id, call->name, "missing"))
				Warning(eDLL_T::ENGINE, "[PLUGIN] %s@%s: script function %s does not exist\n", p->id, p->version, call->name);
		}
		else if (status < 0)
		{
			if (CallWarnOnce(p->id, call->name, "failed"))
				Warning(eDLL_T::ENGINE, "[PLUGIN] %s@%s: script function %s failed (%d)\n", p->id, p->version, call->name, status);
		}
		FreeScriptCall(call);
		if (p->disabled)
		{
			ClearScriptCalls(p);
			break;
		}
	}
}

void PluginHost_OnLevelInit(void)
{
	s_bLevelActive = true;
	EngineMods_OnEvent(FLOWSTATE_ENGINE_EV_BEFORE_LEVEL_INIT, nullptr, nullptr);
	if (s_bDev)
		Warning(eDLL_T::ENGINE, "[PLUGIN] dev plugins are loaded unsigned\n");
	Dispatch(CAFE_CB_LEVEL_INIT, 0, 0);
	EngineMods_OnEvent(FLOWSTATE_ENGINE_EV_AFTER_LEVEL_INIT, nullptr, nullptr);
}

void PluginHost_OnLevelShutdown(void)
{
	s_bLevelActive = false;
	EngineMods_OnEvent(FLOWSTATE_ENGINE_EV_BEFORE_LEVEL_SHUTDOWN, nullptr, nullptr);
	for (int i = 0; i < s_nPlugins; ++i)
		ClearScriptCalls(&s_plugins[i]);
	if (s_pfnNetReset)
		s_pfnNetReset();
	Dispatch(CAFE_CB_LEVEL_SHUTDOWN, 0, 0);
	for (int i = 0; i < s_nPlugins; ++i)
		ClearScriptCalls(&s_plugins[i]);
	EngineMods_OnEvent(FLOWSTATE_ENGINE_EV_AFTER_LEVEL_SHUTDOWN, nullptr, nullptr);
}

void PluginHost_Dispatch(int cb, int32_t a, int32_t b)
{
	Dispatch(cb, a, b);
}

void PluginHost_Dispatch3(int cb, int32_t a, int32_t b, int32_t c)
{
	for (int i = 0; i < s_nPlugins; ++i)
		PluginHost_Call3(&s_plugins[i], cb, a, b, c);
}

void PluginHost_BeginFrame(void)
{
	for (int i = 0; i < s_nPlugins; ++i)
		s_plugins[i].frameTicks = 0;
}

void PluginHost_OnFrame(void)
{
	if (s_pfnFrameTick)
		s_pfnFrameTick();
	if (s_pfnNetDrain)
		s_pfnNetDrain();
	FetchHttp();
	FireTimers();
	for (int i = 0; i < s_nPlugins; ++i)
		DrainScriptCalls(&s_plugins[i]);
	Dispatch(CAFE_CB_FRAME, 0, 0);
	EngineMods_OnFrame();
}

bool PluginHost_OnClientConnect(int32_t slot)
{
	EngineMods_OnEvent(FLOWSTATE_ENGINE_EV_CONNECT, (void*)(intptr_t)slot, nullptr);
	for (int i = 0; i < s_nPlugins; ++i)
	{
		if (PluginHost_Call(&s_plugins[i], CAFE_CB_CONNECT, slot, 0) == 0)
			return false;
	}
	return true;
}

void PluginHost_OnClientDisconnect(int32_t slot)
{
	EngineMods_OnEvent(FLOWSTATE_ENGINE_EV_DISCONNECT, (void*)(intptr_t)slot, nullptr);
	if (s_pfnNetDropSlot)
		s_pfnNetDropSlot(slot);
	Dispatch(CAFE_CB_DISCONNECT, slot, 0);
}

bool PluginHost_OnChat(int32_t slot, int32_t teamOnly, const char* text)
{
	char copy[4096];
	copy[0] = 0;
	if (text)
	{
		uint32_t n = 0;
		while (text[n] && n + 1 < sizeof(copy))
		{
			copy[n] = text[n];
			++n;
		}
		copy[n] = 0;
	}
	const char* prev = s_pChat;
	s_pChat = copy;
	bool allow = true;
	for (int i = 0; i < s_nPlugins; ++i)
	{
		if (PluginHost_Call(&s_plugins[i], CAFE_CB_CHAT, slot, teamOnly) == 0)
		{
			allow = false;
			break;
		}
	}
	s_pChat = prev;
	return allow;
}

static bool WCat(wchar_t* dst, size_t cap, const wchar_t* a, const wchar_t* b)
{
	if (!dst || !a || !b)
		return false;
	size_t na = wcslen(a);
	size_t nb = wcslen(b);
	if (na + 1 + nb + 1 > cap)
		return false;
	memcpy(dst, a, na * sizeof(wchar_t));
	dst[na] = L'\\';
	memcpy(dst + na + 1, b, (nb + 1) * sizeof(wchar_t));
	return true;
}

static void Widen(const char* s, wchar_t* dst, size_t cap)
{
	size_t n = 0;
	if (s)
	{
		while (s[n] && n + 1 < cap)
		{
			dst[n] = (wchar_t)(unsigned char)s[n];
			++n;
		}
	}
	dst[n] = 0;
}

static bool PluginFile(const char* id, const char* ver, const wchar_t* leaf, wchar_t* dst, size_t cap)
{
	wchar_t idw[40];
	wchar_t verw[32];
	wchar_t a[MAX_PATH];
	wchar_t b[MAX_PATH];
	wchar_t c[MAX_PATH];
	wchar_t d[MAX_PATH];
	Widen(id, idw, 40);
	Widen(ver, verw, 32);
	if (!WCat(a, MAX_PATH, s_root, L"platform"))
		return false;
	if (!WCat(b, MAX_PATH, a, L"plugins"))
		return false;
	if (!WCat(c, MAX_PATH, b, idw))
		return false;
	if (!WCat(d, MAX_PATH, c, verw))
		return false;
	return WCat(dst, cap, d, leaf);
}

static int ReadBounded(const wchar_t* path, uint32_t cap, uint8_t** out, uint32_t* outLen)
{
	*out = NULL;
	*outLen = 0;
	HANDLE h = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
	if (h == INVALID_HANDLE_VALUE)
		return 0;
	LARGE_INTEGER sz;
	if (!GetFileSizeEx(h, &sz) || sz.QuadPart < 1 || sz.QuadPart > cap)
	{
		CloseHandle(h);
		return -1;
	}
	uint32_t n = (uint32_t)sz.QuadPart;
	uint8_t* buf = (uint8_t*)malloc(n);
	if (!buf)
	{
		CloseHandle(h);
		return -1;
	}
	uint32_t got = 0;
	BOOL ok = TRUE;
	while (got < n && ok)
	{
		DWORD chunk = n - got;
		if (chunk > 65536)
			chunk = 65536;
		DWORD nread = 0;
		ok = ReadFile(h, buf + got, chunk, &nread, NULL);
		if (!ok || nread == 0)
			break;
		got += nread;
	}
	CloseHandle(h);
	if (!ok || got != n)
	{
		free(buf);
		return -1;
	}
	*out = buf;
	*outLen = n;
	return 1;
}

static bool LoadedId(const char* id)
{
	for (int i = 0; i < s_nPlugins; ++i)
	{
		if (strcmp(s_plugins[i].id, id) == 0)
			return true;
	}
	return false;
}

static bool FileRevoked(const char* id, const char* ver)
{
	if (!id || !ver || !id[0] || !ver[0])
		return false;
	wchar_t path[MAX_PATH];
	if (_snwprintf_s(path, MAX_PATH, _TRUNCATE, L"%s\\platform\\plugin_data\\_list\\revoked_%s.txt", s_root, RealmTag()) < 0)
		return false;
	HANDLE h = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
	if (h == INVALID_HANDLE_VALUE)
		return false;
	LARGE_INTEGER sz;
	if (!GetFileSizeEx(h, &sz) || sz.QuadPart < 1)
	{
		CloseHandle(h);
		return false;
	}
	uint32_t n = (uint32_t)sz.QuadPart;
	if (sz.QuadPart > (256 * 1024))
		n = 256 * 1024;
	char* buf = (char*)malloc((size_t)n + 1);
	if (!buf)
	{
		CloseHandle(h);
		return false;
	}
	DWORD got = 0;
	BOOL ok = ReadFile(h, buf, n, &got, NULL);
	CloseHandle(h);
	if (!ok || got == 0)
	{
		free(buf);
		return false;
	}
	buf[got] = 0;
	bool hit = false;
	uint32_t i = 0;
	while (i < got)
	{
		const uint32_t start = i;
		while (i < got && buf[i] != '\n' && buf[i] != '\r')
			++i;
		char pinId[33];
		char pinVer[24];
		if (PluginVerify_PinSplit(buf + start, i - start, pinId, sizeof(pinId), pinVer, sizeof(pinVer))
			&& strcmp(pinId, id) == 0 && strcmp(pinVer, ver) == 0)
		{
			hit = true;
			break;
		}
		while (i < got && (buf[i] == '\n' || buf[i] == '\r'))
			++i;
	}
	free(buf);
	return hit;
}

static bool IsRevoked(const char* id, const char* ver)
{
	if (id && ver && s_bList && s_list.revoked)
	{
		for (int i = 0; i < s_list.nRevoked; ++i)
		{
			if (strcmp(s_list.revoked[i].id, id) == 0 && strcmp(s_list.revoked[i].version, ver) == 0)
				return true;
		}
	}
	return FileRevoked(id, ver);
}

static bool RealmMatch(const char* realm)
{
	if (!realm)
		return false;
	if (strcmp(realm, "both") == 0)
		return true;
	if (s_nRealm == CAFE_REALM_CLIENT)
		return strcmp(realm, "client") == 0;
	return strcmp(realm, "server") == 0;
}

static bool TierOk(const char* tier, int firstParty, int source, int* bucket, const char** why)
{
	if (source == CAFE_SRC_DEV && s_nRealm == CAFE_REALM_CLIENT && !CommandLine()->CheckParm("-devsdk"))
	{
		*bucket = CAFE_REF_OTHER;
		*why = "dev plugins need -devsdk";
		return false;
	}
	if (strcmp(tier, "wasm") == 0)
		return true;
	if (strcmp(tier, "native") != 0)
	{
		*bucket = CAFE_REF_OTHER;
		*why = "tier";
		return false;
	}
	if (source == CAFE_SRC_COMMUNITY)
	{
		*bucket = CAFE_REF_OTHER;
		*why = "community native";
		return false;
	}
	if (source == CAFE_SRC_DEV)
	{
		if (!CommandLine()->CheckParm("-devsdk"))
		{
			*bucket = CAFE_REF_OTHER;
			*why = "dev native";
			return false;
		}
		return true;
	}
	// Players enable signed plugins for the game and its local server alike, so
	// third-party native code only runs where an operator pinned it by hash.
	if (source == CAFE_SRC_SIGNED && !firstParty)
	{
		*bucket = CAFE_REF_REALM;
		*why = "third-party native";
		return false;
	}
	return true;
}

static bool SignedFresh(const char* tier)
{
	int64_t now = PluginVerify_Now();
	if (strcmp(tier, "native") == 0)
		return now < s_list.expires;
	if ((now - s_list.issued) > (int64_t)30 * 24 * 3600)
		return false;
	if (s_list.issued > now + 86400)
		return false;
	return true;
}

static void Abandon(CafePluginRec* p)
{
	if (!p)
		return;
	FreeQueue(p);
	ClearScriptCalls(p);
	if (p->cbCounted)
	{
		CountEventCallbacks(p, -1);
		p->cbCounted = 0;
	}
	if (p->nativeMod)
		PluginHost_CrashUnwatch(p->nativeMod);
	if (p->wasmBytes || p->wasmMod || p->wasmInst || p->wasmEnv)
		PluginWasm_Unload(p);
	memset(p, 0, sizeof(*p));
}

static bool FinishInit(CafePluginRec* p)
{
	if (strcmp(p->tier, "wasm") == 0 && p->wasmInitialize)
	{
		char trap[256];
		trap[0] = 0;
		CafePluginRec* prev = s_pCurrent;
		int prevCtx = s_nContext;
		s_pCurrent = p;
		s_nContext = CAFE_CTX_NONE;
		p->depth++;
		int limit = Budget();
		bool ok = PluginWasm_CallExport(p, limit, trap, sizeof(trap));
		p->depth--;
		s_pCurrent = prev;
		s_nContext = prevCtx;
		if (!ok)
		{
			if (strstr(trap, "instruction limit exceeded"))
				p->instructions += (uint64_t)limit;
			PluginHost_Disable(p, trap[0] ? trap : "trap");
			AddRefuse(CAFE_REF_OTHER);
			return false;
		}
	}
	if (p->disabled)
	{
		AddRefuse(CAFE_REF_OTHER);
		return false;
	}
	p->inited = 1;
	int32_t rc = CallForce(p, CAFE_CB_INIT, 0, 0);
	if (rc != CAFE_OK || p->disabled)
	{
		if (!p->disabled)
			WarnRefuse(CAFE_REF_OTHER, p->id, p->version, "init");
		else
			AddRefuse(CAFE_REF_OTHER);
		p->inited = 0;
		return false;
	}
	if (p->source == CAFE_SRC_DEV)
		s_bDev = true;
	return true;
}

static bool TakeWasm(CafePluginRec* p, const wchar_t* path, const uint8_t* expectSha, uint32_t expectSize)
{
	if (!s_bWasm)
	{
		WarnRefuse(CAFE_REF_OTHER, p->id, p->version, "wasm runtime");
		return false;
	}
	uint8_t* bytes = NULL;
	uint32_t n = 0;
	int rd = ReadBounded(path, 8 * 1024 * 1024, &bytes, &n);
	if (rd == 0)
	{
		WarnRefuse(CAFE_REF_OTHER, p->id, p->version, "missing");
		return false;
	}
	if (rd < 0 || (expectSize && n != expectSize))
	{
		free(bytes);
		WarnRefuse(CAFE_REF_HASH, p->id, p->version, "hash");
		return false;
	}
	uint8_t sha[32];
	if (!PluginVerify_Sha256(bytes, n, sha) || (expectSha && !ShaEq(sha, expectSha)))
	{
		free(bytes);
		WarnRefuse(CAFE_REF_HASH, p->id, p->version, "hash");
		return false;
	}
	memcpy(p->sha, sha, 32);
	PluginVerify_Hex(p->sha, p->shaHex);
	memcpy(p->sha8, p->shaHex, 8);
	p->sha8[8] = 0;
	p->artifactSize = n;
	if (PluginHost_Quarantined(p->id, p->sha8))
	{
		free(bytes);
		WarnRefuse(CAFE_REF_QUARANTINE, p->id, p->version, "quarantine");
		return false;
	}
	char err[128];
	err[0] = 0;
	if (!PluginWasm_Load(p, bytes, n, err, sizeof(err)))
	{
		free(bytes);
		WarnRefuse(CAFE_REF_OTHER, p->id, p->version, err[0] ? err : "wasm");
		return false;
	}
	return true;
}

static bool TakeNative(CafePluginRec* p, const wchar_t* path, const uint8_t* expectSha, uint32_t expectSize)
{
	char err[64];
	err[0] = 0;
	if (!PluginNative_Load(p, path, expectSha, expectSize, err, sizeof(err)))
	{
		WarnRefuse(BucketOf(err), p->id, p->version, err[0] ? err : "native");
		return false;
	}
	return true;
}

static void Accept(const char* id, const char* ver, const char* tier, const char* realm, uint32_t caps, int api, int source, int firstParty, const wchar_t* path, const uint8_t* expectSha, uint32_t expectSize, bool checkFresh, const char (*hosts)[64], int nHosts)
{
	if (!id || !ver || LoadedId(id))
		return;
	if (!RealmMatch(realm))
	{
		WarnRefuse(CAFE_REF_REALM, id, ver, "realm");
		return;
	}
	int bucket = CAFE_REF_OTHER;
	const char* why = "tier";
	if (!TierOk(tier, firstParty, source, &bucket, &why))
	{
		WarnRefuse(bucket, id, ver, why);
		return;
	}
	if (api < 1 || api > CAFE_PLUGIN_API_VERSION)
	{
		WarnRefuse(CAFE_REF_OTHER, id, ver, "api");
		return;
	}
	if (IsRevoked(id, ver))
	{
		WarnRefuse(CAFE_REF_REVOKED, id, ver, "revoked");
		return;
	}
	if (checkFresh && !SignedFresh(tier))
	{
		WarnRefuse(CAFE_REF_EXPIRED, id, ver, "expired");
		return;
	}
	if (!s_pReloadSlot && s_nPlugins >= CAFE_PLUGIN_MAX)
	{
		WarnRefuse(CAFE_REF_OTHER, id, ver, "full");
		return;
	}
	const bool bReloadSlot = s_pReloadSlot != NULL;
	CafePluginRec* p = bReloadSlot ? s_pReloadSlot : &s_plugins[s_nPlugins];
	const uint32_t reloadEpoch = bReloadSlot ? s_pReloadSlot->epoch : 0;
	s_pReloadSlot = NULL;
	memset(p, 0, sizeof(*p));
	if (bReloadSlot)
		p->epoch = reloadEpoch;
	strncpy_s(p->id, id, _TRUNCATE);
	strncpy_s(p->version, ver, _TRUNCATE);
	strncpy_s(p->tier, tier, _TRUNCATE);
	strncpy_s(p->realm, realm ? realm : "", _TRUNCATE);
	p->caps = caps;
	p->api = api;
	p->source = (uint8_t)source;
	p->firstParty = (uint8_t)firstParty;
	if (hosts && nHosts > 0)
	{
		if (nHosts > CAFE_HOSTS_MAX)
			nHosts = CAFE_HOSTS_MAX;
		for (int i = 0; i < nHosts; ++i)
			strncpy_s(p->hosts[i], hosts[i], _TRUNCATE);
		p->nHosts = nHosts;
	}
	p->storageUsed = PluginStorage_Measure(p->id);
	PluginFiles_Measure(p->id, &p->filesUsed, &p->filesCount);
	bool ok = false;
	if (strcmp(tier, "wasm") == 0)
		ok = TakeWasm(p, path, expectSha, expectSize) && FinishInit(p);
	else
		ok = TakeNative(p, path, expectSha, expectSize) && FinishInit(p);
	if (!ok)
	{
		PluginNatives_Release(p);
		if (p->nConvars > 0 || p->nCmds > 0 || PluginNatives_References(p))
		{
			p->disabled = 1;
			p->inited = 0;
			FreeQueue(p);
			ClearMsgs(p);
			if (p->wasmBytes || p->wasmMod || p->wasmInst || p->wasmEnv)
				PluginWasm_Unload(p);
			if (p == &s_plugins[s_nPlugins])
				++s_nPlugins;
			InterlockedIncrement(&s_nPluginGen);
			return;
		}
		Abandon(p);
		return;
	}
	if (p == &s_plugins[s_nPlugins])
		++s_nPlugins;
	if (p->inited && !p->disabled)
	{
		CountEventCallbacks(p, 1);
		p->cbCounted = 1;
	}
	InterlockedIncrement(&s_nPluginGen);
	if ((p->caps & CAFE_CAP_HTTP) != 0 && s_pfnAllowHost)
	{
		for (int i = 0; i < p->nHosts; ++i)
			s_pfnAllowHost(p->hosts[i]);
	}
}

static char s_enabledId[64][33];
static char s_enabledVer[64][24];
static int s_nEnabledPins = 0;
static bool s_bEnabledOk = false;

static bool EnabledHas(const char* id, const char* ver)
{
	if (!s_bEnabledOk || !id || !ver)
		return false;
	for (int i = 0; i < s_nEnabledPins; ++i)
	{
		if (strcmp(s_enabledId[i], id) == 0 && strcmp(s_enabledVer[i], ver) == 0)
			return true;
	}
	return false;
}

static int CommunityPinCount(void);

static void LoadEnabled(void)
{
	s_nEnabledPins = 0;
	s_bEnabledOk = false;
	wchar_t enabledPath[MAX_PATH];
	if (_snwprintf_s(enabledPath, MAX_PATH, _TRUNCATE, L"%s\\platform\\plugins\\enabled.json", s_root) < 0)
		return;
	uint8_t* file = NULL;
	uint32_t n = 0;
	int rd = ReadBounded(enabledPath, 8192, &file, &n);
	if (rd == 0)
	{
		// An install with no plugins has no list; only name the file when it blocks something.
		if (CommunityPinCount() > 0)
			Warning(eDLL_T::ENGINE, "[PLUGIN] enabled.json missing: community plugins stay off\n");
		return;
	}
	if (rd < 0)
	{
		Warning(eDLL_T::ENGINE, "[PLUGIN] enabled.json unreadable: no signed or community plugins load\n");
		return;
	}
	rapidjson::Document doc;
	doc.Parse((const char*)file, n);
	free(file);
	if (doc.HasParseError() || !doc.IsObject() || !doc.HasMember("v") || !doc["v"].IsInt() || doc["v"].GetInt() != 1
		|| !doc.HasMember("enabled") || !doc["enabled"].IsArray() || doc["enabled"].Size() > 64)
	{
		Warning(eDLL_T::ENGINE, "[PLUGIN] enabled.json invalid: no signed or community plugins load\n");
		return;
	}
	int count = 0;
	for (rapidjson::SizeType i = 0; i < doc["enabled"].Size(); ++i)
	{
		if (!doc["enabled"][i].IsString())
		{
			WarnRefuse(CAFE_REF_OTHER, NULL, NULL, "enabled pin");
			continue;
		}
		const char* pin = doc["enabled"][i].GetString();
		char id[33];
		char ver[24];
		if (!PluginVerify_PinSplit(pin, (uint32_t)doc["enabled"][i].GetStringLength(), id, sizeof(id), ver, sizeof(ver)))
		{
			WarnRefuse(CAFE_REF_OTHER, NULL, NULL, "enabled pin");
			continue;
		}
		strncpy_s(s_enabledId[count], id, _TRUNCATE);
		strncpy_s(s_enabledVer[count], ver, _TRUNCATE);
		++count;
	}
	s_nEnabledPins = count;
	s_bEnabledOk = true;
}

struct CafeCommunityPin
{
	char id[33];
	char version[24];
};

static CafeCommunityPin s_communityPins[64];
static int s_nCommunityPins = 0;
static bool s_bCommunityScanned = false;

static void ScanCommunityPins(void)
{
	if (s_bCommunityScanned)
		return;
	s_bCommunityScanned = true;
	wchar_t path[MAX_PATH];
	if (_snwprintf_s(path, MAX_PATH, _TRUNCATE, L"%s\\platform\\plugins\\community.json", s_root) < 0)
		return;
	uint8_t* file = NULL;
	uint32_t n = 0;
	int rd = ReadBounded(path, 65536, &file, &n);
	if (rd != 1)
		return;
	rapidjson::Document doc;
	doc.Parse((const char*)file, n);
	free(file);
	if (doc.HasParseError() || !doc.IsObject() || !doc.HasMember("plugins") || !doc["plugins"].IsArray())
		return;
	const rapidjson::Value& arr = doc["plugins"];
	for (rapidjson::SizeType i = 0; i < arr.Size() && s_nCommunityPins < 64; ++i)
	{
		const rapidjson::Value& e = arr[i];
		if (!e.IsObject() || !e.HasMember("id") || !e.HasMember("version") || !e["id"].IsString() || !e["version"].IsString())
			continue;
		const char* id = e["id"].GetString();
		const char* ver = e["version"].GetString();
		const size_t idLen = strlen(id);
		const size_t verLen = strlen(ver);
		if (idLen + 1 > sizeof(s_communityPins[0].id) || verLen + 1 > sizeof(s_communityPins[0].version))
			continue;
		memcpy(s_communityPins[s_nCommunityPins].id, id, idLen + 1);
		memcpy(s_communityPins[s_nCommunityPins].version, ver, verLen + 1);
		++s_nCommunityPins;
	}
}

static int CommunityPinCount(void)
{
	ScanCommunityPins();
	return s_nCommunityPins;
}

static bool CommunityPinListed(const char* id, const char* ver)
{
	if (!id || !ver)
		return false;
	ScanCommunityPins();
	for (int i = 0; i < s_nCommunityPins; ++i)
	{
		if (strcmp(s_communityPins[i].id, id) == 0 && strcmp(s_communityPins[i].version, ver) == 0)
			return true;
	}
	return false;
}

static void LoadSigned(void)
{
	wchar_t listPath[MAX_PATH];
	wchar_t serialPath[MAX_PATH];
	if (_snwprintf_s(listPath, MAX_PATH, _TRUNCATE, L"%s\\platform\\plugins\\curated.json", s_root) < 0)
		return;
	if (_snwprintf_s(serialPath, MAX_PATH, _TRUNCATE, L"%s\\platform\\plugin_data\\_list\\serial_%s", s_root, RealmTag()) < 0)
		return;
	int st = PluginVerify_LoadList(listPath, serialPath, &s_list);
	if (st == CAFE_LIST_MISSING)
		return;
	for (int i = 0; i < CAFE_REF_COUNT; ++i)
	{
		s_refuse[i] += s_list.refuse[i];
		s_nRefused += s_list.refuse[i];
	}
	if (st != CAFE_LIST_OK)
	{
		PluginVerify_FreeList(&s_list);
		return;
	}
	s_bList = true;
	if (!s_bEnabledOk)
		return;
	for (int e = 0; e < s_nEnabledPins; ++e)
	{
		const char* const id = s_enabledId[e];
		const char* const ver = s_enabledVer[e];
		const CafeSignedPlugin* found = NULL;
		for (int j = 0; j < s_list.nPlugins; ++j)
		{
			if (strcmp(s_list.plugins[j].id, id) == 0 && strcmp(s_list.plugins[j].version, ver) == 0)
			{
				found = &s_list.plugins[j];
				break;
			}
		}
		if (!found)
		{
			if (!CommunityPinListed(id, ver))
				WarnRefuse(CAFE_REF_OTHER, id, ver, "not listed");
			continue;
		}
		wchar_t path[MAX_PATH];
		const wchar_t* leaf = (strcmp(found->tier, "native") == 0) ? L"plugin.dll" : L"plugin.wasm";
		if (!PluginFile(found->id, found->version, leaf, path, MAX_PATH))
		{
			WarnRefuse(CAFE_REF_OTHER, found->id, found->version, "path");
			continue;
		}
		uint32_t expectSize = 0;
		if (found->artifactSize > 0 && found->artifactSize <= 0xFFFFFFFFLL)
			expectSize = (uint32_t)found->artifactSize;
		Accept(found->id, found->version, found->tier, found->realm, found->caps, found->api, CAFE_SRC_SIGNED, found->firstParty, path, found->sha, expectSize, true, NULL, 0);
	}
}

static bool ReadManifestAt(const wchar_t* path, CafeManifest* man)
{
	uint8_t* file = NULL;
	uint32_t n = 0;
	int rd = ReadBounded(path, 4096, &file, &n);
	if (rd != 1)
		return false;
	bool ok = PluginVerify_ParseManifest(file, n, man);
	free(file);
	return ok;
}

struct CafeCommunityEntry
{
	char id[33];
	char version[24];
	uint8_t sha[32];
	uint32_t caps;
	char hosts[CAFE_HOSTS_MAX][64];
	int nHosts;
};

static bool CommunityCapKnown(const char* s)
{
	const int n = PluginVerify_CapCount();
	for (int i = 0; i < n; ++i)
	{
		if (strcmp(s, PluginVerify_CapName(i)) == 0)
			return true;
	}
	return false;
}

static bool CommunityCapsOk(const rapidjson::Value& v, uint32_t* bits)
{
	*bits = 0;
	if (!v.IsArray() || v.Size() > 12)
		return false;
	for (rapidjson::SizeType i = 0; i < v.Size(); ++i)
	{
		if (!v[i].IsString() || !CommunityCapKnown(v[i].GetString()))
			return false;
		const int n = PluginVerify_CapCount();
		for (int c = 0; c < n; ++c)
		{
			if (strcmp(v[i].GetString(), PluginVerify_CapName(c)) == 0)
			{
				const uint32_t bit = 1u << c;
				if (*bits & bit)
					return false;
				*bits |= bit;
				break;
			}
		}
	}
	return true;
}

static bool CommunityHostsOk(const rapidjson::Value& v, char hosts[CAFE_HOSTS_MAX][64], int* nHosts)
{
	*nHosts = 0;
	if (!v.IsArray() || v.Size() > CAFE_HOSTS_MAX)
		return false;
	for (rapidjson::SizeType i = 0; i < v.Size(); ++i)
	{
		if (!v[i].IsString())
			return false;
		const char* s = v[i].GetString();
		const uint32_t len = (uint32_t)v[i].GetStringLength();
		if (!s || strlen(s) != len || len + 1 > 64 || !PluginVerify_HostOk(s, len))
			return false;
		memcpy(hosts[*nHosts], s, len);
		hosts[*nHosts][len] = 0;
		(*nHosts)++;
	}
	return true;
}

static bool SameHostSet(const char a[CAFE_HOSTS_MAX][64], int na, const char b[CAFE_HOSTS_MAX][64], int nb)
{
	if (na != nb)
		return false;
	bool used[CAFE_HOSTS_MAX];
	memset(used, 0, sizeof(used));
	for (int i = 0; i < na; ++i)
	{
		bool found = false;
		for (int j = 0; j < nb; ++j)
		{
			if (!used[j] && strcmp(a[i], b[j]) == 0)
			{
				used[j] = true;
				found = true;
				break;
			}
		}
		if (!found)
			return false;
	}
	return true;
}

static bool CuratedHas(const char* id, const char* ver)
{
	if (!s_bList || !s_list.plugins)
		return false;
	for (int i = 0; i < s_list.nPlugins; ++i)
	{
		if (strcmp(s_list.plugins[i].id, id) == 0 && strcmp(s_list.plugins[i].version, ver) == 0)
			return true;
	}
	return false;
}

static void LoadCommunity(void)
{
	if (!s_bEnabledOk)
		return;
	wchar_t path[MAX_PATH];
	if (_snwprintf_s(path, MAX_PATH, _TRUNCATE, L"%s\\platform\\plugins\\community.json", s_root) < 0)
		return;
	uint8_t* file = NULL;
	uint32_t n = 0;
	int rd = ReadBounded(path, 65536, &file, &n);
	if (rd == 0)
		return;
	if (rd < 0)
	{
		WarnRefuse(CAFE_REF_OTHER, NULL, NULL, "community.json");
		return;
	}
	rapidjson::Document doc;
	doc.Parse((const char*)file, n);
	free(file);
	if (doc.HasParseError() || !doc.IsObject())
	{
		WarnRefuse(CAFE_REF_OTHER, NULL, NULL, "community.json");
		return;
	}
	int members = 0;
	bool orderOk = true;
	for (rapidjson::Value::ConstMemberIterator it = doc.MemberBegin(); it != doc.MemberEnd(); ++it, ++members)
	{
		const char* expect = (members == 0) ? "v" : (members == 1 ? "plugins" : NULL);
		if (!expect || strcmp(it->name.GetString(), expect) != 0)
		{
			orderOk = false;
			break;
		}
	}
	if (!orderOk || members != 2 || !doc["v"].IsInt() || doc["v"].GetInt() != 1 || !doc["plugins"].IsArray() || doc["plugins"].Size() > 64)
	{
		WarnRefuse(CAFE_REF_OTHER, NULL, NULL, "community.json");
		return;
	}
	const int count = (int)doc["plugins"].Size();
	CafeCommunityEntry* entries = NULL;
	if (count > 0)
	{
		entries = (CafeCommunityEntry*)malloc(sizeof(CafeCommunityEntry) * (size_t)count);
		if (!entries)
		{
			WarnRefuse(CAFE_REF_OTHER, NULL, NULL, "community.json");
			return;
		}
	}
	for (int i = 0; i < count; ++i)
	{
		const rapidjson::Value& e = doc["plugins"][i];
		bool entryOk = e.IsObject();
		int keys = 0;
		if (entryOk)
		{
			for (rapidjson::Value::ConstMemberIterator it = e.MemberBegin(); it != e.MemberEnd(); ++it, ++keys)
			{
				const char* expect = NULL;
				if (keys == 0) expect = "id";
				else if (keys == 1) expect = "version";
				else if (keys == 2) expect = "sha256";
				else if (keys == 3) expect = "caps";
				else if (keys == 4) expect = "hosts";
				if (!expect || strcmp(it->name.GetString(), expect) != 0)
				{
					entryOk = false;
					break;
				}
			}
			if (keys != 5)
				entryOk = false;
		}
		if (!entryOk || !e.HasMember("id") || !e.HasMember("version") || !e.HasMember("sha256") || !e.HasMember("caps") || !e.HasMember("hosts"))
		{
			free(entries);
			WarnRefuse(CAFE_REF_OTHER, NULL, NULL, "community.json");
			return;
		}
		if (!e["id"].IsString() || !e["version"].IsString() || !e["sha256"].IsString())
		{
			free(entries);
			WarnRefuse(CAFE_REF_OTHER, NULL, NULL, "community.json");
			return;
		}
		const char* id = e["id"].GetString();
		const char* ver = e["version"].GetString();
		const uint32_t idLen = (uint32_t)e["id"].GetStringLength();
		const uint32_t verLen = (uint32_t)e["version"].GetStringLength();
		const uint32_t shaTextLen = (uint32_t)e["sha256"].GetStringLength();
		if (!id || strlen(id) != idLen || idLen + 1 > sizeof(entries[i].id) || !PluginVerify_IdOk(id, idLen)
			|| !ver || strlen(ver) != verLen || verLen + 1 > sizeof(entries[i].version) || !PluginVerify_VersionOk(ver, verLen)
			|| shaTextLen != 64)
		{
			free(entries);
			WarnRefuse(CAFE_REF_OTHER, NULL, NULL, "community.json");
			return;
		}
		char hex[65];
		memcpy(hex, e["sha256"].GetString(), 64);
		hex[64] = 0;
		memset(&entries[i], 0, sizeof(entries[i]));
		memcpy(entries[i].id, id, idLen);
		memcpy(entries[i].version, ver, verLen);
		if (!PluginVerify_Unhex(hex, entries[i].sha)
			|| !CommunityCapsOk(e["caps"], &entries[i].caps)
			|| !CommunityHostsOk(e["hosts"], entries[i].hosts, &entries[i].nHosts))
		{
			free(entries);
			WarnRefuse(CAFE_REF_OTHER, NULL, NULL, "community.json");
			return;
		}
		if ((entries[i].caps & CAFE_CAP_HTTP) != 0 && entries[i].nHosts == 0)
		{
			free(entries);
			WarnRefuse(CAFE_REF_OTHER, NULL, NULL, "community.json");
			return;
		}
	}
	for (int i = 0; i < count; ++i)
	{
		const CafeCommunityEntry* e = &entries[i];
		if (!EnabledHas(e->id, e->version))
			continue;
		if (CuratedHas(e->id, e->version))
			continue;
		wchar_t jsonPath[MAX_PATH];
		if (!PluginFile(e->id, e->version, L"plugin.json", jsonPath, MAX_PATH))
		{
			WarnRefuse(CAFE_REF_OTHER, e->id, e->version, "community path");
			continue;
		}
		CafeManifest man;
		if (!ReadManifestAt(jsonPath, &man) || strcmp(man.id, e->id) != 0 || strcmp(man.version, e->version) != 0)
		{
			WarnRefuse(CAFE_REF_OTHER, e->id, e->version, "community manifest");
			continue;
		}
		if (strcmp(man.tier, "wasm") != 0)
		{
			WarnRefuse(CAFE_REF_OTHER, e->id, e->version, "community native");
			continue;
		}
		if (man.caps != e->caps)
		{
			WarnRefuse(CAFE_REF_OTHER, e->id, e->version, "community caps");
			continue;
		}
		if (!SameHostSet(man.hosts, man.nHosts, e->hosts, e->nHosts))
		{
			WarnRefuse(CAFE_REF_OTHER, e->id, e->version, "community hosts");
			continue;
		}
		wchar_t art[MAX_PATH];
		if (!PluginFile(e->id, e->version, L"plugin.wasm", art, MAX_PATH))
		{
			WarnRefuse(CAFE_REF_OTHER, e->id, e->version, "path");
			continue;
		}
		Accept(man.id, man.version, man.tier, man.realm, man.caps, man.api, CAFE_SRC_COMMUNITY, 0, art, e->sha, 0, false, man.hosts, man.nHosts);
	}
	free(entries);
}

static void LoadDevOne(const wchar_t* root, const wchar_t* folder)
{
	char idFolder[40];
	int n = WideCharToMultiByte(CP_ACP, 0, folder, -1, idFolder, sizeof(idFolder), NULL, NULL);
	if (n <= 0)
		return;
	if (!PluginVerify_IdOk(idFolder, (uint32_t)strlen(idFolder)))
		return;
	wchar_t jsonPath[MAX_PATH];
	wchar_t dir[MAX_PATH];
	if (!WCat(dir, MAX_PATH, root, folder))
		return;
	if (!WCat(jsonPath, MAX_PATH, dir, L"plugin.json"))
		return;
	uint8_t* file = NULL;
	uint32_t len = 0;
	int rd = ReadBounded(jsonPath, 4096, &file, &len);
	if (rd <= 0)
	{
		WarnRefuse(CAFE_REF_OTHER, idFolder, "", rd == 0 ? "no plugin.json" : "plugin.json");
		return;
	}
	CafeManifest man;
	bool parsed = PluginVerify_ParseManifest(file, len, &man);
	free(file);
	if (!parsed || strcmp(man.id, idFolder) != 0)
	{
		WarnRefuse(CAFE_REF_OTHER, idFolder, parsed ? man.version : "", "plugin.json");
		return;
	}
	wchar_t art[MAX_PATH];
	const wchar_t* leaf = (strcmp(man.tier, "native") == 0) ? L"plugin.dll" : L"plugin.wasm";
	if (!WCat(art, MAX_PATH, dir, leaf))
	{
		WarnRefuse(CAFE_REF_OTHER, man.id, man.version, "path");
		return;
	}
	Accept(man.id, man.version, man.tier, man.realm, man.caps, man.api, CAFE_SRC_DEV, 0, art, NULL, 0, false, man.hosts, man.nHosts);
}

static void LoadDev(void)
{
	const char* dir = CommandLine()->ParmValue("-plugin_dev", (const char*)NULL);
	if (!dir || !dir[0] || dir[0] == '-')
		return;
	wchar_t wide[MAX_PATH];
	if (MultiByteToWideChar(CP_ACP, 0, dir, -1, wide, MAX_PATH) <= 0)
	{
		WarnRefuse(CAFE_REF_OTHER, NULL, NULL, "dev path");
		return;
	}
	wchar_t full[MAX_PATH];
	DWORD gn = GetFullPathNameW(wide, MAX_PATH, full, NULL);
	if (gn == 0 || gn >= MAX_PATH)
	{
		WarnRefuse(CAFE_REF_OTHER, NULL, NULL, "dev path");
		return;
	}
	wchar_t pat[MAX_PATH];
	if (!WCat(pat, MAX_PATH, full, L"*"))
		return;
	WIN32_FIND_DATAW fd;
	HANDLE h = FindFirstFileW(pat, &fd);
	if (h == INVALID_HANDLE_VALUE)
	{
		Warning(eDLL_T::ENGINE, "[PLUGIN] -plugin_dev folder not found: %ls\n", full);
		return;
	}
	int seen = 0;
	do
	{
		if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY))
			continue;
		if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0)
			continue;
		++seen;
		if (seen > 128)
			break;
		LoadDevOne(full, fd.cFileName);
	} while (FindNextFileW(h, &fd));
	FindClose(h);
}

static void LoadOperator(void)
{
	if (s_nRealm != CAFE_REALM_SERVER)
	{
		if (CommandLine()->CheckParm("-plugins_unsigned"))
			Warning(eDLL_T::ENGINE, "[PLUGIN] -plugins_unsigned ignored on client\n");
		return;
	}
	if (!CommandLine()->CheckParm("-plugins_unsigned"))
		return;
	wchar_t path[MAX_PATH];
	if (_snwprintf_s(path, MAX_PATH, _TRUNCATE, L"%s\\platform\\cfg\\plugins_trust.cfg", s_root) < 0)
		return;
	uint8_t* file = NULL;
	uint32_t n = 0;
	int rd = ReadBounded(path, 65536, &file, &n);
	if (rd == 0)
	{
		WarnRefuse(CAFE_REF_OTHER, NULL, NULL, "plugins_trust.cfg");
		return;
	}
	if (rd < 0)
	{
		WarnRefuse(CAFE_REF_OTHER, NULL, NULL, "plugins_trust.cfg");
		return;
	}
	uint32_t i = 0;
	int lines = 0;
	while (i < n && lines < 64)
	{
		uint32_t start = i;
		while (i < n && file[i] != '\n')
			++i;
		uint32_t end = i;
		if (i < n && file[i] == '\n')
			++i;
		while (end > start && (file[end - 1] == '\r' || file[end - 1] == ' ' || file[end - 1] == '\t'))
			--end;
		while (start < end && (file[start] == ' ' || file[start] == '\t'))
			++start;
		if (start == end)
			continue;
		++lines;
		if ((end - start) < 66 || file[start + 64] != ' ')
		{
			WarnRefuse(CAFE_REF_OTHER, NULL, NULL, "trust line");
			continue;
		}
		char hex[65];
		memcpy(hex, file + start, 64);
		hex[64] = 0;
		uint8_t sha[32];
		if (!PluginVerify_Unhex(hex, sha))
		{
			WarnRefuse(CAFE_REF_OTHER, NULL, NULL, "trust line");
			continue;
		}
		uint32_t pinLen = end - (start + 65);
		char pin[80];
		if (pinLen == 0 || pinLen >= sizeof(pin))
		{
			WarnRefuse(CAFE_REF_OTHER, NULL, NULL, "trust line");
			continue;
		}
		memcpy(pin, file + start + 65, pinLen);
		pin[pinLen] = 0;
		char id[33];
		char ver[24];
		if (!PluginVerify_PinSplit(pin, pinLen, id, sizeof(id), ver, sizeof(ver)))
		{
			WarnRefuse(CAFE_REF_OTHER, NULL, NULL, "trust line");
			continue;
		}
		wchar_t jsonPath[MAX_PATH];
		if (!PluginFile(id, ver, L"plugin.json", jsonPath, MAX_PATH))
		{
			WarnRefuse(CAFE_REF_OTHER, id, ver, "path");
			continue;
		}
		CafeManifest man;
		if (!ReadManifestAt(jsonPath, &man) || strcmp(man.id, id) != 0 || strcmp(man.version, ver) != 0)
		{
			WarnRefuse(CAFE_REF_OTHER, id, ver, "plugin.json");
			continue;
		}
		wchar_t art[MAX_PATH];
		const wchar_t* leaf = (strcmp(man.tier, "native") == 0) ? L"plugin.dll" : L"plugin.wasm";
		if (!PluginFile(id, ver, leaf, art, MAX_PATH))
		{
			WarnRefuse(CAFE_REF_OTHER, id, ver, "path");
			continue;
		}
		Accept(man.id, man.version, man.tier, man.realm, man.caps, man.api, CAFE_SRC_OPERATOR, 0, art, sha, 0, false, man.hosts, man.nHosts);
	}
	if (i < n)
		WarnRefuse(CAFE_REF_OTHER, NULL, NULL, "trust file");
	free(file);
}

#if defined(S30_PLUGIN_COMPAT)
bool PluginHost_DropConVar(ConVar* pVar)
{
	return S30Plugin_DropConVar(pVar);
}

bool PluginHost_DropConCommand(ConCommand* pCmd)
{
	return S30Plugin_DropConCommand(pCmd);
}
#else
bool PluginHost_DropConVar(ConVar* pVar)
{
	if (!pVar)
		return false;
	if (g_pCVar && pVar->IsRegistered())
		g_pCVar->UnregisterConCommand(pVar);
	return true;
}

bool PluginHost_DropConCommand(ConCommand* pCmd)
{
	if (!pCmd)
		return false;
	if (g_pCVar && pCmd->IsRegistered())
		g_pCVar->UnregisterConCommand(pCmd);
	return true;
}
#endif

// Drops everything a loaded plugin owns except its record. The record's epoch
// moves so late answers from its HTTP or queued work never reach a new load.
static void UnloadPlugin(CafePluginRec* p)
{
	if (!p)
		return;
	if (p->inited && !p->disabled)
		PluginHost_Call(p, CAFE_CB_SHUTDOWN, 0, 0);
	FreeQueue(p);
	ClearMsgs(p);
	ClearScriptCalls(p);
	if (p->cbCounted)
	{
		CountEventCallbacks(p, -1);
		p->cbCounted = 0;
	}
	memset(p->timerArmed, 0, sizeof(p->timerArmed));
	for (int t = 0; t < CAFE_TIMER_MAX; ++t)
		p->timerGen[t] += 1;
	for (int slot = 0; slot < CAFE_HTTP_MAX; ++slot)
	{
		free(p->httpBody[slot]);
		p->httpBody[slot] = NULL;
		p->httpBodyLen[slot] = 0;
		p->httpStatus[slot] = 0;
		p->httpState[slot] = 0;
	}
	p->nHeaders = 0;
	p->epoch += 1;
	for (int i = 0; i < p->nCmds; ++i)
	{
		const bool bDropped = PluginHost_DropConCommand(p->cmds[i]);
		if (p->cmdObj[i])
		{
			CafeCmdThunk* const thunk = static_cast<CafeCmdThunk*>(p->cmdObj[i]);
			thunk->m_pPlugin = NULL;
			if (bDropped)
				delete thunk;
		}
		if (bDropped)
		{
			delete p->cmds[i];
			free(p->cmdName[i]);
			free(p->cmdHelp[i]);
		}
	}
	p->nCmds = 0;
	for (int i = 0; i < p->nConvars; ++i)
	{
		if (PluginHost_DropConVar(p->convars[i]))
		{
			delete p->convars[i];
			free(p->cvarName[i]);
			free(p->cvarDef[i]);
			free(p->cvarHelp[i]);
		}
	}
	p->nConvars = 0;
	PluginNatives_Release(p);
	if (p->nativeMod)
		PluginNative_Unload(p);
	if (p->wasmBytes || p->wasmMod || p->wasmInst || p->wasmEnv)
		PluginWasm_Unload(p);
	p->inited = 0;
	p->disabled = 0;
}

static bool Reload_DevFolder(const char* id, wchar_t* root, size_t rootCap, wchar_t* folder, size_t folderCap)
{
	const char* const dir = CommandLine()->ParmValue("-plugin_dev", (const char*)NULL);
	if (!dir || !dir[0] || dir[0] == '-')
		return false;
	wchar_t wide[MAX_PATH];
	if (MultiByteToWideChar(CP_ACP, 0, dir, -1, wide, MAX_PATH) <= 0)
		return false;
	wchar_t full[MAX_PATH];
	const DWORD gn = GetFullPathNameW(wide, MAX_PATH, full, NULL);
	if (gn == 0 || gn >= MAX_PATH)
		return false;
	size_t i = 0;
	for (; id[i] && i + 1 < folderCap; ++i)
		folder[i] = (wchar_t)(unsigned char)id[i];
	folder[i] = 0;
	if (wcslen(full) + 1 >= rootCap)
		return false;
	wcscpy_s(root, rootCap, full);
	return true;
}

static bool PluginHost_ReloadDev(const char* id)
{
	if (!PluginHost_IsMainThread() || s_pCurrent != NULL)
	{
		Warning(eDLL_T::ENGINE, "[PLUGIN] plugin_reload refused: inside a plugin callback\n");
		return false;
	}
	for (int i = 0; i < s_nPlugins; ++i)
	{
		if (s_plugins[i].depth > 0)
		{
			Warning(eDLL_T::ENGINE, "[PLUGIN] plugin_reload refused: inside a plugin callback\n");
			return false;
		}
	}
	int index = -1;
	for (int i = 0; i < s_nPlugins; ++i)
	{
		if (s_plugins[i].id[0] && strcmp(s_plugins[i].id, id) == 0)
		{
			index = i;
			break;
		}
	}
	if (index < 0 || s_plugins[index].source != CAFE_SRC_DEV)
	{
		Warning(eDLL_T::ENGINE, "[PLUGIN] plugin_reload: '%s' is not a -plugin_dev plugin\n", id);
		return false;
	}
	CafePluginRec* const p = &s_plugins[index];
	char oldVersion[24];
	strncpy_s(oldVersion, p->version, _TRUNCATE);
	const uint32_t oldEpoch = p->epoch;
	UnloadPlugin(p);
	memset(p, 0, sizeof(*p));
	p->epoch = oldEpoch + 1;
	s_pReloadSlot = p;
	wchar_t root[MAX_PATH];
	wchar_t folder[40];
	if (!Reload_DevFolder(id, root, MAX_PATH, folder, 40))
	{
		s_pReloadSlot = NULL;
		strncpy_s(p->id, id, _TRUNCATE);
		strncpy_s(p->version, oldVersion, _TRUNCATE);
		p->source = CAFE_SRC_DEV;
		p->tier[0] = 0;
		p->disabled = 1;
		Warning(eDLL_T::ENGINE, "[PLUGIN] plugin_reload '%s': -plugin_dev is not set; the plugin stays off\n", id);
		InterlockedIncrement(&s_nPluginGen);
		return false;
	}
	LoadDevOne(root, folder);
	const bool bAcceptedPath = s_pReloadSlot == NULL;
	s_pReloadSlot = NULL;
	InterlockedIncrement(&s_nPluginGen);
	if (!bAcceptedPath || !p->id[0])
	{
		strncpy_s(p->id, id, _TRUNCATE);
		strncpy_s(p->version, oldVersion, _TRUNCATE);
		p->source = CAFE_SRC_DEV;
		p->tier[0] = 0;
		p->disabled = 1;
		p->inited = 0;
		Warning(eDLL_T::ENGINE, "[PLUGIN] plugin_reload '%s': the new file did not load; the plugin is left off\n", id);
		return false;
	}
	if (p->source == CAFE_SRC_DEV)
		s_bDev = true;
	if (!p->inited || p->disabled)
	{
		Warning(eDLL_T::ENGINE, "[PLUGIN] plugin_reload '%s': the new file did not load; the plugin is left off\n", id);
		return false;
	}
	if (p->inited && !p->disabled && s_bLevelActive)
		PluginHost_Call(p, CAFE_CB_LEVEL_INIT, 0, 0);
	Msg(eDLL_T::ENGINE, "[PLUGIN] plugin_reload: %s@%s loaded again (%s %s)\n", p->id, p->version, p->tier, p->sha8);
	Msg(eDLL_T::ENGINE, "[PLUGIN] script natives of a running VM cannot be added or removed: a removed native returns its default; changed signatures need moddev_reload\n");
	return p->inited && !p->disabled;
}

static void CC_Plugin_Reload(const CCommand& args)
{
	if (!CommandLine()->CheckParm("-moddev") && !CommandLine()->CheckParm("-devsdk"))
	{
		Warning(eDLL_T::ENGINE, "[PLUGIN] plugin_reload refused: needs -moddev or -devsdk\n");
		return;
	}
	if (s_nRealm == CAFE_REALM_SERVER)
	{
		const CafeServerOps* const ops = ServerOps();
		if (!ops || !ops->commandFromClient || ops->commandFromClient())
		{
			Warning(eDLL_T::ENGINE, "[PLUGIN] plugin_reload refused: not from the server console\n");
			return;
		}
	}
	if (args.ArgC() < 2)
	{
		Warning(eDLL_T::ENGINE, "[PLUGIN] usage: plugin_reload <id>\n");
		return;
	}
	const char* const id = args.Arg(1);
	const uint32_t len = id ? (uint32_t)strlen(id) : 0;
	if (!id || !PluginVerify_IdOk(id, len))
	{
		Warning(eDLL_T::ENGINE, "[PLUGIN] plugin_reload refused: bad plugin id\n");
		return;
	}
	PluginHost_ReloadDev(id);
}

static ConCommand plugin_reload("plugin_reload", CC_Plugin_Reload, "Reload a -plugin_dev plugin (-moddev or -devsdk).", FCVAR_RELEASE);

static void InitRoot(void)
{
	DWORD n = GetModuleFileNameW(NULL, s_root, MAX_PATH);
	if (n == 0 || n >= MAX_PATH)
	{
		s_root[0] = 0;
		return;
	}
	wchar_t* slash = wcsrchr(s_root, L'\\');
	if (!slash)
	{
		s_root[0] = 0;
		return;
	}
	*slash = 0;
}

static void EnsureDataDirs(void)
{
	static const wchar_t* const s_dirs[] = { L"platform\\plugin_data", L"platform\\plugin_data\\_list" };
	if (!s_root[0])
		return;
	for (const wchar_t* sub : s_dirs)
	{
		wchar_t path[MAX_PATH];
		if (_snwprintf_s(path, MAX_PATH, _TRUNCATE, L"%s\\%s", s_root, sub) < 0)
			return;
		if (!CreateDirectoryW(path, NULL) && GetLastError() != ERROR_ALREADY_EXISTS)
		{
			Warning(eDLL_T::ENGINE, "[PLUGIN] cannot create %ls (error %lu)\n", path, GetLastError());
			return;
		}
	}
}

void PluginHost_Init(int32_t realm)
{
	if (s_bInit)
		return;
	s_bInit = true;
	s_nRealm = realm;
	s_dwMain = GetCurrentThreadId();
	QueryPerformanceFrequency(&s_qpcFreq);
	QueryPerformanceCounter(&s_qpcStart);
	memset(s_refuse, 0, sizeof(s_refuse));
	memset(s_nEventCb, 0, sizeof(s_nEventCb));
	InitRoot();
	EnsureDataDirs();
	FillHost();
	WarnLegacy();
	LoadLedger();
	CrashHandler_SetModuleNotify(OnCrashModule);
	if (CommandLine()->CheckParm("-pluginsystem_disable"))
	{
		s_bDisabled = true;
		PluginHost_PrintReport();
		return;
	}
	if (!PluginWasm_InitRuntime())
		Warning(eDLL_T::ENGINE, "[PLUGIN] wasm runtime failed to initialize\n");
	else
		s_bWasm = true;
	LoadEnabled();
	LoadSigned();
	LoadCommunity();
	LoadDev();
	LoadOperator();
	PluginHost_PrintReport();
}

void PluginHost_Shutdown(void)
{
	if (!s_bInit || s_bShut)
		return;
	s_bShut = true;
	EngineMods_Shutdown();
	for (int i = 0; i < s_nPlugins; ++i)
	{
		if (s_plugins[i].inited && !s_plugins[i].disabled)
			PluginHost_Call(&s_plugins[i], CAFE_CB_SHUTDOWN, 0, 0);
	}
	for (int i = 0; i < s_nPlugins; ++i)
		memset(s_plugins[i].timerArmed, 0, sizeof(s_plugins[i].timerArmed));
	HttpShutdown();
	for (int i = 0; i < s_nPlugins; ++i)
	{
		ClearScriptCalls(&s_plugins[i]);
		ClearMsgs(&s_plugins[i]);
		if (s_plugins[i].wasmBytes || s_plugins[i].wasmMod)
			PluginWasm_Unload(&s_plugins[i]);
		s_plugins[i].inited = 0;
	}
	InterlockedIncrement(&s_nPluginGen);
	if (s_bWasm)
	{
		PluginWasm_DestroyRuntime();
		s_bWasm = false;
	}
	if (s_bList)
	{
		PluginVerify_FreeList(&s_list);
		s_bList = false;
	}
}

static void CC_Plugin_List(const CCommand& args)
{
	(void)args;
	PluginHost_PrintReport();
}

static ConCommand plugin_list("plugin_list", CC_Plugin_List, "Print loaded plugins.", FCVAR_RELEASE);

static void CC_Plugin_Stats(const CCommand& args)
{
	(void)args;
	for (int i = 0; i < s_nPlugins; ++i)
	{
		CafePluginRec* p = &s_plugins[i];
		Msg(eDLL_T::ENGINE, "[PLUGIN] %s@%s calls=%llu instructions=%llu ms=%.3f\n",
			p->id, p->version,
			(unsigned long long)p->calls,
			(unsigned long long)p->instructions,
			p->ms);
	}
}

static ConCommand plugin_stats("plugin_stats", CC_Plugin_Stats, "Print plugin call stats.", FCVAR_DEVELOPMENTONLY);
