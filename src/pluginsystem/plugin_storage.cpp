#include "core/stdafx.h"
#include "pluginhost.h"
#include "mod_script_api.h"

static bool IdOk(const char* id)
{
	if (!id)
		return false;
	uint32_t n = 0;
	while (id[n])
	{
		char c = id[n];
		bool ok = (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_';
		if (!ok)
			return false;
		++n;
	}
	return n >= 3 && n <= 32 && id[0] != '_';
}

static bool KeyOk(const char* key, uint32_t keyLen)
{
	if (!key || keyLen < 1 || keyLen > CAFE_STORAGE_KEY_MAX)
		return false;
	if (keyLen == 1 && key[0] == '.')
		return false;
	if (keyLen == 2 && key[0] == '.' && key[1] == '.')
		return false;
	for (uint32_t i = 0; i < keyLen; ++i)
	{
		char c = key[i];
		bool ok = (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '.' || c == '-';
		if (!ok)
			return false;
	}
	if (key[keyLen - 1] == '.')
		return false;
	uint32_t base = 0;
	while (base < keyLen && key[base] != '.')
		++base;
	if (base == 3)
	{
		if ((key[0] == 'c' && key[1] == 'o' && key[2] == 'n') || (key[0] == 'p' && key[1] == 'r' && key[2] == 'n') || (key[0] == 'a' && key[1] == 'u' && key[2] == 'x') || (key[0] == 'n' && key[1] == 'u' && key[2] == 'l'))
			return false;
	}
	if (base == 4 && key[3] >= '1' && key[3] <= '9')
	{
		if ((key[0] == 'c' && key[1] == 'o' && key[2] == 'm') || (key[0] == 'l' && key[1] == 'p' && key[2] == 't'))
			return false;
	}
	return true;
}

static bool Join(wchar_t* dst, uint32_t cap, const wchar_t* a, const wchar_t* b)
{
	if (!dst || !a || !b || cap < 4)
		return false;
	size_t na = wcslen(a);
	size_t nb = wcslen(b);
	if (na + 1 + nb + 1 > cap)
		return false;
	memcpy(dst, a, na * sizeof(wchar_t));
	dst[na] = L'\\';
	memcpy(dst + na + 1, b, nb * sizeof(wchar_t));
	dst[na + 1 + nb] = 0;
	return true;
}

static bool PluginDir(const char* id, wchar_t* dst, uint32_t cap)
{
	const wchar_t* root = PluginHost_Root();
	if (!root || !root[0] || !IdOk(id))
		return false;
	wchar_t idw[40];
	size_t n = strlen(id);
	for (size_t i = 0; i < n; ++i)
		idw[i] = (wchar_t)(unsigned char)id[i];
	idw[n] = 0;
	wchar_t a[MAX_PATH];
	wchar_t b[MAX_PATH];
	if (!Join(a, MAX_PATH, root, L"platform"))
		return false;
	if (!Join(b, MAX_PATH, a, L"plugin_data"))
		return false;
	return Join(dst, cap, b, idw);
}

static bool KvPath(const char* id, const char* key, uint32_t keyLen, wchar_t* dst, uint32_t cap)
{
	wchar_t dir[MAX_PATH];
	if (!PluginDir(id, dir, MAX_PATH))
		return false;
	wchar_t kv[MAX_PATH];
	if (!Join(kv, MAX_PATH, dir, L"kv"))
		return false;
	wchar_t keyw[80];
	if (keyLen >= 80)
		return false;
	for (uint32_t i = 0; i < keyLen; ++i)
		keyw[i] = (wchar_t)(unsigned char)key[i];
	keyw[keyLen] = 0;
	return Join(dst, cap, kv, keyw);
}

static bool EnsureDir(const wchar_t* path)
{
	if (!path || !path[0])
		return false;
	if (CreateDirectoryW(path, NULL))
		return true;
	return GetLastError() == ERROR_ALREADY_EXISTS;
}

static bool EnsureKv(const char* id)
{
	const wchar_t* root = PluginHost_Root();
	wchar_t platform[MAX_PATH];
	wchar_t data[MAX_PATH];
	wchar_t plug[MAX_PATH];
	wchar_t kv[MAX_PATH];
	if (!Join(platform, MAX_PATH, root, L"platform"))
		return false;
	if (!Join(data, MAX_PATH, platform, L"plugin_data"))
		return false;
	if (!PluginDir(id, plug, MAX_PATH))
		return false;
	if (!Join(kv, MAX_PATH, plug, L"kv"))
		return false;
	if (!EnsureDir(platform) || !EnsureDir(data) || !EnsureDir(plug) || !EnsureDir(kv))
		return false;
	return true;
}

static bool FileSizeOf(const wchar_t* path, uint64_t* out)
{
	WIN32_FILE_ATTRIBUTE_DATA info;
	if (!GetFileAttributesExW(path, GetFileExInfoStandard, &info))
		return false;
	if (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
		return false;
	*out = ((uint64_t)info.nFileSizeHigh << 32) | info.nFileSizeLow;
	return true;
}

uint32_t PluginStorage_Measure(const char* id)
{
	wchar_t dir[MAX_PATH];
	wchar_t kv[MAX_PATH];
	if (!PluginDir(id, dir, MAX_PATH))
		return 0;
	if (!Join(kv, MAX_PATH, dir, L"kv"))
		return 0;
	wchar_t pat[MAX_PATH];
	if (!Join(pat, MAX_PATH, kv, L"*"))
		return 0;
	WIN32_FIND_DATAW fd;
	HANDLE h = FindFirstFileW(pat, &fd);
	if (h == INVALID_HANDLE_VALUE)
		return 0;
	uint64_t sum = 0;
	int n = 0;
	bool over = false;
	do
	{
		if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
			continue;
		++n;
		if (n > 4096)
		{
			over = true;
			break;
		}
		uint64_t sz = ((uint64_t)fd.nFileSizeHigh << 32) | fd.nFileSizeLow;
		sum += sz;
		if (sum > CAFE_STORAGE_TOTAL_MAX)
			over = true;
	} while (FindNextFileW(h, &fd));
	FindClose(h);
	if (over)
		return 0xFFFFFFFFu;
	return (uint32_t)sum;
}

int32_t PluginStorage_Get(CafePluginRec* p, const char* key, uint32_t keyLen, void* buf, uint32_t cap)
{
	if (!p || !KeyOk(key, keyLen))
		return CAFE_BADARG;
	wchar_t path[MAX_PATH];
	if (!KvPath(p->id, key, keyLen, path, MAX_PATH))
		return CAFE_ERR;
	uint64_t sz = 0;
	if (!FileSizeOf(path, &sz))
		return CAFE_NOTFOUND;
	if (sz > CAFE_STORAGE_TOTAL_MAX)
		return CAFE_ERR;
	if (cap == 0)
		return (int32_t)sz;
	if (!buf || cap < sz)
		return CAFE_ERR;
	HANDLE h = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
	if (h == INVALID_HANDLE_VALUE)
		return CAFE_NOTFOUND;
	DWORD got = 0;
	BOOL ok = TRUE;
	uint32_t left = (uint32_t)sz;
	uint8_t* out = (uint8_t*)buf;
	while (left && ok)
	{
		DWORD chunk = left > 65536 ? 65536 : left;
		DWORD n = 0;
		ok = ReadFile(h, out, chunk, &n, NULL);
		if (!ok || n == 0)
			break;
		out += n;
		got += n;
		left -= n;
	}
	CloseHandle(h);
	if (!ok || got != sz)
		return CAFE_ERR;
	return (int32_t)sz;
}

int32_t PluginStorage_Set(CafePluginRec* p, const char* key, uint32_t keyLen, const void* val, uint32_t valLen)
{
	if (!p || !KeyOk(key, keyLen))
		return CAFE_BADARG;
	if (valLen > CAFE_STORAGE_TOTAL_MAX)
		return CAFE_FULL;
	if (valLen && !val)
		return CAFE_BADARG;
	wchar_t dir[MAX_PATH];
	wchar_t path[MAX_PATH];
	wchar_t tmp[MAX_PATH];
	if (!PluginDir(p->id, dir, MAX_PATH) || !KvPath(p->id, key, keyLen, path, MAX_PATH))
		return CAFE_ERR;
	if (!Join(tmp, MAX_PATH, dir, L"_wtmp"))
		return CAFE_ERR;
	uint64_t old = 0;
	bool had = FileSizeOf(path, &old);
	if (had && old > CAFE_STORAGE_TOTAL_MAX)
		old = CAFE_STORAGE_TOTAL_MAX;
	uint64_t base = p->storageUsed;
	if (base == 0xFFFFFFFFu)
		return CAFE_FULL;
	if (had && base >= old)
		base -= old;
	else if (had)
		base = 0;
	if (base + valLen > CAFE_STORAGE_TOTAL_MAX)
		return CAFE_FULL;
	if (!EnsureKv(p->id))
		return CAFE_ERR;
	HANDLE h = CreateFileW(tmp, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
	if (h == INVALID_HANDLE_VALUE)
		return CAFE_ERR;
	const uint8_t* src = (const uint8_t*)val;
	uint32_t left = valLen;
	BOOL ok = TRUE;
	while (left && ok)
	{
		DWORD chunk = left > 65536 ? 65536 : left;
		DWORD n = 0;
		ok = WriteFile(h, src, chunk, &n, NULL) && n == chunk;
		src += chunk;
		left -= chunk;
	}
	if (ok)
		ok = FlushFileBuffers(h);
	CloseHandle(h);
	if (!ok)
	{
		DeleteFileW(tmp);
		return CAFE_ERR;
	}
	if (!MoveFileExW(tmp, path, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
	{
		DeleteFileW(tmp);
		return CAFE_ERR;
	}
	p->storageUsed = (uint32_t)(base + valLen);
	return CAFE_OK;
}

static bool FilesDir(const char* id, wchar_t* dst, uint32_t cap)
{
	wchar_t dir[MAX_PATH];
	if (!PluginDir(id, dir, MAX_PATH))
		return false;
	return Join(dst, cap, dir, L"files");
}

void PluginFiles_Measure(const char* id, uint32_t* used, uint32_t* count)
{
	if (used)
		*used = 0;
	if (count)
		*count = 0;
	if (!id || !used || !count)
		return;
	wchar_t dir[MAX_PATH];
	if (!FilesDir(id, dir, MAX_PATH))
	{
		*used = 0xFFFFFFFFu;
		return;
	}
	ModFiles_Measure(dir, used, count);
}

int32_t PluginFiles_Read(CafePluginRec* p, const char* path, uint32_t pathLen, void* buf, uint32_t cap)
{
	if (!p || !ModFiles_PathOk(path, pathLen))
		return CAFE_BADARG;
	wchar_t dir[MAX_PATH];
	if (!FilesDir(p->id, dir, MAX_PATH))
		return CAFE_ERR;
	return ModFiles_Read(dir, path, pathLen, buf, cap);
}

int32_t PluginFiles_Write(CafePluginRec* p, const char* path, uint32_t pathLen, const void* data, uint32_t len)
{
	if (!p || !ModFiles_PathOk(path, pathLen))
		return CAFE_BADARG;
	if (len && !data)
		return CAFE_BADARG;
	wchar_t dir[MAX_PATH];
	if (!FilesDir(p->id, dir, MAX_PATH))
		return CAFE_ERR;
	ModFileQuota_t quota;
	quota.used = p->filesUsed;
	quota.count = p->filesCount;
	quota.budgetLastMs = p->fileBudgetLastMs;
	quota.budgetBytes = p->fileBudgetBytes;
	const int32_t rc = ModFiles_Write(dir, &quota, path, pathLen, data, len);
	p->filesUsed = quota.used;
	p->filesCount = quota.count;
	p->fileBudgetLastMs = quota.budgetLastMs;
	p->fileBudgetBytes = quota.budgetBytes;
	return rc;
}

int32_t PluginFiles_Delete(CafePluginRec* p, const char* path, uint32_t pathLen)
{
	if (!p || !ModFiles_PathOk(path, pathLen))
		return CAFE_BADARG;
	wchar_t dir[MAX_PATH];
	if (!FilesDir(p->id, dir, MAX_PATH))
		return CAFE_ERR;
	ModFileQuota_t quota;
	quota.used = p->filesUsed;
	quota.count = p->filesCount;
	quota.budgetLastMs = p->fileBudgetLastMs;
	quota.budgetBytes = p->fileBudgetBytes;
	const int32_t rc = ModFiles_Delete(dir, &quota, path, pathLen);
	p->filesUsed = quota.used;
	p->filesCount = quota.count;
	p->fileBudgetLastMs = quota.budgetLastMs;
	p->fileBudgetBytes = quota.budgetBytes;
	return rc;
}

int32_t PluginFiles_Size(CafePluginRec* p, const char* path, uint32_t pathLen)
{
	if (!p || !ModFiles_PathOk(path, pathLen))
		return CAFE_BADARG;
	wchar_t dir[MAX_PATH];
	if (!FilesDir(p->id, dir, MAX_PATH))
		return CAFE_ERR;
	return ModFiles_Size(dir, path, pathLen);
}

int32_t PluginFiles_List(CafePluginRec* p, const char* dir, uint32_t dirLen, char* buf, uint32_t cap)
{
	if (!p || !ModFiles_PathOk(dir, dirLen))
		return CAFE_BADARG;
	wchar_t root[MAX_PATH];
	if (!FilesDir(p->id, root, MAX_PATH))
		return CAFE_ERR;
	return ModFiles_List(root, dir, dirLen, buf, cap);
}

int32_t PluginStorage_Delete(CafePluginRec* p, const char* key, uint32_t keyLen)
{
	if (!p || !KeyOk(key, keyLen))
		return CAFE_BADARG;
	wchar_t path[MAX_PATH];
	if (!KvPath(p->id, key, keyLen, path, MAX_PATH))
		return CAFE_ERR;
	uint64_t old = 0;
	if (!FileSizeOf(path, &old))
		return CAFE_NOTFOUND;
	if (!DeleteFileW(path))
		return CAFE_ERR;
	if (p->storageUsed != 0xFFFFFFFFu)
	{
		if (old > p->storageUsed)
			p->storageUsed = 0;
		else
			p->storageUsed -= (uint32_t)old;
	}
	return CAFE_OK;
}
