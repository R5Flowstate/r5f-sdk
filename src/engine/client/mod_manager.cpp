//=============================================================================//
//
// Purpose: In-game mod manager. Script can ask; only the player approves.
//          Downloads run in the pinned r5f-modtool.exe, which only ever writes
//          .r5f/staged; this file moves folders into mods/ when nothing holds
//          them, between sessions or at the next start.
//
//=============================================================================//

#include "core/stdafx.h"
#include "tier0/dbg.h"
#include "tier1/strtools.h"
#include "engine/cmd.h"
#include "engine/cmodel_bsp.h"
#include "engine/client/clientstate.h"
#include "engine/client/local_lobby.h"
#include "engine/client/mod_manager.h"
#include "pluginsystem/modsystem.h"
#include "gameui/imgui_surface.h"
#include "windows/id3dx.h"
#include "vscript/vsquirrel_s21.h"
#include "vscript/languages/squirrel_re/include/sqobject.h"
#include "vscript/languages/squirrel_re/include/sqstring.h"
#include "vscript/languages/squirrel_re/include/sqarray.h"
#include "rapidjson/document.h"

#include <bcrypt.h>

#pragma comment(lib, "bcrypt.lib")

#if __has_include("engine/client/mod_tool_pin.h")
#include "engine/client/mod_tool_pin.h"
#endif

static const wchar_t kToolLeaf[] = L"r5f-modtool.exe";
static const unsigned long long kToolMaxBytes = 256ull * 1024ull * 1024ull;
static const SIZE_T kToolMemoryCap = 2048ull * 1024ull * 1024ull;

static const int kMaxRoots = 64;
static const int kMaxMods = 256;
static const int kMaxPkgs = 1024;
static const int kMaxSteps = 64;
static const int kMaxOps = 96;
static const int kMaxEvents = 2048;
static const int kLineCap = 16 * 1024;
static const unsigned kByteCap = 16u * 1024u * 1024u;
static const unsigned kStageTimeoutMs = 30u * 60u * 1000u;
static const unsigned kOpTimeoutMs = 60u * 1000u;
static const unsigned long long kRetryMs = 5000;
static const DWORD kJournalCap = 256u * 1024u;

enum
{
	EV_PKG = 1,
	EV_MOD,
	EV_STEP,
	EV_PLAN,
	EV_PROGRESS,
	EV_STAGED,
	EV_DONE
};

enum
{
	OP_NONE = 0,
	OP_CATALOG,
	OP_INSTALLED,
	OP_PLAN,
	OP_STAGE
};

enum
{
	ST_IDLE = 0,
	ST_ERROR
};

enum
{
	J_NONE = 0,
	J_SESSION,
	J_RESTART
};

enum
{
	JOP_INSTALL = 1,
	JOP_UNINSTALL
};

enum
{
	AR_DONE = 0,
	AR_LOCKED,
	AR_DROPPED
};

struct Ev_t
{
	int kind;
	char a[140];
	char b[68];
	char c[68];
	char d[48];
	char e[512];
	char f[160];
	char g[192];
	char h[40];
	long long n0;
	long long n1;
	int i0;
	bool flag;
	bool flag2;
	bool flag3;
};

struct Pkg_t
{
	char full[140];
	char owner[68];
	char name[68];
	char version[48];
	char desc[512];
	char cats[160];
	char deps[192];
	char updated[40];
	long long downloads;
	int rating;
	long long size;
	bool official;
	bool restart;
};

struct Inst_t
{
	char id[40];
	char name[68];
	char version[48];
	char catalog[48];
	char folder[140];
	bool enabled;
	bool update;
	bool verified;
	bool revoked;
};

struct Step_t
{
	char pin[140];
	char action[16];
	long long size;
	bool restart;
};

struct Staged_t
{
	char pin[140];
	char folder[140];
	char id[40];
};

struct Live_t
{
	char id[40];
	char name[68];
	char version[48];
	bool enabled;
};

struct Confirm_t
{
	volatile long open;
	bool popupOpened;
	unsigned long long openedTick;
	char approve[16];
	char digest[80];
	char roots[kMaxRoots][140];
	int nRoots;
	char uninstallId[40];
	bool doInstall;
	bool doUninstall;
	bool doMods;
	char title[96];
	char total[48];
	char rowAction[kMaxSteps][16];
	char rowPin[kMaxSteps][140];
	char rowSize[kMaxSteps][24];
	char rowNote[kMaxSteps][64];
	int nRows;
	char lines[72][180];
	int nLines;
	char ids[kMaxMods][40];
	bool enabled[kMaxMods];
	int nIds;
};

struct JOp_t
{
	int kind;
	char folder[140];
	char id[40];
	bool logged;
};

struct Journal_t
{
	JOp_t ops[kMaxOps];
	int nOps;
	bool hasList;
	char ids[kMaxMods][40];
	bool enabled[kMaxMods];
	int nIds;
};

static CRITICAL_SECTION s_lock;
static volatile long s_lockReady = 0;

static Ev_t s_q[kMaxEvents];
static int s_qCount = 0;
static volatile long s_qOverflow = 0;

static wchar_t s_wszRoot[MAX_PATH];
static wchar_t s_wszTool[MAX_PATH];
static bool s_bRootOk = false;
static bool s_bToolMismatch = false;

static HANDLE s_hJob = nullptr;
static HANDLE s_hProc = nullptr;
static HANDLE s_hThread = nullptr;
static HANDLE s_hRead = nullptr;
static bool s_busy = false;
static int s_op = OP_NONE;
static unsigned long long s_deadline = 0;
static bool s_timedOut = false;
static bool s_sawDone = false;
static bool s_doneOk = false;
static char s_doneCode[64];
static char s_doneMsg[300];

// Refreshes fill the *Next buffers; the shown lists only change when an op succeeds,
// so a reopened tab keeps its last catalog while the tool runs.
static Pkg_t s_pkgs[kMaxPkgs];
static int s_nPkgs = 0;
static Pkg_t s_pkgsNext[kMaxPkgs];
static int s_nPkgsNext = 0;
static bool s_bCatalogLoaded = false;
static bool s_bLoggedPkgDrop = false;

static Inst_t s_inst[kMaxMods];
static int s_nInst = 0;
static Inst_t s_instNext[kMaxMods];
static int s_nInstNext = 0;
static bool s_bInstFromTool = false;

static Step_t s_steps[kMaxSteps];
static int s_nSteps = 0;
static char s_digest[80];

static Staged_t s_stagedPkgs[kMaxSteps];
static int s_nStagedPkgs = 0;

static char s_progPin[140];
static char s_progPhase[16];
static long long s_progDone = 0;
static long long s_progTotal = 0;
static bool s_bProg = false;

static Live_t s_live[kMaxMods];
static int s_nLive = 0;
static Live_t s_staged[kMaxMods];
static int s_nStaged = 0;
static bool s_bDirty = false;

static Confirm_t s_confirm;
static volatile long s_approveReq = 0;
static volatile long s_cancelReq = 0;
static bool s_pendingUninstall = false;
static bool s_pendingList = false;

static Journal_t s_journal;
static int s_jState = J_NONE;
static unsigned long long s_jNextTry = 0;
static bool s_bBootApplied = false;

static int s_state = ST_IDLE;
static int s_errorOp = OP_NONE;
static char s_error[300];

enum
{
	JOB_NONE = 0,
	JOB_RUNNING,
	JOB_DONE,
	JOB_FAILED,
	JOB_CANCELLED
};

static int s_jobState = JOB_NONE;
static char s_jobMsg[300];
static Step_t s_jobSteps[kMaxSteps];
static int s_nJobSteps = 0;
static char s_jobRoots[kMaxRoots][140];
static int s_nJobRoots = 0;
static bool s_bJobCancel = false;

static bool s_bWantPlan = false;
static char s_wantRoots[kMaxRoots][140];
static int s_nWantRoots = 0;

static volatile long s_trashBusy = 0;
static char s_errorCode[32];
static unsigned long long s_lastReq = 0;
static unsigned long long s_lastRefresh = 0;
static bool s_bWantCatalog = false;
static bool s_bWantForce = false;
static bool s_bWantInstalled = false;
static bool s_bInputLatched = false;

static wchar_t s_cmd[32768];

class CModConfirm final : public CImguiSurface
{
public:
	virtual bool Init(void)
	{
		return true;
	}
	virtual void Shutdown(void)
	{
	}
	virtual void RunFrame(void);
	virtual bool DrawSurface(void)
	{
		return false;
	}
};

static CModConfirm s_Surface;

static void EnsureLock(void)
{
	if (InterlockedCompareExchange(&s_lockReady, 0, 0) == 2)
		return;

	if (InterlockedCompareExchange(&s_lockReady, 1, 0) == 0)
	{
		InitializeCriticalSection(&s_lock);
		InterlockedExchange(&s_lockReady, 2);
		return;
	}

	while (InterlockedCompareExchange(&s_lockReady, 0, 0) != 2)
		Sleep(0);
}

static bool CopyFit(char* dst, size_t cap, const char* src)
{
	if (!dst || cap == 0)
		return false;

	dst[0] = '\0';
	if (!src)
		return false;

	const size_t n = strlen(src);
	if (n >= cap)
		return false;

	memcpy(dst, src, n + 1);
	return true;
}

static void Sanitize(char* s)
{
	if (!s)
		return;

	for (; *s; ++s)
	{
		const unsigned char c = (unsigned char)*s;
		if (c < 32 || c == '|' || c == 127)
			*s = ' ';
	}
}

static bool WordChar(const char c)
{
	return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_';
}

// Owner-Name: also the folder name a catalog package lives in.
static bool RootOk(const char* s)
{
	if (!s || !s[0])
		return false;

	const char* dash = strchr(s, '-');
	if (!dash || dash == s || strchr(dash + 1, '-'))
		return false;

	const char* parts[2] = { s, dash + 1 };
	const char* ends[2] = { dash, s + strlen(s) };
	for (int p = 0; p < 2; ++p)
	{
		const size_t n = (size_t)(ends[p] - parts[p]);
		if (n < 1 || n > 64)
			return false;

		for (size_t i = 0; i < n; ++i)
		{
			if (!WordChar(parts[p][i]))
				return false;
		}
	}

	return true;
}

static bool ModIdOk(const char* s)
{
	if (!s || !s[0])
		return false;

	const size_t n = strlen(s);
	if (n < 4 || n > 32)
		return false;

	if (!((s[0] >= 'A' && s[0] <= 'Z') || (s[0] >= 'a' && s[0] <= 'z')))
		return false;

	for (size_t i = 0; i < n; ++i)
	{
		if (!WordChar(s[i]) && s[i] != '.')
			return false;
	}

	return true;
}

// A folder already under mods/ (hand-installed ones need not be Owner-Name).
static bool FolderOk(const char* s)
{
	if (!s || !s[0] || s[0] == '.' || s[0] == ' ')
		return false;

	const size_t n = strlen(s);
	if (n > 100 || s[n - 1] == '.' || s[n - 1] == ' ' || strstr(s, ".."))
		return false;

	for (size_t i = 0; i < n; ++i)
	{
		const char c = s[i];
		if (!WordChar(c) && c != '-' && c != '.' && c != ' ')
			return false;
	}

	return true;
}

static bool Hex64(const char* s)
{
	if (!s)
		return false;

	for (int i = 0; i < 64; ++i)
	{
		const char c = s[i];
		const bool ok = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
		if (!ok)
			return false;
	}

	return s[64] == '\0';
}

static bool RegularDir(const wchar_t* path)
{
	const DWORD attr = GetFileAttributesW(path);
	if (attr == INVALID_FILE_ATTRIBUTES)
		return false;
	if ((attr & FILE_ATTRIBUTE_DIRECTORY) == 0)
		return false;
	if (attr & FILE_ATTRIBUTE_REPARSE_POINT)
		return false;

	return true;
}

static bool ResolveRoot(void)
{
	if (s_bRootOk)
		return true;

	wchar_t exe[MAX_PATH];
	const DWORD n = GetModuleFileNameW(nullptr, exe, MAX_PATH);
	if (n == 0 || n >= MAX_PATH)
		return false;

	wchar_t* slash = wcsrchr(exe, L'\\');
	if (!slash || slash[1] == L'\0')
		return false;

	if (_wcsicmp(slash + 1, L"r5apex.exe") != 0 && _wcsicmp(slash + 1, L"r5apex_dx12.exe") != 0)
		return false;

	*slash = L'\0';
	if (!RegularDir(exe) || wcschr(exe, L'"'))
		return false;

	if (swprintf_s(s_wszTool, L"%s\\%s", exe, kToolLeaf) < 0)
		return false;

	wcscpy_s(s_wszRoot, exe);
	s_bRootOk = true;
	return true;
}

static bool ToolPinned(void)
{
#if defined(MOD_TOOL_PIN_PRESENT)
	return true;
#else
	return false;
#endif // MOD_TOOL_PIN_PRESENT
}

static bool ToolAvailable(void)
{
	if (!ToolPinned() || !ResolveRoot())
		return false;

	const DWORD attr = GetFileAttributesW(s_wszTool);
	return attr != INVALID_FILE_ATTRIBUTES && !(attr & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT));
}

// Opens the tool deny-write/deny-delete and checks it against the build's pin.
// The handle stays open across CreateProcess so the checked bytes are the ones run.
static HANDLE OpenPinnedTool(void)
{
#if defined(MOD_TOOL_PIN_PRESENT)
	HANDLE h = CreateFileW(s_wszTool, GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
		FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
	if (h == INVALID_HANDLE_VALUE)
		return INVALID_HANDLE_VALUE;

	BY_HANDLE_FILE_INFORMATION info;
	if (!GetFileInformationByHandle(h, &info)
		|| (info.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT))
		|| GetFileType(h) != FILE_TYPE_DISK)
	{
		CloseHandle(h);
		return INVALID_HANDLE_VALUE;
	}

	const unsigned long long size = ((unsigned long long)info.nFileSizeHigh << 32) | info.nFileSizeLow;
	if (size == 0 || size > kToolMaxBytes)
	{
		CloseHandle(h);
		return INVALID_HANDLE_VALUE;
	}

	BCRYPT_ALG_HANDLE alg = nullptr;
	BCRYPT_HASH_HANDLE hash = nullptr;
	unsigned char digest[32];
	bool ok = BCRYPT_SUCCESS(BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, 0))
		&& BCRYPT_SUCCESS(BCryptCreateHash(alg, &hash, nullptr, 0, nullptr, 0, 0));

	static unsigned char s_buf[64 * 1024];
	unsigned long long total = 0;
	while (ok)
	{
		DWORD got = 0;
		if (!ReadFile(h, s_buf, sizeof(s_buf), &got, nullptr))
		{
			ok = false;
			break;
		}
		if (got == 0)
			break;

		total += got;
		if (total > size || !BCRYPT_SUCCESS(BCryptHashData(hash, s_buf, got, 0)))
			ok = false;
	}

	ok = ok && total == size && BCRYPT_SUCCESS(BCryptFinishHash(hash, digest, sizeof(digest), 0));
	if (hash)
		BCryptDestroyHash(hash);
	if (alg)
		BCryptCloseAlgorithmProvider(alg, 0);

	unsigned char diff = ok ? 0 : 1;
	for (int i = 0; i < 32; ++i)
		diff |= (unsigned char)(digest[i] ^ kModToolSha256[i]);

	s_bToolMismatch = diff != 0;
	if (s_bToolMismatch)
	{
		CloseHandle(h);
		Warning(eDLL_T::CLIENT, "[MODS] r5f-modtool.exe does not match this build; refused\n");
		return INVALID_HANDLE_VALUE;
	}

	return h;
#else
	return INVALID_HANDLE_VALUE;
#endif // MOD_TOOL_PIN_PRESENT
}

static bool EnsureJob(void)
{
	if (s_hJob)
		return true;

	HANDLE job = CreateJobObjectW(nullptr, nullptr);
	if (!job)
		return false;

	JOBOBJECT_EXTENDED_LIMIT_INFORMATION info;
	memset(&info, 0, sizeof(info));
	info.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE
		| JOB_OBJECT_LIMIT_DIE_ON_UNHANDLED_EXCEPTION
		| JOB_OBJECT_LIMIT_ACTIVE_PROCESS
		| JOB_OBJECT_LIMIT_PROCESS_MEMORY;
	info.BasicLimitInformation.ActiveProcessLimit = 1;
	info.ProcessMemoryLimit = kToolMemoryCap;

	JOBOBJECT_BASIC_UI_RESTRICTIONS ui;
	ui.UIRestrictionsClass = JOB_OBJECT_UILIMIT_DESKTOP | JOB_OBJECT_UILIMIT_DISPLAYSETTINGS
		| JOB_OBJECT_UILIMIT_EXITWINDOWS | JOB_OBJECT_UILIMIT_GLOBALATOMS | JOB_OBJECT_UILIMIT_HANDLES
		| JOB_OBJECT_UILIMIT_READCLIPBOARD | JOB_OBJECT_UILIMIT_SYSTEMPARAMETERS
		| JOB_OBJECT_UILIMIT_WRITECLIPBOARD;

	if (!SetInformationJobObject(job, JobObjectExtendedLimitInformation, &info, sizeof(info))
		|| !SetInformationJobObject(job, JobObjectBasicUIRestrictions, &ui, sizeof(ui)))
	{
		CloseHandle(job);
		return false;
	}

	s_hJob = job;
	return true;
}

static void CloseOpHandles(void)
{
	if (s_hRead)
	{
		CloseHandle(s_hRead);
		s_hRead = nullptr;
	}
	if (s_hProc)
	{
		WaitForSingleObject(s_hProc, 2000);
		CloseHandle(s_hProc);
		s_hProc = nullptr;
	}
	if (s_hThread)
	{
		CloseHandle(s_hThread);
		s_hThread = nullptr;
	}
}

static void KillOp(void)
{
	if (s_hProc)
		TerminateProcess(s_hProc, 1);
}

static bool PushEv(const Ev_t* ev)
{
	EnterCriticalSection(&s_lock);
	bool ok = false;
	if (s_qCount < kMaxEvents)
	{
		s_q[s_qCount++] = *ev;
		ok = true;
	}
	else
	{
		InterlockedExchange(&s_qOverflow, 1);
	}
	LeaveCriticalSection(&s_lock);
	if (!ok)
		KillOp();

	return ok;
}

static bool JStr(const rapidjson::Value& o, const char* key, char* dst, size_t cap, bool required)
{
	dst[0] = '\0';
	if (!o.HasMember(key) || !o[key].IsString())
		return !required;

	if (!CopyFit(dst, cap, o[key].GetString()))
	{
		dst[0] = '\0';
		return !required;
	}

	return true;
}

// Display-only text: cut on a UTF-8 boundary instead of dropping the field.
static void JStrClip(const rapidjson::Value& o, const char* key, char* dst, size_t cap)
{
	dst[0] = '\0';
	if (cap == 0 || !o.HasMember(key) || !o[key].IsString())
		return;

	const char* s = o[key].GetString();
	size_t n = strlen(s);
	if (n >= cap)
	{
		n = cap - 1;
		while (n > 0 && ((unsigned char)s[n] & 0xC0) == 0x80)
			--n;
	}

	memcpy(dst, s, n);
	dst[n] = '\0';
}

static bool JBool(const rapidjson::Value& o, const char* key)
{
	return o.HasMember(key) && o[key].IsBool() && o[key].GetBool();
}

static void JNum(const rapidjson::Value& o, const char* key, long long* out)
{
	*out = 0;
	if (!o.HasMember(key))
		return;

	const rapidjson::Value& v = o[key];
	if (v.IsInt64())
		*out = v.GetInt64();
	else if (v.IsUint64())
		*out = (long long)v.GetUint64();
	else if (v.IsInt())
		*out = v.GetInt();
	else if (v.IsDouble())
		*out = (long long)v.GetDouble();
}

static bool JoinArray(const rapidjson::Value& o, const char* key, char* dst, size_t cap)
{
	dst[0] = '\0';
	if (!o.HasMember(key) || !o[key].IsArray())
		return true;

	size_t used = 0;
	for (rapidjson::SizeType i = 0; i < o[key].Size(); ++i)
	{
		if (!o[key][i].IsString())
		{
			dst[0] = '\0';
			return true;
		}

		const char* s = o[key][i].GetString();
		const size_t n = strlen(s);
		const size_t need = n + (used ? 1 : 0);
		if (used + need >= cap)
			break;

		if (used)
			dst[used++] = ',';

		memcpy(dst + used, s, n);
		used += n;
		dst[used] = '\0';
	}

	Sanitize(dst);
	return true;
}

static void ParseLine(const char* line)
{
	rapidjson::Document doc;
	doc.Parse(line);
	if (doc.HasParseError() || !doc.IsObject())
		return;

	if (!doc.HasMember("ev") || !doc["ev"].IsString())
		return;

	const char* ev = doc["ev"].GetString();
	Ev_t item;
	memset(&item, 0, sizeof(item));

	if (strcmp(ev, "pkg") == 0)
	{
		item.kind = EV_PKG;
		if (!JStr(doc, "full_name", item.a, sizeof(item.a), true) || !RootOk(item.a))
			return;
		if (!JBool(doc, "verified"))
			return;
		item.flag = JBool(doc, "official");
		item.flag2 = !doc.HasMember("restart") || JBool(doc, "restart");
		JStrClip(doc, "owner", item.b, sizeof(item.b));
		JStrClip(doc, "name", item.c, sizeof(item.c));
		JStrClip(doc, "description", item.e, sizeof(item.e));
		if (!JStr(doc, "version", item.d, sizeof(item.d), false))
			return;
		if (!JStr(doc, "updated", item.h, sizeof(item.h), false))
			return;
		JoinArray(doc, "categories", item.f, sizeof(item.f));
		JoinArray(doc, "deps", item.g, sizeof(item.g));
		Sanitize(item.e);
		Sanitize(item.b);
		Sanitize(item.c);
		Sanitize(item.d);
		Sanitize(item.h);
		JNum(doc, "downloads", &item.n0);
		JNum(doc, "size", &item.n1);
		long long rating = 0;
		JNum(doc, "rating", &rating);
		item.i0 = (int)rating;
		PushEv(&item);
		return;
	}

	if (strcmp(ev, "mod") == 0)
	{
		item.kind = EV_MOD;
		if (!JStr(doc, "id", item.a, sizeof(item.a), true) || !ModIdOk(item.a))
			return;
		JStrClip(doc, "name", item.b, sizeof(item.b));
		if (!JStr(doc, "version", item.c, sizeof(item.c), false))
			return;
		if (!JStr(doc, "catalog_version", item.d, sizeof(item.d), false))
			return;
		if (!JStr(doc, "folder", item.e, sizeof(item.e), false))
			return;
		Sanitize(item.b);
		Sanitize(item.c);
		Sanitize(item.d);
		Sanitize(item.e);
		item.flag = doc.HasMember("enabled") && doc["enabled"].IsBool() && doc["enabled"].GetBool();
		item.i0 = doc.HasMember("update") && doc["update"].IsBool() && doc["update"].GetBool();
		item.flag2 = JBool(doc, "verified");
		item.flag3 = JBool(doc, "revoked");
		PushEv(&item);
		return;
	}

	if (strcmp(ev, "step") == 0)
	{
		item.kind = EV_STEP;
		if (!JStr(doc, "pin", item.a, sizeof(item.a), true))
			return;
		if (!JStr(doc, "action", item.b, sizeof(item.b), true))
			return;
		if (strcmp(item.b, "install") != 0 && strcmp(item.b, "update") != 0 && strcmp(item.b, "keep") != 0)
			return;
		if (!JBool(doc, "verified"))
			return;
		item.flag = !doc.HasMember("restart") || JBool(doc, "restart");
		Sanitize(item.a);
		JNum(doc, "size", &item.n0);
		if (item.n0 < 0)
			item.n0 = 0;
		PushEv(&item);
		return;
	}

	if (strcmp(ev, "plan") == 0)
	{
		item.kind = EV_PLAN;
		if (!JStr(doc, "digest", item.a, sizeof(item.a), true) || !Hex64(item.a))
			return;
		PushEv(&item);
		return;
	}

	if (strcmp(ev, "staged") == 0)
	{
		item.kind = EV_STAGED;
		if (!JStr(doc, "pin", item.a, sizeof(item.a), true))
			return;
		if (!JStr(doc, "id", item.b, sizeof(item.b), true) || !ModIdOk(item.b))
			return;
		if (!JStr(doc, "folder", item.e, sizeof(item.e), true) || !RootOk(item.e))
			return;
		PushEv(&item);
		return;
	}

	if (strcmp(ev, "progress") == 0)
	{
		item.kind = EV_PROGRESS;
		if (!JStr(doc, "pin", item.a, sizeof(item.a), true))
			return;
		if (!JStr(doc, "phase", item.b, sizeof(item.b), true))
			return;
		if (strcmp(item.b, "download") != 0 && strcmp(item.b, "verify") != 0
			&& strcmp(item.b, "extract") != 0 && strcmp(item.b, "install") != 0)
			return;
		Sanitize(item.a);
		JNum(doc, "done", &item.n0);
		JNum(doc, "total", &item.n1);
		if (item.n0 < 0)
			item.n0 = 0;
		if (item.n1 < 0)
			item.n1 = 0;
		PushEv(&item);
		return;
	}

	if (strcmp(ev, "done") == 0)
	{
		item.kind = EV_DONE;
		item.flag = doc.HasMember("ok") && doc["ok"].IsBool() && doc["ok"].GetBool();
		if (!JStr(doc, "code", item.a, sizeof(item.a), false))
			return;
		if (!JStr(doc, "msg", item.b, sizeof(item.b), false))
			return;
		Sanitize(item.a);
		Sanitize(item.b);
		PushEv(&item);
		return;
	}
}

static DWORD WINAPI ReaderProc(LPVOID pRead)
{
	const HANDLE hRead = (HANDLE)pRead;
	static char s_line[kLineCap + 1];
	int nLine = 0;
	unsigned total = 0;
	bool overflow = false;
	unsigned char buf[4096];

	while (!overflow)
	{
		DWORD got = 0;
		const BOOL ok = ReadFile(hRead, buf, sizeof(buf), &got, nullptr);
		if (!ok || got == 0)
			break;

		if (total > kByteCap || got > kByteCap - total)
		{
			overflow = true;
			break;
		}
		total += got;

		for (DWORD i = 0; i < got; ++i)
		{
			const char c = (char)buf[i];
			if (c == '\n')
			{
				s_line[nLine] = '\0';
				if (nLine > 0 && s_line[nLine - 1] == '\r')
					s_line[nLine - 1] = '\0';
				if (s_line[0])
					ParseLine(s_line);
				nLine = 0;
				continue;
			}

			if (nLine >= kLineCap)
			{
				overflow = true;
				break;
			}
			s_line[nLine++] = c;
		}
	}

	if (overflow)
	{
		InterlockedExchange(&s_qOverflow, 1);
		KillOp();
	}

	return 0;
}

static bool AppendW(const wchar_t* src)
{
	const size_t n = wcslen(s_cmd);
	const size_t m = wcslen(src);
	if (n + m + 1 > sizeof(s_cmd) / sizeof(s_cmd[0]))
		return false;

	memcpy(s_cmd + n, src, (m + 1) * sizeof(wchar_t));
	return true;
}

static bool AppendQuoted(const wchar_t* src)
{
	if (!src || wcschr(src, L'"') || wcschr(src, L'\n') || wcschr(src, L'\r'))
		return false;

	const size_t m = wcslen(src);
	if (m > 0 && src[m - 1] == L'\\')
		return false;

	if (!AppendW(L"\""))
		return false;
	if (!AppendW(src))
		return false;

	return AppendW(L"\"");
}

static bool AppendAscii(const char* src)
{
	wchar_t wide[160];
	if (!src || swprintf_s(wide, L"%hs", src) < 0)
		return false;

	return AppendW(wide);
}

// Only the variables Windows and the runtime need. The game's own environment is
// not the tool's business, and DOTNET_* / COR* variables steer the runtime.
static bool BuildToolEnv(wchar_t* env, size_t cap)
{
	static const wchar_t* const kKeep[] =
	{
		L"SystemRoot", L"windir", L"SystemDrive", L"TEMP", L"TMP", L"USERPROFILE",
		L"LOCALAPPDATA", L"APPDATA", L"ProgramData", L"NUMBER_OF_PROCESSORS",
		L"PROCESSOR_ARCHITECTURE", L"OS",
	};

	size_t used = 0;
	wchar_t value[1024];
	for (const wchar_t* const key : kKeep)
	{
		const DWORD n = GetEnvironmentVariableW(key, value, (DWORD)(sizeof(value) / sizeof(value[0])));
		if (n == 0 || n >= sizeof(value) / sizeof(value[0]))
			continue;

		const int w = swprintf_s(env + used, cap - used, L"%s=%s", key, value);
		if (w < 0)
			return false;
		used += (size_t)w + 1;
		if (used + 1 >= cap)
			return false;
	}

	wchar_t sys[MAX_PATH];
	const UINT nSys = GetSystemDirectoryW(sys, MAX_PATH);
	if (nSys == 0 || nSys >= MAX_PATH)
		return false;

	const int w = swprintf_s(env + used, cap - used, L"PATH=%s", sys);
	if (w < 0)
		return false;
	used += (size_t)w + 1;
	if (used + 1 >= cap)
		return false;

	env[used] = L'\0';
	return true;
}

static bool SpawnCaptured(unsigned timeoutMs)
{
	EnsureLock();
	if (!EnsureJob())
	{
		Warning(eDLL_T::CLIENT, "[MODS] job create failed\n");
		return false;
	}

	const HANDLE hImage = OpenPinnedTool();
	if (hImage == INVALID_HANDLE_VALUE)
	{
		Warning(eDLL_T::CLIENT, "[MODS] tool refused\n");
		return false;
	}

	static wchar_t s_env[8192];
	if (!BuildToolEnv(s_env, sizeof(s_env) / sizeof(s_env[0])))
	{
		CloseHandle(hImage);
		Warning(eDLL_T::CLIENT, "[MODS] tool environment failed\n");
		return false;
	}

	SECURITY_ATTRIBUTES sa;
	memset(&sa, 0, sizeof(sa));
	sa.nLength = sizeof(sa);
	sa.bInheritHandle = TRUE;

	HANDLE readEnd = nullptr;
	HANDLE writeEnd = nullptr;
	if (!CreatePipe(&readEnd, &writeEnd, &sa, 0))
	{
		CloseHandle(hImage);
		return false;
	}

	SetHandleInformation(readEnd, HANDLE_FLAG_INHERIT, 0);

	HANDLE nul = CreateFileW(L"NUL", GENERIC_READ | GENERIC_WRITE,
		FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING, 0, nullptr);
	if (nul == INVALID_HANDLE_VALUE)
	{
		CloseHandle(readEnd);
		CloseHandle(writeEnd);
		CloseHandle(hImage);
		return false;
	}

	// bInheritHandles must be TRUE for the std handles, so the list is what keeps
	// every other inheritable handle in this process out of the child.
	SIZE_T attrBytes = 0;
	InitializeProcThreadAttributeList(nullptr, 2, 0, &attrBytes);
	LPPROC_THREAD_ATTRIBUTE_LIST attrs = (LPPROC_THREAD_ATTRIBUTE_LIST)HeapAlloc(GetProcessHeap(), 0, attrBytes);
	HANDLE inherit[2] = { writeEnd, nul };
	DWORD64 policy = PROCESS_CREATION_MITIGATION_POLICY_IMAGE_LOAD_PREFER_SYSTEM32_ALWAYS_ON
		| PROCESS_CREATION_MITIGATION_POLICY_IMAGE_LOAD_NO_REMOTE_ALWAYS_ON
		| PROCESS_CREATION_MITIGATION_POLICY_IMAGE_LOAD_NO_LOW_LABEL_ALWAYS_ON
		| PROCESS_CREATION_MITIGATION_POLICY_EXTENSION_POINT_DISABLE_ALWAYS_ON
		| PROCESS_CREATION_MITIGATION_POLICY_HEAP_TERMINATE_ALWAYS_ON;

	bool bAttrs = attrs
		&& InitializeProcThreadAttributeList(attrs, 2, 0, &attrBytes)
		&& UpdateProcThreadAttribute(attrs, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, inherit, sizeof(inherit), nullptr, nullptr)
		&& UpdateProcThreadAttribute(attrs, 0, PROC_THREAD_ATTRIBUTE_MITIGATION_POLICY, &policy, sizeof(policy), nullptr, nullptr);

	PROCESS_INFORMATION pi;
	memset(&pi, 0, sizeof(pi));
	BOOL created = FALSE;
	if (bAttrs)
	{
		STARTUPINFOEXW si;
		memset(&si, 0, sizeof(si));
		si.StartupInfo.cb = sizeof(si);
		si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
		si.StartupInfo.hStdInput = nul;
		si.StartupInfo.hStdOutput = writeEnd;
		si.StartupInfo.hStdError = nul;
		si.lpAttributeList = attrs;

		created = CreateProcessW(s_wszTool, s_cmd, nullptr, nullptr, TRUE,
			CREATE_NO_WINDOW | CREATE_SUSPENDED | CREATE_UNICODE_ENVIRONMENT | EXTENDED_STARTUPINFO_PRESENT,
			s_env, s_wszRoot, &si.StartupInfo, &pi);
	}

	const DWORD gle = GetLastError();
	if (attrs)
	{
		if (bAttrs)
			DeleteProcThreadAttributeList(attrs);
		HeapFree(GetProcessHeap(), 0, attrs);
	}

	CloseHandle(writeEnd);
	CloseHandle(nul);
	CloseHandle(hImage);

	if (!created)
	{
		CloseHandle(readEnd);
		Warning(eDLL_T::CLIENT, "[MODS] spawn failed gle=%lu attrs=%d\n", gle, bAttrs ? 1 : 0);
		return false;
	}

	if (!AssignProcessToJobObject(s_hJob, pi.hProcess) || ResumeThread(pi.hThread) == (DWORD)-1)
	{
		TerminateProcess(pi.hProcess, 1);
		CloseHandle(pi.hProcess);
		CloseHandle(pi.hThread);
		CloseHandle(readEnd);
		Warning(eDLL_T::CLIENT, "[MODS] job assign failed\n");
		return false;
	}

	CloseHandle(pi.hThread);
	s_hProc = pi.hProcess;
	s_hRead = readEnd;
	s_timedOut = false;
	s_sawDone = false;
	s_doneOk = false;
	s_doneCode[0] = '\0';
	s_doneMsg[0] = '\0';
	InterlockedExchange(&s_qOverflow, 0);
	s_deadline = GetTickCount64() + timeoutMs;
	s_busy = true;

	EnterCriticalSection(&s_lock);
	s_qCount = 0;
	LeaveCriticalSection(&s_lock);

	s_hThread = CreateThread(nullptr, 0, ReaderProc, s_hRead, 0, nullptr);
	if (!s_hThread)
	{
		KillOp();
		CloseOpHandles();
		s_busy = false;
		Warning(eDLL_T::CLIENT, "[MODS] reader thread failed\n");
		return false;
	}

	return true;
}

static bool BeginCmd(const wchar_t* op)
{
	s_cmd[0] = L'\0';
	if (!AppendQuoted(s_wszTool))
		return false;
	if (!AppendW(L" "))
		return false;
	if (!AppendW(op))
		return false;
	if (!AppendW(L" --install-root "))
		return false;

	return AppendQuoted(s_wszRoot);
}

// The tool's refusal codes, in words a player can act on.
static const char* CodeMessage(const char* code, const char* fallback)
{
	if (!V_strcmp(code, "catalog_unavailable"))
		return "The mod list could not be checked. Try again later.";
	if (!V_strcmp(code, "dependency_unverified"))
		return "A mod this needs has not been reviewed yet, so it cannot be installed.";
	if (!V_strcmp(code, "not_in_catalog"))
		return "This mod is not on the reviewed list.";
	if (!V_strcmp(code, "hash_mismatch"))
		return "A download did not match the reviewed copy and was discarded.";
	return fallback;
}

static void SetError(const char* msg)
{
	s_state = ST_ERROR;
	s_errorOp = s_op;
	CopyFit(s_error, sizeof(s_error), msg ? msg : "failed");
	Warning(eDLL_T::CLIENT, "[MODS] %s\n", s_error);
}

static bool s_bLoggedNoTool = false;

static void NoteNoTool(void)
{
	CopyFit(s_error, sizeof(s_error), ToolPinned()
		? "Mod downloads need r5f-modtool.exe. Repair the game files with the launcher."
		: "Mod downloads are not available in this build.");
	if (s_bLoggedNoTool)
		return;
	s_bLoggedNoTool = true;
	Warning(eDLL_T::CLIENT, "[MODS] mod tool unavailable (pinned=%d)\n", ToolPinned() ? 1 : 0);
}

static void ApplyEv(const Ev_t* ev)
{
	if (ev->kind == EV_PKG && s_op == OP_CATALOG)
	{
		if (s_nPkgsNext >= kMaxPkgs)
		{
			if (!s_bLoggedPkgDrop)
			{
				s_bLoggedPkgDrop = true;
				Warning(eDLL_T::CLIENT, "[MODS] catalog cap; extra packages dropped\n");
			}
			return;
		}

		Pkg_t* p = &s_pkgsNext[s_nPkgsNext];
		memset(p, 0, sizeof(*p));
		CopyFit(p->full, sizeof(p->full), ev->a);
		CopyFit(p->owner, sizeof(p->owner), ev->b);
		CopyFit(p->name, sizeof(p->name), ev->c);
		CopyFit(p->version, sizeof(p->version), ev->d);
		CopyFit(p->desc, sizeof(p->desc), ev->e);
		CopyFit(p->cats, sizeof(p->cats), ev->f);
		CopyFit(p->deps, sizeof(p->deps), ev->g);
		CopyFit(p->updated, sizeof(p->updated), ev->h);
		p->downloads = ev->n0;
		p->size = ev->n1;
		p->rating = ev->i0;
		p->official = ev->flag;
		p->restart = ev->flag2;
		s_nPkgsNext++;
		return;
	}

	if (ev->kind == EV_MOD && s_op == OP_INSTALLED)
	{
		if (s_nInstNext >= kMaxMods)
			return;

		Inst_t* m = &s_instNext[s_nInstNext];
		memset(m, 0, sizeof(*m));
		CopyFit(m->id, sizeof(m->id), ev->a);
		CopyFit(m->name, sizeof(m->name), ev->b);
		CopyFit(m->version, sizeof(m->version), ev->c);
		CopyFit(m->catalog, sizeof(m->catalog), ev->d);
		CopyFit(m->folder, sizeof(m->folder), ev->e);
		m->enabled = ev->flag;
		m->update = ev->i0 != 0;
		m->verified = ev->flag2;
		m->revoked = ev->flag3;
		s_nInstNext++;
		return;
	}

	if (ev->kind == EV_STEP && s_op == OP_PLAN)
	{
		if (s_nSteps >= kMaxSteps)
			return;

		CopyFit(s_steps[s_nSteps].pin, sizeof(s_steps[s_nSteps].pin), ev->a);
		CopyFit(s_steps[s_nSteps].action, sizeof(s_steps[s_nSteps].action), ev->b);
		s_steps[s_nSteps].size = ev->n0;
		s_steps[s_nSteps].restart = ev->flag;
		s_nSteps++;
		return;
	}

	if (ev->kind == EV_PLAN && s_op == OP_PLAN)
	{
		CopyFit(s_digest, sizeof(s_digest), ev->a);
		return;
	}

	if (ev->kind == EV_STAGED && s_op == OP_STAGE)
	{
		if (s_nStagedPkgs >= kMaxSteps)
			return;

		Staged_t* p = &s_stagedPkgs[s_nStagedPkgs];
		CopyFit(p->pin, sizeof(p->pin), ev->a);
		CopyFit(p->id, sizeof(p->id), ev->b);
		CopyFit(p->folder, sizeof(p->folder), ev->e);
		s_nStagedPkgs++;
		return;
	}

	if (ev->kind == EV_PROGRESS)
	{
		CopyFit(s_progPin, sizeof(s_progPin), ev->a);
		CopyFit(s_progPhase, sizeof(s_progPhase), ev->b);
		s_progDone = ev->n0;
		s_progTotal = ev->n1;
		s_bProg = true;
		return;
	}

	if (ev->kind == EV_DONE)
	{
		s_sawDone = true;
		s_doneOk = ev->flag;
		CopyFit(s_doneCode, sizeof(s_doneCode), ev->a);
		CopyFit(s_doneMsg, sizeof(s_doneMsg), ev->b);
	}
}

static void Drain(void)
{
	EnsureLock();
	static Ev_t s_local[kMaxEvents];
	EnterCriticalSection(&s_lock);
	const int n = s_qCount;
	memcpy(s_local, s_q, (size_t)n * sizeof(Ev_t));
	s_qCount = 0;
	LeaveCriticalSection(&s_lock);

	for (int i = 0; i < n; ++i)
		ApplyEv(&s_local[i]);
}

static void RefreshLive(void)
{
	s_nLive = 0;
	CModSystem* const pSys = ModSystem();
	pSys->LockModList();
	const CUtlVector<CModSystem::ModInstance_t*>& list = pSys->GetModList();
	int nSafety = 0;
	FOR_EACH_VEC(list, i)
	{
		if (++nSafety > kMaxMods)
			break;

		CModSystem::ModInstance_t* const pMod = list[i];
		if (!pMod || s_nLive >= kMaxMods)
			break;
		if (!CopyFit(s_live[s_nLive].id, sizeof(s_live[s_nLive].id), pMod->id.String()))
			continue;
		if (!ModIdOk(s_live[s_nLive].id))
			continue;

		s_live[s_nLive].name[0] = '\0';
		s_live[s_nLive].version[0] = '\0';
		if (!CopyFit(s_live[s_nLive].name, sizeof(s_live[s_nLive].name), pMod->name.String()))
			CopyFit(s_live[s_nLive].name, sizeof(s_live[s_nLive].name), s_live[s_nLive].id);
		CopyFit(s_live[s_nLive].version, sizeof(s_live[s_nLive].version), pMod->version.String());
		Sanitize(s_live[s_nLive].name);
		Sanitize(s_live[s_nLive].version);
		s_live[s_nLive].enabled = pMod->userEnabled;
		s_nLive++;
	}
	pSys->UnlockModList();

	if (!s_bDirty)
	{
		memcpy(s_staged, s_live, sizeof(s_live));
		s_nStaged = s_nLive;
	}
}

static const Live_t* FindLive(const char* id)
{
	for (int i = 0; i < s_nLive; ++i)
	{
		if (V_stricmp(s_live[i].id, id) == 0)
			return &s_live[i];
	}

	return nullptr;
}

static bool FindLiveIn(const Live_t* rows, int n, const char* id)
{
	for (int i = 0; i < n; ++i)
	{
		if (V_stricmp(rows[i].id, id) == 0)
			return true;
	}

	return false;
}

static bool StagedDiffers(void)
{
	RefreshLive();
	if (!s_bDirty)
		return false;
	if (s_nStaged != s_nLive)
		return true;

	for (int i = 0; i < s_nStaged; ++i)
	{
		if (V_stricmp(s_staged[i].id, s_live[i].id) != 0 || s_staged[i].enabled != s_live[i].enabled)
			return true;
	}

	return false;
}

// "mods/<folder>/" of a loaded mod, by id.
static bool LiveFolderOf(const char* id, char* folder, size_t cap)
{
	folder[0] = '\0';
	bool bFound = false;
	CModSystem* const pSys = ModSystem();
	pSys->LockModList();
	FOR_EACH_VEC(pSys->GetModList(), i)
	{
		const CModSystem::ModInstance_t* const pMod = pSys->GetModList()[i];
		if (!pMod || V_stricmp(pMod->id.String(), id) != 0)
			continue;

		const char* const base = pMod->basePath.String();
		const size_t nPrefix = sizeof(MOD_BASE_DIRECTORY);
		if (V_strnicmp(base, MOD_BASE_DIRECTORY "/", nPrefix))
			break;

		char leaf[160];
		if (!CopyFit(leaf, sizeof(leaf), base + nPrefix))
			break;
		V_StripTrailingSlash(leaf);
		if (FolderOk(leaf) && CopyFit(folder, cap, leaf))
			bFound = true;
		break;
	}
	pSys->UnlockModList();
	return bFound;
}

//-----------------------------------------------------------------------------
// Journal: what the player approved, waiting until nothing holds the folders.
//-----------------------------------------------------------------------------
static bool R5fPath(const wchar_t* leaf, wchar_t* out, size_t cap)
{
	if (!ResolveRoot())
		return false;

	wchar_t dir[MAX_PATH];
	if (swprintf_s(dir, L"%s\\.r5f", s_wszRoot) < 0)
		return false;

	const DWORD dirAttr = GetFileAttributesW(dir);
	if (dirAttr != INVALID_FILE_ATTRIBUTES && (dirAttr & FILE_ATTRIBUTE_REPARSE_POINT))
		return false;
	if (dirAttr == INVALID_FILE_ATTRIBUTES && !CreateDirectoryW(dir, nullptr))
		return false;

	if (swprintf_s(out, cap, L"%s\\%s", dir, leaf) < 0)
		return false;

	const DWORD attr = GetFileAttributesW(out);
	return attr == INVALID_FILE_ATTRIBUTES || !(attr & FILE_ATTRIBUTE_REPARSE_POINT);
}

static bool WriteFileAtomic(const wchar_t* path, const char* data, size_t n)
{
	wchar_t tmp[MAX_PATH];
	if (swprintf_s(tmp, L"%s.tmp", path) < 0)
		return false;

	HANDLE h = CreateFileW(tmp, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
	if (h == INVALID_HANDLE_VALUE)
		return false;

	DWORD wrote = 0;
	const BOOL ok = WriteFile(h, data, (DWORD)n, &wrote, nullptr) && FlushFileBuffers(h);
	CloseHandle(h);
	if (!ok || wrote != n)
	{
		DeleteFileW(tmp);
		return false;
	}

	return MoveFileExW(tmp, path, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != FALSE;
}

static bool SaveJournal(void)
{
	wchar_t path[MAX_PATH];
	if (!R5fPath(L"mods_apply.json", path, MAX_PATH))
		return false;

	if (s_journal.nOps == 0 && !s_journal.hasList)
	{
		DeleteFileW(path);
		return true;
	}

	static char s_body[64 * 1024];
	size_t used = 0;
	auto put = [&](const char* fmt, ...) -> bool
	{
		va_list ap;
		va_start(ap, fmt);
		const int n = V_vsnprintf(s_body + used, sizeof(s_body) - used, fmt, ap);
		va_end(ap);
		if (n < 0 || (size_t)n >= sizeof(s_body) - used)
			return false;
		used += (size_t)n;
		return true;
	};

	bool ok = put("{\"v\":1,\"restart\":%s,\"ops\":[", s_jState == J_RESTART ? "true" : "false");
	for (int i = 0; ok && i < s_journal.nOps; ++i)
	{
		const JOp_t& op = s_journal.ops[i];
		ok = put("%s{\"op\":\"%s\",\"folder\":\"%s\",\"id\":\"%s\"}", i ? "," : "",
			op.kind == JOP_INSTALL ? "install" : "uninstall", op.folder, op.id);
	}
	ok = ok && put("]");
	if (ok && s_journal.hasList)
	{
		ok = put(",\"mods\":[");
		for (int i = 0; ok && i < s_journal.nIds; ++i)
			ok = put("%s{\"id\":\"%s\",\"enabled\":%s}", i ? "," : "", s_journal.ids[i], s_journal.enabled[i] ? "true" : "false");
		ok = ok && put("]");
	}
	ok = ok && put("}");

	if (!ok || !WriteFileAtomic(path, s_body, used))
	{
		Warning(eDLL_T::CLIENT, "[MODS] journal write failed\n");
		return false;
	}

	return true;
}

static bool s_bJournalLoaded = false;

static bool LoadJournal(void)
{
	s_bJournalLoaded = true;
	memset(&s_journal, 0, sizeof(s_journal));
	s_jState = J_NONE;

	wchar_t path[MAX_PATH];
	if (!R5fPath(L"mods_apply.json", path, MAX_PATH))
		return false;

	HANDLE h = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
		FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
	if (h == INVALID_HANDLE_VALUE)
		return true;

	static char s_body[kJournalCap + 1];
	DWORD got = 0;
	const DWORD size = GetFileSize(h, nullptr);
	const BOOL ok = size != INVALID_FILE_SIZE && size > 0 && size <= kJournalCap
		&& ReadFile(h, s_body, size, &got, nullptr) && got == size;
	CloseHandle(h);
	if (!ok)
	{
		Warning(eDLL_T::CLIENT, "[MODS] journal unreadable; dropped\n");
		DeleteFileW(path);
		return false;
	}
	s_body[got] = '\0';

	rapidjson::Document doc;
	doc.Parse(s_body);
	if (doc.HasParseError() || !doc.IsObject() || !doc.HasMember("v") || !doc["v"].IsInt() || doc["v"].GetInt() != 1
		|| !doc.HasMember("ops") || !doc["ops"].IsArray())
	{
		Warning(eDLL_T::CLIENT, "[MODS] journal malformed; dropped\n");
		DeleteFileW(path);
		return false;
	}

	const rapidjson::Value& ops = doc["ops"];
	for (rapidjson::SizeType i = 0; i < ops.Size() && s_journal.nOps < kMaxOps; ++i)
	{
		const rapidjson::Value& o = ops[i];
		if (!o.IsObject())
			continue;

		JOp_t op;
		memset(&op, 0, sizeof(op));
		char kind[16];
		if (!JStr(o, "op", kind, sizeof(kind), true) || !JStr(o, "folder", op.folder, sizeof(op.folder), true)
			|| !JStr(o, "id", op.id, sizeof(op.id), true) || !ModIdOk(op.id))
			continue;

		if (!V_strcmp(kind, "install") && RootOk(op.folder))
			op.kind = JOP_INSTALL;
		else if (!V_strcmp(kind, "uninstall") && FolderOk(op.folder))
			op.kind = JOP_UNINSTALL;
		else
			continue;

		s_journal.ops[s_journal.nOps++] = op;
	}

	if (doc.HasMember("mods") && doc["mods"].IsArray())
	{
		const rapidjson::Value& mods = doc["mods"];
		for (rapidjson::SizeType i = 0; i < mods.Size() && s_journal.nIds < kMaxMods; ++i)
		{
			const rapidjson::Value& m = mods[i];
			char id[40];
			if (!m.IsObject() || !JStr(m, "id", id, sizeof(id), true) || !ModIdOk(id)
				|| !m.HasMember("enabled") || !m["enabled"].IsBool())
				continue;

			CopyFit(s_journal.ids[s_journal.nIds], sizeof(s_journal.ids[0]), id);
			s_journal.enabled[s_journal.nIds] = m["enabled"].GetBool();
			s_journal.nIds++;
		}
		s_journal.hasList = true;
	}

	if (s_journal.nOps > 0 || s_journal.hasList)
		s_jState = doc.HasMember("restart") && doc["restart"].IsBool() && doc["restart"].GetBool() ? J_RESTART : J_SESSION;

	return true;
}

static void JournalAddOp(int kind, const char* folder, const char* id)
{
	for (int i = 0; i < s_journal.nOps; ++i)
	{
		if (!V_stricmp(s_journal.ops[i].folder, folder))
		{
			s_journal.ops[i].kind = kind;
			CopyFit(s_journal.ops[i].id, sizeof(s_journal.ops[i].id), id);
			s_journal.ops[i].logged = false;
			return;
		}
	}

	if (s_journal.nOps >= kMaxOps)
	{
		Warning(eDLL_T::CLIENT, "[MODS] journal full; change dropped\n");
		return;
	}

	JOp_t& op = s_journal.ops[s_journal.nOps++];
	memset(&op, 0, sizeof(op));
	op.kind = kind;
	CopyFit(op.folder, sizeof(op.folder), folder);
	CopyFit(op.id, sizeof(op.id), id);
}

static bool InstanceNeedsRestart(CModSystem::ModInstance_t* mod, char* why, size_t cap)
{
	return mod && mod->NeedsRestart(why, cap);
}

// Live instance at mods/<folder>/, judged under the list lock.
static bool LiveNeedsRestart(const char* folder, char* why, size_t cap)
{
	char base[192];
	if (V_snprintf(base, sizeof(base), MOD_BASE_DIRECTORY "/%s/", folder) <= 0)
		return true;

	bool bNeeds = false;
	CModSystem* const pSys = ModSystem();
	pSys->LockModList();
	FOR_EACH_VEC(pSys->GetModList(), i)
	{
		CModSystem::ModInstance_t* const pMod = pSys->GetModList()[i];
		if (pMod && !V_stricmp(pMod->basePath.String(), base))
		{
			bNeeds = InstanceNeedsRestart(pMod, why, cap);
			break;
		}
	}
	pSys->UnlockModList();
	return bNeeds;
}

static CModSystem::ModInstance_t* ProbeFolder(const char* container, const char* folder, bool bProbe)
{
	char base[192];
	if (V_snprintf(base, sizeof(base), "%s/%s", container, folder) <= 0)
		return nullptr;

	CModSystem::ModInstance_t* const mod = new CModSystem::ModInstance_t(ModSystem(), base, bProbe);
	if (!mod->IsLoaded())
	{
		delete mod;
		return nullptr;
	}

	return mod;
}

static bool ModNeedsRestartById(const char* id, char* why, size_t cap)
{
	char folder[140];
	if (!LiveFolderOf(id, folder, sizeof(folder)))
		return false;

	return LiveNeedsRestart(folder, why, cap);
}

// One approval is one batch; if any part of the pending set only takes effect at
// start, all of it waits for the start, so mods never run half-updated.
static void ClassifyJournal(void)
{
	if (s_journal.nOps == 0 && !s_journal.hasList)
	{
		s_jState = J_NONE;
		return;
	}

	if (s_jState == J_RESTART)
		return;

	char why[64];
	why[0] = '\0';
	bool bRestart = false;
	for (int i = 0; i < s_journal.nOps && !bRestart; ++i)
	{
		const JOp_t& op = s_journal.ops[i];
		if (LiveNeedsRestart(op.folder, why, sizeof(why)))
		{
			bRestart = true;
			break;
		}

		if (op.kind == JOP_INSTALL)
		{
			CModSystem::ModInstance_t* const probe = ProbeFolder(MOD_STAGED_DIRECTORY, op.folder, true);
			if (!probe)
			{
				V_strncpy(why, "unchecked download", sizeof(why));
				bRestart = true;
				break;
			}

			bRestart = InstanceNeedsRestart(probe, why, sizeof(why));
			delete probe;
		}
	}

	if (!bRestart && s_journal.hasList)
	{
		RefreshLive();
		for (int i = 0; i < s_journal.nIds && !bRestart; ++i)
		{
			const Live_t* const live = FindLive(s_journal.ids[i]);
			const bool bMoved = i >= s_nLive || V_stricmp(s_live[i].id, s_journal.ids[i]) != 0;
			if (live && live->enabled == s_journal.enabled[i] && !bMoved)
				continue;

			bRestart = ModNeedsRestartById(s_journal.ids[i], why, sizeof(why));
		}
	}

	s_jState = bRestart ? J_RESTART : J_SESSION;
	Warning(eDLL_T::CLIENT, "[MODS] pending %d change(s)%s; applies %s%s%s\n",
		s_journal.nOps, s_journal.hasList ? " + mod list" : "",
		bRestart ? "at next start (" : "between sessions", bRestart ? why : "", bRestart ? ")" : "");
}

static bool EnsureDir(const wchar_t* dir)
{
	const DWORD attr = GetFileAttributesW(dir);
	if (attr == INVALID_FILE_ATTRIBUTES)
		return CreateDirectoryW(dir, nullptr) != FALSE;

	return (attr & FILE_ATTRIBUTE_DIRECTORY) && !(attr & FILE_ATTRIBUTE_REPARSE_POINT);
}

// Links are removed as links, never followed: a junction inside a mod must not
// take anything outside the trash folder with it.
static void DeleteTreeNoFollow(const wchar_t* dir, int depth)
{
	if (depth > 16)
		return;

	wchar_t glob[MAX_PATH];
	if (swprintf_s(glob, L"%s\\*", dir) < 0)
		return;

	WIN32_FIND_DATAW fd;
	const HANDLE hFind = FindFirstFileExW(glob, FindExInfoBasic, &fd, FindExSearchNameMatch, nullptr, 0);
	if (hFind != INVALID_HANDLE_VALUE)
	{
		int nSafety = 0;
		do
		{
			if (!wcscmp(fd.cFileName, L".") || !wcscmp(fd.cFileName, L".."))
				continue;
			if (++nSafety > 20000)
				break;

			wchar_t child[MAX_PATH];
			if (swprintf_s(child, L"%s\\%s", dir, fd.cFileName) < 0)
				continue;

			if (fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)
			{
				if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
					RemoveDirectoryW(child);
				else
					DeleteFileW(child);
				continue;
			}

			if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
			{
				DeleteTreeNoFollow(child, depth + 1);
				continue;
			}

			if (fd.dwFileAttributes & FILE_ATTRIBUTE_READONLY)
				SetFileAttributesW(child, FILE_ATTRIBUTE_NORMAL);
			DeleteFileW(child);
		} while (FindNextFileW(hFind, &fd));
		FindClose(hFind);
	}

	RemoveDirectoryW(dir);
}

static bool TrashDir(wchar_t* out, size_t cap)
{
	wchar_t trash[MAX_PATH];
	return R5fPath(L"trash", trash, MAX_PATH) && EnsureDir(trash) && swprintf_s(out, cap, L"%s", trash) >= 0;
}

static void EmptyTrash(void)
{
	wchar_t trash[MAX_PATH];
	if (!R5fPath(L"trash", trash, MAX_PATH) || !RegularDir(trash))
		return;

	wchar_t glob[MAX_PATH];
	if (swprintf_s(glob, L"%s\\*", trash) < 0)
		return;

	WIN32_FIND_DATAW fd;
	const HANDLE hFind = FindFirstFileExW(glob, FindExInfoBasic, &fd, FindExSearchNameMatch, nullptr, 0);
	if (hFind == INVALID_HANDLE_VALUE)
		return;

	int nSafety = 0;
	do
	{
		if (!wcscmp(fd.cFileName, L".") || !wcscmp(fd.cFileName, L".."))
			continue;
		if (++nSafety > 256)
			break;

		wchar_t child[MAX_PATH];
		if (swprintf_s(child, L"%s\\%s", trash, fd.cFileName) < 0)
			continue;

		if (fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)
			RemoveDirectoryW(child);
		else if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
			DeleteTreeNoFollow(child, 0);
		else
			DeleteFileW(child);
	} while (FindNextFileW(hFind, &fd));
	FindClose(hFind);
}

static DWORD WINAPI TrashProc(LPVOID)
{
	EmptyTrash();
	InterlockedExchange(&s_trashBusy, 0);
	return 0;
}

// A big mod is thousands of files; deleting them must not stall a frame.
static void EmptyTrashAsync(void)
{
	if (InterlockedCompareExchange(&s_trashBusy, 1, 0) != 0)
		return;

	const HANDLE h = CreateThread(nullptr, 0, TrashProc, nullptr, 0, nullptr);
	if (!h)
	{
		InterlockedExchange(&s_trashBusy, 0);
		return;
	}

	CloseHandle(h);
}

static bool MoveToTrash(const wchar_t* src, const char* folder, wchar_t* trashOut, size_t cap)
{
	wchar_t trash[MAX_PATH];
	if (!TrashDir(trash, MAX_PATH))
		return false;

	if (swprintf_s(trashOut, cap, L"%s\\%hs.%llu", trash, folder, GetTickCount64()) < 0)
		return false;

	return MoveFileExW(src, trashOut, 0) != FALSE;
}

static int ApplyInstall(JOp_t* op, CUtlVector<CUtlString>& touched)
{
	wchar_t src[MAX_PATH];
	wchar_t dst[MAX_PATH];
	wchar_t mods[MAX_PATH];
	if (swprintf_s(src, L"%s\\.r5f\\staged\\%hs", s_wszRoot, op->folder) < 0
		|| swprintf_s(mods, L"%s\\mods", s_wszRoot) < 0
		|| swprintf_s(dst, L"%s\\%hs", mods, op->folder) < 0)
		return AR_DROPPED;

	wchar_t staged[MAX_PATH];
	if (!R5fPath(L"staged", staged, MAX_PATH) || !RegularDir(staged) || !RegularDir(src))
	{
		Warning(eDLL_T::CLIENT, "[MODS] '%s' has no staged copy; dropped\n", op->folder);
		return AR_DROPPED;
	}

	CModSystem::ModInstance_t* const probe = ProbeFolder(MOD_STAGED_DIRECTORY, op->folder, true);
	const bool bOk = probe && !V_stricmp(probe->id.String(), op->id);
	delete probe;
	if (!bOk)
	{
		Warning(eDLL_T::CLIENT, "[MODS] staged '%s' failed the game's mod checks; dropped\n", op->folder);
		wchar_t junk[MAX_PATH];
		if (MoveToTrash(src, op->folder, junk, MAX_PATH))
			DeleteTreeNoFollow(junk, 0);
		return AR_DROPPED;
	}

	if (!EnsureDir(mods))
		return AR_DROPPED;

	wchar_t old[MAX_PATH];
	old[0] = L'\0';
	const DWORD attr = GetFileAttributesW(dst);
	if (attr != INVALID_FILE_ATTRIBUTES)
	{
		if (attr & FILE_ATTRIBUTE_REPARSE_POINT)
		{
			Warning(eDLL_T::CLIENT, "[MODS] mods/%s is a link; refused\n", op->folder);
			return AR_DROPPED;
		}
		if (!MoveToTrash(dst, op->folder, old, MAX_PATH))
			return AR_LOCKED;
	}

	if (!MoveFileExW(src, dst, 0))
	{
		if (old[0] && !MoveFileExW(old, dst, 0))
			Warning(eDLL_T::CLIENT, "[MODS] could not put mods/%s back; it is in .r5f/trash\n", op->folder);
		return AR_LOCKED;
	}

	char base[192];
	V_snprintf(base, sizeof(base), MOD_BASE_DIRECTORY "/%s/", op->folder);
	touched.AddToTail(base);
	Msg(eDLL_T::CLIENT, "[MODS] installed '%s' into mods/%s\n", op->id, op->folder);
	return AR_DONE;
}

static int ApplyUninstall(JOp_t* op, CUtlVector<CUtlString>& touched)
{
	wchar_t dst[MAX_PATH];
	if (swprintf_s(dst, L"%s\\mods\\%hs", s_wszRoot, op->folder) < 0)
		return AR_DROPPED;

	const DWORD attr = GetFileAttributesW(dst);
	if (attr == INVALID_FILE_ATTRIBUTES)
		return AR_DONE;
	if (!(attr & FILE_ATTRIBUTE_DIRECTORY) || (attr & FILE_ATTRIBUTE_REPARSE_POINT))
		return AR_DROPPED;

	CModSystem::ModInstance_t* const probe = ProbeFolder(MOD_BASE_DIRECTORY, op->folder, false);
	const bool bSame = probe && !V_stricmp(probe->id.String(), op->id);
	delete probe;
	if (!bSame)
	{
		Warning(eDLL_T::CLIENT, "[MODS] mods/%s no longer holds '%s'; uninstall dropped\n", op->folder, op->id);
		return AR_DROPPED;
	}

	wchar_t old[MAX_PATH];
	if (!MoveToTrash(dst, op->folder, old, MAX_PATH))
		return AR_LOCKED;

	char base[192];
	V_snprintf(base, sizeof(base), MOD_BASE_DIRECTORY "/%s/", op->folder);
	touched.AddToTail(base);
	Msg(eDLL_T::CLIENT, "[MODS] uninstalled '%s' (mods/%s)\n", op->id, op->folder);
	return AR_DONE;
}

static bool WriteJournalList(void)
{
	if (!s_journal.hasList || s_journal.nIds <= 0)
		return true;

	const char* ids[kMaxMods];
	for (int i = 0; i < s_journal.nIds; ++i)
		ids[i] = s_journal.ids[i];

	return ModSystem()->WriteStatusListRaw(ids, s_journal.enabled, s_journal.nIds);
}

// Main thread only. bBoot: before CModSystem::Init, nothing loaded yet.
static void ApplyJournal(bool bBoot)
{
	if (!ResolveRoot())
		return;

	CUtlVector<CUtlString> touched;
	int nLocked = 0;
	int nKeep = 0;
	for (int i = 0; i < s_journal.nOps; ++i)
	{
		JOp_t op = s_journal.ops[i];
		const int r = op.kind == JOP_INSTALL ? ApplyInstall(&op, touched) : ApplyUninstall(&op, touched);
		if (r == AR_LOCKED)
		{
			++nLocked;
			if (!op.logged)
				Warning(eDLL_T::CLIENT, "[MODS] mods/%s is in use; retrying later\n", op.folder);
			op.logged = true;
			s_journal.ops[nKeep++] = op;
		}
	}
	s_journal.nOps = nKeep;

	bool bListWritten = false;
	if (s_journal.hasList && nLocked == 0)
	{
		if (WriteJournalList())
		{
			s_journal.hasList = false;
			s_journal.nIds = 0;
			bListWritten = true;
		}
		else
		{
			Warning(eDLL_T::CLIENT, "[MODS] mods.vdf write failed; retrying later\n");
		}
	}

	const bool bChanged = touched.Count() > 0 || bListWritten;
	if (!bBoot && bChanged)
	{
		ModSystem()->Rescan(touched);
		Mod_InitiateUserLevelModPaksReprocess();
		s_bDirty = false;
		RefreshLive();
		s_bInstFromTool = false;
		s_bWantInstalled = true;
	}

	if (s_journal.nOps == 0 && !s_journal.hasList)
		s_jState = J_NONE;

	if (bChanged || bBoot)
	{
		SaveJournal();
		if (bBoot)
			EmptyTrash();
		else
			EmptyTrashAsync();
	}
}

static bool SessionWindowOpen(void)
{
	if (!g_pClientState || g_pClientState->m_nSignonState != SIGNONSTATE::SIGNONSTATE_NONE)
		return false;

	return !LocalLobby_HoldsServer();
}

static void TryApplySession(const char* pszWhen)
{
	if (s_jState != J_SESSION || s_busy || InterlockedCompareExchange(&s_confirm.open, 0, 0))
		return;

	const unsigned long long now = GetTickCount64();
	if (now < s_jNextTry)
		return;
	s_jNextTry = now + kRetryMs;

	Msg(eDLL_T::CLIENT, "[MODS] applying pending changes (%s)\n", pszWhen);
	ApplyJournal(false);
}

//-----------------------------------------------------------------------------
// Confirm modal. The ImGui side only draws and posts a decision; the main
// thread owns every piece of state below.
//-----------------------------------------------------------------------------
static void FormatSize(char* dst, size_t cap, long long bytes)
{
	if (bytes <= 0)
		V_snprintf(dst, cap, "-");
	else if (bytes < 1024ll * 1024ll)
		V_snprintf(dst, cap, "%lld KB", (bytes + 1023) / 1024);
	else
		V_snprintf(dst, cap, "%.1f MB", (double)bytes / (1024.0 * 1024.0));
}

static void AddLine(const char* text)
{
	if (s_confirm.nLines >= 72)
		return;

	if (!CopyFit(s_confirm.lines[s_confirm.nLines], sizeof(s_confirm.lines[0]), text))
	{
		s_confirm.lines[s_confirm.nLines][0] = '\0';
		return;
	}

	s_confirm.nLines++;
}

static void LatchInput(void)
{
	if (!InterlockedCompareExchange(&s_confirm.open, 0, 0))
	{
		if (s_bInputLatched)
		{
			s_Surface.SetActive(false);
			ResetInput();
			s_bInputLatched = false;
		}
		return;
	}

	if (!s_Surface.IsActivated())
	{
		s_Surface.SetActive(true);
		ResetInput();
		s_bInputLatched = true;
	}
}

static void CloseConfirm(void)
{
	InterlockedExchange(&s_confirm.open, 0);
	InterlockedExchange(&s_approveReq, 0);
	InterlockedExchange(&s_cancelReq, 0);
	LatchInput();
}

static void OpenConfirm(void)
{
	s_confirm.popupOpened = false;
	s_confirm.openedTick = GetTickCount64();
	s_confirm.doMods = StagedDiffers();
	s_confirm.nIds = 0;
	if (s_confirm.doMods)
	{
		s_confirm.nIds = s_nStaged;
		for (int i = 0; i < s_nStaged && i < kMaxMods; ++i)
		{
			CopyFit(s_confirm.ids[i], sizeof(s_confirm.ids[i]), s_staged[i].id);
			s_confirm.enabled[i] = s_staged[i].enabled;
		}
	}

	s_confirm.nLines = 0;
	s_confirm.nRows = 0;
	long long download = 0;
	int nNew = 0;
	s_confirm.doInstall = false;
	for (int i = 0; i < s_nSteps && s_confirm.nRows < kMaxSteps; ++i)
	{
		if (strcmp(s_steps[i].action, "keep") == 0)
			continue;

		const int r = s_confirm.nRows++;
		CopyFit(s_confirm.rowAction[r], sizeof(s_confirm.rowAction[r]), strcmp(s_steps[i].action, "update") == 0 ? "UPDATE" : "INSTALL");
		CopyFit(s_confirm.rowPin[r], sizeof(s_confirm.rowPin[r]), s_steps[i].pin);
		FormatSize(s_confirm.rowSize[r], sizeof(s_confirm.rowSize[r]), s_steps[i].size);
		CopyFit(s_confirm.rowNote[r], sizeof(s_confirm.rowNote[r]), s_steps[i].restart
			? "verified by R5Flowstate review, needs a restart" : "verified by R5Flowstate review");
		s_confirm.doInstall = true;
		download += s_steps[i].size;
		++nNew;
	}

	s_confirm.total[0] = '\0';
	if (s_confirm.doInstall)
	{
		FormatSize(s_confirm.total, sizeof(s_confirm.total), download);
		if (nNew == 1)
			CopyFit(s_confirm.title, sizeof(s_confirm.title), "Install 1 mod?");
		else
			V_snprintf(s_confirm.title, sizeof(s_confirm.title), "Install %d mods?", nNew);
		CopyFit(s_confirm.approve, sizeof(s_confirm.approve), "INSTALL");
	}
	else if (s_confirm.doUninstall)
	{
		V_snprintf(s_confirm.title, sizeof(s_confirm.title), "Uninstall %s?", s_confirm.uninstallId);
		CopyFit(s_confirm.approve, sizeof(s_confirm.approve), "UNINSTALL");
	}
	else
	{
		CopyFit(s_confirm.title, sizeof(s_confirm.title), "Apply mod changes?");
		CopyFit(s_confirm.approve, sizeof(s_confirm.approve), "APPLY");
	}

	if (s_confirm.doMods)
	{
		bool bOrder = s_nStaged != s_nLive;
		for (int i = 0; i < s_nStaged; ++i)
		{
			if (!bOrder && V_stricmp(s_staged[i].id, s_live[i].id) != 0)
				bOrder = true;

			const Live_t* live = FindLive(s_staged[i].id);
			const bool was = live ? live->enabled : s_staged[i].enabled;
			if (was == s_staged[i].enabled)
				continue;

			char line[180];
			V_snprintf(line, sizeof(line), "%s %s", s_staged[i].enabled ? "Enable" : "Disable",
				s_staged[i].name[0] ? s_staged[i].name : s_staged[i].id);
			AddLine(line);
		}

		if (bOrder)
			AddLine("Change the load order");
	}

	CopyFit(s_confirm.digest, sizeof(s_confirm.digest), s_digest);
	InterlockedExchange(&s_approveReq, 0);
	InterlockedExchange(&s_cancelReq, 0);
	MemoryBarrier();
	InterlockedExchange(&s_confirm.open, 1);
	Warning(eDLL_T::CLIENT, "[MODS] confirm open\n");
	LatchInput();
}

static void JournalFromConfirm(void)
{
	if (s_pendingUninstall)
	{
		char folder[140];
		if (LiveFolderOf(s_confirm.uninstallId, folder, sizeof(folder)))
			JournalAddOp(JOP_UNINSTALL, folder, s_confirm.uninstallId);
		else
			Warning(eDLL_T::CLIENT, "[MODS] uninstall: '%s' has no folder under mods/\n", s_confirm.uninstallId);
	}

	if (s_pendingList && s_confirm.nIds > 0)
	{
		s_journal.hasList = true;
		s_journal.nIds = s_confirm.nIds;
		for (int i = 0; i < s_confirm.nIds; ++i)
		{
			CopyFit(s_journal.ids[i], sizeof(s_journal.ids[i]), s_confirm.ids[i]);
			s_journal.enabled[i] = s_confirm.enabled[i];
		}
	}

	s_pendingUninstall = false;
	s_pendingList = false;
	ClassifyJournal();
	SaveJournal();
	s_bDirty = false;
}

static bool SpawnOp(int op, unsigned timeoutMs)
{
	if (!ToolAvailable())
	{
		NoteNoTool();
		return false;
	}

	s_op = op;
	s_bProg = false;
	if (op == OP_CATALOG)
	{
		s_nPkgsNext = 0;
		s_bLoggedPkgDrop = false;
	}
	else if (op == OP_INSTALLED)
	{
		s_nInstNext = 0;
	}
	else if (op == OP_PLAN)
	{
		s_nSteps = 0;
		s_digest[0] = '\0';
	}
	else if (op == OP_STAGE)
	{
		s_nStagedPkgs = 0;
	}

	Msg(eDLL_T::CLIENT, "[MODS] tool op %d\n", op);
	if (SpawnCaptured(timeoutMs))
		return true;

	s_op = OP_NONE;
	SetError(s_bToolMismatch
		? "r5f-modtool.exe failed its check. Repair the game files with the launcher."
		: "The mod tool could not start.");
	return false;
}

static bool SpawnStage(void)
{
	if (!Hex64(s_confirm.digest) || s_confirm.nRoots <= 0)
		return false;
	if (!BeginCmd(L"stage") || !AppendW(L" --digest ") || !AppendAscii(s_confirm.digest))
		return false;

	for (int i = 0; i < s_confirm.nRoots; ++i)
	{
		if (!RootOk(s_confirm.roots[i]) || !AppendW(L" --root ") || !AppendAscii(s_confirm.roots[i]))
			return false;
	}

	return SpawnOp(OP_STAGE, kStageTimeoutMs);
}

// A staged event is trusted only for a pin the player approved, under the folder
// that pin implies, carrying the id the catalog rule implies.
static bool StagedMatchesPlan(void)
{
	int nWant = 0;
	for (int i = 0; i < s_nSteps; ++i)
	{
		if (strcmp(s_steps[i].action, "keep") != 0)
			++nWant;
	}
	if (nWant != s_nStagedPkgs)
		return false;

	for (int i = 0; i < s_nStagedPkgs; ++i)
	{
		const Staged_t& p = s_stagedPkgs[i];
		bool bApproved = false;
		for (int j = 0; j < s_nSteps; ++j)
		{
			if (strcmp(s_steps[j].action, "keep") != 0 && !V_strcmp(s_steps[j].pin, p.pin))
			{
				bApproved = true;
				break;
			}
		}

		const size_t nFolder = strlen(p.folder);
		char expectId[160];
		CopyFit(expectId, sizeof(expectId), p.folder);
		char* dash = strchr(expectId, '-');
		if (dash)
			*dash = '.';

		if (!bApproved || V_strncmp(p.pin, p.folder, nFolder) != 0 || p.pin[nFolder] != '-'
			|| V_stricmp(expectId, p.id) != 0)
			return false;
	}

	return true;
}

static void OnOpDone(void)
{
	const bool overflow = InterlockedCompareExchange(&s_qOverflow, 0, 0) != 0;
	const bool timedOut = s_timedOut;
	const bool saw = s_sawDone;
	const bool ok = s_doneOk;
	char msg[300];
	CopyFit(msg, sizeof(msg), s_doneMsg[0] ? s_doneMsg : "failed");

	s_busy = false;
	CloseOpHandles();

	const int op = s_op;
	if (timedOut || overflow || !saw || !ok)
	{
		const char* const why = timedOut ? "The download took too long and was stopped."
			: overflow ? "The mod tool sent too much output and was stopped."
			: !saw ? "The mod tool closed without finishing."
			: CodeMessage(s_doneCode, msg);
		if (op == OP_STAGE)
		{
			s_pendingUninstall = false;
			s_pendingList = false;
			s_jobState = s_bJobCancel ? JOB_CANCELLED : JOB_FAILED;
			CopyFit(s_jobMsg, sizeof(s_jobMsg), s_bJobCancel ? "Cancelled. Your mods were not changed." : why);
			s_bJobCancel = false;
			s_op = OP_NONE;
			Warning(eDLL_T::CLIENT, "[MODS] download %s: %s\n", s_jobState == JOB_CANCELLED ? "cancelled" : "failed", s_jobMsg);
			return;
		}
		SetError(why);
		CopyFit(s_errorCode, sizeof(s_errorCode), saw && !timedOut && !overflow ? s_doneCode : "");
		s_op = OP_NONE;
		return;
	}
	s_op = OP_NONE;

	if (op == OP_CATALOG)
	{
		memcpy(s_pkgs, s_pkgsNext, sizeof(Pkg_t) * (size_t)s_nPkgsNext);
		s_nPkgs = s_nPkgsNext;
		s_bCatalogLoaded = true;
	}

	if (op == OP_INSTALLED)
	{
		memcpy(s_inst, s_instNext, sizeof(Inst_t) * (size_t)s_nInstNext);
		s_nInst = s_nInstNext;
		s_bInstFromTool = true;
	}

	if (op == OP_PLAN)
	{
		if (!Hex64(s_digest) || s_nSteps <= 0)
		{
			SetError("The mod tool returned an empty install plan.");
			s_errorOp = OP_PLAN;
			return;
		}

		OpenConfirm();
	}

	if (op == OP_STAGE)
	{
		if (!StagedMatchesPlan())
		{
			s_pendingUninstall = false;
			s_pendingList = false;
			s_jobState = JOB_FAILED;
			CopyFit(s_jobMsg, sizeof(s_jobMsg), "The downloads did not match what you approved and were discarded.");
			Warning(eDLL_T::CLIENT, "[MODS] download failed: staged set does not match the plan\n");
			return;
		}

		for (int i = 0; i < s_nStagedPkgs; ++i)
			JournalAddOp(JOP_INSTALL, s_stagedPkgs[i].folder, s_stagedPkgs[i].id);
		JournalFromConfirm();
		s_bWantInstalled = true;
		s_jobState = JOB_DONE;
		s_jobMsg[0] = '\0';
	}

	s_state = ST_IDLE;
	s_error[0] = '\0';
	s_errorCode[0] = '\0';
}

static void ConfirmApprove(void)
{
	Warning(eDLL_T::CLIENT, "[MODS] confirm approved\n");
	const bool bInstall = s_confirm.doInstall;
	s_pendingUninstall = s_confirm.doUninstall;
	s_pendingList = s_confirm.doMods;
	CloseConfirm();

	if (!s_bJournalLoaded)
		LoadJournal();

	if (!bInstall)
	{
		JournalFromConfirm();
		return;
	}

	if (!ToolAvailable())
	{
		NoteNoTool();
		s_pendingUninstall = false;
		s_pendingList = false;
		return;
	}

	s_nJobSteps = 0;
	for (int i = 0; i < s_nSteps && s_nJobSteps < kMaxSteps; ++i)
	{
		if (strcmp(s_steps[i].action, "keep") != 0)
			s_jobSteps[s_nJobSteps++] = s_steps[i];
	}
	s_nJobRoots = s_confirm.nRoots;
	for (int i = 0; i < s_confirm.nRoots; ++i)
		CopyFit(s_jobRoots[i], sizeof(s_jobRoots[i]), s_confirm.roots[i]);
	s_bJobCancel = false;
	s_jobMsg[0] = '\0';
	s_jobState = JOB_RUNNING;

	if (!SpawnStage())
	{
		s_pendingUninstall = false;
		s_pendingList = false;
		s_jobState = JOB_FAILED;
		CopyFit(s_jobMsg, sizeof(s_jobMsg), "The download could not start.");
	}
}

static void ConfirmCancel(void)
{
	Warning(eDLL_T::CLIENT, "[MODS] confirm cancelled\n");
	CloseConfirm();
}

// Refreshes only read; script may ask any time and they run one after another.
static bool StartPlan(char (*roots)[140], int n)
{
	if (!BeginCmd(L"plan"))
		return false;

	for (int i = 0; i < n; ++i)
	{
		if (!AppendW(L" --root ") || !AppendAscii(roots[i]))
			return false;
		CopyFit(s_confirm.roots[i], sizeof(s_confirm.roots[i]), roots[i]);
	}

	s_confirm.nRoots = n;
	s_confirm.doUninstall = false;
	s_confirm.uninstallId[0] = '\0';
	if (s_state == ST_ERROR && s_errorOp == OP_PLAN)
		s_state = ST_IDLE;
	return SpawnOp(OP_PLAN, kOpTimeoutMs);
}

static void RunQueuedRefresh(void)
{
	if (s_busy || InterlockedCompareExchange(&s_confirm.open, 0, 0))
		return;

	if (s_bWantPlan)
	{
		s_bWantPlan = false;
		if (!ToolAvailable())
		{
			NoteNoTool();
			return;
		}
		StartPlan(s_wantRoots, s_nWantRoots);
		return;
	}

	if (!s_bWantCatalog && !s_bWantInstalled)
		return;

	const unsigned long long now = GetTickCount64();
	if (s_lastRefresh != 0 && now - s_lastRefresh < 1000)
		return;

	if (!ToolAvailable())
	{
		s_bWantCatalog = false;
		s_bWantForce = false;
		s_bWantInstalled = false;
		NoteNoTool();
		return;
	}

	s_lastRefresh = now;
	if (s_bWantCatalog)
	{
		const bool force = s_bWantForce;
		s_bWantCatalog = false;
		s_bWantForce = false;
		if (BeginCmd(L"catalog") && (!force || AppendW(L" --refresh")))
			SpawnOp(OP_CATALOG, kOpTimeoutMs);
		return;
	}

	s_bWantInstalled = false;
	if (BeginCmd(L"installed"))
		SpawnOp(OP_INSTALLED, kOpTimeoutMs);
}

static void ModManager_Think(void)
{
	if (InterlockedCompareExchange(&s_confirm.open, 0, 0))
	{
		if (InterlockedExchange(&s_approveReq, 0))
			ConfirmApprove();
		else if (InterlockedExchange(&s_cancelReq, 0))
			ConfirmCancel();
	}

	if (s_busy)
	{
		Drain();
		if (s_hProc && GetTickCount64() > s_deadline)
		{
			s_timedOut = true;
			KillOp();
		}

		if (s_hThread && WaitForSingleObject(s_hThread, 0) == WAIT_OBJECT_0)
		{
			Drain();
			OnOpDone();
		}
	}

	RunQueuedRefresh();
	LatchInput();
}

static void DrawConfirm(void)
{
	if (!InterlockedCompareExchange(&s_confirm.open, 0, 0))
		return;

	ImGui::SetNextWindowPos(ImVec2(0.0f, 0.0f));
	ImGui::SetNextWindowSize(ImVec2(0.0f, 0.0f));
	ImGui::Begin("##ModConfirmHost", nullptr,
		ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoMove);

	if (!s_confirm.popupOpened)
	{
		ImGui::OpenPopup("Mods##ModConfirm");
		s_confirm.popupOpened = true;
	}

	const ImVec2 center = ImGui::GetMainViewport()->GetCenter();
	ImGui::SetNextWindowPos(center, ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
	const ImVec4 white(1.0f, 1.0f, 1.0f, 1.0f);
	const ImVec4 dim(1.0f, 1.0f, 1.0f, 0.62f);
	const ImVec4 accent(1.0f, 0.784f, 0.239f, 1.0f);

	ImGui::PushStyleColor(ImGuiCol_PopupBg, ImVec4(0.106f, 0.114f, 0.133f, 1.0f));
	ImGui::PushStyleColor(ImGuiCol_ModalWindowDimBg, ImVec4(0.0f, 0.0f, 0.0f, 0.65f));
	ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(1.0f, 1.0f, 1.0f, 0.16f));
	ImGui::PushStyleColor(ImGuiCol_Separator, ImVec4(1.0f, 1.0f, 1.0f, 0.10f));
	ImGui::PushStyleColor(ImGuiCol_TableBorderLight, ImVec4(1.0f, 1.0f, 1.0f, 0.10f));
	ImGui::PushStyleColor(ImGuiCol_Text, white);
	ImGui::PushStyleVar(ImGuiStyleVar_PopupRounding, 0.0f);
	ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 0.0f);
	ImGui::PushStyleVar(ImGuiStyleVar_PopupBorderSize, 1.0f);
	ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(32.0f, 28.0f));
	ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(12.0f, 10.0f));
	ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(28.0f, 14.0f));

	ImGui::SetNextWindowSizeConstraints(ImVec2(620.0f, 0.0f), ImVec2(1100.0f, FLT_MAX));
	if (ImGui::BeginPopupModal("Mods##ModConfirm", nullptr,
		ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoMove))
	{
		ImGui::SetWindowFontScale(1.6f);
		ImGui::TextUnformatted(s_confirm.title);
		ImGui::SetWindowFontScale(1.0f);
		ImGui::Spacing();

		const int nRows = s_confirm.nRows < kMaxSteps ? s_confirm.nRows : kMaxSteps;
		if (nRows > 0 && ImGui::BeginTable("##ModConfirmRows", 4, ImGuiTableFlags_BordersInnerH | ImGuiTableFlags_SizingFixedFit))
		{
			ImGui::TableSetupColumn("action", ImGuiTableColumnFlags_WidthFixed, 90.0f);
			ImGui::TableSetupColumn("pin", ImGuiTableColumnFlags_WidthStretch);
			ImGui::TableSetupColumn("note", ImGuiTableColumnFlags_WidthFixed, 320.0f);
			ImGui::TableSetupColumn("size", ImGuiTableColumnFlags_WidthFixed, 90.0f);
			for (int i = 0; i < nRows; ++i)
			{
				ImGui::TableNextRow(ImGuiTableRowFlags_None, 30.0f);
				ImGui::TableNextColumn();
				ImGui::TextColored(s_confirm.rowAction[i][0] == 'U' ? accent : white, "%s", s_confirm.rowAction[i]);
				ImGui::TableNextColumn();
				ImGui::TextUnformatted(s_confirm.rowPin[i]);
				ImGui::TableNextColumn();
				ImGui::TextColored(dim, "%s", s_confirm.rowNote[i]);
				ImGui::TableNextColumn();
				ImGui::TextColored(dim, "%s", s_confirm.rowSize[i]);
			}
			ImGui::EndTable();
		}

		if (s_confirm.total[0])
		{
			ImGui::Separator();
			ImGui::TextColored(dim, "Total download");
			ImGui::SameLine();
			ImGui::TextUnformatted(s_confirm.total);
		}

		const int nLines = s_confirm.nLines < 72 ? s_confirm.nLines : 72;
		for (int i = 0; i < nLines; ++i)
			ImGui::TextUnformatted(s_confirm.lines[i]);

		ImGui::Spacing();
		ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + 640.0f);
		ImGui::TextColored(dim, "Nothing changes during a match. Your mods change the next time you join a server, "
			"or at the next start for mods with settings, text, audio or menus.");
		ImGui::PopTextWrapPos();
		ImGui::Spacing();
		ImGui::Spacing();

		const bool armed = (GetTickCount64() - s_confirm.openedTick) >= 500;
		ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(1.0f, 1.0f, 1.0f, 0.08f));
		ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(1.0f, 1.0f, 1.0f, 0.16f));
		ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4(1.0f, 1.0f, 1.0f, 0.22f));
		ImGui::Button("CANCEL");
		if (ImGui::IsItemClicked(ImGuiMouseButton_Left) || ImGui::IsKeyPressed(ImGuiKey_Escape, false))
			InterlockedExchange(&s_cancelReq, 1);
		ImGui::PopStyleColor(3);

		ImGui::SameLine();
		ImGui::PushStyleColor(ImGuiCol_Button, armed ? accent : ImVec4(1.0f, 0.784f, 0.239f, 0.35f));
		ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(1.0f, 0.843f, 0.420f, 1.0f));
		ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4(0.902f, 0.690f, 0.180f, 1.0f));
		ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.055f, 0.059f, 0.067f, 1.0f));
		ImGui::Button(s_confirm.approve);
		if (armed && ImGui::IsItemClicked(ImGuiMouseButton_Left))
			InterlockedExchange(&s_approveReq, 1);
		ImGui::PopStyleColor(4);

		ImGui::EndPopup();
	}

	ImGui::PopStyleVar(6);
	ImGui::PopStyleColor(6);

	ImGui::End();
}

void CModConfirm::RunFrame(void)
{
	DrawConfirm();
}

CImguiSurface* ModManager_ConfirmSurface(void)
{
	return &s_Surface;
}

//-----------------------------------------------------------------------------
// Session boundaries
//-----------------------------------------------------------------------------
void ModManager_MainThink(void)
{
	EnsureLock();
	ModManager_Think();
	if (s_jState == J_SESSION && SessionWindowOpen())
		TryApplySession("disconnected");
}

void ModManager_OnConnect(bool bOwnLocalHost)
{
	// The local server keeps the mod list it booted with; only a fresh one sees changes.
	if (bOwnLocalHost)
		return;

	s_jNextTry = 0;
	TryApplySession("connect");
}

void ModManager_BeforeLocalHost(void)
{
	if (g_pClientState && g_pClientState->m_nSignonState != SIGNONSTATE::SIGNONSTATE_NONE)
		return;

	s_jNextTry = 0;
	TryApplySession("local server start");
}

void ModManager_ApplyAtBoot(void)
{
	if (s_bBootApplied)
		return;
	s_bBootApplied = true;

	EnsureLock();
	if (!ResolveRoot())
		return;

	EmptyTrash();
	LoadJournal();
	if (s_jState == J_NONE)
		return;

	Msg(eDLL_T::CLIENT, "[MODS] applying %d pending change(s) at start\n", s_journal.nOps);
	ApplyJournal(true);
	if (s_jState != J_NONE)
	{
		s_jState = J_RESTART;
		SaveJournal();
	}
}

//-----------------------------------------------------------------------------
// UI VM natives
//-----------------------------------------------------------------------------
static bool AllowRequest(void)
{
	ModManager_Think();
	if (InterlockedCompareExchange(&s_confirm.open, 0, 0) || s_busy)
	{
		Warning(eDLL_T::CLIENT, "[MODS] refused request; plan open or busy\n");
		return false;
	}

	const unsigned long long now = GetTickCount64();
	if (s_lastReq != 0 && now - s_lastReq < 1000)
	{
		Warning(eDLL_T::CLIENT, "[MODS] refused request; rate limit\n");
		return false;
	}

	s_lastReq = now;
	return true;
}

// Staging only edits the in-memory list the next approval shows; it never waits on the tool.
static bool StageAllowed(void)
{
	ModManager_Think();
	if (InterlockedCompareExchange(&s_confirm.open, 0, 0))
	{
		Warning(eDLL_T::CLIENT, "[MODS] refused staging; approval open\n");
		return false;
	}

	return true;
}

static bool UiVm(HSQUIRRELVM v)
{
	if (SQVM_GetVMType_S21(v) != eDLL_T::SCRIPT_UI)
	{
		Warning(eDLL_T::CLIENT, "[MODS] refused native on a non-UI VM\n");
		return false;
	}

	EnsureLock();
	return true;
}

static bool ArgStr(HSQUIRRELVM v, SQInteger idx, char* dst, size_t cap)
{
	dst[0] = '\0';
	SQObject obj;
	if (SQ_FAILED(sq_getstackobj(v, idx, &obj)))
		return false;
	if (sq_type(obj) != OT_STRING || !_string(obj))
		return false;

	const SQChar* s = _stringval(obj);
	if (!s)
		return false;

	return CopyFit(dst, cap, s);
}

static bool ArgBool(HSQUIRRELVM v, SQInteger idx, bool* out)
{
	SQObject obj;
	if (SQ_FAILED(sq_getstackobj(v, idx, &obj)))
		return false;
	if (sq_type(obj) != OT_BOOL)
		return false;

	*out = _bool(obj) ? true : false;
	return true;
}

static bool ArgStrings(HSQUIRRELVM v, SQInteger idx, char* out, int stride, int cap, int* pCount)
{
	*pCount = 0;
	SQObject obj;
	if (SQ_FAILED(sq_getstackobj(v, idx, &obj)))
		return false;
	if (sq_type(obj) != OT_ARRAY || !_array(obj))
		return false;

	SQArray* arr = _array(obj);
	const SQInteger n = arr->Size();
	if (n < 0 || n > cap)
		return false;

	for (SQInteger i = 0; i < n; ++i)
	{
		const SQObjectPtr& el = arr->_values[i];
		if (sq_type(el) != OT_STRING || !_string(el))
			return false;

		const SQChar* s = _stringval(el);
		if (!s || !CopyFit(out + (int)i * stride, (size_t)stride, s))
			return false;
	}

	*pCount = (int)n;
	return true;
}

static bool RecordOk(char* dst, size_t cap, const char* fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	const int n = V_vsnprintf(dst, cap, fmt, ap);
	va_end(ap);
	if (n < 0 || (size_t)n >= cap)
	{
		dst[0] = '\0';
		return false;
	}

	return true;
}

static const char* StateName(void)
{
	ModManager_Think();
	if (s_busy)
	{
		if (s_op == OP_STAGE)
			return "downloading";
		if (s_op == OP_PLAN)
			return "planning";
		return "loading";
	}
	if (s_bWantPlan)
		return "planning";
	if (s_state == ST_ERROR)
		return "error";
	if (!ToolAvailable())
		return "no_tool";

	return "idle";
}

static SQRESULT Script_GetState(HSQUIRRELVM v)
{
	sq_pushstring(v, UiVm(v) ? StateName() : "", -1);
	return SQ_OK;
}

// The last refusal code from the tool while the state is error, e.g. catalog_unavailable.
static SQRESULT Script_GetErrorCode(HSQUIRRELVM v)
{
	if (!UiVm(v))
	{
		sq_pushstring(v, "", -1);
		return SQ_OK;
	}

	ModManager_Think();
	sq_pushstring(v, s_state == ST_ERROR ? s_errorCode : "", -1);
	return SQ_OK;
}

static SQRESULT Script_GetError(HSQUIRRELVM v)
{
	if (!UiVm(v))
	{
		sq_pushstring(v, "", -1);
		return SQ_OK;
	}

	ModManager_Think();
	if (s_state != ST_ERROR && !ToolAvailable())
		NoteNoTool();
	sq_pushstring(v, s_error, -1);
	return SQ_OK;
}

static SQRESULT Script_RefreshCatalog(HSQUIRRELVM v)
{
	if (!UiVm(v))
		return SQ_OK;

	bool force = false;
	if (!ArgBool(v, 2, &force))
	{
		Warning(eDLL_T::CLIENT, "[MODS] refused catalog refresh args\n");
		return SQ_OK;
	}

	s_bWantCatalog = true;
	s_bWantForce = s_bWantForce || force;
	ModManager_Think();
	return SQ_OK;
}

static SQRESULT Script_RefreshInstalled(HSQUIRRELVM v)
{
	if (!UiVm(v))
		return SQ_OK;

	s_bWantInstalled = true;
	ModManager_Think();
	return SQ_OK;
}

static void PushCatalog(HSQUIRRELVM v)
{
	sq_newarray(v, 0);
	for (int i = 0; i < s_nPkgs; ++i)
	{
		char rec[2048];
		if (!RecordOk(rec, sizeof(rec), "%s|%s|%s|%s|%lld|%d|%lld|%s|%s|%s|%s|1|%d|%d",
			s_pkgs[i].full, s_pkgs[i].owner, s_pkgs[i].name, s_pkgs[i].version,
			s_pkgs[i].downloads, s_pkgs[i].rating, s_pkgs[i].size, s_pkgs[i].updated,
			s_pkgs[i].cats, s_pkgs[i].deps, s_pkgs[i].desc,
			s_pkgs[i].official ? 1 : 0, s_pkgs[i].restart ? 1 : 0))
		{
			Warning(eDLL_T::CLIENT, "[MODS] dropped catalog record\n");
			continue;
		}

		sq_pushstring(v, rec, -1);
		sq_arrayappend(v, -2);
	}
}

static void PushInstalled(HSQUIRRELVM v)
{
	sq_newarray(v, 0);

	// Order and enabled come from the staged list; catalog facts are joined by id.
	RefreshLive();
	for (int i = 0; i < s_nStaged; ++i)
	{
		const Inst_t* tool = nullptr;
		for (int j = 0; s_bInstFromTool && j < s_nInst; ++j)
		{
			if (V_stricmp(s_inst[j].id, s_staged[i].id) == 0)
			{
				tool = &s_inst[j];
				break;
			}
		}

		const Live_t* const live = FindLive(s_staged[i].id);
		const int changed = live && live->enabled != s_staged[i].enabled ? 1 : 0;

		char rec[512];
		if (!RecordOk(rec, sizeof(rec), "%s|%s|%s|%d|%s|%d|%s|%d|%d|%d",
			s_staged[i].id, s_staged[i].name, s_staged[i].version, s_staged[i].enabled ? 1 : 0,
			tool ? tool->catalog : "", tool && tool->update ? 1 : 0, tool ? tool->folder : "", changed,
			tool && tool->verified ? 1 : 0, tool && tool->revoked ? 1 : 0))
			continue;

		sq_pushstring(v, rec, -1);
		sq_arrayappend(v, -2);
	}
}

static SQRESULT Script_GetCatalog(HSQUIRRELVM v)
{
	if (!UiVm(v))
	{
		sq_newarray(v, 0);
		return SQ_OK;
	}

	ModManager_Think();
	PushCatalog(v);
	return SQ_OK;
}

static SQRESULT Script_GetInstalled(HSQUIRRELVM v)
{
	if (!UiVm(v))
	{
		sq_newarray(v, 0);
		return SQ_OK;
	}

	ModManager_Think();
	PushInstalled(v);
	return SQ_OK;
}

static SQRESULT Script_GetProgress(HSQUIRRELVM v)
{
	if (!UiVm(v))
	{
		sq_pushstring(v, "", -1);
		return SQ_OK;
	}

	ModManager_Think();
	char rec[256];
	if (!s_bProg || !RecordOk(rec, sizeof(rec), "%s|%s|%lld|%lld", s_progPin, s_progPhase, s_progDone, s_progTotal))
	{
		sq_pushstring(v, "", -1);
		return SQ_OK;
	}

	sq_pushstring(v, rec, -1);
	return SQ_OK;
}

static SQRESULT Script_GetPending(HSQUIRRELVM v)
{
	if (!UiVm(v))
	{
		sq_pushstring(v, "", -1);
		return SQ_OK;
	}

	ModManager_Think();
	if (!s_bJournalLoaded)
		LoadJournal();

	const char* const psz = s_jState == J_RESTART ? "restart" : s_jState == J_SESSION ? "next_session" : "none";
	sq_pushstring(v, psz, -1);
	return SQ_OK;
}

static SQRESULT Script_RequestPlan(HSQUIRRELVM v)
{
	if (!UiVm(v))
		return SQ_OK;

	static char s_roots[kMaxRoots][140];
	int n = 0;
	if (!ArgStrings(v, 2, &s_roots[0][0], 140, kMaxRoots, &n) || n <= 0)
	{
		Warning(eDLL_T::CLIENT, "[MODS] refused plan args\n");
		return SQ_OK;
	}

	for (int i = 0; i < n; ++i)
	{
		if (!RootOk(s_roots[i]))
		{
			Warning(eDLL_T::CLIENT, "[MODS] refused plan root\n");
			return SQ_OK;
		}
	}

	if (!ToolAvailable())
	{
		NoteNoTool();
		return SQ_OK;
	}

	// A read-only refresh in flight finishes first; the plan runs right after it.
	ModManager_Think();
	if (s_busy && (s_op == OP_CATALOG || s_op == OP_INSTALLED) && !s_bWantPlan
		&& !InterlockedCompareExchange(&s_confirm.open, 0, 0))
	{
		for (int i = 0; i < n; ++i)
			CopyFit(s_wantRoots[i], sizeof(s_wantRoots[i]), s_roots[i]);
		s_nWantRoots = n;
		s_bWantPlan = true;
		return SQ_OK;
	}

	if (!AllowRequest())
		return SQ_OK;

	StartPlan(s_roots, n);
	return SQ_OK;
}

static SQRESULT Script_RequestUninstall(HSQUIRRELVM v)
{
	if (!UiVm(v))
		return SQ_OK;
	if (!AllowRequest())
		return SQ_OK;

	char id[40];
	if (!ArgStr(v, 2, id, sizeof(id)) || !ModIdOk(id))
	{
		Warning(eDLL_T::CLIENT, "[MODS] refused uninstall id\n");
		return SQ_OK;
	}

	char folder[140];
	if (!ResolveRoot() || !LiveFolderOf(id, folder, sizeof(folder)))
	{
		Warning(eDLL_T::CLIENT, "[MODS] refused uninstall; not an installed mod\n");
		return SQ_OK;
	}

	CopyFit(s_confirm.uninstallId, sizeof(s_confirm.uninstallId), id);
	s_confirm.doUninstall = true;
	s_confirm.nRoots = 0;
	s_nSteps = 0;
	s_digest[0] = '\0';
	OpenConfirm();
	return SQ_OK;
}

static SQRESULT Script_StageEnabled(HSQUIRRELVM v)
{
	if (!UiVm(v) || !StageAllowed())
		return SQ_OK;

	char id[40];
	bool enabled = false;
	if (!ArgStr(v, 2, id, sizeof(id)) || !ArgBool(v, 3, &enabled) || !ModIdOk(id))
	{
		Warning(eDLL_T::CLIENT, "[MODS] refused stage enable args\n");
		return SQ_OK;
	}

	RefreshLive();
	int found = -1;
	for (int i = 0; i < s_nStaged; ++i)
	{
		if (V_stricmp(s_staged[i].id, id) == 0)
		{
			found = i;
			break;
		}
	}

	if (found < 0)
	{
		Warning(eDLL_T::CLIENT, "[MODS] refused unknown mod id\n");
		return SQ_OK;
	}

	s_staged[found].enabled = enabled;
	s_bDirty = true;
	return SQ_OK;
}

static SQRESULT Script_StageOrder(HSQUIRRELVM v)
{
	if (!UiVm(v) || !StageAllowed())
		return SQ_OK;

	static char s_ids[kMaxMods][40];
	int n = 0;
	if (!ArgStrings(v, 2, &s_ids[0][0], 40, kMaxMods, &n) || n <= 0)
	{
		Warning(eDLL_T::CLIENT, "[MODS] refused stage order args\n");
		return SQ_OK;
	}

	RefreshLive();
	int index[kMaxMods];
	for (int i = 0; i < n; ++i)
	{
		if (!ModIdOk(s_ids[i]))
		{
			Warning(eDLL_T::CLIENT, "[MODS] refused stage order id\n");
			return SQ_OK;
		}

		index[i] = -1;
		for (int j = 0; j < s_nStaged; ++j)
		{
			if (V_stricmp(s_staged[j].id, s_ids[i]) == 0)
			{
				index[i] = j;
				break;
			}
		}

		if (index[i] < 0)
		{
			Warning(eDLL_T::CLIENT, "[MODS] refused unknown mod id\n");
			return SQ_OK;
		}

		for (int j = 0; j < i; ++j)
		{
			if (index[j] == index[i])
			{
				Warning(eDLL_T::CLIENT, "[MODS] refused duplicate mod id\n");
				return SQ_OK;
			}
		}
	}

	static Live_t s_next[kMaxMods];
	int nNext = 0;
	bool used[kMaxMods];
	memset(used, 0, sizeof(used));
	for (int i = 0; i < n; ++i)
	{
		s_next[nNext++] = s_staged[index[i]];
		used[index[i]] = true;
	}

	for (int i = 0; i < s_nStaged; ++i)
	{
		if (!used[i])
			s_next[nNext++] = s_staged[i];
	}

	memcpy(s_staged, s_next, sizeof(Live_t) * (size_t)nNext);
	s_nStaged = nNext;
	s_bDirty = true;
	return SQ_OK;
}

static SQRESULT Script_RequestApply(HSQUIRRELVM v)
{
	if (!UiVm(v))
		return SQ_OK;
	if (!AllowRequest())
		return SQ_OK;

	if (!StagedDiffers())
	{
		Warning(eDLL_T::CLIENT, "[MODS] nothing to apply\n");
		return SQ_OK;
	}

	s_confirm.doUninstall = false;
	s_confirm.uninstallId[0] = '\0';
	s_confirm.nRoots = 0;
	s_nSteps = 0;
	s_digest[0] = '\0';
	OpenConfirm();
	return SQ_OK;
}

// "<any staged edit 0|1>|<load order changed 0|1>"
static SQRESULT Script_GetStaged(HSQUIRRELVM v)
{
	if (!UiVm(v))
	{
		sq_pushstring(v, "0|0", -1);
		return SQ_OK;
	}

	ModManager_Think();
	const bool bAny = StagedDiffers();
	bool bOrder = false;
	if (bAny)
	{
		int j = 0;
		for (int i = 0; i < s_nStaged && !bOrder; ++i)
		{
			if (!FindLive(s_staged[i].id))
				continue;
			while (j < s_nLive && !FindLiveIn(s_staged, s_nStaged, s_live[j].id))
				++j;
			if (j >= s_nLive || V_stricmp(s_live[j].id, s_staged[i].id) != 0)
				bOrder = true;
			++j;
		}
	}

	sq_pushstring(v, bAny ? (bOrder ? "1|1" : "1|0") : "0|0", -1);
	return SQ_OK;
}

static SQRESULT Script_DiscardStaged(HSQUIRRELVM v)
{
	if (!UiVm(v) || !StageAllowed())
		return SQ_OK;

	s_bDirty = false;
	RefreshLive();
	return SQ_OK;
}

static SQRESULT Script_GetPendingOps(HSQUIRRELVM v)
{
	sq_newarray(v, 0);
	if (!UiVm(v))
		return SQ_OK;

	ModManager_Think();
	if (!s_bJournalLoaded)
		LoadJournal();

	for (int i = 0; i < s_journal.nOps; ++i)
	{
		char rec[256];
		if (!RecordOk(rec, sizeof(rec), "%s|%s|%s", s_journal.ops[i].kind == JOP_INSTALL ? "install" : "uninstall",
			s_journal.ops[i].folder, s_journal.ops[i].id))
			continue;

		sq_pushstring(v, rec, -1);
		sq_arrayappend(v, -2);
	}

	return SQ_OK;
}

static SQRESULT Script_IsCatalogLoaded(HSQUIRRELVM v)
{
	ModManager_Think();
	sq_pushbool(v, UiVm(v) && s_bCatalogLoaded);
	return SQ_OK;
}

static SQRESULT Script_GetErrorKind(HSQUIRRELVM v)
{
	if (!UiVm(v))
	{
		sq_pushstring(v, "", -1);
		return SQ_OK;
	}

	ModManager_Think();
	const char* psz = "";
	if (s_state == ST_ERROR)
		psz = s_errorOp == OP_CATALOG ? "catalog" : s_errorOp == OP_INSTALLED ? "installed" : s_errorOp == OP_PLAN ? "plan" : "tool";
	sq_pushstring(v, psz, -1);
	return SQ_OK;
}

// "job|<none|running|done|failed|cancelled>|<message>", "root|<Owner-Name>" per root,
// then "step|<pin>|<install|update>|<size>|<waiting|running|done|failed>" per step.
static SQRESULT Script_GetJob(HSQUIRRELVM v)
{
	sq_newarray(v, 0);
	if (!UiVm(v))
		return SQ_OK;

	ModManager_Think();
	static const char* const kStates[] = { "none", "running", "done", "failed", "cancelled" };
	char rec[512];
	if (RecordOk(rec, sizeof(rec), "job|%s|%s", kStates[s_jobState], s_jobMsg))
	{
		sq_pushstring(v, rec, -1);
		sq_arrayappend(v, -2);
	}

	for (int i = 0; i < s_nJobRoots; ++i)
	{
		if (!RecordOk(rec, sizeof(rec), "root|%s", s_jobRoots[i]))
			continue;
		sq_pushstring(v, rec, -1);
		sq_arrayappend(v, -2);
	}

	for (int i = 0; i < s_nJobSteps; ++i)
	{
		const Step_t& st = s_jobSteps[i];
		bool bDone = s_jobState == JOB_DONE;
		for (int j = 0; !bDone && j < s_nStagedPkgs; ++j)
			bDone = !V_strcmp(s_stagedPkgs[j].pin, st.pin);

		const char* state = "waiting";
		if (bDone)
			state = "done";
		else if (s_jobState == JOB_RUNNING && s_bProg && !V_strcmp(s_progPin, st.pin))
			state = "running";
		else if (s_jobState == JOB_FAILED || s_jobState == JOB_CANCELLED)
			state = "failed";

		if (!RecordOk(rec, sizeof(rec), "step|%s|%s|%lld|%s", st.pin, st.action, st.size, state))
			continue;
		sq_pushstring(v, rec, -1);
		sq_arrayappend(v, -2);
	}

	return SQ_OK;
}

static SQRESULT Script_CancelJob(HSQUIRRELVM v)
{
	if (!UiVm(v))
		return SQ_OK;

	ModManager_Think();
	if (s_busy && s_op == OP_STAGE)
	{
		s_bJobCancel = true;
		KillOp();
		Warning(eDLL_T::CLIENT, "[MODS] download cancel requested\n");
	}

	return SQ_OK;
}

static SQRESULT Script_ClearJob(HSQUIRRELVM v)
{
	if (!UiVm(v))
		return SQ_OK;

	ModManager_Think();
	if (s_jobState != JOB_RUNNING)
	{
		s_jobState = JOB_NONE;
		s_jobMsg[0] = '\0';
		s_nJobSteps = 0;
		s_nJobRoots = 0;
	}

	return SQ_OK;
}

void ModManager_RegisterUIFunctions(CSquirrelVM* s)
{
	if (!s)
	{
		Warning(eDLL_T::CLIENT, "[MODS] UI VM null; natives not registered\n");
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
		{ "ModManager_GetState", (void*)Script_GetState, "string", "" },
		{ "ModManager_GetError", (void*)Script_GetError, "string", "" },
		{ "ModManager_GetErrorCode", (void*)Script_GetErrorCode, "string", "" },
		{ "ModManager_GetErrorKind", (void*)Script_GetErrorKind, "string", "" },
		{ "ModManager_IsCatalogLoaded", (void*)Script_IsCatalogLoaded, "bool", "" },
		{ "ModManager_GetJob", (void*)Script_GetJob, "array< string >", "" },
		{ "ModManager_CancelJob", (void*)Script_CancelJob, "void", "" },
		{ "ModManager_ClearJob", (void*)Script_ClearJob, "void", "" },
		{ "ModManager_RefreshCatalog", (void*)Script_RefreshCatalog, "void", "bool force" },
		{ "ModManager_RefreshInstalled", (void*)Script_RefreshInstalled, "void", "" },
		{ "ModManager_GetCatalog", (void*)Script_GetCatalog, "array< string >", "" },
		{ "ModManager_GetInstalled", (void*)Script_GetInstalled, "array< string >", "" },
		{ "ModManager_GetProgress", (void*)Script_GetProgress, "string", "" },
		{ "ModManager_GetPending", (void*)Script_GetPending, "string", "" },
		{ "ModManager_RequestPlan", (void*)Script_RequestPlan, "void", "array< string > roots" },
		{ "ModManager_RequestUninstall", (void*)Script_RequestUninstall, "void", "string id" },
		{ "ModManager_StageEnabled", (void*)Script_StageEnabled, "void", "string id, bool enabled" },
		{ "ModManager_StageOrder", (void*)Script_StageOrder, "void", "array< string > ids" },
		{ "ModManager_RequestApply", (void*)Script_RequestApply, "void", "" },
		{ "ModManager_DiscardStaged", (void*)Script_DiscardStaged, "void", "" },
		{ "ModManager_GetStaged", (void*)Script_GetStaged, "string", "" },
		{ "ModManager_GetPendingOps", (void*)Script_GetPendingOps, "array< string >", "" },
	};

	for (const Reg_s& n : kReg)
	{
		if (Script_RegisterFuncTC_S21(s, n.name, n.func, n.ret, n.params) == SQ_ERROR)
			Warning(eDLL_T::CLIENT, "[S21-REG] %s registration FAILED\n", n.name);
	}
}
