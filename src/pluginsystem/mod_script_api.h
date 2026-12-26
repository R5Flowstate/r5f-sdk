#pragma once

// Engine-free core of the ModJson/ModFile/ModHttp script natives.
//
// Every script native takes the mod id first and resolves it to an enabled
// mod before calling in here. Mods in one script VM can call each other's ids,
// so the mod id scopes JSON handles, file quotas and HTTP hosts per mod; it is
// not isolation between mods.

#include <stdint.h>
#include <stddef.h>
#include <string>
#include <utility>
#include <vector>
#include "cafe_plugin/cafe_plugin.h"

#define MODSCRIPT_JSON_TEXT_MAX        (1024 * 1024)
#define MODSCRIPT_JSON_DEPTH_MAX       32
#define MODSCRIPT_JSON_HANDLES         64
#define MODSCRIPT_JSON_SIZE_MAX        (1024 * 1024)
#define MODSCRIPT_JSON_PATH_MAX        256
#define MODSCRIPT_FILE_MAX             (4 * 1024 * 1024)
#define MODSCRIPT_FILE_PATH_MAX        CAFE_FILE_PATH_MAX
#define MODSCRIPT_FILE_COUNT_MAX       CAFE_FILES_COUNT_MAX
#define MODSCRIPT_FILE_TOTAL_MAX       CAFE_FILES_TOTAL_MAX
#define MODSCRIPT_HTTP_URL_MAX         CAFE_HTTP_URL_MAX
#define MODSCRIPT_HTTP_REQ_MAX         CAFE_HTTP_REQ_MAX
#define MODSCRIPT_HTTP_BODY_MAX        CAFE_HTTP_BODY_MAX
#define MODSCRIPT_HTTP_MAX             CAFE_HTTP_MAX
#define MODSCRIPT_HTTP_HEADERS_MAX     CAFE_HTTP_MAX
#define MODSCRIPT_HTTP_HEADER_LINE_MAX 1152
#define MODSCRIPT_HTTP_HEADER_TEXT_MAX (16 * 1024)
#define MODSCRIPT_HTTP_HOSTS_MAX       CAFE_HOSTS_MAX
#define MODSCRIPT_HTTP_TIMES_MAX       30
#define MODSCRIPT_HTTP_WINDOW_SEC      60.0
#define MODSCRIPT_TOKEN_HANDLES        4
#define MODSCRIPT_TOKEN_BATCH          2048
#define MODSCRIPT_CON_MAX_NAMES        128
#define MODSCRIPT_CON_MAX_ARGS         32
#define MODSCRIPT_CON_MAX_LINE         1024
#define MODSCRIPT_CON_MAX_QUEUE        64
#define MODSCRIPT_CON_KEY_MAX          64
#define MODSCRIPT_CON_HELP_MAX         256
#define MODSCRIPT_CON_VM_COUNT         3

// Shared validation rules (the same ones plugin manifests, headers and URLs use).
bool ModScript_HasNul(const char* psz, size_t nLen);
bool ModScript_HostOk(const char* pszHost, size_t nLen);
bool ModScript_HeaderNameOk(const char* pszName, size_t nLen);
bool ModScript_HeaderValueOk(const char* pszValue, size_t nLen);
// One "Name: value" line (no line break); false and empty outputs when malformed.
bool ModScript_ParseHeaderLine(const char* pszLine, size_t nLen, std::string& outName, std::string& outValue);
// Header text as one "Name: value" per line, at most nMaxHeaders lines.
bool ModScript_ParseHeaders(const char* pszText, size_t nLen,
	std::vector<std::pair<std::string, std::string>>& outHeaders, int nMaxHeaders);
// https:// only, host must be in hosts[], no credentials/fragment/backslash/..
bool ModScript_UrlOk(const char* pszUrl, size_t nLen, const char* const* ppHosts, int nHosts);
// Console command names: [a-z][a-z0-9_]{2,63}, case-insensitive matching.
bool ModScript_ConNameOk(const char* pszName, size_t nLen);
// Quoted JSON literal, pure ASCII (UTF-8 decoded; invalid bytes become U+FFFD).
std::string ModScript_JsonQuote(const char* pszText, size_t nLen);

struct ModFileQuota_t
{
	uint32_t used;
	uint32_t count;
	uint64_t budgetLastMs;
	double budgetBytes;
};

// File API under a root directory (root itself is created when missing).
bool ModFiles_PathOk(const char* pszPath, uint32_t nLen);
void ModFiles_QuotaInit(ModFileQuota_t* pQuota);
bool ModFiles_EnsureRoot(const wchar_t* pszRoot);
int32_t ModFiles_Read(const wchar_t* pszRoot, const char* pszPath, uint32_t nLen, void* pBuf, uint32_t nCap);
int32_t ModFiles_Write(const wchar_t* pszRoot, ModFileQuota_t* pQuota, const char* pszPath, uint32_t nLen,
	const void* pData, uint32_t nDataLen);
int32_t ModFiles_Delete(const wchar_t* pszRoot, ModFileQuota_t* pQuota, const char* pszPath, uint32_t nLen);
int32_t ModFiles_List(const wchar_t* pszRoot, const char* pszDir, uint32_t nLen, char* pBuf, uint32_t nCap);
int32_t ModFiles_Size(const wchar_t* pszRoot, const char* pszPath, uint32_t nLen);
bool ModFiles_IsFolder(const wchar_t* pszRoot, const char* pszPath, uint32_t nLen);
int32_t ModFiles_SpaceRemaining(const ModFileQuota_t* pQuota);
void ModFiles_Measure(const wchar_t* pszRoot, uint32_t* pUsed, uint32_t* pCount);

struct ModScriptConLine_t
{
	std::string name;
	std::vector<std::string> args;
};

// Per-VM and process-wide console command bookkeeping: names, the queue and
// the staged args of the command being run. Engine-free.
class ModScriptConHub
{
public:
	ModScriptConHub();
	~ModScriptConHub();

	// 0 refused, 1 added to this VM (name already registered by another VM),
	// 2 added to this VM and newly owned (needs a new engine command).
	int Register(int nVm, const std::string& name);
	// Undoes a Register that returned 2 when the engine command could not be made.
	void Forget(int nVm, const std::string& name);
	bool IsOwned(const std::string& name) const;
	bool VmHas(int nVm, const std::string& name) const;
	void ResetVm(int nVm);
	void Reset();

	bool Queue(const std::string& name, const std::vector<std::string>& args);
	bool Pop(ModScriptConLine_t& out);
	size_t QueuedCount() const;

	void SetStaged(int nVm, const std::vector<std::string>& args);
	std::vector<std::string> Staged(int nVm) const;
	void ClearStaged(int nVm);
	int OwnedCount() const;

private:
	struct Impl;
	Impl* m_pImpl;
};

// Per-VM state: JSON handles, file quotas. Freed by Reset() at VM end.
class ModScriptHub
{
public:
	ModScriptHub();
	~ModScriptHub();
	ModScriptHub(const ModScriptHub&) = delete;
	ModScriptHub& operator=(const ModScriptHub&) = delete;

	void Reset();

	int JsonParse(const std::string& modNs, const char* pszText, size_t nLen);
	int JsonNew(const std::string& modNs);
	void JsonFree(const std::string& modNs, int nHandle);
	// Token stream for Flowstate_DecodeJSON: up to MODSCRIPT_TOKEN_BATCH per call;
	// the handle frees itself when the stream ends.
	int JsonTokenOpen(const char* pszText, size_t nLen);
	void JsonTokenNext(int nHandle, std::vector<std::string>& out);
	void JsonTokenClose(int nHandle);
	std::string JsonType(const std::string& modNs, int nHandle, const std::string& path) const;
	int JsonSize(const std::string& modNs, int nHandle, const std::string& path) const;
	void JsonKeys(const std::string& modNs, int nHandle, const std::string& path, std::vector<std::string>& outKeys) const;
	bool JsonGetInt(const std::string& modNs, int nHandle, const std::string& path, int32_t& outValue) const;
	bool JsonGetFloat(const std::string& modNs, int nHandle, const std::string& path, float& outValue) const;
	bool JsonGetBool(const std::string& modNs, int nHandle, const std::string& path, bool& outValue) const;
	bool JsonGetString(const std::string& modNs, int nHandle, const std::string& path, std::string& outValue) const;
	bool JsonSetInt(const std::string& modNs, int nHandle, const std::string& path, int32_t nValue);
	bool JsonSetFloat(const std::string& modNs, int nHandle, const std::string& path, float flValue);
	bool JsonSetBool(const std::string& modNs, int nHandle, const std::string& path, bool bValue);
	bool JsonSetString(const std::string& modNs, int nHandle, const std::string& path, const std::string& value);
	bool JsonSetObject(const std::string& modNs, int nHandle, const std::string& path);
	bool JsonSetArray(const std::string& modNs, int nHandle, const std::string& path);
	bool JsonAppendInt(const std::string& modNs, int nHandle, const std::string& path, int32_t nValue);
	bool JsonAppendFloat(const std::string& modNs, int nHandle, const std::string& path, float flValue);
	bool JsonAppendBool(const std::string& modNs, int nHandle, const std::string& path, bool bValue);
	bool JsonAppendString(const std::string& modNs, int nHandle, const std::string& path, const std::string& value);
	bool JsonAppendObject(const std::string& modNs, int nHandle, const std::string& path);
	bool JsonAppendArray(const std::string& modNs, int nHandle, const std::string& path);
	bool JsonRemove(const std::string& modNs, int nHandle, const std::string& path);
	std::string JsonStringify(const std::string& modNs, int nHandle) const;

	// Per-mod file quota for this VM, measured from disk on first use.
	ModFileQuota_t* FileQuota(const std::string& modNs, const wchar_t* pszRoot);

	struct Impl;

private:
	Impl* m_pImpl;
};
