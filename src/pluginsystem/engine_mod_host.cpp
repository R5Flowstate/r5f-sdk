#include "core/stdafx.h"
#include "engine_mod_host.h"
#include "engine_mod_instance.h"
#include "engine_mod_manifest.h"
#include "engine_mod_hooks.h"
#include "pluginhost.h"
#include "plugin_verify.h"
#include "tier0/commandline.h"
#include "rapidjson/document.h"
#include <psapi.h>
#include <stdio.h>
#include <string.h>
#include <algorithm>
#include <string>
#include <vector>

static const int kMaxEngineMods = 64;
static const wchar_t* kEngineProductName(int32_t product)
{
	return product == FLOWSTATE_ENGINE_PRODUCT_CLIENT ? L"client" : L"server";
}
static const char* kEngineProductNameA(int32_t product)
{
	return product == FLOWSTATE_ENGINE_PRODUCT_CLIENT ? "client" : "server";
}

static EngineModHostOps_t s_ops;
static wchar_t s_rootW[1024] = {};
static std::string s_rootA;
static EngineModInstance s_inst[kMaxEngineMods];
static bool s_bLoaded = false;
static bool s_bLoading = false;
static bool s_bAnyBootFrame = false;
static bool s_bAllOff = false;
static volatile LONG s_bFaultPending = 0;
static std::wstring s_policyPathW;
static std::wstring s_quarantinePathW;
static std::wstring s_markerPathW;
static std::wstring s_failCountPathW;
static std::wstring s_allOffFlagPathW;

struct QuarantineEntry_t
{
	std::string id;
	std::string version;
	std::string product;
	std::string sha256;
	std::string reason;
	std::string date;
};
static std::vector<QuarantineEntry_t> s_quarantine;

struct MarkerMod_t
{
	std::string id;
	std::string version;
	std::string sha256;
};
static std::vector<MarkerMod_t> s_markerMods;
static bool s_bMarkerActive = false;

static void HostLog(int32_t level, const char* modId, const char* text)
{
	if (level == FLOWSTATE_ENGINE_LOG_WARN)
		Warning(eDLL_T::ENGINE, "[ENGINE] %s: %s\n", modId && modId[0] ? modId : "-", text ? text : "");
	else
		Msg(eDLL_T::ENGINE, "[ENGINE] %s: %s\n", modId && modId[0] ? modId : "-", text ? text : "");
}

static void HookLog(int32_t level, const char* modId, const char* text)
{
	HostLog(level, modId, text);
}

// Snapshot events run on job threads; hooks and patches are only taken out on the main thread.
static void FaultHook(const FlowstateEngineMod* self, const char* what)
{
	EngineModInstance* const inst = EngineMod_FromPub(self);
	if (!inst || inst->disabled)
		return;
	inst->disabled = true;
	inst->rec.disabled = 1;
	HostLog(FLOWSTATE_ENGINE_LOG_WARN, inst->id.c_str(), what ? what : "fault");
	if (PluginHost_IsMainThread())
		EngineModHooks_RemoveOwner(self);
	else
		InterlockedExchange(&s_bFaultPending, 1);
}

static void RemoveFaultedHooks(void)
{
	if (!InterlockedExchange(&s_bFaultPending, 0))
		return;
	for (EngineModInstance& inst : s_inst)
		if (inst.mod && inst.disabled)
			EngineModHooks_RemoveOwner(&inst.pub);
}

static std::string WideToUtf8(const wchar_t* w)
{
	std::string out;
	if (!w)
		return out;
	const int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, nullptr, 0, nullptr, nullptr);
	if (n <= 1)
		return out;
	out.resize((size_t)n - 1);
	WideCharToMultiByte(CP_UTF8, 0, w, -1, &out[0], n - 1, nullptr, nullptr);
	return out;
}

static bool IsReparse(const wchar_t* path)
{
	const DWORD attr = GetFileAttributesW(path);
	return attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
}

static bool PathHasReparse(const wchar_t* full)
{
	wchar_t buff[1024];
	if (!full || wcslen(full) >= 1024)
		return true;
	wcscpy_s(buff, full);
	for (size_t i = 0; buff[i]; ++i)
	{
		if (buff[i] != L'\\' && buff[i] != L'/')
			continue;
		if (i == 0 || (i == 2 && buff[1] == L':'))
			continue;
		buff[i] = 0;
		if (IsReparse(buff))
			return true;
		buff[i] = L'\\';
	}
	return IsReparse(full);
}

static bool WJoin(wchar_t* out, size_t cap, const wchar_t* a, const wchar_t* b)
{
	if (!out || !cap || !a || !b)
		return false;
	const size_t na = wcslen(a);
	const bool bHas = na && (a[na - 1] == L'\\' || a[na - 1] == L'/');
	if (*b == L'\\')
		++b;
	const int n = _snwprintf_s(out, cap, _TRUNCATE, L"%s%s%s", a, bHas ? L"" : L"\\", b);
	return n > 0 && (size_t)n < cap;
}

static bool ReadFileBounded(const wchar_t* path, uint32_t maxBytes, std::string& out, bool& missing)
{
	out.clear();
	missing = false;
	if (!path || !path[0] || PathHasReparse(path))
		return false;
	HANDLE h = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
	if (h == INVALID_HANDLE_VALUE)
	{
		missing = (GetLastError() == ERROR_FILE_NOT_FOUND || GetLastError() == ERROR_PATH_NOT_FOUND);
		return false;
	}
	LARGE_INTEGER sz;
	if (!GetFileSizeEx(h, &sz) || sz.QuadPart < 0 || sz.QuadPart > maxBytes)
	{
		CloseHandle(h);
		return false;
	}
	out.resize((size_t)sz.QuadPart);
	uint32_t done = 0;
	while (done < out.size())
	{
		DWORD got = 0;
		const DWORD want = (DWORD)((out.size() - done) > 65536 ? 65536 : (out.size() - done));
		if (!ReadFile(h, &out[done], want, &got, NULL) || got == 0)
		{
			CloseHandle(h);
			out.clear();
			return false;
		}
		done += got;
	}
	CloseHandle(h);
	return true;
}

static bool WriteFileAtomic(const wchar_t* path, const std::string& text)
{
	if (!path || !path[0])
		return false;
	std::wstring tmp = path;
	tmp += L".tmp";
	HANDLE h = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
	if (h == INVALID_HANDLE_VALUE)
		return false;
	DWORD wrote = 0;
	const bool ok = WriteFile(h, text.data(), (DWORD)text.size(), &wrote, NULL) && wrote == text.size();
	FlushFileBuffers(h);
	CloseHandle(h);
	if (!ok || !MoveFileExW(tmp.c_str(), path, MOVEFILE_REPLACE_EXISTING))
	{
		DeleteFileW(tmp.c_str());
		return false;
	}
	return true;
}

static bool ValidJsonString(const rapidjson::Value& v, std::string& out, size_t maxLen)
{
	if (!v.IsString())
		return false;
	const uint32_t n = v.GetStringLength();
	const char* s = v.GetString();
	if (!s || strlen(s) != n || n == 0 || n > maxLen)
		return false;
	out.assign(s, n);
	return true;
}

static std::string QuoteJson(const std::string& s)
{
	std::string out = "\"";
	for (char c : s)
	{
		if (c == '"' || c == '\\')
		{
			out += '\\';
			out += c;
		}
		else if ((unsigned char)c >= 0x20 && (unsigned char)c <= 0x7e)
			out += c;
	}
	out += '"';
	return out;
}

//-----------------------------------------------------------------------------
static void LoadQuarantine(void)
{
	s_quarantine.clear();
	std::string text;
	bool missing = false;
	if (!ReadFileBounded(s_quarantinePathW.c_str(), ENGINE_MOD_POLICY_MAX_BYTES, text, missing))
		return;
	rapidjson::Document doc;
	doc.Parse(text.c_str(), text.size());
	if (doc.HasParseError() || !doc.IsObject() || !doc.HasMember("v") || !doc["v"].IsInt() || doc["v"].GetInt() != 1
		|| !doc.HasMember("entries") || !doc["entries"].IsArray() || doc["entries"].Size() > 256)
	{
		HostLog(FLOWSTATE_ENGINE_LOG_WARN, "", "engine_quarantine.json is malformed; no engine mods load");
		s_bAllOff = true;
		return;
	}
	for (rapidjson::SizeType i = 0; i < doc["entries"].Size(); ++i)
	{
		const rapidjson::Value& e = doc["entries"][i];
		if (!e.IsObject())
		{
			s_bAllOff = true;
			continue;
		}
		QuarantineEntry_t q;
		if (!ValidJsonString(e["id"], q.id, 32) || !ValidJsonString(e["version"], q.version, 24)
			|| !ValidJsonString(e["product"], q.product, 8) || !ValidJsonString(e["sha256"], q.sha256, 64)
			|| !ValidJsonString(e["reason"], q.reason, 120) || !ValidJsonString(e["date"], q.date, 10))
		{
			s_bAllOff = true;
			continue;
		}
		s_quarantine.push_back(q);
	}
}

static void SaveQuarantine(void)
{
	std::string text = "{\"v\":1,\"entries\":[";
	for (size_t i = 0; i < s_quarantine.size(); ++i)
	{
		if (i)
			text += ",";
		const QuarantineEntry_t& q = s_quarantine[i];
		text += "{\"id\":" + QuoteJson(q.id) + ",\"version\":" + QuoteJson(q.version)
			+ ",\"product\":" + QuoteJson(q.product) + ",\"sha256\":" + QuoteJson(q.sha256)
			+ ",\"reason\":" + QuoteJson(q.reason) + ",\"date\":" + QuoteJson(q.date) + "}";
	}
	text += "]}";
	if (!WriteFileAtomic(s_quarantinePathW.c_str(), text))
		HostLog(FLOWSTATE_ENGINE_LOG_WARN, "", "could not write engine_quarantine.json");
}

static void QuarantineAdd(const std::string& id, const std::string& version, const std::string& product,
	const std::string& sha256, const std::string& reason, const std::string& date)
{
	for (size_t i = 0; i < s_quarantine.size(); ++i)
	{
		QuarantineEntry_t& q = s_quarantine[i];
		if (q.id == id && q.version == version && q.sha256 == sha256 && q.product == product)
		{
			q.reason = reason;
			SaveQuarantine();
			return;
		}
	}
	if (s_quarantine.size() >= 256)
		return;
	QuarantineEntry_t q;
	q.id = id;
	q.version = version;
	q.product = product;
	q.sha256 = sha256;
	q.reason = reason;
	q.date = date;
	s_quarantine.push_back(q);
	SaveQuarantine();
}

bool EngineMods_IsQuarantined(const char* id, const char* sha8)
{
	if (!id || !sha8)
		return false;
	for (const QuarantineEntry_t& q : s_quarantine)
	{
		if (q.product != "client" && q.product != "server")
			continue;
		if (q.product != kEngineProductNameA(s_ops.product))
			continue;
		if (q.id == id && strncmp(q.sha256.c_str(), sha8, 8) == 0)
			return true;
	}
	return false;
}

//-----------------------------------------------------------------------------
static void WriteBootMarker(const std::vector<MarkerMod_t>& mods, const char* phase)
{
	std::string text = "{\"v\":1,\"phase\":";
	text += QuoteJson(phase ? phase : "");
	text += ",\"pid\":" + std::to_string(GetCurrentProcessId());
	text += ",\"product\":";
	text += QuoteJson(kEngineProductNameA(s_ops.product));
	text += ",\"mods\":[";
	for (size_t i = 0; i < mods.size(); ++i)
	{
		if (i)
			text += ",";
		text += "{\"id\":" + QuoteJson(mods[i].id) + ",\"version\":" + QuoteJson(mods[i].version)
			+ ",\"sha256\":" + QuoteJson(mods[i].sha256) + "}";
	}
	text += "]}";
	if (WriteFileAtomic(s_markerPathW.c_str(), text))
		s_bMarkerActive = true;
	else
		Warning(eDLL_T::ENGINE, "[ENGINE] could not write %ls (error %lu); a crash during this start will not be blamed on a mod\n", s_markerPathW.c_str(), GetLastError());
}

// A second server started from the same folder must not read the first one's marker as a crash.
static bool MarkerOwnerRuns(const DWORD nPid)
{
	if (!nPid || nPid == GetCurrentProcessId())
		return false;
	const HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE, nPid);
	if (!h)
		return false;
	wchar_t theirs[1024] = {};
	wchar_t ours[1024] = {};
	DWORD n = 1024;
	const bool bRuns = WaitForSingleObject(h, 0) == WAIT_TIMEOUT && QueryFullProcessImageNameW(h, 0, theirs, &n)
		&& GetModuleFileNameW(NULL, ours, 1024) && _wcsicmp(theirs, ours) == 0;
	CloseHandle(h);
	return bRuns;
}

static void ClearBootMarker(void)
{
	if (!s_bMarkerActive)
		return;
	DeleteFileW(s_markerPathW.c_str());
	s_bMarkerActive = false;
	s_markerMods.clear();
	DeleteFileW(s_failCountPathW.c_str());
}

static void ReadFailCount(int& out)
{
	out = 0;
	std::string text;
	bool missing = false;
	if (ReadFileBounded(s_failCountPathW.c_str(), 64, text, missing) && !text.empty())
		out = atoi(text.c_str());
}

static std::string Today(void)
{
	SYSTEMTIME st;
	GetSystemTime(&st);
	char sz[16];
	_snprintf_s(sz, sizeof(sz), _TRUNCATE, "%04u-%02u-%02u", st.wYear, st.wMonth, st.wDay);
	return sz;
}

static void HandleBootMarker(void)
{
	std::string text;
	bool missing = false;
	if (!ReadFileBounded(s_markerPathW.c_str(), ENGINE_MOD_MANIFEST_MAX_BYTES, text, missing))
		return;
	std::vector<MarkerMod_t> mods;
	bool ok = false;
	bool bInit = false;
	rapidjson::Document doc;
	doc.Parse(text.c_str(), text.size());
	if (!doc.HasParseError() && doc.IsObject() && doc.HasMember("v") && doc["v"].IsInt() && doc["v"].GetInt() == 1
		&& doc.HasMember("mods") && doc["mods"].IsArray())
	{
		if (doc.HasMember("pid") && doc["pid"].IsUint() && MarkerOwnerRuns(doc["pid"].GetUint()))
			return;
		bInit = doc.HasMember("phase") && doc["phase"].IsString() && !strcmp(doc["phase"].GetString(), "init");
		ok = true;
		for (rapidjson::SizeType i = 0; i < doc["mods"].Size() && i < 64; ++i)
		{
			const rapidjson::Value& v = doc["mods"][i];
			MarkerMod_t m;
			if (!v.IsObject() || !ValidJsonString(v["id"], m.id, 32) || !ValidJsonString(v["version"], m.version, 24)
				|| !ValidJsonString(v["sha256"], m.sha256, 64))
			{
				ok = false;
				break;
			}
			mods.push_back(m);
		}
	}
	DeleteFileW(s_markerPathW.c_str());
	// "init": this mod was loading. "boot": all of them had loaded, so closing the game early
	// looks the same as a crash and it takes a second failure.
	if (ok && bInit && mods.size() == 1)
	{
		const MarkerMod_t& m = mods[0];
		QuarantineAdd(m.id, m.version, kEngineProductNameA(s_ops.product), m.sha256,
			"the game closed while this mod was starting", Today());
		HostLog(FLOWSTATE_ENGINE_LOG_WARN, m.id.c_str(), "quarantined after a failed boot (same hash will not load again)");
		DeleteFileW(s_failCountPathW.c_str());
		return;
	}
	int fails = 0;
	ReadFailCount(fails);
	++fails;
	if (fails >= 2)
	{
		if (ok)
		{
			for (const MarkerMod_t& m : mods)
				QuarantineAdd(m.id, m.version, kEngineProductNameA(s_ops.product), m.sha256,
					"two starts in a row did not reach the first frame", Today());
		}
		else
		{
			std::string flag = "1";
			WriteFileAtomic(s_allOffFlagPathW.c_str(), flag);
		}
		HostLog(FLOWSTATE_ENGINE_LOG_WARN, "", "two failed boots with no single suspect: engine mods are off until the launcher retry or remove");
		DeleteFileW(s_failCountPathW.c_str());
		return;
	}
	char count[16];
	_snprintf_s(count, sizeof(count), _TRUNCATE, "%d", fails);
	WriteFileAtomic(s_failCountPathW.c_str(), count);
}

//-----------------------------------------------------------------------------
// PE and file checks
//-----------------------------------------------------------------------------
static bool PeExportOk(const uint8_t* b, size_t size, const char* expectedExport)
{
	if (!b || size < sizeof(IMAGE_DOS_HEADER))
		return false;
	const IMAGE_DOS_HEADER* dos = (const IMAGE_DOS_HEADER*)b;
	if (dos->e_magic != IMAGE_DOS_SIGNATURE || dos->e_lfanew < (LONG)sizeof(IMAGE_DOS_HEADER))
		return false;
	size_t ntOff = (size_t)dos->e_lfanew;
	if (ntOff + sizeof(DWORD) + sizeof(IMAGE_FILE_HEADER) > size)
		return false;
	if (*(const DWORD*)(b + ntOff) != IMAGE_NT_SIGNATURE)
		return false;
	const IMAGE_FILE_HEADER* fh = (const IMAGE_FILE_HEADER*)(b + ntOff + sizeof(DWORD));
	if (fh->Machine != IMAGE_FILE_MACHINE_AMD64)
		return false;
	if ((fh->Characteristics & IMAGE_FILE_DLL) == 0)
		return false;
	if (fh->NumberOfSections == 0 || fh->NumberOfSections > 96)
		return false;
	size_t optOff = ntOff + sizeof(DWORD) + sizeof(IMAGE_FILE_HEADER);
	if (optOff + fh->SizeOfOptionalHeader > size || fh->SizeOfOptionalHeader < sizeof(IMAGE_OPTIONAL_HEADER64))
		return false;
	const IMAGE_OPTIONAL_HEADER64* opt = (const IMAGE_OPTIONAL_HEADER64*)(b + optOff);
	if (opt->Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC)
		return false;
	if (opt->NumberOfRvaAndSizes <= IMAGE_DIRECTORY_ENTRY_EXPORT)
		return false;
	if (opt->SizeOfImage < sizeof(IMAGE_DOS_HEADER) || opt->SizeOfImage > 256u * 1024u * 1024u)
		return false;
	size_t secOff = optOff + fh->SizeOfOptionalHeader;
	if (secOff + (size_t)fh->NumberOfSections * sizeof(IMAGE_SECTION_HEADER) > size)
		return false;
	const IMAGE_SECTION_HEADER* sec = (const IMAGE_SECTION_HEADER*)(b + secOff);
	for (WORD i = 0; i < fh->NumberOfSections; ++i)
	{
		if ((sec[i].Characteristics & IMAGE_SCN_MEM_WRITE) && (sec[i].Characteristics & IMAGE_SCN_MEM_EXECUTE))
			return false;
	}
	const IMAGE_DATA_DIRECTORY* dir = opt->DataDirectory;
	const IMAGE_DATA_DIRECTORY exp = dir[IMAGE_DIRECTORY_ENTRY_EXPORT];
	if (!exp.VirtualAddress || exp.Size < sizeof(IMAGE_EXPORT_DIRECTORY))
		return false;
	if ((uint64_t)exp.VirtualAddress + exp.Size > opt->SizeOfImage)
		return false;
	const IMAGE_EXPORT_DIRECTORY* ed = (const IMAGE_EXPORT_DIRECTORY*)(b + exp.VirtualAddress);
	if (ed->NumberOfNames != 1 || ed->NumberOfFunctions < 1)
		return false;
	if (ed->AddressOfNames < exp.VirtualAddress || ed->AddressOfNames + 4 > exp.VirtualAddress + exp.Size)
		return false;
	const uint32_t nameRva = *(const uint32_t*)(b + ed->AddressOfNames);
	if (nameRva < exp.VirtualAddress || nameRva + 4 > exp.VirtualAddress + exp.Size)
		return false;
	const char* name = (const char*)(b + nameRva);
	const size_t expLen = strlen(expectedExport);
	if (strncmp(name, expectedExport, expLen) != 0 || name[expLen] != 0)
		return false;
	if (ed->AddressOfNameOrdinals < exp.VirtualAddress || ed->AddressOfNameOrdinals + 2 > exp.VirtualAddress + exp.Size)
		return false;
	const uint16_t ord = *(const uint16_t*)(b + ed->AddressOfNameOrdinals);
	if ((uint32_t)ord >= ed->NumberOfFunctions)
		return false;
	if (ed->AddressOfFunctions < exp.VirtualAddress || ed->AddressOfFunctions + ((uint32_t)ord + 1) * 4 > exp.VirtualAddress + exp.Size)
		return false;
	const uint32_t funcRva = ((const uint32_t*)(b + ed->AddressOfFunctions))[ord];
	if (funcRva == 0)
		return false;
	if (funcRva >= exp.VirtualAddress && funcRva < exp.VirtualAddress + exp.Size)
		return false;
	return true;
}

static bool SameFileId(const FILE_ID_INFO& a, const FILE_ID_INFO& b)
{
	if (a.VolumeSerialNumber != b.VolumeSerialNumber)
		return false;
	return memcmp(&a.FileId, &b.FileId, sizeof(a.FileId)) == 0;
}

static bool LoadVerifiedDll(const std::wstring& path, const std::string& expectSha, uint64_t expectSize,
	const char* exportName, HMODULE* outMod, std::string& err)
{
	err.clear();
	if (PathHasReparse(path.c_str()))
	{
		err = "reparse point";
		return false;
	}
	HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
	if (h == INVALID_HANDLE_VALUE)
	{
		err = "cannot open";
		return false;
	}
	LARGE_INTEGER sz;
	if (!GetFileSizeEx(h, &sz) || sz.QuadPart < 1 || (uint64_t)sz.QuadPart > ENGINE_MOD_MAX_DLL_BYTES)
	{
		CloseHandle(h);
		err = "size";
		return false;
	}
	if ((uint64_t)sz.QuadPart != expectSize)
	{
		CloseHandle(h);
		err = "size mismatch";
		return false;
	}
	uint32_t n = (uint32_t)sz.QuadPart;
	uint8_t* bytes = (uint8_t*)malloc(n);
	if (!bytes)
	{
		CloseHandle(h);
		err = "memory";
		return false;
	}
	uint32_t done = 0;
	while (done < n)
	{
		DWORD got = 0;
		if (!ReadFile(h, bytes + done, n - done > 65536 ? 65536 : n - done, &got, NULL) || got == 0)
			break;
		done += got;
	}
	if (done != n)
	{
		free(bytes);
		CloseHandle(h);
		err = "read";
		return false;
	}
	uint8_t sha[32];
	if (!PluginVerify_Sha256(bytes, n, sha))
	{
		free(bytes);
		CloseHandle(h);
		err = "hash";
		return false;
	}
	char hex[65];
	PluginVerify_Hex(sha, hex);
	if (expectSha != hex)
	{
		free(bytes);
		CloseHandle(h);
		err = "hash mismatch";
		return false;
	}
	free(bytes);
	FILE_ID_INFO idInfo;
	memset(&idInfo, 0, sizeof(idInfo));
	if (!GetFileInformationByHandleEx(h, FileIdInfo, &idInfo, sizeof(idInfo)))
	{
		CloseHandle(h);
		err = "file id";
		return false;
	}
	// Not the mod's own folder: an unlisted DLL there would load without a hash check.
	// Listed extras are already in memory, so imports find them by name.
	HMODULE mod = LoadLibraryExW(path.c_str(), NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
	if (!mod)
	{
		CloseHandle(h);
		err = "load failed";
		return false;
	}
	wchar_t mapped[1024];
	DWORD mn = GetMappedFileNameW(GetCurrentProcess(), mod, mapped, 1024);
	if (mn == 0 || mn >= 1000)
	{
		CloseHandle(h);
		FreeLibrary(mod);
		err = "mapped name";
		return false;
	}
	mapped[mn] = 0;
	wchar_t globalPath[1100];
	if (_snwprintf_s(globalPath, 1100, _TRUNCATE, L"\\\\?\\GLOBALROOT%s", mapped) < 0)
	{
		CloseHandle(h);
		FreeLibrary(mod);
		err = "mapped path";
		return false;
	}
	HANDLE hMap = CreateFileW(globalPath, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
	if (hMap == INVALID_HANDLE_VALUE)
	{
		CloseHandle(h);
		FreeLibrary(mod);
		err = "mapped open";
		return false;
	}
	FILE_ID_INFO mapInfo;
	memset(&mapInfo, 0, sizeof(mapInfo));
	const bool same = GetFileInformationByHandleEx(hMap, FileIdInfo, &mapInfo, sizeof(mapInfo)) && SameFileId(idInfo, mapInfo);
	CloseHandle(hMap);
	CloseHandle(h);
	if (!same)
	{
		FreeLibrary(mod);
		err = "file changed before load";
		return false;
	}
	const uint8_t* base = (const uint8_t*)mod;
	if (exportName && !PeExportOk(base, 0x1000, exportName))
	{
		const IMAGE_DOS_HEADER* dos = (const IMAGE_DOS_HEADER*)base;
		const IMAGE_NT_HEADERS64* nt = (dos->e_magic == IMAGE_DOS_SIGNATURE) ? (const IMAGE_NT_HEADERS64*)(base + dos->e_lfanew) : nullptr;
		if (!nt || !PeExportOk(base, nt->OptionalHeader.SizeOfImage, exportName))
		{
			FreeLibrary(mod);
			err = "export";
			return false;
		}
	}
	*outMod = mod;
	return true;
}

//-----------------------------------------------------------------------------
// Plugin host trampolines for engine mod records
//-----------------------------------------------------------------------------
static EngineModInstance* FromCurrentRec(void)
{
	return EngineMod_FromRec(PluginHost_Current());
}

EngineModInstance* EngineMod_FromRec(CafePluginRec* rec)
{
	if (!rec)
		return nullptr;
	for (int i = 0; i < kMaxEngineMods; ++i)
	{
		if (s_inst[i].mod && &s_inst[i].rec == rec)
			return &s_inst[i];
	}
	return nullptr;
}

static int32_t EngineMod_InitCb(void)
{
	EngineModInstance* inst = FromCurrentRec();
	if (!inst)
		return CAFE_ERR;
	return EngineModApi_InitTrampoline(inst);
}

static int32_t EngineMod_NativeCb(int32_t vm, int32_t fnId)
{
	EngineModInstance* inst = FromCurrentRec();
	if (!inst)
		return CAFE_OK;
	EngineModApi_InvokeNative(inst, vm, fnId);
	return CAFE_OK;
}

static int32_t EngineMod_CommandCb(int32_t cmdId)
{
	EngineModInstance* inst = FromCurrentRec();
	if (!inst)
		return CAFE_OK;
	EngineModApi_InvokeCommand(inst, cmdId);
	return CAFE_OK;
}

static int32_t EngineMod_NetCb(int32_t slot)
{
	EngineModInstance* inst = FromCurrentRec();
	if (!inst || inst->disabled)
		return CAFE_OK;
	void* a = (void*)(intptr_t)slot;
	EngineModHooks_DispatchEvent(FLOWSTATE_ENGINE_EV_MESSAGE, a, nullptr, &inst->pub);
	return CAFE_OK;
}

int32_t EngineMods_HostCall(CafePluginRec*, int cb, int32_t a, int32_t b, bool* invoked)
{
	*invoked = true;
	switch (cb)
	{
	case CAFE_CB_INIT:
		return EngineMod_InitCb();
	case CAFE_CB_NATIVE:
		return EngineMod_NativeCb(a, b);
	case CAFE_CB_COMMAND:
		return EngineMod_CommandCb(a);
	case CAFE_CB_NET:
		return EngineMod_NetCb(a);
	default:
		*invoked = false;
		return CAFE_OK;
	}
}

static void ProductCommandArgc(int32_t* out)
{
	if (out)
		*out = Cafe_cmd_argc();
}

static int32_t ProductCommandArg(int32_t index, char* out, uint32_t cap)
{
	return Cafe_cmd_arg(index, out, cap);
}

//-----------------------------------------------------------------------------
static bool s_opsConfigured = false;

void EngineMods_SetOps(const EngineModHostOps_t* ops)
{
	if (!ops)
		return;
	s_ops = *ops;
	s_opsConfigured = true;
	if (ops->installRoot && ops->installRoot[0])
		wcscpy_s(s_rootW, ops->installRoot);
	EngineModApi_SetModule(ops->moduleBase, ops->moduleSize, ops->product, ops->exeTimestamp, ops->sdkVersion);
	EngineModProductOps po;
	memset(&po, 0, sizeof(po));
	po.entityResolve = ops->entityResolve;
	po.entityClassName = ops->entityClassName;
	po.netvarOffset = ops->netvarOffset;
	po.commandArgc = &ProductCommandArgc;
	po.commandArg = &ProductCommandArg;
	EngineModApi_SetProductOps(&po);
	EngineModApi_SetLog(&HostLog);
	EngineModHooks_SetContext(ops->moduleBase, ops->moduleSize, &HookLog, &FaultHook);
}

static void SetInstallRootDefault(void)
{
	if (s_rootW[0])
		return;
	wchar_t exe[1024];
	const DWORD n = GetModuleFileNameW(NULL, exe, 1024);
	if (!n || n >= 1024)
		return;
	wchar_t* slash = wcsrchr(exe, L'\\');
	if (!slash)
		return;
	slash[1] = 0;
	wcscpy_s(s_rootW, exe);
}

static void InitPaths(void)
{
	const size_t n = wcslen(s_rootW);
	if (n && n + 1 < _countof(s_rootW) && s_rootW[n - 1] != L'\\')
		wcscat_s(s_rootW, L"\\");
	s_rootA = WideToUtf8(s_rootW);
	std::wstring base = s_rootW;
	if (!base.empty() && base.back() != L'\\')
		base += L'\\';
	base += L"platform\\plugins\\";
	s_policyPathW = base + L"engine_mods.json";
	s_quarantinePathW = base + L"engine_quarantine.json";
	s_markerPathW = base + L"engine_boot_" + kEngineProductName(s_ops.product) + L".json";
	s_failCountPathW = base + L"engine_boot_fail_" + kEngineProductName(s_ops.product) + L".txt";
	s_allOffFlagPathW = base + L"engine_all_off_" + kEngineProductName(s_ops.product) + L".flag";
	CreateDirectoryW((std::wstring(s_rootW) + L"platform").c_str(), NULL);
	CreateDirectoryW((std::wstring(s_rootW) + L"platform\\plugins").c_str(), NULL);
}

static bool PolicyAllowed(const EngineModPolicy_t& policy, const std::string& id, const std::string& version,
	const char* product, const std::string& sha, const EngineModManifest_t& man, std::string& why)
{
	if (!policy.enabled)
	{
		why = "engine mods are off in engine_mods.json";
		return false;
	}
	if (!EngineMod_Approved(policy, id.c_str(), version.c_str(), product, sha.c_str()))
	{
		why = "not approved for this product (missing or changed hash; ask again in the launcher)";
		return false;
	}
	for (const EngineModExtra_t& x : man.extra)
	{
		if (!EngineMod_Approved(policy, id.c_str(), version.c_str(), product, x.sha256.c_str()))
		{
			why = x.file + " is not approved (approve this mod again in the launcher)";
			return false;
		}
	}
	return true;
}

static bool LoadOne(const std::wstring& folder, bool dev, const EngineModPolicy_t& policy, bool policyOk)
{
	if (s_ops.product == 0)
		return false;
	std::string folderA = WideToUtf8(folder.c_str());
	if (PathHasReparse(folder.c_str()))
	{
		HostLog(FLOWSTATE_ENGINE_LOG_WARN, "", "refused engine mod: reparse point in folder");
		return false;
	}
	const std::wstring jsonPath = folder + L"\\engine.json";
	std::string text;
	bool missing = false;
	if (!ReadFileBounded(jsonPath.c_str(), ENGINE_MOD_MANIFEST_MAX_BYTES, text, missing))
	{
		HostLog(FLOWSTATE_ENGINE_LOG_WARN, "", "refused engine mod: engine.json missing or unreadable");
		return false;
	}
	EngineModManifest_t man;
	std::string err;
	if (!EngineMod_ParseManifest(text.c_str(), text.size(), man, err))
	{
		HostLog(FLOWSTATE_ENGINE_LOG_WARN, "", ("refused engine mod: engine.json " + err).c_str());
		return false;
	}
	std::wstring leaf = folder;
	const size_t slash = leaf.find_last_of(L"\\/");
	if (slash != std::wstring::npos)
		leaf = leaf.substr(slash + 1);
	const std::string leafA = WideToUtf8(leaf.c_str());
	if (leafA != man.id)
	{
		HostLog(FLOWSTATE_ENGINE_LOG_WARN, man.id.c_str(), "refused engine mod: folder name does not match engine.json id");
		return false;
	}
	{
		wchar_t srcPath[1024];
		if (!WJoin(srcPath, 1024, folder.c_str(), L"\\src"))
			return false;
		const DWORD srcAttr = GetFileAttributesW(srcPath);
		if (srcAttr == INVALID_FILE_ATTRIBUTES || !(srcAttr & FILE_ATTRIBUTE_DIRECTORY) || (srcAttr & FILE_ATTRIBUTE_REPARSE_POINT))
		{
			HostLog(FLOWSTATE_ENGINE_LOG_WARN, man.id.c_str(), "refused engine mod: src/ is missing");
			return false;
		}
	}
	const char* product = kEngineProductNameA(s_ops.product);
	const EngineModProduct_t& prod = s_ops.product == FLOWSTATE_ENGINE_PRODUCT_CLIENT ? man.client : man.server;
	if (!prod.present)
		return false;
	bool buildMatch = false;
	for (uint32_t b : prod.builds)
	{
		if (b == s_ops.exeTimestamp)
			buildMatch = true;
	}
	if (!buildMatch)
	{
		HostLog(FLOWSTATE_ENGINE_LOG_WARN, man.id.c_str(), "not loaded: no build entry for this game executable");
		return false;
	}
	if (!dev)
	{
		if (!policyOk)
		{
			HostLog(FLOWSTATE_ENGINE_LOG_WARN, man.id.c_str(), "not loaded: engine_mods.json missing or malformed");
			return false;
		}
		std::string why;
		if (!PolicyAllowed(policy, man.id, man.version, product, prod.sha256, man, why))
		{
			HostLog(FLOWSTATE_ENGINE_LOG_WARN, man.id.c_str(), ("not loaded: " + why).c_str());
			return false;
		}
	}
	const char* sha8 = prod.sha256.c_str();
	char sha8buf[9];
	memcpy(sha8buf, sha8, 8);
	sha8buf[8] = 0;
	if (EngineMods_IsQuarantined(man.id.c_str(), sha8buf))
	{
		HostLog(FLOWSTATE_ENGINE_LOG_WARN, man.id.c_str(), "not loaded: quarantined hash");
		return false;
	}
	for (int i = 0; i < kMaxEngineMods; ++i)
	{
		if (s_inst[i].mod && s_inst[i].id == man.id)
		{
			HostLog(FLOWSTATE_ENGINE_LOG_WARN, man.id.c_str(), "not loaded: this id is already loaded");
			return false;
		}
	}
	int slot = -1;
	for (int i = 0; i < kMaxEngineMods; ++i)
	{
		if (!s_inst[i].mod)
		{
			slot = i;
			break;
		}
	}
	if (slot < 0)
	{
		HostLog(FLOWSTATE_ENGINE_LOG_WARN, man.id.c_str(), "not loaded: too many engine mods");
		return false;
	}
	// Before any of its code can run: this hash is the suspect if the game dies here.
	WriteBootMarker({ MarkerMod_t{ man.id, man.version, prod.sha256 } }, "init");
	// Extra DLLs first, from the mod's own folder only.
	std::vector<HMODULE> loadedExtras;
	for (const EngineModExtra_t& x : man.extra)
	{
		const std::wstring xp = folder + L"\\" + std::wstring(x.file.begin(), x.file.end());
		HMODULE extraMod = nullptr;
		std::string xerr;
		if (!LoadVerifiedDll(xp, x.sha256, x.size, nullptr, &extraMod, xerr))
		{
			for (HMODULE hm : loadedExtras)
				FreeLibrary(hm);
			HostLog(FLOWSTATE_ENGINE_LOG_WARN, man.id.c_str(), ("not loaded: extra " + x.file + " " + xerr).c_str());
			return false;
		}
		loadedExtras.push_back(extraMod);
	}
	const std::wstring dllPath = folder + L"\\" + std::wstring(prod.file.begin(), prod.file.end());
	HMODULE mod = nullptr;
	std::string lerr;
	if (!LoadVerifiedDll(dllPath, prod.sha256, prod.size, "FlowstateEngine_Init", &mod, lerr))
	{
		for (HMODULE hm : loadedExtras)
			FreeLibrary(hm);
		HostLog(FLOWSTATE_ENGINE_LOG_WARN, man.id.c_str(), ("not loaded: " + prod.file + " " + lerr).c_str());
		return false;
	}
	EngineModInstance& inst = s_inst[slot];
	inst.manifest = man;
	inst.mod = mod;
	inst.size = prod.size;
	PluginVerify_Unhex(prod.sha256.c_str(), inst.sha);
	PluginVerify_Hex(inst.sha, inst.shaHex);
	memcpy(inst.sha8, inst.shaHex, 8);
	inst.sha8[8] = 0;
	inst.id = man.id;
	inst.version = man.version;
	inst.folder = folderA;
	inst.installRoot = s_rootA;
	inst.modDir = folderA;
	inst.installRootW = s_rootW;
	inst.modDirW = folder;
	if (!inst.installRootW.empty() && inst.installRootW.back() != L'\\')
		inst.installRootW.push_back(L'\\');
	if (!inst.modDirW.empty() && inst.modDirW.back() != L'\\')
		inst.modDirW.push_back(L'\\');
	inst.installRoot = WideToUtf8(inst.installRootW.c_str());
	inst.modDir = WideToUtf8(inst.modDirW.c_str());
	inst.sdkVersion = s_ops.sdkVersion ? s_ops.sdkVersion : "";
	inst.dev = dev;
	inst.disabled = false;
	inst.inited = false;
	inst.faulted = false;
	inst.initRan = false;
	inst.initOk = false;
	inst.nNatives = 0;
	inst.nCmds = 0;
	memset(&inst.rec, 0, sizeof(inst.rec));
	strncpy_s(inst.rec.id, man.id.c_str(), _TRUNCATE);
	strncpy_s(inst.rec.version, man.version.c_str(), _TRUNCATE);
	strncpy_s(inst.rec.tier, "engine", _TRUNCATE);
	strncpy_s(inst.rec.realm, product, _TRUNCATE);
	strncpy_s(inst.rec.shaHex, inst.shaHex, _TRUNCATE);
	strncpy_s(inst.rec.sha8, inst.sha8, _TRUNCATE);
	// The message layer pairs the two halves by id and the first bytes of this field.
	// The client and server DLLs of one mod never share a file hash, so it holds the version.
	const uint32_t nPair = PluginHost_Fnv1a32(man.version.c_str());
	memcpy(inst.rec.sha, &nPair, sizeof(nPair));
	inst.rec.artifactSize = (uint32_t)prod.size;
	inst.rec.caps = 0x7FF;
	inst.rec.source = dev ? CAFE_SRC_DEV : CAFE_SRC_OPERATOR;
	inst.rec.inited = 0;
	inst.rec.disabled = 0;
	EngineModApi_Fill(inst);
	if (dev)
		HostLog(FLOWSTATE_ENGINE_LOG_WARN, inst.id.c_str(),
			"DEV LANE: loading unapproved engine build - this is a -engine_dev -devsdk build, not an approved file");
	const int32_t rc = PluginHost_Call(&inst.rec, CAFE_CB_INIT, 0, 0);
	if (rc != CAFE_OK || !inst.initOk || inst.faulted || inst.disabled)
	{
		inst.disabled = true;
		inst.rec.disabled = 1;
		EngineModHooks_RemoveOwner(&inst.pub);
		EngineModApi_Free(inst);
		HostLog(FLOWSTATE_ENGINE_LOG_WARN, inst.id.c_str(),
			inst.faulted ? "Init faulted; mod disabled, hooks and patches removed"
				: "Init returned false; mod disabled, hooks and patches removed");
		// Its code has run and may have left a thread or a pointer behind, so the DLL stays
		// mapped and the slot is not used again.
		return false;
	}
	inst.inited = true;
	inst.rec.inited = 1;
	s_markerMods.push_back(MarkerMod_t{ man.id, man.version, prod.sha256 });
	PluginHost_AddNetPeer(&inst.rec);
	Msg(eDLL_T::ENGINE, "[ENGINE] loaded %s@%s %s sha %s (%s)\n", inst.id.c_str(), inst.version.c_str(),
		product, inst.sha8, dev ? "dev" : "approved");
	return true;
}

static bool LoadDev(const wchar_t* arg)
{
	wchar_t dir[1024];
	const DWORD nFull = GetFullPathNameW(arg, _countof(dir), dir, nullptr);
	if (!nFull || nFull >= _countof(dir))
		return false;
	Warning(eDLL_T::ENGINE, "[ENGINE] DEV LANE: -engine_dev loads unapproved engine builds\n");
	EngineModPolicy_t policy;
	wchar_t pat[1024];
	if (!WJoin(pat, 1024, dir, L"\\engine.json"))
		return false;
	const DWORD attr = GetFileAttributesW(pat);
	bool any = false;
	if (attr != INVALID_FILE_ATTRIBUTES)
		any = LoadOne(dir, true, policy, false);
	else
	{
		wchar_t wild[1024];
		if (!WJoin(wild, 1024, dir, L"\\*"))
			return false;
		WIN32_FIND_DATAW fd;
		HANDLE h = FindFirstFileW(wild, &fd);
		if (h == INVALID_HANDLE_VALUE)
		{
			Warning(eDLL_T::ENGINE, "[ENGINE] -engine_dev folder not found: %ls\n", dir);
			return false;
		}
		int seen = 0;
		do
		{
			if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY))
				continue;
			if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0)
				continue;
			if (++seen > 64)
				break;
			wchar_t sub[1024];
			if (WJoin(sub, 1024, dir, fd.cFileName) && WJoin(wild, 1024, sub, L"\\engine.json"))
			{
				if (GetFileAttributesW(wild) != INVALID_FILE_ATTRIBUTES)
					any = LoadOne(sub, true, policy, false) || any;
			}
		} while (FindNextFileW(h, &fd));
		FindClose(h);
	}
	return any;
}

// From here to the first frame every loaded mod is a suspect.
static void FinishBootMarker(void)
{
	if (s_markerMods.empty())
	{
		if (s_bMarkerActive)
			DeleteFileW(s_markerPathW.c_str());
		s_bMarkerActive = false;
		return;
	}
	const std::vector<MarkerMod_t> mods = s_markerMods;
	WriteBootMarker(mods, "boot");
}

bool EngineMods_Load(const EngineModDir_t* dirs, int nDirs)
{
	if (s_bLoaded)
		return EngineMods_Count() > 0;
	s_bLoaded = true;
	if (!s_opsConfigured)
		return false;
	SetInstallRootDefault();
	InitPaths();
	if (CommandLine()->CheckParm("-no_engine_mods"))
	{
		Msg(eDLL_T::ENGINE, "[ENGINE] -no_engine_mods: engine mods off\n");
		return false;
	}
	std::string flag;
	bool missing = false;
	if (ReadFileBounded(s_allOffFlagPathW.c_str(), 64, flag, missing))
	{
		HostLog(FLOWSTATE_ENGINE_LOG_WARN, "", "engine mods are off until retry or remove in the launcher (engine_all_off flag)");
		return false;
	}
	LoadQuarantine();
	HandleBootMarker();
	if (s_bAllOff)
	{
		HostLog(FLOWSTATE_ENGINE_LOG_WARN, "", "engine mods stay off this boot (malformed quarantine)");
		return false;
	}
	const char* devDir = CommandLine()->ParmValue("-engine_dev", (const char*)nullptr);
	if (devDir && devDir[0] && devDir[0] != '-')
	{
		if (!CommandLine()->CheckParm("-devsdk"))
			Warning(eDLL_T::ENGINE, "[ENGINE] -engine_dev requires -devsdk; ignored\n");
		else
		{
			wchar_t wide[1024];
			if (MultiByteToWideChar(CP_ACP, 0, devDir, -1, wide, 1024) > 0)
				LoadDev(wide);
			FinishBootMarker();
			return EngineMods_Count() > 0;
		}
	}
	// Policy file (consent and pinning).
	EngineModPolicy_t policy;
	bool policyOk = false;
	std::string policyText;
	bool policyMissing = false;
	std::wstring policyPath;
	const char* overridePath = CommandLine()->ParmValue("-engine_mods", (const char*)nullptr);
	if (s_ops.product == FLOWSTATE_ENGINE_PRODUCT_SERVER && overridePath && overridePath[0] && overridePath[0] != '-')
	{
		wchar_t wide[1024];
		if (MultiByteToWideChar(CP_ACP, 0, overridePath, -1, wide, 1024) > 0)
			policyPath = wide;
	}
	else
	{
		policyPath = s_policyPathW;
	}
	if (ReadFileBounded(policyPath.c_str(), ENGINE_MOD_POLICY_MAX_BYTES, policyText, policyMissing))
	{
		std::string err;
		if (EngineMod_ParsePolicy(policyText.c_str(), policyText.size(), policy, err))
			policyOk = true;
		else
			Warning(eDLL_T::ENGINE, "[ENGINE] engine_mods.json malformed: %s\n", err.c_str());
	}
	else if (!policyMissing)
		Warning(eDLL_T::ENGINE, "[ENGINE] engine_mods.json unreadable: no engine mods load\n");
	else
		Msg(eDLL_T::ENGINE, "[ENGINE] engine_mods.json missing: no engine mods load\n");
	if (policyOk && !policy.enabled)
		Msg(eDLL_T::ENGINE, "[ENGINE] engine mods are off in engine_mods.json\n");
	// Mod order, dependencies first; by name inside one mod.
	std::vector<std::wstring> folders;
	if (dirs && nDirs > 0)
	{
		for (int i = 0; i < nDirs && i < 1024; ++i)
		{
			const std::string& base = dirs[i].basePath;
			if (base.empty())
				continue;
			wchar_t baseW[1024];
			if (MultiByteToWideChar(CP_ACP, 0, base.c_str(), -1, baseW, 1024) <= 0)
				continue;
			wchar_t engW[1024];
			if (!WJoin(engW, 1024, baseW, L"engine"))
				continue;
			wchar_t wild[1024];
			if (!WJoin(wild, 1024, engW, L"\\*"))
				continue;
			WIN32_FIND_DATAW fd;
			HANDLE h = FindFirstFileW(wild, &fd);
			if (h == INVALID_HANDLE_VALUE)
				continue;
			int seen = 0;
			const size_t nFirst = folders.size();
			do
			{
				if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY))
					continue;
				if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0)
					continue;
				if (++seen > 16 || folders.size() >= 64)
					break;
				wchar_t sub[1024];
				if (WJoin(sub, 1024, engW, fd.cFileName))
					folders.push_back(sub);
			} while (FindNextFileW(h, &fd));
			FindClose(h);
			std::sort(folders.begin() + static_cast<ptrdiff_t>(nFirst), folders.end());
		}
	}
	int loaded = 0;
	for (const std::wstring& f : folders)
		loaded += LoadOne(f, false, policy, policyOk) ? 1 : 0;
	FinishBootMarker();
	return loaded > 0;
}

void EngineMods_OnFrame(void)
{
	if (!s_bAnyBootFrame && s_bLoaded)
	{
		s_bAnyBootFrame = true;
		ClearBootMarker();
	}
	RemoveFaultedHooks();
	EngineModHooks_DispatchEvent(FLOWSTATE_ENGINE_EV_FRAME, nullptr, nullptr);
}

void EngineMods_OnEvent(int32_t eventId, void* a, void* b)
{
	EngineModHooks_DispatchEvent(eventId, a, b);
}

void EngineMods_Shutdown(void)
{
	if (!s_bLoaded)
		return;
	if (!PluginHost_IsMainThread())
	{
		Warning(eDLL_T::ENGINE, "[ENGINE] shutdown called off the main thread; skipped\n");
		return;
	}
	EngineModHooks_DispatchEvent(FLOWSTATE_ENGINE_EV_SHUTDOWN, nullptr, nullptr);
	for (int i = 0; i < kMaxEngineMods; ++i)
	{
		EngineModInstance& inst = s_inst[i];
		if (!inst.mod)
			continue;
		if (inst.inited && !inst.disabled)
			PluginHost_RemoveNetPeer(&inst.rec);
		inst.inited = false;
		inst.rec.inited = 0;
		// Hooks stay: other threads are still running through them.
		EngineModHooks_RemoveOwnerEvents(&inst.pub);
	}
	s_bLoaded = false;
}

int32_t EngineMods_Count(void)
{
	int n = 0;
	for (int i = 0; i < kMaxEngineMods; ++i)
		if (s_inst[i].mod && s_inst[i].inited && !s_inst[i].disabled)
			++n;
	return n;
}

bool EngineMods_HasLoaded(void)
{
	return EngineMods_Count() > 0;
}

bool EngineMods_HasToken(const char* id, const char* sha8)
{
	if (!id || !sha8)
		return false;
	for (int i = 0; i < kMaxEngineMods; ++i)
	{
		const EngineModInstance& inst = s_inst[i];
		if (inst.inited && !inst.disabled && inst.id == id && strcmp(inst.sha8, sha8) == 0)
			return true;
	}
	return false;
}

int EngineMods_CopyAttestTokens(char out[][48], int max)
{
	if (!out || max <= 0)
		return 0;
	int n = 0;
	for (int i = 0; i < kMaxEngineMods && n < max; ++i)
	{
		const EngineModInstance& inst = s_inst[i];
		if (!inst.mod || !inst.inited || inst.disabled)
			continue;
		if (EngineMod_FormatAttestToken(inst.id.c_str(), inst.sha8, out[n], 48))
			++n;
	}
	return n;
}

void EngineMods_PrintReport(void)
{
	Msg(eDLL_T::ENGINE, "[ENGINE] %d engine mod(s) loaded\n", EngineMods_Count());
	for (int i = 0; i < kMaxEngineMods; ++i)
	{
		const EngineModInstance& inst = s_inst[i];
		if (!inst.mod)
			continue;
		Msg(eDLL_T::ENGINE, "[ENGINE] %s@%s %s sha %s %s%s\n", inst.id.c_str(), inst.version.c_str(),
			kEngineProductNameA(s_ops.product), inst.sha8,
			inst.dev ? "dev" : "approved",
			inst.disabled ? " disabled" : inst.inited ? "" : " not inited");
	}
}

//-----------------------------------------------------------------------------
// Crash helpers
//-----------------------------------------------------------------------------
static bool AddrInModule(const EngineModInstance& inst, const void* addr, size_t limit)
{
	if (!inst.mod || !addr)
		return false;
	const uint8_t* base = (const uint8_t*)inst.mod;
	const IMAGE_DOS_HEADER* dos = (const IMAGE_DOS_HEADER*)base;
	if (dos->e_magic != IMAGE_DOS_SIGNATURE)
		return false;
	const IMAGE_NT_HEADERS64* nt = (const IMAGE_NT_HEADERS64*)(base + dos->e_lfanew);
	const uint8_t* p = (const uint8_t*)addr;
	return p >= base && p < base + nt->OptionalHeader.SizeOfImage && (size_t)(p - base) < limit;
}

static bool FindCrashMod(const void* addr, char* outName, size_t cap, int* outIndex)
{
	for (int i = 0; i < kMaxEngineMods; ++i)
	{
		const EngineModInstance& inst = s_inst[i];
		if (!inst.mod)
			continue;
		if (!AddrInModule(inst, addr, 256u * 1024u * 1024u))
			continue;
		if (outName && cap)
			_snprintf_s(outName, cap, _TRUNCATE, "%s@%s sha %s", inst.id.c_str(), inst.version.c_str(), inst.sha8);
		if (outIndex)
			*outIndex = i;
		return true;
	}
	return false;
}

bool EngineMods_CrashSuspect(const void* addr, char* outName, size_t cap)
{
	return FindCrashMod(addr, outName, cap, nullptr);
}

bool EngineMods_CrashSuspectFrames(const void* addr, const void* const* frames, int nFrames, char* outName, size_t cap)
{
	if (FindCrashMod(addr, outName, cap, nullptr))
		return true;
	if (!frames)
		return false;
	for (int i = 0; i < nFrames && i < 512; ++i)
	{
		if (frames[i] && FindCrashMod(frames[i], outName, cap, nullptr))
			return true;
	}
	return false;
}

bool EngineMods_CrashModded(void)
{
	for (int i = 0; i < kMaxEngineMods; ++i)
	{
		const EngineModInstance& inst = s_inst[i];
		if (inst.mod && inst.inited && !inst.disabled)
			return true;
	}
	return false;
}

int EngineMods_CrashLinesFrames(const void* faultAddr, const void* const* frames, int nFrames, char* out, size_t cap)
{
	if (!out || cap < 16)
		return 0;
	bool bAny = false;
	for (const EngineModInstance& inst : s_inst)
		bAny |= inst.mod != nullptr;
	if (!bAny)
		return 0;
	int pos = 0;
	const bool modded = EngineMods_CrashModded();
	pos += _snprintf_s(out + pos, cap - pos, _TRUNCATE, "\tmodded = %d\n", modded ? 1 : 0);
	char suspect[128] = "";
	const bool inMod = EngineMods_CrashSuspectFrames(faultAddr, frames, nFrames, suspect, sizeof(suspect));
	if (inMod)
		pos += _snprintf_s(out + pos, cap - pos, _TRUNCATE, "\tfirst_suspect_engine_mod = \"%s\"\n", suspect);
	int count = 0;
	for (int i = 0; i < kMaxEngineMods; ++i)
	{
		const EngineModInstance& inst = s_inst[i];
		if (!inst.mod || !inst.inited || inst.disabled)
			continue;
		if (++count > 16)
			break;
		pos += _snprintf_s(out + pos, cap - pos, _TRUNCATE, "\tengine_mod = \"%s@%s sha %s %s\"\n",
			inst.id.c_str(), inst.version.c_str(), inst.sha8, inst.dev ? "dev" : "approved");
	}
	return pos;
}

int EngineMods_CrashLines(const void* faultAddr, char* out, size_t cap)
{
	return EngineMods_CrashLinesFrames(faultAddr, nullptr, 0, out, cap);
}
