//=============================================================================//
//
// Purpose: One-shot main-menu update check against the channel document,
//          and the patch notes the lobby shows. Tells the player only; it
//          never starts another program.
//
//=============================================================================//

#include "core/stdafx.h"
#include "tier0/dbg.h"
#include "tier1/strtools.h"
#include "tier2/curlutils.h"
#include "engine/client/update_check.h"
#include "rapidjson/document.h"
#include "vscript/vsquirrel_s21.h"
#include "vscript/languages/squirrel_re/include/sqobject.h"

#include <new>

static const char kLiveUrl[] = "https://cdn.r5flowstate.org/channel/CHANNEL_MANIFEST.json";
static const char kPlayUrl[] = "https://cdn.r5flowstate.org/channel/playtest/CHANNEL_MANIFEST.json";
static const char kNotesUrl[] = "https://cdn.r5flowstate.org/channel/NOTES.json";
static const size_t kStateCap = 1024u * 1024u;
static const size_t kBodyCap = 8u * 1024u * 1024u;
static const size_t kNotesCap = 512u * 1024u;
static const int kNotesEntries = 8;
static const int kNotesItems = 160;
static const size_t kNotesTitle = 64;
static const size_t kNotesDate = 32;
static const size_t kNotesItem = 240;

enum
{
	UPD_NONE = 0,
	UPD_CHECKING,
	UPD_AVAILABLE,
	UPD_ERROR,
	UPD_CURRENT,
	UPD_REJECT
};

static volatile long s_started = 0;
static volatile long s_outcome = UPD_NONE;
static volatile long s_logged = 0;
static CRITICAL_SECTION s_lock;
static bool s_lockReady = false;
static char s_tag[17];

struct Cap_t
{
	char* data;
	size_t used;
	size_t cap;
	bool overflow;
};

static void EnsureLock(void)
{
	if (s_lockReady)
		return;

	InitializeCriticalSection(&s_lock);
	s_lockReady = true;
}

static bool TagOk(const char* s)
{
	if (!s || !s[0])
		return false;

	const size_t n = strlen(s);
	if (n > 16)
		return false;

	for (size_t i = 0; i < n; ++i)
	{
		const char c = s[i];
		const bool ok = (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z')
			|| c == '.' || c == '_' || c == '-';
		if (!ok)
			return false;
	}

	return true;
}

static bool ParseVer(const char* s, int* parts, int* nParts)
{
	*nParts = 0;
	if (!s || !s[0])
		return false;

	int idx = 0;
	const char* p = s;
	while (*p)
	{
		if (idx >= 4 || *p < '0' || *p > '9')
			return false;

		int val = 0;
		int digits = 0;
		while (*p >= '0' && *p <= '9')
		{
			if (++digits > 6)
				return false;

			val = val * 10 + (*p - '0');
			++p;
		}

		parts[idx++] = val;
		if (*p == '\0')
			break;
		if (*p != '.')
			return false;

		++p;
		if (*p == '\0')
			return false;
	}

	*nParts = idx;
	return idx > 0;
}

static int CmpVer(const int* a, int na, const int* b, int nb)
{
	for (int i = 0; i < 4; ++i)
	{
		const int av = i < na ? a[i] : 0;
		const int bv = i < nb ? b[i] : 0;
		if (av < bv)
			return -1;
		if (av > bv)
			return 1;
	}

	return 0;
}

static bool InstallRoot(wchar_t* out, size_t cap)
{
	wchar_t exe[MAX_PATH];
	const DWORD n = GetModuleFileNameW(nullptr, exe, MAX_PATH);
	if (n == 0 || n >= MAX_PATH || n >= cap)
		return false;

	wchar_t* slash = wcsrchr(exe, L'\\');
	if (!slash)
		return false;

	*slash = L'\0';
	wcscpy_s(out, cap, exe);
	return true;
}

static bool PlaytestOptIn(void)
{
	HKEY key = nullptr;
	if (RegOpenKeyExW(HKEY_CURRENT_USER, L"Software\\R5Flowstate", 0, KEY_QUERY_VALUE, &key) != ERROR_SUCCESS)
		return false;

	DWORD typ = 0;
	DWORD val = 0;
	DWORD cb = sizeof(val);
	const LONG rc = RegQueryValueExW(key, L"JoinPlaytests", nullptr, &typ, (BYTE*)&val, &cb);
	RegCloseKey(key);
	return rc == ERROR_SUCCESS && typ == REG_DWORD && cb == sizeof(DWORD) && val == 1;
}

static size_t WriteCb(char* data, size_t size, size_t nmemb, void* user)
{
	Cap_t* cap = (Cap_t*)user;
	if (!cap || !data || size == 0 || nmemb > (size_t)-1 / size)
	{
		if (cap)
			cap->overflow = true;
		return 0;
	}

	const size_t add = size * nmemb;
	if (cap->used > cap->cap || add > cap->cap - cap->used)
	{
		cap->overflow = true;
		return 0;
	}

	memcpy(cap->data + cap->used, data, add);
	cap->used += add;
	return add;
}

static bool TrackNewer(const rapidjson::Document& channel, const rapidjson::Document& state, const char* track, const char* stateKey)
{
	if (!channel.HasMember(track) || !channel[track].IsObject())
		return false;
	if (!channel[track].HasMember("catalog_version") || !channel[track]["catalog_version"].IsString())
		return false;
	if (!state.HasMember(stateKey) || !state[stateKey].IsString())
		return false;

	int remote[4];
	int local[4];
	int nr = 0;
	int nl = 0;
	if (!ParseVer(channel[track]["catalog_version"].GetString(), remote, &nr))
		return false;
	if (!ParseVer(state[stateKey].GetString(), local, &nl))
		return false;

	return CmpVer(remote, nr, local, nl) > 0;
}

static DWORD WINAPI UpdateThread(LPVOID param)
{
	char* stateBuf = (char*)param;
	int outcome = UPD_REJECT;
	char tag[17];
	tag[0] = '\0';

	rapidjson::Document state;
	state.Parse(stateBuf);
	delete[] stateBuf;
	if (state.HasParseError() || !state.IsObject())
	{
		InterlockedExchange(&s_outcome, UPD_REJECT);
		return 0;
	}

	const bool serverReady = state.HasMember("server_ready") && state["server_ready"].IsBool() && state["server_ready"].GetBool();
	const char* url = PlaytestOptIn() ? kPlayUrl : kLiveUrl;

	Cap_t cap;
	memset(&cap, 0, sizeof(cap));
	cap.cap = kBodyCap;
	cap.data = new (std::nothrow) char[kBodyCap + 1];
	if (!cap.data)
	{
		InterlockedExchange(&s_outcome, UPD_REJECT);
		return 0;
	}

	string unused;
	curl_slist* slist = nullptr;
	CURLParams params;
	params.verifyPeer = true;
	params.followRedirect = false;
	params.timeout = 10;
	params.writeFunction = (void*)WriteCb;

	CURL* curl = CURLInitRequest(url, nullptr, unused, slist, params);
	if (!curl)
	{
		if (slist)
			curl_slist_free_all(slist);
		delete[] cap.data;
		InterlockedExchange(&s_outcome, UPD_ERROR);
		return 0;
	}

	curl_easy_setopt(curl, CURLOPT_WRITEDATA, &cap);
	curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, WriteCb);
	curl_easy_setopt(curl, CURLOPT_PROTOCOLS, (long)CURLPROTO_HTTPS);
	curl_easy_setopt(curl, CURLOPT_REDIR_PROTOCOLS, (long)CURLPROTO_HTTPS);
	curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 0L);
	curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 1L);
	curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 2L);
	curl_easy_setopt(curl, CURLOPT_MAXFILESIZE_LARGE, (curl_off_t)kBodyCap);
	curl_easy_setopt(curl, CURLOPT_HTTPGET, 1L);
	curl_easy_setopt(curl, CURLOPT_TIMEOUT, 10L);

	const CURLcode rc = CURLSubmitRequest(curl, slist);
	long http = 0;
	char* effective = nullptr;
	curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &http);
	curl_easy_getinfo(curl, CURLINFO_EFFECTIVE_URL, &effective);
	const bool urlOk = effective && strcmp(effective, url) == 0;
	curl_easy_cleanup(curl);

	if (rc != CURLE_OK || http != 200 || !urlOk || cap.overflow || cap.used == 0 || cap.used > kBodyCap)
	{
		delete[] cap.data;
		InterlockedExchange(&s_outcome, cap.overflow ? UPD_REJECT : UPD_ERROR);
		return 0;
	}

	cap.data[cap.used] = '\0';
	rapidjson::Document doc;
	doc.Parse(cap.data, cap.used);
	delete[] cap.data;
	if (doc.HasParseError() || !doc.IsObject())
	{
		InterlockedExchange(&s_outcome, UPD_REJECT);
		return 0;
	}

	if (!doc.HasMember("marketing_tag") || !doc["marketing_tag"].IsString() || !TagOk(doc["marketing_tag"].GetString()))
	{
		InterlockedExchange(&s_outcome, UPD_REJECT);
		return 0;
	}

	bool newer = TrackNewer(doc, state, "client", "client_catalog_version");
	newer = newer || TrackNewer(doc, state, "platform", "platform_catalog_version");
	if (serverReady)
		newer = newer || TrackNewer(doc, state, "server", "server_catalog_version");

	if (!newer)
	{
		InterlockedExchange(&s_outcome, UPD_CURRENT);
		return 0;
	}

	EnsureLock();
	EnterCriticalSection(&s_lock);
	V_strncpy(s_tag, doc["marketing_tag"].GetString(), sizeof(s_tag));
	LeaveCriticalSection(&s_lock);
	(void)tag;
	(void)outcome;
	InterlockedExchange(&s_outcome, UPD_AVAILABLE);
	return 0;
}

static void Publish(void)
{
	const long outcome = s_outcome;
	if (outcome == UPD_NONE || outcome == UPD_CHECKING)
		return;
	if (InterlockedCompareExchange(&s_logged, 1, 0) != 0)
		return;

	if (outcome == UPD_AVAILABLE)
		Warning(eDLL_T::CLIENT, "[UPDATE] status available\n");
	else if (outcome == UPD_CURRENT)
		Warning(eDLL_T::CLIENT, "[UPDATE] status current\n");
	else if (outcome == UPD_REJECT)
		Warning(eDLL_T::CLIENT, "[UPDATE] channel document rejected\n");
	else
		Warning(eDLL_T::CLIENT, "[UPDATE] channel fetch failed\n");
}

static const char* StatusName(void)
{
	Publish();
	switch (s_outcome)
	{
	case UPD_CHECKING: return "checking";
	case UPD_AVAILABLE: return "available";
	case UPD_ERROR: return "error";
	default: return "none";
	}
}

static bool UiVm(HSQUIRRELVM v)
{
	if (SQVM_GetVMType_S21(v) != eDLL_T::SCRIPT_UI)
	{
		Warning(eDLL_T::CLIENT, "[UPDATE] refused native on a non-UI VM\n");
		return false;
	}

	return true;
}

static void StartCheck(void)
{
	if (InterlockedCompareExchange(&s_started, 1, 0) != 0)
		return;

	wchar_t root[MAX_PATH];
	wchar_t path[MAX_PATH];
	if (!InstallRoot(root, MAX_PATH) || swprintf_s(path, L"%s\\INSTALL_STATE.json", root) < 0)
	{
		Warning(eDLL_T::CLIENT, "[UPDATE] INSTALL_STATE.json missing; update check skipped\n");
		return;
	}

	const DWORD attr = GetFileAttributesW(path);
	if (attr == INVALID_FILE_ATTRIBUTES)
	{
		Warning(eDLL_T::CLIENT, "[UPDATE] INSTALL_STATE.json missing; update check skipped\n");
		return;
	}
	if (attr & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT))
	{
		Warning(eDLL_T::CLIENT, "[UPDATE] INSTALL_STATE.json rejected\n");
		return;
	}

	HANDLE h = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
	if (h == INVALID_HANDLE_VALUE)
	{
		Warning(eDLL_T::CLIENT, "[UPDATE] INSTALL_STATE.json missing; update check skipped\n");
		return;
	}

	LARGE_INTEGER sz;
	if (!GetFileSizeEx(h, &sz) || sz.QuadPart <= 0 || (unsigned long long)sz.QuadPart > kStateCap)
	{
		CloseHandle(h);
		Warning(eDLL_T::CLIENT, "[UPDATE] INSTALL_STATE.json too large; update check skipped\n");
		return;
	}

	char* buf = new (std::nothrow) char[(size_t)sz.QuadPart + 1];
	if (!buf)
	{
		CloseHandle(h);
		Warning(eDLL_T::CLIENT, "[UPDATE] INSTALL_STATE.json rejected\n");
		return;
	}

	DWORD got = 0;
	const BOOL ok = ReadFile(h, buf, (DWORD)sz.QuadPart, &got, nullptr);
	CloseHandle(h);
	if (!ok || got != (DWORD)sz.QuadPart)
	{
		delete[] buf;
		Warning(eDLL_T::CLIENT, "[UPDATE] INSTALL_STATE.json rejected\n");
		return;
	}

	buf[got] = '\0';
	EnsureLock();
	InterlockedExchange(&s_outcome, UPD_CHECKING);
	HANDLE thread = CreateThread(nullptr, 0, UpdateThread, buf, 0, nullptr);
	if (!thread)
	{
		delete[] buf;
		InterlockedExchange(&s_outcome, UPD_ERROR);
		Warning(eDLL_T::CLIENT, "[UPDATE] channel fetch failed\n");
		return;
	}

	CloseHandle(thread);
}

static SQRESULT Script_UpdateCheck(HSQUIRRELVM v)
{
	if (!UiVm(v))
		return SQ_OK;

	StartCheck();
	return SQ_OK;
}

static SQRESULT Script_UpdateStatus(HSQUIRRELVM v)
{
	if (!UiVm(v))
	{
		sq_pushstring(v, "", -1);
		return SQ_OK;
	}

	sq_pushstring(v, StatusName(), -1);
	return SQ_OK;
}

static SQRESULT Script_UpdateTag(HSQUIRRELVM v)
{
	if (!UiVm(v) || s_outcome != UPD_AVAILABLE)
	{
		sq_pushstring(v, "", -1);
		return SQ_OK;
	}

	EnsureLock();
	EnterCriticalSection(&s_lock);
	char tag[17];
	V_strncpy(tag, s_tag, sizeof(tag));
	LeaveCriticalSection(&s_lock);
	if (!TagOk(tag))
	{
		sq_pushstring(v, "", -1);
		return SQ_OK;
	}

	sq_pushstring(v, tag, -1);
	return SQ_OK;
}

//-----------------------------------------------------------------------------
// Patch notes: NOTES.json beside the channel document.
//-----------------------------------------------------------------------------
enum
{
	NEWS_NONE = 0,
	NEWS_LOADING,
	NEWS_READY,
	NEWS_ERROR
};

struct NewsEntry_t
{
	char date[kNotesDate];
	char title[kNotesTitle];
	int nItems;
	char items[kNotesItems][kNotesItem];
};

static volatile long s_newsState = NEWS_NONE;
static NewsEntry_t* s_pNews = nullptr;
static int s_nNews = 0;

// Display text: printable characters only, '|' is the record separator, and a
// UTF-8 sequence cut by the cap is dropped rather than left half-written.
static void NewsCopy(char* dst, size_t cap, const char* src)
{
	size_t n = 0;
	for (const unsigned char* p = (const unsigned char*)src; *p && n + 1 < cap; ++p)
	{
		const unsigned char c = *p;
		if (c < 0x20 || c == 0x7F)
			continue;
		dst[n++] = c == '|' ? '/' : (char)c;
	}
	dst[n] = '\0';

	size_t lead = n;
	while (lead > 0 && ((unsigned char)dst[lead - 1] & 0xC0) == 0x80)
		lead--;
	if (lead > 0 && ((unsigned char)dst[lead - 1] & 0x80))
	{
		const unsigned char c = (unsigned char)dst[lead - 1];
		const size_t want = (c & 0xE0) == 0xC0 ? 2 : (c & 0xF0) == 0xE0 ? 3 : (c & 0xF8) == 0xF0 ? 4 : 1;
		if (n - (lead - 1) < want)
			dst[lead - 1] = '\0';
	}
}

static DWORD WINAPI NewsThread(LPVOID)
{
	Cap_t cap;
	memset(&cap, 0, sizeof(cap));
	cap.cap = kNotesCap;
	cap.data = new (std::nothrow) char[kNotesCap + 1];
	if (!cap.data)
	{
		InterlockedExchange(&s_newsState, NEWS_ERROR);
		return 0;
	}

	string unused;
	curl_slist* slist = nullptr;
	CURLParams params;
	params.verifyPeer = true;
	params.followRedirect = false;
	params.timeout = 10;
	params.writeFunction = (void*)WriteCb;

	CURL* curl = CURLInitRequest(kNotesUrl, nullptr, unused, slist, params);
	if (!curl)
	{
		if (slist)
			curl_slist_free_all(slist);
		delete[] cap.data;
		InterlockedExchange(&s_newsState, NEWS_ERROR);
		return 0;
	}

	curl_easy_setopt(curl, CURLOPT_WRITEDATA, &cap);
	curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, WriteCb);
	curl_easy_setopt(curl, CURLOPT_PROTOCOLS, (long)CURLPROTO_HTTPS);
	curl_easy_setopt(curl, CURLOPT_REDIR_PROTOCOLS, (long)CURLPROTO_HTTPS);
	curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 0L);
	curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 1L);
	curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 2L);
	curl_easy_setopt(curl, CURLOPT_MAXFILESIZE_LARGE, (curl_off_t)kNotesCap);
	curl_easy_setopt(curl, CURLOPT_HTTPGET, 1L);
	curl_easy_setopt(curl, CURLOPT_TIMEOUT, 10L);

	const CURLcode rc = CURLSubmitRequest(curl, slist);
	long http = 0;
	char* effective = nullptr;
	curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &http);
	curl_easy_getinfo(curl, CURLINFO_EFFECTIVE_URL, &effective);
	const bool urlOk = effective && strcmp(effective, kNotesUrl) == 0;
	curl_easy_cleanup(curl);

	if (rc != CURLE_OK || http != 200 || !urlOk || cap.overflow || cap.used == 0 || cap.used > kNotesCap)
	{
		delete[] cap.data;
		InterlockedExchange(&s_newsState, NEWS_ERROR);
		return 0;
	}

	cap.data[cap.used] = '\0';
	rapidjson::Document doc;
	doc.Parse(cap.data, cap.used);
	delete[] cap.data;

	const rapidjson::Value* entries = nullptr;
	if (!doc.HasParseError() && doc.IsObject() && doc.HasMember("entries") && doc["entries"].IsArray())
		entries = &doc["entries"];
	else if (!doc.HasParseError() && doc.IsArray())
		entries = &doc;
	if (!entries)
	{
		InterlockedExchange(&s_newsState, NEWS_ERROR);
		return 0;
	}

	NewsEntry_t* out = new (std::nothrow) NewsEntry_t[kNotesEntries];
	if (!out)
	{
		InterlockedExchange(&s_newsState, NEWS_ERROR);
		return 0;
	}

	int n = 0;
	for (rapidjson::SizeType i = 0; i < entries->Size() && n < kNotesEntries; ++i)
	{
		const rapidjson::Value& e = (*entries)[i];
		if (!e.IsObject() || !e.HasMember("title") || !e["title"].IsString())
			continue;

		NewsEntry_t& dst = out[n];
		memset(&dst, 0, sizeof(dst));
		NewsCopy(dst.title, sizeof(dst.title), e["title"].GetString());
		if (e.HasMember("date") && e["date"].IsString())
			NewsCopy(dst.date, sizeof(dst.date), e["date"].GetString());
		if (e.HasMember("items") && e["items"].IsArray())
		{
			const rapidjson::Value& items = e["items"];
			for (rapidjson::SizeType j = 0; j < items.Size() && dst.nItems < kNotesItems; ++j)
			{
				if (!items[j].IsString())
					continue;
				NewsCopy(dst.items[dst.nItems], kNotesItem, items[j].GetString());
				if (dst.items[dst.nItems][0])
					dst.nItems++;
			}
		}
		if (dst.title[0])
			n++;
	}

	EnsureLock();
	EnterCriticalSection(&s_lock);
	delete[] s_pNews;
	s_pNews = out;
	s_nNews = n;
	LeaveCriticalSection(&s_lock);
	InterlockedExchange(&s_newsState, NEWS_READY);
	return 0;
}

static SQRESULT Script_NewsRequest(HSQUIRRELVM v)
{
	if (!UiVm(v))
		return SQ_OK;

	const long st = s_newsState;
	if (st == NEWS_LOADING || st == NEWS_READY)
		return SQ_OK;

	EnsureLock();
	InterlockedExchange(&s_newsState, NEWS_LOADING);
	HANDLE thread = CreateThread(nullptr, 0, NewsThread, nullptr, 0, nullptr);
	if (!thread)
	{
		InterlockedExchange(&s_newsState, NEWS_ERROR);
		Warning(eDLL_T::CLIENT, "[NEWS] notes fetch failed to start\n");
		return SQ_OK;
	}
	CloseHandle(thread);
	return SQ_OK;
}

static SQRESULT Script_NewsGetState(HSQUIRRELVM v)
{
	if (!UiVm(v))
	{
		sq_pushstring(v, "", -1);
		return SQ_OK;
	}

	static const char* const kNames[] = { "none", "loading", "ready", "error" };
	const long st = s_newsState;
	sq_pushstring(v, (st >= 0 && st <= NEWS_ERROR) ? kNames[st] : "none", -1);
	return SQ_OK;
}

// "<date>|<title>|<item count>" per release, newest first.
static SQRESULT Script_NewsGetEntries(HSQUIRRELVM v)
{
	sq_newarray(v, 0);
	if (!UiVm(v) || s_newsState != NEWS_READY)
		return SQ_OK;

	EnsureLock();
	EnterCriticalSection(&s_lock);
	for (int i = 0; i < s_nNews && s_pNews; ++i)
	{
		char rec[kNotesDate + kNotesTitle + 16];
		V_snprintf(rec, sizeof(rec), "%s|%s|%d", s_pNews[i].date, s_pNews[i].title, s_pNews[i].nItems);
		sq_pushstring(v, rec, -1);
		sq_arrayappend(v, -2);
	}
	LeaveCriticalSection(&s_lock);
	return SQ_OK;
}

// The lines of one release; a line starting "## " is a section heading.
static SQRESULT Script_NewsGetItems(HSQUIRRELVM v)
{
	SQInteger idx = -1;
	SQObject obj;
	if (SQ_SUCCEEDED(sq_getstackobj(v, 2, &obj)) && sq_type(obj) == OT_INTEGER)
		idx = _integer(obj);

	sq_newarray(v, 0);
	if (!UiVm(v) || s_newsState != NEWS_READY)
		return SQ_OK;

	EnsureLock();
	EnterCriticalSection(&s_lock);
	if (s_pNews && idx >= 0 && idx < s_nNews)
	{
		const NewsEntry_t& e = s_pNews[idx];
		for (int j = 0; j < e.nItems; ++j)
		{
			sq_pushstring(v, e.items[j], -1);
			sq_arrayappend(v, -2);
		}
	}
	LeaveCriticalSection(&s_lock);
	return SQ_OK;
}

void Update_RegisterUIFunctions(CSquirrelVM* s)
{
	if (!s)
	{
		Warning(eDLL_T::CLIENT, "[UPDATE] UI VM null; natives not registered\n");
		return;
	}

	struct Reg_s
	{
		const char* name;
		void* func;
		const char* ret;
		const char* params;
	};

	static const Reg_s kReg[] =
	{
		{ "Update_Check", (void*)Script_UpdateCheck, "void", "" },
		{ "Update_GetStatus", (void*)Script_UpdateStatus, "string", "" },
		{ "Update_GetLatestTag", (void*)Script_UpdateTag, "string", "" },
		{ "News_Request", (void*)Script_NewsRequest, "void", "" },
		{ "News_GetState", (void*)Script_NewsGetState, "string", "" },
		{ "News_GetEntries", (void*)Script_NewsGetEntries, "array< string >", "" },
		{ "News_GetItems", (void*)Script_NewsGetItems, "array< string >", "int index" },
	};

	for (const Reg_s& n : kReg)
	{
		if (Script_RegisterFuncTC_S21(s, n.name, n.func, n.ret, n.params) == SQ_ERROR)
			Warning(eDLL_T::CLIENT, "[S21-REG] %s registration FAILED\n", n.name);
	}
}
