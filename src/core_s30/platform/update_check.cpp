//=============================================================================//
//
// Purpose: one-shot main-menu update check against the channel document, and
// the patch notes the lobby shows (S30 UI VM). Tells the player only; it never
// starts another program.
//
// The check compares the install's INSTALL_STATE.json catalog versions with the
// channel's; an install without that file (not installed from a channel) skips
// the check and reports "none".
//
//=============================================================================//
#include <windows.h>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>
#include "rapidjson/document.h"
#include "natives_http.h"
#include "net_guard.h"
#include "natives.h"
#include "s30_log.h"
#include "script_natives.h"

static const char kCdnHost[] = "cdn.r5flowstate.org";
static const char kLivePath[] = "/channel/CHANNEL_MANIFEST.json";
static const char kPlaytestPath[] = "/channel/playtest/CHANNEL_MANIFEST.json";
static const char kNotesPath[] = "/channel/NOTES.json";
static const size_t kStateCap = 1024u * 1024u;
static const size_t kBodyCap = 8u * 1024u * 1024u;
static const size_t kNotesCap = 512u * 1024u;
static const int kTimeoutMs = 10000;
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

enum
{
	NEWS_NONE = 0,
	NEWS_LOADING,
	NEWS_READY,
	NEWS_ERROR
};

struct NewsEntry_t
{
	std::string date;
	std::string title;
	std::vector<std::string> items;
};

static SRWLOCK s_lock = SRWLOCK_INIT;
static volatile LONG s_bStarted = 0;
static volatile LONG s_nOutcome = UPD_NONE;
static volatile LONG s_bLogged = 0;
static char s_szTag[17] = {};               // under s_lock
static volatile LONG s_nNewsState = NEWS_NONE;
static std::vector<NewsEntry_t> s_news;     // under s_lock

static bool Update_TagOk(const char* psz)
{
	const size_t n = psz ? strlen(psz) : 0;
	if (!n || n > 16)
		return false;
	for (size_t i = 0; i < n; ++i)
	{
		const char c = psz[i];
		if (!((c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '.' || c == '_' || c == '-'))
			return false;
	}
	return true;
}

static bool Update_ParseVersion(const char* psz, int* pParts, int* pnParts)
{
	*pnParts = 0;
	if (!psz || !psz[0])
		return false;
	int nIndex = 0;
	const char* p = psz;
	while (*p)
	{
		if (nIndex >= 4 || *p < '0' || *p > '9')
			return false;
		int nValue = 0, nDigits = 0;
		while (*p >= '0' && *p <= '9')
		{
			if (++nDigits > 6)
				return false;
			nValue = nValue * 10 + (*p - '0');
			++p;
		}
		pParts[nIndex++] = nValue;
		if (*p == '\0')
			break;
		if (*p != '.' || *++p == '\0')
			return false;
	}
	*pnParts = nIndex;
	return nIndex > 0;
}

static int Update_CompareVersion(const int* a, int na, const int* b, int nb)
{
	for (int i = 0; i < 4; ++i)
	{
		const int av = i < na ? a[i] : 0;
		const int bv = i < nb ? b[i] : 0;
		if (av != bv)
			return av < bv ? -1 : 1;
	}
	return 0;
}

static bool Update_PlaytestOptIn(void)
{
	HKEY hKey = nullptr;
	if (RegOpenKeyExW(HKEY_CURRENT_USER, L"Software\\R5Flowstate", 0, KEY_QUERY_VALUE, &hKey) != ERROR_SUCCESS)
		return false;
	DWORD nType = 0, nValue = 0, nSize = sizeof(nValue);
	const LONG nResult = RegQueryValueExW(hKey, L"JoinPlaytests", nullptr, &nType, reinterpret_cast<BYTE*>(&nValue), &nSize);
	RegCloseKey(hKey);
	return nResult == ERROR_SUCCESS && nType == REG_DWORD && nSize == sizeof(DWORD) && nValue == 1;
}

static bool Update_TrackNewer(const rapidjson::Document& channel, const rapidjson::Document& state, const char* pszTrack,
	const char* pszStateKey)
{
	const auto itTrack = channel.FindMember(pszTrack);
	if (itTrack == channel.MemberEnd() || !itTrack->value.IsObject())
		return false;
	const auto itRemote = itTrack->value.FindMember("catalog_version");
	const auto itLocal = state.FindMember(pszStateKey);
	if (itRemote == itTrack->value.MemberEnd() || !itRemote->value.IsString() || itLocal == state.MemberEnd()
		|| !itLocal->value.IsString())
		return false;
	int remote[4], local[4], nRemote = 0, nLocal = 0;
	if (!Update_ParseVersion(itRemote->value.GetString(), remote, &nRemote)
		|| !Update_ParseVersion(itLocal->value.GetString(), local, &nLocal))
		return false;
	return Update_CompareVersion(remote, nRemote, local, nLocal) > 0;
}

static DWORD WINAPI Update_Worker(LPVOID pParam)
{
	std::string* const pState = static_cast<std::string*>(pParam);
	rapidjson::Document state;
	state.Parse(pState->c_str(), pState->size());
	delete pState;
	if (state.HasParseError() || !state.IsObject())
	{
		InterlockedExchange(&s_nOutcome, UPD_REJECT);
		return 0;
	}
	const auto itReady = state.FindMember("server_ready");
	const bool bServerReady = itReady != state.MemberEnd() && itReady->value.IsBool() && itReady->value.GetBool();

	S30HttpsReply_t reply;
	S30NetGuard_AllowHost(kCdnHost);
	const bool bOk = S30Https_Request(kCdnHost, Update_PlaytestOptIn() ? kPlaytestPath : kLivePath, std::string(), kBodyCap,
		kTimeoutMs, reply);
	if (!bOk || reply.nStatus != 200 || reply.body.empty())
	{
		InterlockedExchange(&s_nOutcome, reply.bOverflow ? UPD_REJECT : UPD_ERROR);
		return 0;
	}
	rapidjson::Document doc;
	doc.Parse(reply.body.c_str(), reply.body.size());
	if (doc.HasParseError() || !doc.IsObject())
	{
		InterlockedExchange(&s_nOutcome, UPD_REJECT);
		return 0;
	}
	const auto itTag = doc.FindMember("marketing_tag");
	if (itTag == doc.MemberEnd() || !itTag->value.IsString() || !Update_TagOk(itTag->value.GetString()))
	{
		InterlockedExchange(&s_nOutcome, UPD_REJECT);
		return 0;
	}
	bool bNewer = Update_TrackNewer(doc, state, "client", "client_catalog_version");
	bNewer = bNewer || Update_TrackNewer(doc, state, "platform", "platform_catalog_version");
	if (bServerReady)
		bNewer = bNewer || Update_TrackNewer(doc, state, "server", "server_catalog_version");
	if (!bNewer)
	{
		InterlockedExchange(&s_nOutcome, UPD_CURRENT);
		return 0;
	}
	AcquireSRWLockExclusive(&s_lock);
	strncpy_s(s_szTag, itTag->value.GetString(), _TRUNCATE);
	ReleaseSRWLockExclusive(&s_lock);
	InterlockedExchange(&s_nOutcome, UPD_AVAILABLE);
	return 0;
}

static void Update_Start(void)
{
	if (InterlockedCompareExchange(&s_bStarted, 1, 0) != 0)
		return;

	wchar_t wszPath[MAX_PATH];
	const DWORD n = GetModuleFileNameW(nullptr, wszPath, MAX_PATH);
	wchar_t* const pSlash = (n && n < MAX_PATH) ? wcsrchr(wszPath, L'\\') : nullptr;
	if (!pSlash || wcscpy_s(pSlash + 1, MAX_PATH - (pSlash + 1 - wszPath), L"INSTALL_STATE.json") != 0)
		return;
	const DWORD nAttr = GetFileAttributesW(wszPath);
	if (nAttr == INVALID_FILE_ATTRIBUTES)
	{
		S30Log("[UPDATE] INSTALL_STATE.json missing; update check skipped\n");
		return;
	}
	if (nAttr & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT))
	{
		S30Log("[UPDATE] INSTALL_STATE.json rejected\n");
		return;
	}
	const HANDLE h = CreateFileW(wszPath, GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
	if (h == INVALID_HANDLE_VALUE)
		return;
	LARGE_INTEGER size;
	std::string* const pState = new std::string();
	bool bOk = GetFileSizeEx(h, &size) && size.QuadPart > 0 && static_cast<unsigned long long>(size.QuadPart) <= kStateCap;
	if (bOk)
	{
		pState->resize(static_cast<size_t>(size.QuadPart));
		DWORD nRead = 0;
		bOk = ReadFile(h, &(*pState)[0], static_cast<DWORD>(pState->size()), &nRead, nullptr) && nRead == pState->size();
	}
	CloseHandle(h);
	if (!bOk)
	{
		delete pState;
		S30Log("[UPDATE] INSTALL_STATE.json rejected\n");
		return;
	}
	InterlockedExchange(&s_nOutcome, UPD_CHECKING);
	const HANDLE hThread = CreateThread(nullptr, 0, Update_Worker, pState, 0, nullptr);
	if (!hThread)
	{
		delete pState;
		InterlockedExchange(&s_nOutcome, UPD_ERROR);
		return;
	}
	CloseHandle(hThread);
}

static const char* Update_StatusName(void)
{
	const LONG nOutcome = s_nOutcome;
	if (nOutcome != UPD_NONE && nOutcome != UPD_CHECKING && !InterlockedExchange(&s_bLogged, 1))
	{
		static const char* const s_pszOutcome[] = { "", "", "available", "channel fetch failed", "current", "channel document rejected" };
		S30Log("[UPDATE] status %s\n", s_pszOutcome[nOutcome]);
	}
	switch (nOutcome)
	{
	case UPD_CHECKING: return "checking";
	case UPD_AVAILABLE: return "available";
	case UPD_ERROR: return "error";
	default: return "none";
	}
}

static int64_t UIScript_UpdateCheck(HSQUIRRELVM_S30 v)
{
	Update_Start();
	return S30Sq_ReturnVoid(v);
}

static int64_t UIScript_UpdateStatus(HSQUIRRELVM_S30 v)
{
	return S30Sq_ReturnString(v, Update_StatusName());
}

static int64_t UIScript_UpdateTag(HSQUIRRELVM_S30 v)
{
	char szTag[17] = {};
	if (s_nOutcome == UPD_AVAILABLE)
	{
		AcquireSRWLockShared(&s_lock);
		strncpy_s(szTag, s_szTag, _TRUNCATE);
		ReleaseSRWLockShared(&s_lock);
	}
	return S30Sq_ReturnString(v, Update_TagOk(szTag) ? szTag : "");
}

//-----------------------------------------------------------------------------
// Patch notes: NOTES.json beside the channel document.
//-----------------------------------------------------------------------------
// Display text: printable characters only, '|' is the record separator, and a
// UTF-8 sequence cut by the cap is dropped rather than left half-written.
static std::string News_Copy(const char* pszSource, size_t nCap)
{
	std::string out;
	for (const unsigned char* p = reinterpret_cast<const unsigned char*>(pszSource); *p && out.size() + 1 < nCap; ++p)
	{
		const unsigned char c = *p;
		if (c < 0x20 || c == 0x7F)
			continue;
		out += c == '|' ? '/' : static_cast<char>(c);
	}
	size_t nLead = out.size();
	while (nLead > 0 && (static_cast<unsigned char>(out[nLead - 1]) & 0xC0) == 0x80)
		--nLead;
	if (nLead > 0 && (static_cast<unsigned char>(out[nLead - 1]) & 0x80))
	{
		const unsigned char c = static_cast<unsigned char>(out[nLead - 1]);
		const size_t nWant = (c & 0xE0) == 0xC0 ? 2 : (c & 0xF0) == 0xE0 ? 3 : (c & 0xF8) == 0xF0 ? 4 : 1;
		if (out.size() - (nLead - 1) < nWant)
			out.resize(nLead - 1);
	}
	return out;
}

static DWORD WINAPI News_Worker(LPVOID)
{
	S30HttpsReply_t reply;
	S30NetGuard_AllowHost(kCdnHost);
	if (!S30Https_Request(kCdnHost, kNotesPath, std::string(), kNotesCap, kTimeoutMs, reply) || reply.nStatus != 200
		|| reply.body.empty())
	{
		InterlockedExchange(&s_nNewsState, NEWS_ERROR);
		return 0;
	}
	rapidjson::Document doc;
	doc.Parse(reply.body.c_str(), reply.body.size());
	const rapidjson::Value* pEntries = nullptr;
	if (!doc.HasParseError() && doc.IsObject())
	{
		const auto it = doc.FindMember("entries");
		if (it != doc.MemberEnd() && it->value.IsArray())
			pEntries = &it->value;
	}
	else if (!doc.HasParseError() && doc.IsArray())
		pEntries = &doc;
	if (!pEntries)
	{
		InterlockedExchange(&s_nNewsState, NEWS_ERROR);
		return 0;
	}

	std::vector<NewsEntry_t> news;
	for (rapidjson::SizeType i = 0; i < pEntries->Size() && news.size() < static_cast<size_t>(kNotesEntries); ++i)
	{
		const rapidjson::Value& e = (*pEntries)[i];
		if (!e.IsObject())
			continue;
		const auto itTitle = e.FindMember("title");
		if (itTitle == e.MemberEnd() || !itTitle->value.IsString())
			continue;
		NewsEntry_t entry;
		entry.title = News_Copy(itTitle->value.GetString(), kNotesTitle);
		const auto itDate = e.FindMember("date");
		if (itDate != e.MemberEnd() && itDate->value.IsString())
			entry.date = News_Copy(itDate->value.GetString(), kNotesDate);
		const auto itItems = e.FindMember("items");
		if (itItems != e.MemberEnd() && itItems->value.IsArray())
		{
			for (const rapidjson::Value& item : itItems->value.GetArray())
			{
				if (entry.items.size() >= static_cast<size_t>(kNotesItems))
					break;
				if (!item.IsString())
					continue;
				std::string line = News_Copy(item.GetString(), kNotesItem);
				if (!line.empty())
					entry.items.push_back(std::move(line));
			}
		}
		if (!entry.title.empty())
			news.push_back(std::move(entry));
	}
	AcquireSRWLockExclusive(&s_lock);
	s_news.swap(news);
	ReleaseSRWLockExclusive(&s_lock);
	InterlockedExchange(&s_nNewsState, NEWS_READY);
	return 0;
}

static int64_t UIScript_NewsRequest(HSQUIRRELVM_S30 v)
{
	const LONG nState = s_nNewsState;
	if (nState == NEWS_LOADING || nState == NEWS_READY)
		return S30Sq_ReturnVoid(v);
	InterlockedExchange(&s_nNewsState, NEWS_LOADING);
	const HANDLE hThread = CreateThread(nullptr, 0, News_Worker, nullptr, 0, nullptr);
	if (hThread)
		CloseHandle(hThread);
	else
	{
		InterlockedExchange(&s_nNewsState, NEWS_ERROR);
		S30Log("[NEWS] notes fetch failed to start\n");
	}
	return S30Sq_ReturnVoid(v);
}

static int64_t UIScript_NewsGetState(HSQUIRRELVM_S30 v)
{
	static const char* const s_pszNames[] = { "none", "loading", "ready", "error" };
	const LONG nState = s_nNewsState;
	return S30Sq_ReturnString(v, (nState >= 0 && nState <= NEWS_ERROR) ? s_pszNames[nState] : "none");
}

// "<date>|<title>|<item count>" per release, newest first.
static int64_t UIScript_NewsGetEntries(HSQUIRRELVM_S30 v)
{
	std::vector<std::string> records;
	if (s_nNewsState == NEWS_READY)
	{
		AcquireSRWLockShared(&s_lock);
		for (const NewsEntry_t& e : s_news)
			records.push_back(e.date + "|" + e.title + "|" + std::to_string(e.items.size()));
		ReleaseSRWLockShared(&s_lock);
	}
	return S30Sq_ReturnStringArray(v, records);
}

// The lines of one release; a line starting "## " is a section heading.
static int64_t UIScript_NewsGetItems(HSQUIRRELVM_S30 v)
{
	const int nIndex = S30Sq_GetInt(v, 1);
	std::vector<std::string> items;
	if (s_nNewsState == NEWS_READY)
	{
		AcquireSRWLockShared(&s_lock);
		if (nIndex >= 0 && static_cast<size_t>(nIndex) < s_news.size())
			items = s_news[static_cast<size_t>(nIndex)].items;
		ReleaseSRWLockShared(&s_lock);
	}
	return S30Sq_ReturnStringArray(v, items);
}

void S30UpdateCheck_Register(void)
{
	S30Natives_Add(S30_VM_UI, "Update_Check", "void", "", UIScript_UpdateCheck);
	S30Natives_Add(S30_VM_UI, "Update_GetStatus", "string", "", UIScript_UpdateStatus);
	S30Natives_Add(S30_VM_UI, "Update_GetLatestTag", "string", "", UIScript_UpdateTag);
	S30Natives_Add(S30_VM_UI, "News_Request", "void", "", UIScript_NewsRequest);
	S30Natives_Add(S30_VM_UI, "News_GetState", "string", "", UIScript_NewsGetState);
	S30Natives_Add(S30_VM_UI, "News_GetEntries", "array< string >", "", UIScript_NewsGetEntries);
	S30Natives_Add(S30_VM_UI, "News_GetItems", "array< string >", "int index", UIScript_NewsGetItems);
}
