#include "mod_script_api.h"

#include <windows.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <float.h>
#include <map>
#include <mutex>
#include <string>
#include <vector>
#include "rapidjson/document.h"
#include "rapidjson/stringbuffer.h"
#include "rapidjson/writer.h"

// rapidjson stores numbers without a recursive callback here; the parse itself
// is iterative and the depth walk below uses an explicit stack, so a deeply
// nested hostile document cannot touch the machine stack.

//-----------------------------------------------------------------------------
// Shared validation rules
//-----------------------------------------------------------------------------
bool ModScript_HasNul(const char* psz, size_t nLen)
{
	if (!psz)
		return nLen != 0;
	for (size_t i = 0; i < nLen; ++i)
	{
		if (psz[i] == '\0')
			return true;
	}
	return false;
}

bool ModScript_HostOk(const char* s, size_t n)
{
	if (!s || n < 1 || n > 64)
		return false;
	if (s[0] == '.' || s[n - 1] == '.')
		return false;
	if (n == 9 && !_strnicmp(s, "localhost", 9))
		return false;
	if (n > 10 && !_strnicmp(s + n - 10, ".localhost", 10))
		return false;
	if (n > 6 && !_strnicmp(s + n - 6, ".local", 6))
		return false;
	bool bDigitsDots = true;
	for (size_t i = 0; i < n; ++i)
	{
		const char c = s[i];
		const bool ok = (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '.' || c == '-';
		if (!ok)
			return false;
		if ((c < '0' || c > '9') && c != '.')
			bDigitsDots = false;
		if (c == '.' && i + 1 < n && s[i + 1] == '.')
			return false;
	}
	return !bDigitsDots;
}

static bool HeaderNameForbidden(const char* name, size_t len)
{
	if ((len == 4 && !_strnicmp(name, "host", 4))
		|| (len == 14 && !_strnicmp(name, "content-length", 14))
		|| (len == 17 && !_strnicmp(name, "transfer-encoding", 17))
		|| (len == 10 && !_strnicmp(name, "connection", 10))
		|| (len == 6 && !_strnicmp(name, "cookie", 6))
		|| (len >= 6 && !_strnicmp(name, "proxy-", 6)))
		return true;
	return false;
}

bool ModScript_HeaderNameOk(const char* name, size_t len)
{
	if (!name || len < 1 || len > 64)
		return false;
	for (size_t i = 0; i < len; ++i)
	{
		const char c = name[i];
		if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-'))
			return false;
	}
	return !HeaderNameForbidden(name, len);
}

bool ModScript_HeaderValueOk(const char* value, size_t len)
{
	if (!value || len < 1 || len > 1024)
		return false;
	for (size_t i = 0; i < len; ++i)
	{
		const unsigned char c = static_cast<unsigned char>(value[i]);
		if (c < 0x20 || c > 0x7e)
			return false;
	}
	return true;
}

bool ModScript_ParseHeaderLine(const char* pszLine, size_t nLen, std::string& outName, std::string& outValue)
{
	outName.clear();
	outValue.clear();
	if (!pszLine || nLen < 1 || nLen > MODSCRIPT_HTTP_HEADER_LINE_MAX)
		return false;
	const char* const colon = static_cast<const char*>(memchr(pszLine, ':', nLen));
	if (!colon)
		return false;
	const size_t nName = static_cast<size_t>(colon - pszLine);
	if (!ModScript_HeaderNameOk(pszLine, nName))
		return false;
	const char* p = colon + 1;
	const char* const end = pszLine + nLen;
	while (p < end && (*p == ' ' || *p == '\t'))
		++p;
	const size_t nValue = static_cast<size_t>(end - p);
	if (!ModScript_HeaderValueOk(p, nValue))
		return false;
	outName.assign(pszLine, nName);
	outValue.assign(p, nValue);
	return true;
}

bool ModScript_ParseHeaders(const char* pszText, size_t nLen,
	std::vector<std::pair<std::string, std::string>>& outHeaders, int nMaxHeaders)
{
	outHeaders.clear();
	if (nLen == 0)
		return true;
	if (!pszText || nLen > MODSCRIPT_HTTP_HEADER_TEXT_MAX || nMaxHeaders < 0 || nMaxHeaders > MODSCRIPT_HTTP_HEADERS_MAX)
		return false;
	size_t i = 0;
	while (i < nLen)
	{
		size_t lineEnd = i;
		while (lineEnd < nLen && pszText[lineEnd] != '\n')
			++lineEnd;
		size_t nLine = lineEnd - i;
		if (nLine && pszText[i + nLine - 1] == '\r')
			--nLine;
		if (nLine)
		{
			if (static_cast<int>(outHeaders.size()) >= nMaxHeaders)
				return false;
			std::string name;
			std::string value;
			if (!ModScript_ParseHeaderLine(pszText + i, nLine, name, value))
				return false;
			outHeaders.emplace_back(std::move(name), std::move(value));
		}
		i = lineEnd + 1;
	}
	return true;
}

bool ModScript_ConNameOk(const char* p, size_t n)
{
	if (!p || n < 3 || n > MODSCRIPT_CON_KEY_MAX)
		return false;
	if (p[0] < 'a' || p[0] > 'z')
		return false;
	for (size_t i = 1; i < n; ++i)
	{
		const char c = p[i];
		if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_'))
			return false;
	}
	return true;
}

std::string ModScript_JsonQuote(const char* p, size_t n)
{
	std::string out = "\"";
	out.reserve(n + 16);
	size_t i = 0;
	while (i < n)
	{
		const unsigned char c = static_cast<unsigned char>(p[i]);
		uint32_t cp = 0;
		size_t nRead = 1;
		bool bOk = false;
		if (c < 0x80)
		{
			cp = c;
			bOk = true;
		}
		else if (c >= 0xC2 && c <= 0xDF && i + 1 < n
			&& (static_cast<unsigned char>(p[i + 1]) & 0xC0) == 0x80)
		{
			cp = ((c & 0x1F) << 6) | (static_cast<unsigned char>(p[i + 1]) & 0x3F);
			nRead = 2;
			bOk = true;
		}
		else if (c >= 0xE0 && c <= 0xEF && i + 2 < n
			&& (static_cast<unsigned char>(p[i + 1]) & 0xC0) == 0x80
			&& (static_cast<unsigned char>(p[i + 2]) & 0xC0) == 0x80)
		{
			const uint32_t v = ((c & 0x0F) << 12)
				| ((static_cast<unsigned char>(p[i + 1]) & 0x3F) << 6)
				| (static_cast<unsigned char>(p[i + 2]) & 0x3F);
			if (v >= 0x800 && !(v >= 0xD800 && v <= 0xDFFF))
			{
				cp = v;
				nRead = 3;
				bOk = true;
			}
		}
		else if (c >= 0xF0 && c <= 0xF4 && i + 3 < n
			&& (static_cast<unsigned char>(p[i + 1]) & 0xC0) == 0x80
			&& (static_cast<unsigned char>(p[i + 2]) & 0xC0) == 0x80
			&& (static_cast<unsigned char>(p[i + 3]) & 0xC0) == 0x80)
		{
			const uint32_t v = ((c & 0x07) << 18)
				| ((static_cast<unsigned char>(p[i + 1]) & 0x3F) << 12)
				| ((static_cast<unsigned char>(p[i + 2]) & 0x3F) << 6)
				| (static_cast<unsigned char>(p[i + 3]) & 0x3F);
			if (v >= 0x10000 && v <= 0x10FFFF)
			{
				cp = v;
				nRead = 4;
				bOk = true;
			}
		}
		if (!bOk)
		{
			cp = 0xFFFD;
			nRead = 1;
		}
		i += nRead;
		if (cp == '"')
			out += "\\\"";
		else if (cp == '\\')
			out += "\\\\";
		else if (cp == '\b')
			out += "\\b";
		else if (cp == '\f')
			out += "\\f";
		else if (cp == '\n')
			out += "\\n";
		else if (cp == '\r')
			out += "\\r";
		else if (cp == '\t')
			out += "\\t";
		else if (cp >= 0x20 && cp <= 0x7e)
			out += static_cast<char>(cp);
		else if (cp <= 0xFFFF)
		{
			char buf[8];
			snprintf(buf, sizeof(buf), "\\u%04x", static_cast<unsigned>(cp));
			out += buf;
		}
		else
		{
			const uint32_t v = cp - 0x10000;
			char buf[16];
			snprintf(buf, sizeof(buf), "\\u%04x\\u%04x",
				static_cast<unsigned>(0xD800 + (v >> 10)), static_cast<unsigned>(0xDC00 + (v & 0x3FF)));
			out += buf;
		}
	}
	out += '"';
	return out;
}

bool ModScript_UrlOk(const char* url, size_t urlLen, const char* const* hosts, int nHosts)
{
	if (!url || urlLen < 8 || urlLen > MODSCRIPT_HTTP_URL_MAX || !hosts || nHosts < 1 || nHosts > MODSCRIPT_HTTP_HOSTS_MAX)
		return false;
	for (size_t i = 0; i < urlLen; ++i)
	{
		const unsigned char c = static_cast<unsigned char>(url[i]);
		if (c < 0x21 || c > 0x7e)
			return false;
		if (c == '#' || c == '@' || c == '\\')
			return false;
		if (c == '.' && i + 1 < urlLen && url[i + 1] == '.')
			return false;
	}
	char tmp[MODSCRIPT_HTTP_URL_MAX + 1];
	memcpy(tmp, url, urlLen);
	tmp[urlLen] = 0;
	if (strncmp(tmp, "https://", 8) != 0)
		return false;
	const char* const auth = tmp + 8;
	const char* const slash = strchr(auth, '/');
	if (!slash || slash == auth)
		return false;
	const char* const colon = strchr(auth, ':');
	size_t hostLen = static_cast<size_t>(slash - auth);
	if (colon && colon < slash)
	{
		hostLen = static_cast<size_t>(colon - auth);
		const char* const port = colon + 1;
		const size_t portLen = static_cast<size_t>(slash - port);
		if (portLen < 1 || portLen > 5)
			return false;
		uint32_t portVal = 0;
		for (size_t i = 0; i < portLen; ++i)
		{
			if (port[i] < '0' || port[i] > '9')
				return false;
			portVal = portVal * 10 + static_cast<uint32_t>(port[i] - '0');
		}
		if (portVal < 1 || portVal > 65535)
			return false;
	}
	if (hostLen < 1 || hostLen > 64)
		return false;
	char host[65];
	for (size_t i = 0; i < hostLen; ++i)
	{
		char c = auth[i];
		if (c >= 'A' && c <= 'Z')
			c = static_cast<char>(c - 'A' + 'a');
		host[i] = c;
	}
	host[hostLen] = 0;
	bool bMatch = false;
	for (int i = 0; i < nHosts; ++i)
	{
		if (hosts[i] && strcmp(host, hosts[i]) == 0)
		{
			bMatch = true;
			break;
		}
	}
	if (!bMatch)
		return false;
	const char* const end = tmp + urlLen;
	for (const char* q = slash; q < end; ++q)
	{
		if (*q != '%')
			continue;
		if (q + 2 >= end)
			return false;
		const unsigned char h1 = static_cast<unsigned char>(q[1]);
		const unsigned char h2 = static_cast<unsigned char>(q[2]);
		const bool b1 = (h1 >= '0' && h1 <= '9') || (h1 >= 'a' && h1 <= 'f') || (h1 >= 'A' && h1 <= 'F');
		const bool b2 = (h2 >= '0' && h2 <= '9') || (h2 >= 'a' && h2 <= 'f') || (h2 >= 'A' && h2 <= 'F');
		if (!b1 || !b2)
			return false;
		++q;
		++q;
	}
	return true;
}

//-----------------------------------------------------------------------------
// Files under a root directory (shared by plugin files and mod files)
//-----------------------------------------------------------------------------
static bool JoinPath(wchar_t* dst, uint32_t cap, const wchar_t* a, const wchar_t* b)
{
	if (!dst || !a || !b || cap < 4)
		return false;
	const size_t na = wcslen(a);
	const size_t nb = wcslen(b);
	if (na + 1 + nb + 1 > cap)
		return false;
	memcpy(dst, a, na * sizeof(wchar_t));
	dst[na] = L'\\';
	memcpy(dst + na + 1, b, nb * sizeof(wchar_t));
	dst[na + 1 + nb] = 0;
	return true;
}

bool ModFiles_PathOk(const char* p, uint32_t n)
{
	if (!p || n < 1 || n > MODSCRIPT_FILE_PATH_MAX)
		return false;
	if (p[0] == '/' || p[n - 1] == '/')
		return false;
	uint32_t segStart = 0;
	for (uint32_t i = 0; i <= n; ++i)
	{
		if (i == n || p[i] == '/')
		{
			const uint32_t len = i - segStart;
			if (len == 0)
				return false;
			if (len == 1 && p[segStart] == '.')
				return false;
			if (len == 2 && p[segStart] == '.' && p[segStart + 1] == '.')
				return false;
			segStart = i + 1;
			continue;
		}
		const char c = p[i];
		const bool ok = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '.' || c == '-';
		if (!ok)
			return false;
	}
	return true;
}

void ModFiles_QuotaInit(ModFileQuota_t* pQuota)
{
	if (!pQuota)
		return;
	pQuota->used = 0;
	pQuota->count = 0;
	pQuota->budgetLastMs = 0;
	pQuota->budgetBytes = 0.0;
}

static bool EnsureDir(const wchar_t* path)
{
	if (!path || !path[0])
		return false;
	if (CreateDirectoryW(path, NULL))
		return true;
	return GetLastError() == ERROR_ALREADY_EXISTS;
}

bool ModFiles_EnsureRoot(const wchar_t* pszRoot)
{
	if (!pszRoot || !pszRoot[0])
		return false;
	const size_t n = wcslen(pszRoot);
	if (n >= MAX_PATH)
		return false;
	wchar_t buf[MAX_PATH];
	memcpy(buf, pszRoot, (n + 1) * sizeof(wchar_t));
	for (size_t i = 1; i < n; ++i)
	{
		if (buf[i] != L'\\' && buf[i] != L'/')
			continue;
		if (i == 2 && buf[1] == L':')
			continue;
		const wchar_t saved = buf[i];
		buf[i] = 0;
		if (buf[0])
		{
			if (!EnsureDir(buf))
			{
				const DWORD attr = GetFileAttributesW(buf);
				if (attr == INVALID_FILE_ATTRIBUTES || !(attr & FILE_ATTRIBUTE_DIRECTORY))
					return false;
			}
		}
		buf[i] = saved;
	}
	if (!EnsureDir(buf))
	{
		const DWORD attr = GetFileAttributesW(buf);
		return attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY);
	}
	return true;
}

static bool WideRel(const char* path, uint32_t len, wchar_t* dst, uint32_t cap)
{
	if (!path || len + 1 > cap)
		return false;
	for (uint32_t i = 0; i < len; ++i)
		dst[i] = path[i] == '/' ? L'\\' : static_cast<wchar_t>(static_cast<unsigned char>(path[i]));
	dst[len] = 0;
	return true;
}

static bool RelativeNoReparse(const wchar_t* root, const wchar_t* rel)
{
	const size_t nRoot = wcslen(root);
	const size_t nRel = wcslen(rel);
	if (nRoot + 1 + nRel + 1 > MAX_PATH)
		return false;
	wchar_t buf[MAX_PATH];
	memcpy(buf, root, nRoot * sizeof(wchar_t));
	buf[nRoot] = L'\\';
	size_t out = nRoot + 1;
	for (size_t i = 0; i <= nRel; ++i)
	{
		if (i < nRel && rel[i] != L'\\')
		{
			buf[out++] = rel[i];
			continue;
		}
		buf[out] = 0;
		const DWORD attr = GetFileAttributesW(buf);
		if (attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_REPARSE_POINT))
			return false;
		if (i < nRel)
			buf[out++] = L'\\';
	}
	return true;
}

static bool FullPathOf(const wchar_t* root, const char* path, uint32_t len, wchar_t* dst, uint32_t cap)
{
	wchar_t rel[MODSCRIPT_FILE_PATH_MAX + 1];
	if (!WideRel(path, len, rel, MODSCRIPT_FILE_PATH_MAX + 1))
		return false;
	if (!RelativeNoReparse(root, rel))
		return false;
	return JoinPath(dst, cap, root, rel);
}

static bool FileSizeOf(const wchar_t* path, uint64_t* out)
{
	WIN32_FILE_ATTRIBUTE_DATA info;
	if (!GetFileAttributesExW(path, GetFileExInfoStandard, &info))
		return false;
	if (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
		return false;
	*out = (static_cast<uint64_t>(info.nFileSizeHigh) << 32) | info.nFileSizeLow;
	return true;
}

static bool EnsureParents(const wchar_t* root, const wchar_t* relW)
{
	const size_t n = wcslen(relW);
	for (size_t i = 0; i < n; ++i)
	{
		if (relW[i] != L'\\')
			continue;
		wchar_t prefix[MODSCRIPT_FILE_PATH_MAX + 1];
		wchar_t full[MAX_PATH];
		if (i > MODSCRIPT_FILE_PATH_MAX)
			return false;
		memcpy(prefix, relW, i * sizeof(wchar_t));
		prefix[i] = 0;
		if (!JoinPath(full, MAX_PATH, root, prefix))
			return false;
		if (!EnsureDir(full))
		{
			const DWORD attr = GetFileAttributesW(full);
			if (attr == INVALID_FILE_ATTRIBUTES || !(attr & FILE_ATTRIBUTE_DIRECTORY))
				return false;
		}
	}
	return true;
}

static void ScanFilesDir(const wchar_t* dir, int depth, uint64_t* bytes, uint32_t* count, int* entries, bool* over)
{
	if (*over || depth > 16)
	{
		*over = true;
		return;
	}
	wchar_t pat[MAX_PATH];
	if (!JoinPath(pat, MAX_PATH, dir, L"*"))
	{
		*over = true;
		return;
	}
	WIN32_FIND_DATAW fd;
	HANDLE h = FindFirstFileW(pat, &fd);
	if (h == INVALID_HANDLE_VALUE)
		return;
	do
	{
		if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0)
			continue;
		if (++(*entries) > 4096)
		{
			*over = true;
			break;
		}
		if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
		{
			wchar_t sub[MAX_PATH];
			if (!JoinPath(sub, MAX_PATH, dir, fd.cFileName))
			{
				*over = true;
				break;
			}
			ScanFilesDir(sub, depth + 1, bytes, count, entries, over);
			continue;
		}
		(*count)++;
		*bytes += (static_cast<uint64_t>(fd.nFileSizeHigh) << 32) | fd.nFileSizeLow;
		if (*count > MODSCRIPT_FILE_COUNT_MAX || *bytes > MODSCRIPT_FILE_TOTAL_MAX)
			*over = true;
	} while (!*over && FindNextFileW(h, &fd));
	FindClose(h);
}

void ModFiles_Measure(const wchar_t* pszRoot, uint32_t* pUsed, uint32_t* pCount)
{
	if (pUsed)
		*pUsed = 0;
	if (pCount)
		*pCount = 0;
	if (!pszRoot || !pszRoot[0] || !pUsed || !pCount)
		return;
	uint64_t bytes = 0;
	uint32_t files = 0;
	int entries = 0;
	bool over = false;
	ScanFilesDir(pszRoot, 0, &bytes, &files, &entries, &over);
	if (over)
	{
		*pUsed = 0xFFFFFFFFu;
		*pCount = MODSCRIPT_FILE_COUNT_MAX;
		return;
	}
	*pUsed = static_cast<uint32_t>(bytes);
	*pCount = files;
}

int32_t ModFiles_Read(const wchar_t* pszRoot, const char* pszPath, uint32_t nLen, void* pBuf, uint32_t nCap)
{
	if (!pszRoot || !ModFiles_PathOk(pszPath, nLen))
		return CAFE_BADARG;
	wchar_t full[MAX_PATH];
	if (!FullPathOf(pszRoot, pszPath, nLen, full, MAX_PATH))
		return CAFE_ERR;
	uint64_t sz = 0;
	if (!FileSizeOf(full, &sz))
		return CAFE_NOTFOUND;
	if (sz > MODSCRIPT_FILE_MAX || sz > 0x7FFFFFFF)
		return CAFE_ERR;
	const uint32_t n = static_cast<uint32_t>(sz);
	if (nCap == 0)
		return static_cast<int32_t>(n);
	if (!pBuf || nCap < n + 1)
		return CAFE_ERR;
	HANDLE h = CreateFileW(full, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
	if (h == INVALID_HANDLE_VALUE)
		return CAFE_NOTFOUND;
	DWORD got = 0;
	BOOL ok = TRUE;
	uint32_t left = n;
	uint8_t* out = static_cast<uint8_t*>(pBuf);
	while (left && ok)
	{
		const DWORD chunk = left > 65536 ? 65536 : left;
		DWORD rd = 0;
		ok = ReadFile(h, out, chunk, &rd, NULL);
		if (!ok || rd == 0)
			break;
		out += rd;
		got += rd;
		left -= rd;
	}
	CloseHandle(h);
	if (!ok || got != n)
		return CAFE_ERR;
	static_cast<char*>(pBuf)[n] = 0;
	return static_cast<int32_t>(n);
}

int32_t ModFiles_Write(const wchar_t* pszRoot, ModFileQuota_t* pQuota, const char* pszPath, uint32_t nLen,
	const void* pData, uint32_t nDataLen)
{
	if (!pszRoot || !pQuota || !ModFiles_PathOk(pszPath, nLen))
		return CAFE_BADARG;
	if (nDataLen && !pData)
		return CAFE_BADARG;
	if (nDataLen > MODSCRIPT_FILE_MAX)
		return CAFE_FULL;
	wchar_t full[MAX_PATH];
	wchar_t relW[MODSCRIPT_FILE_PATH_MAX + 1];
	if (!FullPathOf(pszRoot, pszPath, nLen, full, MAX_PATH) || !WideRel(pszPath, nLen, relW, MODSCRIPT_FILE_PATH_MAX + 1))
		return CAFE_ERR;
	uint64_t old = 0;
	const bool had = FileSizeOf(full, &old);
	if (!had)
	{
		WIN32_FILE_ATTRIBUTE_DATA info;
		if (GetFileAttributesExW(full, GetFileExInfoStandard, &info) && (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY))
			return CAFE_ERR;
	}
	if (pQuota->used == 0xFFFFFFFFu)
		return CAFE_FULL;
	if (!had && pQuota->count >= MODSCRIPT_FILE_COUNT_MAX)
		return CAFE_FULL;
	uint64_t base = pQuota->used;
	if (had)
	{
		if (old > base)
			base = 0;
		else
			base -= old;
	}
	if (base + nDataLen > MODSCRIPT_FILE_TOTAL_MAX)
		return CAFE_FULL;

	const uint64_t nowMs = GetTickCount64();
	if (pQuota->budgetLastMs == 0)
	{
		pQuota->budgetLastMs = nowMs;
		pQuota->budgetBytes = 4.0 * 1024.0 * 1024.0;
	}
	else if (nowMs > pQuota->budgetLastMs)
	{
		pQuota->budgetBytes += static_cast<double>(nowMs - pQuota->budgetLastMs) * (1024.0 * 1024.0 / 1000.0);
		if (pQuota->budgetBytes > 4.0 * 1024.0 * 1024.0)
			pQuota->budgetBytes = 4.0 * 1024.0 * 1024.0;
		pQuota->budgetLastMs = nowMs;
	}
	if (pQuota->budgetBytes < static_cast<double>(nDataLen))
		return CAFE_FULL;
	const double budgetAfter = pQuota->budgetBytes - static_cast<double>(nDataLen);

	if (!ModFiles_EnsureRoot(pszRoot) || !EnsureParents(pszRoot, relW))
		return CAFE_ERR;
	wchar_t tmp[MAX_PATH];
	if (!JoinPath(tmp, MAX_PATH, pszRoot, L"_ftmp~"))
		return CAFE_ERR;
	HANDLE h = CreateFileW(tmp, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
	if (h == INVALID_HANDLE_VALUE)
		return CAFE_ERR;
	const uint8_t* src = static_cast<const uint8_t*>(pData);
	uint32_t left = nDataLen;
	BOOL ok = TRUE;
	while (left && ok)
	{
		const DWORD chunk = left > 65536 ? 65536 : left;
		DWORD wrote = 0;
		ok = WriteFile(h, src, chunk, &wrote, NULL) && wrote == chunk;
		src += chunk;
		left -= chunk;
	}
	CloseHandle(h);
	if (!ok)
	{
		DeleteFileW(tmp);
		return CAFE_ERR;
	}
	if (!MoveFileExW(tmp, full, MOVEFILE_REPLACE_EXISTING))
	{
		DeleteFileW(tmp);
		return CAFE_ERR;
	}
	pQuota->budgetBytes = budgetAfter;
	pQuota->used = static_cast<uint32_t>(base + nDataLen);
	if (!had)
		pQuota->count += 1;
	return CAFE_OK;
}

int32_t ModFiles_Delete(const wchar_t* pszRoot, ModFileQuota_t* pQuota, const char* pszPath, uint32_t nLen)
{
	if (!pszRoot || !pQuota || !ModFiles_PathOk(pszPath, nLen))
		return CAFE_BADARG;
	wchar_t full[MAX_PATH];
	if (!FullPathOf(pszRoot, pszPath, nLen, full, MAX_PATH))
		return CAFE_ERR;
	uint64_t old = 0;
	if (!FileSizeOf(full, &old))
		return CAFE_NOTFOUND;
	if (!DeleteFileW(full))
		return CAFE_ERR;
	if (pQuota->used != 0xFFFFFFFFu)
	{
		if (old > pQuota->used)
			pQuota->used = 0;
		else
			pQuota->used -= static_cast<uint32_t>(old);
	}
	if (pQuota->count > 0)
		pQuota->count -= 1;
	const size_t rootLen = wcslen(pszRoot);
	wchar_t parent[MAX_PATH];
	wcsncpy_s(parent, full, _TRUNCATE);
	for (;;)
	{
		wchar_t* const slash = wcsrchr(parent, L'\\');
		if (!slash || static_cast<size_t>(slash - parent) <= rootLen)
			break;
		*slash = 0;
		if (!RemoveDirectoryW(parent))
			break;
	}
	return CAFE_OK;
}

int32_t ModFiles_Size(const wchar_t* pszRoot, const char* pszPath, uint32_t nLen)
{
	if (!pszRoot || !ModFiles_PathOk(pszPath, nLen))
		return CAFE_BADARG;
	wchar_t full[MAX_PATH];
	if (!FullPathOf(pszRoot, pszPath, nLen, full, MAX_PATH))
		return CAFE_ERR;
	uint64_t sz = 0;
	if (!FileSizeOf(full, &sz))
		return CAFE_NOTFOUND;
	if (sz > 0x7FFFFFFF)
		return CAFE_ERR;
	return static_cast<int32_t>(sz);
}

bool ModFiles_IsFolder(const wchar_t* pszRoot, const char* pszPath, uint32_t nLen)
{
	if (!pszRoot || !ModFiles_PathOk(pszPath, nLen))
		return false;
	wchar_t full[MAX_PATH];
	if (!FullPathOf(pszRoot, pszPath, nLen, full, MAX_PATH))
		return false;
	const DWORD attr = GetFileAttributesW(full);
	if (attr == INVALID_FILE_ATTRIBUTES || !(attr & FILE_ATTRIBUTE_DIRECTORY) || (attr & FILE_ATTRIBUTE_REPARSE_POINT))
		return false;
	return true;
}

int32_t ModFiles_SpaceRemaining(const ModFileQuota_t* pQuota)
{
	if (!pQuota || pQuota->used == 0xFFFFFFFFu || pQuota->used >= MODSCRIPT_FILE_TOTAL_MAX)
		return 0;
	return static_cast<int32_t>(MODSCRIPT_FILE_TOTAL_MAX - pQuota->used);
}

struct ModFileName
{
	char name[129];
};

static int ModFileNameCmp(const void* a, const void* b)
{
	return strcmp(static_cast<const ModFileName*>(a)->name, static_cast<const ModFileName*>(b)->name);
}

int32_t ModFiles_List(const wchar_t* pszRoot, const char* pszDir, uint32_t nLen, char* pBuf, uint32_t nCap)
{
	if (!pszRoot || !ModFiles_PathOk(pszDir, nLen))
		return CAFE_BADARG;
	wchar_t full[MAX_PATH];
	if (!FullPathOf(pszRoot, pszDir, nLen, full, MAX_PATH))
		return CAFE_ERR;
	const DWORD attrs = GetFileAttributesW(full);
	if (attrs == INVALID_FILE_ATTRIBUTES)
		return CAFE_NOTFOUND;
	if (!(attrs & FILE_ATTRIBUTE_DIRECTORY))
		return CAFE_BADARG;
	wchar_t pat[MAX_PATH];
	if (!JoinPath(pat, MAX_PATH, full, L"*"))
		return CAFE_ERR;
	WIN32_FIND_DATAW fd;
	HANDLE h = FindFirstFileW(pat, &fd);
	if (h == INVALID_HANDLE_VALUE)
		return 0;
	const int kMaxNames = 1024;
	const int kMaxTotal = 128 * 1024;
	ModFileName* names = static_cast<ModFileName*>(malloc(sizeof(ModFileName) * static_cast<size_t>(kMaxNames)));
	if (!names)
	{
		FindClose(h);
		return CAFE_ERR;
	}
	int n = 0;
	bool over = false;
	do
	{
		if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0)
			continue;
		if (n >= kMaxNames)
		{
			over = true;
			break;
		}
		char narrow[129];
		const int conv = WideCharToMultiByte(CP_ACP, 0, fd.cFileName, -1, narrow, sizeof(narrow), NULL, NULL);
		if (conv <= 0)
			continue;
		narrow[sizeof(narrow) - 1] = 0;
		strncpy_s(names[n].name, narrow, _TRUNCATE);
		n++;
	} while (FindNextFileW(h, &fd));
	FindClose(h);
	if (over)
	{
		free(names);
		return CAFE_FULL;
	}
	qsort(names, static_cast<size_t>(n), sizeof(ModFileName), ModFileNameCmp);
	uint32_t total = 0;
	for (int i = 0; i < n; ++i)
	{
		const uint32_t len = static_cast<uint32_t>(strlen(names[i].name)) + 1;
		if (total > static_cast<uint32_t>(kMaxTotal) - len)
		{
			over = true;
			break;
		}
		total += len;
	}
	if (over)
	{
		free(names);
		return CAFE_FULL;
	}
	if (nCap == 0)
	{
		free(names);
		return static_cast<int32_t>(total);
	}
	if (!pBuf || nCap < total)
	{
		free(names);
		return CAFE_ERR;
	}
	uint32_t pos = 0;
	for (int i = 0; i < n; ++i)
	{
		const uint32_t len = static_cast<uint32_t>(strlen(names[i].name));
		memcpy(pBuf + pos, names[i].name, len + 1);
		pos += len + 1;
	}
	free(names);
	return static_cast<int32_t>(pos);
}

//-----------------------------------------------------------------------------
// JSON handles
//-----------------------------------------------------------------------------
namespace
{

struct JsonSlot
{
	bool used;
	rapidjson::Document* pDoc;
	size_t estBytes;
};

struct JsonModState
{
	JsonSlot slots[MODSCRIPT_JSON_HANDLES];
};

typedef rapidjson::Value JsonValue;
typedef rapidjson::Document JsonDoc;

bool SplitPath(const std::string& path, std::vector<std::string>& outSegs)
{
	outSegs.clear();
	if (path.empty() || path == "/")
		return true;
	if (path.size() > MODSCRIPT_JSON_PATH_MAX)
		return false;
	size_t start = 0;
	if (path[0] == '/')
		start = 1;
	if (start >= path.size())
		return false;
	size_t segStart = start;
	for (size_t i = start; i <= path.size(); ++i)
	{
		if (i == path.size() || path[i] == '/')
		{
			if (i == segStart)
				return false;
			outSegs.push_back(path.substr(segStart, i - segStart));
			if (outSegs.size() > MODSCRIPT_JSON_DEPTH_MAX)
				return false;
			segStart = i + 1;
		}
	}
	return !outSegs.empty();
}

bool ParseIndex(const std::string& seg, size_t& outIdx)
{
	if (seg.empty() || seg.size() > 9)
		return false;
	if (seg.size() > 1 && seg[0] == '0')
		return false;
	size_t v = 0;
	for (size_t i = 0; i < seg.size(); ++i)
	{
		if (seg[i] < '0' || seg[i] > '9')
			return false;
		v = v * 10 + static_cast<size_t>(seg[i] - '0');
	}
	if (v > 1000000)
		return false;
	outIdx = v;
	return true;
}

bool DepthOk(const JsonValue& root)
{
	struct Item { const JsonValue* v; int depth; };
	std::vector<Item> stack;
	stack.push_back({ &root, 0 });
	while (!stack.empty())
	{
		const Item it = stack.back();
		stack.pop_back();
		if (!it.v)
			continue;
		if (it.depth > MODSCRIPT_JSON_DEPTH_MAX)
			return false;
		if (it.v->IsObject())
		{
			for (rapidjson::Value::ConstMemberIterator m = it.v->MemberBegin(); m != it.v->MemberEnd(); ++m)
				stack.push_back({ &m->value, it.depth + 1 });
		}
		else if (it.v->IsArray())
		{
			for (rapidjson::Value::ConstValueIterator a = it.v->Begin(); a != it.v->End(); ++a)
				stack.push_back({ &(*a), it.depth + 1 });
		}
	}
	return true;
}

JsonValue* FindMember(JsonValue* obj, const std::string& key)
{
	if (!obj || !obj->IsObject())
		return nullptr;
	rapidjson::Value::MemberIterator m = obj->FindMember(rapidjson::StringRef(key.c_str(), key.size()));
	if (m == obj->MemberEnd())
		return nullptr;
	return &m->value;
}

const JsonValue* FindMember(const JsonValue* obj, const std::string& key)
{
	if (!obj || !obj->IsObject())
		return nullptr;
	rapidjson::Value::ConstMemberIterator m = obj->FindMember(rapidjson::StringRef(key.c_str(), key.size()));
	if (m == obj->MemberEnd())
		return nullptr;
	return &m->value;
}

const JsonValue* ResolveRead(const JsonDoc& doc, const std::vector<std::string>& segs)
{
	const JsonValue* cur = &doc;
	for (const std::string& seg : segs)
	{
		if (cur->IsObject())
		{
			cur = FindMember(cur, seg);
			if (!cur)
				return nullptr;
		}
		else if (cur->IsArray())
		{
			size_t idx = 0;
			if (!ParseIndex(seg, idx) || idx >= cur->Size())
				return nullptr;
			cur = &(*cur)[static_cast<rapidjson::SizeType>(idx)];
		}
		else
		{
			return nullptr;
		}
	}
	return cur;
}

JsonValue* GetOrCreateContainer(JsonDoc& doc, const std::vector<std::string>& segs, size_t nCount,
	bool bCreate, size_t& nAdded)
{
	JsonValue* cur = &doc;
	for (size_t i = 0; i < nCount; ++i)
	{
		const std::string& seg = segs[i];
		if (cur->IsObject())
		{
			JsonValue* next = FindMember(cur, seg);
			if (!next)
			{
				if (!bCreate)
					return nullptr;
				nAdded += seg.size() + 12;
				rapidjson::MemoryPoolAllocator<rapidjson::CrtAllocator>& alloc = doc.GetAllocator();
				JsonValue key(seg.c_str(), static_cast<rapidjson::SizeType>(seg.size()), alloc);
				JsonValue obj(rapidjson::kObjectType);
				cur->AddMember(key, obj, alloc);
				next = FindMember(cur, seg);
			}
			if (!next->IsObject() && !next->IsArray())
				return nullptr;
			cur = next;
		}
		else if (cur->IsArray())
		{
			size_t idx = 0;
			if (!ParseIndex(seg, idx) || idx >= cur->Size())
				return nullptr;
			cur = &(*cur)[static_cast<rapidjson::SizeType>(idx)];
			if (!cur->IsObject() && !cur->IsArray())
				return nullptr;
		}
		else
		{
			return nullptr;
		}
	}
	return cur;
}

bool ResolveParent(JsonDoc& doc, const std::vector<std::string>& segs, bool createObjects,
	JsonValue*& outParent, const JsonValue*& outFinal, size_t& nAdded)
{
	outParent = nullptr;
	outFinal = nullptr;
	if (segs.empty())
		return true;
	const JsonValue* final = ResolveRead(doc, segs);
	outFinal = final;
	JsonValue* parent = GetOrCreateContainer(doc, segs, segs.size() - 1, createObjects, nAdded);
	if (!parent)
		return false;
	outParent = parent;
	return parent->IsObject() || parent->IsArray();
}

size_t ValueSizeEstimate(const JsonValue* v)
{
	if (!v)
		return 0;
	if (v->IsString())
		return static_cast<size_t>(v->GetStringLength()) + 3;
	size_t n = 8;
	if (v->IsObject())
	{
		for (rapidjson::Value::ConstMemberIterator m = v->MemberBegin(); m != v->MemberEnd(); ++m)
			n += ValueSizeEstimate(&m->value) + static_cast<size_t>(m->name.GetStringLength()) + 4;
	}
	else if (v->IsArray())
	{
		for (rapidjson::Value::ConstValueIterator a = v->Begin(); a != v->End(); ++a)
			n += ValueSizeEstimate(&*a) + 1;
	}
	return n;
}

//-----------------------------------------------------------------------------
// JSON token stream (Flowstate_DecodeJSON)
//-----------------------------------------------------------------------------
enum TokenFrameKind_e { TF_VALUE = 0, TF_OBJ, TF_ARR };

struct TokenFrame
{
	const JsonValue* v;
	int kind;
	rapidjson::SizeType idx;
};

struct TokenSlot
{
	bool used = false;
	JsonDoc* pDoc = nullptr;
	bool started = false;
	bool done = false;
	std::vector<TokenFrame> stack;
};

bool JsonTokenValueOk(const JsonValue& root)
{
	struct Item { const JsonValue* v; int depth; };
	std::vector<Item> stack;
	stack.push_back({ &root, 0 });
	while (!stack.empty())
	{
		const Item it = stack.back();
		stack.pop_back();
		if (!it.v)
			continue;
		if (it.depth > MODSCRIPT_JSON_DEPTH_MAX)
			return false;
		if (it.v->IsString())
		{
			if (memchr(it.v->GetString(), 0, it.v->GetStringLength()))
				return false;
		}
		else if (it.v->IsNumber())
		{
			const double d = it.v->GetDouble();
			if (!(d == d) || d > 3.402823466e38 || d < -3.402823466e38)
				return false;
		}
		else if (it.v->IsObject())
		{
			for (rapidjson::Value::ConstMemberIterator m = it.v->MemberBegin(); m != it.v->MemberEnd(); ++m)
			{
				if (memchr(m->name.GetString(), 0, m->name.GetStringLength()))
					return false;
				stack.push_back({ &m->value, it.depth + 1 });
			}
		}
		else if (it.v->IsArray())
		{
			for (rapidjson::Value::ConstValueIterator a = it.v->Begin(); a != it.v->End(); ++a)
				stack.push_back({ &(*a), it.depth + 1 });
		}
	}
	return true;
}

std::string JsonFloatTokenText(const double d)
{
	char buf[64];
	snprintf(buf, sizeof(buf), "%.9g", static_cast<double>(static_cast<float>(d)));
	bool bDot = false;
	for (const char* p = buf; *p; ++p)
		bDot |= (*p == '.' || *p == 'e' || *p == 'E');
	std::string out = buf;
	if (!bDot)
		out += ".0";
	return out;
}

bool JsonScalarToken(const JsonValue& v, std::string& out)
{
	if (v.IsNull())
	{
		out = "n";
		return true;
	}
	if (v.IsBool())
	{
		out = v.GetBool() ? "t" : "F";
		return true;
	}
	if (v.IsString())
	{
		out = "s";
		out.append(v.GetString(), v.GetStringLength());
		return true;
	}
	if (v.IsInt())
	{
		out = "i" + std::to_string(v.GetInt());
		return true;
	}
	if (v.IsUint())
	{
		const uint32_t n = v.GetUint();
		if (n <= 2147483647u)
			out = "i" + std::to_string(n);
		else
			out = "f" + JsonFloatTokenText(static_cast<double>(n));
		return true;
	}
	if (v.IsInt64())
	{
		const int64_t n = v.GetInt64();
		if (n >= (-2147483647LL - 1) && n <= 2147483647LL)
			out = "i" + std::to_string(static_cast<int32_t>(n));
		else
			out = "f" + JsonFloatTokenText(static_cast<double>(n));
		return true;
	}
	if (v.IsUint64())
	{
		const uint64_t n = v.GetUint64();
		if (n <= 2147483647ull)
			out = "i" + std::to_string(static_cast<int32_t>(n));
		else
			out = "f" + JsonFloatTokenText(static_cast<double>(n));
		return true;
	}
	if (v.IsDouble())
	{
		out = "f" + JsonFloatTokenText(v.GetDouble());
		return true;
	}
	return false;
}

bool JsonTokenStep(TokenSlot& slot, std::string& out)
{
	if (!slot.started)
	{
		slot.started = true;
		slot.stack.push_back({ slot.pDoc, TF_VALUE, 0 });
	}
	while (!slot.stack.empty())
	{
		TokenFrame f = slot.stack.back();
		if (f.kind == TF_VALUE)
		{
			slot.stack.pop_back();
			const JsonValue* const v = f.v;
			if (v->IsObject())
			{
				out = "{";
				slot.stack.push_back({ v, TF_OBJ, 0 });
				return true;
			}
			if (v->IsArray())
			{
				out = "[";
				slot.stack.push_back({ v, TF_ARR, 0 });
				return true;
			}
			return JsonScalarToken(*v, out);
		}
		if (f.kind == TF_OBJ)
		{
			if (f.idx >= f.v->MemberCount())
			{
				slot.stack.pop_back();
				out = "}";
				return true;
			}
			rapidjson::Value::ConstMemberIterator m = f.v->MemberBegin() + f.idx;
			slot.stack.back().idx = f.idx + 1;
			out = "k";
			out.append(m->name.GetString(), m->name.GetStringLength());
			slot.stack.push_back({ &m->value, TF_VALUE, 0 });
			return true;
		}
		if (f.idx >= f.v->Size())
		{
			slot.stack.pop_back();
			out = "]";
			return true;
		}
		const JsonValue* const el = &(*f.v)[f.idx];
		slot.stack.back().idx = f.idx + 1;
		slot.stack.push_back({ el, TF_VALUE, 0 });
	}
	slot.done = true;
	return false;
}

} // namespace

struct ModScriptHub::Impl
{
	std::map<std::string, JsonModState> json;
	std::map<std::string, ModFileQuota_t> quotas;
	TokenSlot tokens[MODSCRIPT_TOKEN_HANDLES];
};

ModScriptHub::ModScriptHub()
	: m_pImpl(new Impl())
{
}

ModScriptHub::~ModScriptHub()
{
	Reset();
	delete m_pImpl;
}

void ModScriptHub::Reset()
{
	for (int i = 0; i < MODSCRIPT_TOKEN_HANDLES; ++i)
	{
		TokenSlot& t = m_pImpl->tokens[i];
		if (t.pDoc)
			delete t.pDoc;
		t.pDoc = nullptr;
		t.used = false;
		t.started = false;
		t.done = false;
		t.stack.clear();
	}
	for (auto& kv : m_pImpl->json)
	{
		for (int i = 0; i < MODSCRIPT_JSON_HANDLES; ++i)
		{
			JsonSlot& s = kv.second.slots[i];
			if (s.used && s.pDoc)
				delete s.pDoc;
			s.pDoc = nullptr;
			s.used = false;
			s.estBytes = 0;
		}
	}
	m_pImpl->json.clear();
	m_pImpl->quotas.clear();
}

static JsonModState* JsonMod(ModScriptHub::Impl* impl, const std::string& ns, bool create)
{
	auto it = impl->json.find(ns);
	if (it != impl->json.end())
		return &it->second;
	if (!create)
		return nullptr;
	JsonModState& st = impl->json[ns];
	for (int i = 0; i < MODSCRIPT_JSON_HANDLES; ++i)
	{
		st.slots[i].used = false;
		st.slots[i].pDoc = nullptr;
		st.slots[i].estBytes = 0;
	}
	return &st;
}

static JsonSlot* JsonSlotOf(ModScriptHub::Impl* impl, const std::string& ns, int handle)
{
	if (handle < 1 || handle > MODSCRIPT_JSON_HANDLES)
		return nullptr;
	JsonModState* m = JsonMod(impl, ns, false);
	if (!m)
		return nullptr;
	JsonSlot& s = m->slots[handle - 1];
	return s.used && s.pDoc ? &s : nullptr;
}

static int JsonStoreDoc(ModScriptHub::Impl* impl, const std::string& ns, JsonDoc* pDoc, size_t estBytes)
{
	JsonModState* m = JsonMod(impl, ns, true);
	if (!m)
		return 0;
	for (int i = 0; i < MODSCRIPT_JSON_HANDLES; ++i)
	{
		if (m->slots[i].used)
			continue;
		m->slots[i].used = true;
		m->slots[i].pDoc = pDoc;
		m->slots[i].estBytes = estBytes;
		return i + 1;
	}
	return 0;
}

int ModScriptHub::JsonParse(const std::string& modNs, const char* pszText, size_t nLen)
{
	if (!pszText || nLen == 0 || nLen > MODSCRIPT_JSON_TEXT_MAX || ModScript_HasNul(pszText, nLen))
		return 0;
	JsonDoc* const pDoc = new JsonDoc();
	pDoc->Parse<rapidjson::kParseIterativeFlag>(pszText, nLen);
	if (pDoc->HasParseError() || !DepthOk(*pDoc))
	{
		delete pDoc;
		return 0;
	}
	const int handle = JsonStoreDoc(m_pImpl, modNs, pDoc, nLen);
	if (!handle)
		delete pDoc;
	return handle;
}

int ModScriptHub::JsonNew(const std::string& modNs)
{
	JsonDoc* const pDoc = new JsonDoc();
	pDoc->SetObject();
	const int handle = JsonStoreDoc(m_pImpl, modNs, pDoc, 2);
	if (!handle)
		delete pDoc;
	return handle;
}

void ModScriptHub::JsonFree(const std::string& modNs, int nHandle)
{
	JsonSlot* const s = JsonSlotOf(m_pImpl, modNs, nHandle);
	if (!s)
		return;
	delete s->pDoc;
	s->pDoc = nullptr;
	s->used = false;
	s->estBytes = 0;
}

std::string ModScriptHub::JsonType(const std::string& modNs, int nHandle, const std::string& path) const
{
	JsonSlot* const s = JsonSlotOf(m_pImpl, modNs, nHandle);
	if (!s)
		return "";
	std::vector<std::string> segs;
	if (!SplitPath(path, segs))
		return "";
	const JsonValue* const v = ResolveRead(*s->pDoc, segs);
	if (!v)
		return "";
	if (v->IsNull())
		return "null";
	if (v->IsBool())
		return "bool";
	if (v->IsString())
		return "string";
	if (v->IsArray())
		return "array";
	if (v->IsObject())
		return "object";
	if (v->IsDouble())
		return "float";
	if (v->IsInt() || v->IsUint() || v->IsInt64() || v->IsUint64())
		return "int";
	return "";
}

int ModScriptHub::JsonSize(const std::string& modNs, int nHandle, const std::string& path) const
{
	JsonSlot* const s = JsonSlotOf(m_pImpl, modNs, nHandle);
	if (!s)
		return 0;
	std::vector<std::string> segs;
	if (!SplitPath(path, segs))
		return 0;
	const JsonValue* const v = ResolveRead(*s->pDoc, segs);
	if (!v)
		return 0;
	if (v->IsArray())
		return static_cast<int>(v->Size());
	if (v->IsObject())
		return static_cast<int>(v->MemberCount());
	return 0;
}

void ModScriptHub::JsonKeys(const std::string& modNs, int nHandle, const std::string& path, std::vector<std::string>& outKeys) const
{
	outKeys.clear();
	JsonSlot* const s = JsonSlotOf(m_pImpl, modNs, nHandle);
	if (!s)
		return;
	std::vector<std::string> segs;
	if (!SplitPath(path, segs))
		return;
	const JsonValue* const v = ResolveRead(*s->pDoc, segs);
	if (!v)
		return;
	if (v->IsObject())
	{
		for (rapidjson::Value::ConstMemberIterator m = v->MemberBegin(); m != v->MemberEnd(); ++m)
			outKeys.emplace_back(m->name.GetString(), m->name.GetStringLength());
	}
	else if (v->IsArray())
	{
		for (rapidjson::SizeType i = 0; i < v->Size(); ++i)
			outKeys.push_back(std::to_string(i));
	}
}

bool ModScriptHub::JsonGetInt(const std::string& modNs, int nHandle, const std::string& path, int32_t& outValue) const
{
	JsonSlot* const s = JsonSlotOf(m_pImpl, modNs, nHandle);
	if (!s)
		return false;
	std::vector<std::string> segs;
	if (!SplitPath(path, segs))
		return false;
	const JsonValue* const v = ResolveRead(*s->pDoc, segs);
	if (!v)
		return false;
	if (v->IsInt())
	{
		outValue = v->GetInt();
		return true;
	}
	if (v->IsInt64())
	{
		const int64_t n = v->GetInt64();
		if (n < (-2147483647LL - 1) || n > 2147483647LL)
			return false;
		outValue = static_cast<int32_t>(n);
		return true;
	}
	if (v->IsUint())
	{
		const uint32_t n = v->GetUint();
		if (n > 2147483647u)
			return false;
		outValue = static_cast<int32_t>(n);
		return true;
	}
	if (v->IsUint64())
	{
		const uint64_t n = v->GetUint64();
		if (n > 2147483647ull)
			return false;
		outValue = static_cast<int32_t>(n);
		return true;
	}
	return false;
}

bool ModScriptHub::JsonGetFloat(const std::string& modNs, int nHandle, const std::string& path, float& outValue) const
{
	JsonSlot* const s = JsonSlotOf(m_pImpl, modNs, nHandle);
	if (!s)
		return false;
	std::vector<std::string> segs;
	if (!SplitPath(path, segs))
		return false;
	const JsonValue* const v = ResolveRead(*s->pDoc, segs);
	if (!v || !v->IsNumber())
		return false;
	const double d = v->GetDouble();
	if (!(d == d) || d > 3.402823466e38 || d < -3.402823466e38)
		return false;
	outValue = static_cast<float>(d);
	return true;
}

bool ModScriptHub::JsonGetBool(const std::string& modNs, int nHandle, const std::string& path, bool& outValue) const
{
	JsonSlot* const s = JsonSlotOf(m_pImpl, modNs, nHandle);
	if (!s)
		return false;
	std::vector<std::string> segs;
	if (!SplitPath(path, segs))
		return false;
	const JsonValue* const v = ResolveRead(*s->pDoc, segs);
	if (!v || !v->IsBool())
		return false;
	outValue = v->GetBool();
	return true;
}

bool ModScriptHub::JsonGetString(const std::string& modNs, int nHandle, const std::string& path, std::string& outValue) const
{
	JsonSlot* const s = JsonSlotOf(m_pImpl, modNs, nHandle);
	if (!s)
		return false;
	std::vector<std::string> segs;
	if (!SplitPath(path, segs))
		return false;
	const JsonValue* const v = ResolveRead(*s->pDoc, segs);
	if (!v || !v->IsString())
		return false;
	outValue.assign(v->GetString(), v->GetStringLength());
	return true;
}

// The document's pool never gives memory back, so replacing strings in a loop would grow it for
// the whole match. Copy into a fresh document once the pool is well past the live size.
static void JsonCompact(JsonSlot* const s)
{
	if (s->pDoc->GetAllocator().Size() < 4 * MODSCRIPT_JSON_SIZE_MAX + 4 * s->estBytes)
		return;
	JsonDoc* const pNew = new JsonDoc();
	pNew->CopyFrom(*s->pDoc, pNew->GetAllocator(), true);
	delete s->pDoc;
	s->pDoc = pNew;
}

static bool SetValueAt(ModScriptHub::Impl* impl, const std::string& modNs, int nHandle, const std::string& path,
	const JsonValue& value, size_t valueBytes)
{
	JsonSlot* const s = JsonSlotOf(impl, modNs, nHandle);
	if (!s)
		return false;
	std::vector<std::string> segs;
	if (!SplitPath(path, segs))
		return false;
	if (s->estBytes + path.size() + 12 * segs.size() > MODSCRIPT_JSON_SIZE_MAX)
		return false;
	JsonCompact(s);
	size_t nAdded = 0;
	rapidjson::MemoryPoolAllocator<rapidjson::CrtAllocator>& alloc = s->pDoc->GetAllocator();
	if (segs.empty())
	{
		if (valueBytes > MODSCRIPT_JSON_SIZE_MAX)
			return false;
		JsonDoc* const pNew = new JsonDoc();
		pNew->CopyFrom(value, pNew->GetAllocator(), true);
		delete s->pDoc;
		s->pDoc = pNew;
		s->estBytes = ValueSizeEstimate(s->pDoc);
		return true;
	}
	JsonValue* parent = nullptr;
	const JsonValue* final = nullptr;
	const bool bParent = ResolveParent(*s->pDoc, segs, true, parent, final, nAdded);
	s->estBytes += nAdded;
	if (!bParent)
		return false;
	if (!parent)
		return false;
	const size_t oldBytes = final ? ValueSizeEstimate(final) : 0;
	if (final && oldBytes > s->estBytes)
		return false;
	if (parent->IsObject())
	{
		JsonValue* existing = FindMember(parent, segs.back());
		if (existing)
		{
			if (s->estBytes - oldBytes + valueBytes > MODSCRIPT_JSON_SIZE_MAX)
				return false;
			s->estBytes = s->estBytes - oldBytes + valueBytes;
			existing->CopyFrom(value, alloc, true);
		}
		else
		{
			const size_t keyBytes = segs.back().size() + 4;
			if (s->estBytes + valueBytes + keyBytes > MODSCRIPT_JSON_SIZE_MAX)
				return false;
			JsonValue key(segs.back().c_str(), static_cast<rapidjson::SizeType>(segs.back().size()), alloc);
			JsonValue copy;
			copy.CopyFrom(value, alloc, true);
			parent->AddMember(key, copy, alloc);
			s->estBytes += valueBytes + keyBytes;
		}
	}
	else if (parent->IsArray())
	{
		size_t idx = 0;
		if (!ParseIndex(segs.back(), idx) || idx >= parent->Size())
			return false;
		if (s->estBytes - oldBytes + valueBytes > MODSCRIPT_JSON_SIZE_MAX)
			return false;
		s->estBytes = s->estBytes - oldBytes + valueBytes;
		(*parent)[static_cast<rapidjson::SizeType>(idx)].CopyFrom(value, alloc, true);
	}
	else
	{
		return false;
	}
	return true;
}

bool ModScriptHub::JsonSetInt(const std::string& modNs, int nHandle, const std::string& path, int32_t nValue)
{
	JsonValue v;
	v.SetInt(nValue);
	return SetValueAt(m_pImpl, modNs, nHandle, path, v, 8);
}

bool ModScriptHub::JsonSetFloat(const std::string& modNs, int nHandle, const std::string& path, float flValue)
{
	if (!(flValue == flValue) || flValue > 3.402823466e38f || flValue < -3.402823466e38f)
		return false;
	JsonValue v;
	v.SetDouble(static_cast<double>(flValue));
	return SetValueAt(m_pImpl, modNs, nHandle, path, v, 12);
}

bool ModScriptHub::JsonSetBool(const std::string& modNs, int nHandle, const std::string& path, bool bValue)
{
	JsonValue v;
	v.SetBool(bValue);
	return SetValueAt(m_pImpl, modNs, nHandle, path, v, 6);
}

bool ModScriptHub::JsonSetString(const std::string& modNs, int nHandle, const std::string& path, const std::string& value)
{
	if (value.size() > MODSCRIPT_JSON_SIZE_MAX)
		return false;
	JsonValue v;
	v.SetString(value.c_str(), static_cast<rapidjson::SizeType>(value.size()));
	return SetValueAt(m_pImpl, modNs, nHandle, path, v, value.size() + 3);
}

bool ModScriptHub::JsonSetObject(const std::string& modNs, int nHandle, const std::string& path)
{
	JsonValue v(rapidjson::kObjectType);
	return SetValueAt(m_pImpl, modNs, nHandle, path, v, 2);
}

bool ModScriptHub::JsonSetArray(const std::string& modNs, int nHandle, const std::string& path)
{
	JsonValue v(rapidjson::kArrayType);
	return SetValueAt(m_pImpl, modNs, nHandle, path, v, 2);
}

static bool AppendToArrayAt(ModScriptHub::Impl* impl, const std::string& modNs, int nHandle, const std::string& path,
	const JsonValue& value, size_t valueBytes)
{
	JsonSlot* const s = JsonSlotOf(impl, modNs, nHandle);
	if (!s)
		return false;
	std::vector<std::string> segs;
	if (!SplitPath(path, segs))
		return false;
	if (s->estBytes + valueBytes + path.size() + 12 * segs.size() > MODSCRIPT_JSON_SIZE_MAX)
		return false;
	JsonCompact(s);
	JsonValue* arr = nullptr;
	if (segs.empty())
	{
		arr = s->pDoc;
	}
	else
	{
		size_t nAdded = 0;
		JsonValue* const parent = GetOrCreateContainer(*s->pDoc, segs, segs.size() - 1, true, nAdded);
		s->estBytes += nAdded;
		if (!parent)
			return false;
		rapidjson::MemoryPoolAllocator<rapidjson::CrtAllocator>& alloc = s->pDoc->GetAllocator();
		if (parent->IsObject())
		{
			JsonValue* existing = FindMember(parent, segs.back());
			if (!existing)
			{
				if (s->estBytes + segs.back().size() + 6 > MODSCRIPT_JSON_SIZE_MAX)
					return false;
				JsonValue key(segs.back().c_str(), static_cast<rapidjson::SizeType>(segs.back().size()), alloc);
				JsonValue arrVal(rapidjson::kArrayType);
				parent->AddMember(key, arrVal, alloc);
				s->estBytes += segs.back().size() + 6;
				existing = FindMember(parent, segs.back());
			}
			if (!existing || !existing->IsArray())
				return false;
			arr = existing;
		}
		else if (parent->IsArray())
		{
			size_t idx = 0;
			if (!ParseIndex(segs.back(), idx) || idx >= parent->Size())
				return false;
			JsonValue* const el = &(*parent)[static_cast<rapidjson::SizeType>(idx)];
			if (!el->IsArray())
				return false;
			arr = el;
		}
		else
		{
			return false;
		}
	}
	if (!arr || !arr->IsArray())
		return false;
	rapidjson::Value copy;
	copy.CopyFrom(value, s->pDoc->GetAllocator());
	arr->PushBack(copy, s->pDoc->GetAllocator());
	s->estBytes += valueBytes;
	return true;
}

bool ModScriptHub::JsonAppendInt(const std::string& modNs, int nHandle, const std::string& path, int32_t nValue)
{
	JsonValue v;
	v.SetInt(nValue);
	return AppendToArrayAt(m_pImpl, modNs, nHandle, path, v, 8);
}

bool ModScriptHub::JsonAppendFloat(const std::string& modNs, int nHandle, const std::string& path, float flValue)
{
	if (!(flValue == flValue) || flValue > 3.402823466e38f || flValue < -3.402823466e38f)
		return false;
	JsonValue v;
	v.SetDouble(static_cast<double>(flValue));
	return AppendToArrayAt(m_pImpl, modNs, nHandle, path, v, 12);
}

bool ModScriptHub::JsonAppendBool(const std::string& modNs, int nHandle, const std::string& path, bool bValue)
{
	JsonValue v;
	v.SetBool(bValue);
	return AppendToArrayAt(m_pImpl, modNs, nHandle, path, v, 6);
}

bool ModScriptHub::JsonAppendString(const std::string& modNs, int nHandle, const std::string& path, const std::string& value)
{
	if (value.size() > MODSCRIPT_JSON_SIZE_MAX)
		return false;
	JsonValue v;
	v.SetString(value.c_str(), static_cast<rapidjson::SizeType>(value.size()));
	return AppendToArrayAt(m_pImpl, modNs, nHandle, path, v, value.size() + 3);
}

bool ModScriptHub::JsonAppendObject(const std::string& modNs, int nHandle, const std::string& path)
{
	JsonValue v(rapidjson::kObjectType);
	return AppendToArrayAt(m_pImpl, modNs, nHandle, path, v, 2);
}

bool ModScriptHub::JsonAppendArray(const std::string& modNs, int nHandle, const std::string& path)
{
	JsonValue v(rapidjson::kArrayType);
	return AppendToArrayAt(m_pImpl, modNs, nHandle, path, v, 2);
}

bool ModScriptHub::JsonRemove(const std::string& modNs, int nHandle, const std::string& path)
{
	JsonSlot* const s = JsonSlotOf(m_pImpl, modNs, nHandle);
	if (!s)
		return false;
	std::vector<std::string> segs;
	if (!SplitPath(path, segs) || segs.empty())
		return false;
	JsonValue* parent = nullptr;
	const JsonValue* final = nullptr;
	size_t nAdded = 0;
	if (!ResolveParent(*s->pDoc, segs, false, parent, final, nAdded))
		return false;
	if (!parent)
		return false;
	const size_t oldBytes = final ? ValueSizeEstimate(final) : 0;
	if (parent->IsObject())
	{
		rapidjson::Value::MemberIterator m = parent->FindMember(rapidjson::StringRef(segs.back().c_str(), segs.back().size()));
		if (m == parent->MemberEnd())
			return false;
		parent->RemoveMember(m);
	}
	else if (parent->IsArray())
	{
		size_t idx = 0;
		if (!ParseIndex(segs.back(), idx) || idx >= parent->Size())
			return false;
		parent->Erase(parent->Begin() + static_cast<rapidjson::SizeType>(idx));
	}
	else
	{
		return false;
	}
	s->estBytes = oldBytes <= s->estBytes ? s->estBytes - oldBytes : 0;
	return true;
}

std::string ModScriptHub::JsonStringify(const std::string& modNs, int nHandle) const
{
	JsonSlot* const s = JsonSlotOf(m_pImpl, modNs, nHandle);
	if (!s)
		return "";
	rapidjson::StringBuffer buf;
	rapidjson::Writer<rapidjson::StringBuffer> writer(buf);
	if (!s->pDoc->Accept(writer))
		return "";
	if (buf.GetSize() > MODSCRIPT_JSON_TEXT_MAX)
		return "";
	return std::string(buf.GetString(), buf.GetSize());
}

int ModScriptHub::JsonTokenOpen(const char* pszText, size_t nLen)
{
	if (!pszText || nLen == 0 || nLen > MODSCRIPT_JSON_TEXT_MAX || ModScript_HasNul(pszText, nLen))
		return 0;
	int nSlot = -1;
	for (int i = 0; i < MODSCRIPT_TOKEN_HANDLES; ++i)
	{
		if (!m_pImpl->tokens[i].used)
		{
			nSlot = i;
			break;
		}
	}
	if (nSlot < 0)
		return 0;
	JsonDoc* const pDoc = new JsonDoc();
	pDoc->Parse<rapidjson::kParseIterativeFlag>(pszText, nLen);
	if (pDoc->HasParseError() || !JsonTokenValueOk(*pDoc))
	{
		delete pDoc;
		return 0;
	}
	TokenSlot& t = m_pImpl->tokens[nSlot];
	t.used = true;
	t.pDoc = pDoc;
	t.started = false;
	t.done = false;
	t.stack.clear();
	return nSlot + 1;
}

void ModScriptHub::JsonTokenNext(int nHandle, std::vector<std::string>& out)
{
	out.clear();
	if (nHandle < 1 || nHandle > MODSCRIPT_TOKEN_HANDLES)
		return;
	TokenSlot& t = m_pImpl->tokens[nHandle - 1];
	if (!t.used || !t.pDoc)
		return;
	while (out.size() < MODSCRIPT_TOKEN_BATCH)
	{
		std::string tok;
		if (!JsonTokenStep(t, tok))
		{
			delete t.pDoc;
			t.pDoc = nullptr;
			t.used = false;
			t.started = false;
			t.done = false;
			t.stack.clear();
			break;
		}
		out.push_back(std::move(tok));
	}
}

void ModScriptHub::JsonTokenClose(int nHandle)
{
	if (nHandle < 1 || nHandle > MODSCRIPT_TOKEN_HANDLES)
		return;
	TokenSlot& t = m_pImpl->tokens[nHandle - 1];
	if (t.pDoc)
		delete t.pDoc;
	t.pDoc = nullptr;
	t.used = false;
	t.started = false;
	t.done = false;
	t.stack.clear();
}

ModFileQuota_t* ModScriptHub::FileQuota(const std::string& modNs, const wchar_t* pszRoot)
{
	auto it = m_pImpl->quotas.find(modNs);
	if (it != m_pImpl->quotas.end())
		return &it->second;
	ModFileQuota_t q;
	ModFiles_QuotaInit(&q);
	if (pszRoot && pszRoot[0])
		ModFiles_Measure(pszRoot, &q.used, &q.count);
	ModFileQuota_t& stored = m_pImpl->quotas[modNs];
	stored = q;
	return &stored;
}

//-----------------------------------------------------------------------------
// Console command state
//-----------------------------------------------------------------------------
struct ModScriptConHub::Impl
{
	mutable std::mutex lock;
	std::vector<std::string> owned;
	std::vector<std::string> perVm[MODSCRIPT_CON_VM_COUNT];
	std::vector<ModScriptConLine_t> queue;
	std::vector<std::string> staged[MODSCRIPT_CON_VM_COUNT];
};

static std::string ConLower(const std::string& s)
{
	std::string out = s;
	for (char& c : out)
	{
		if (c >= 'A' && c <= 'Z')
			c = static_cast<char>(c - 'A' + 'a');
	}
	return out;
}

static bool ConHas(const std::vector<std::string>& list, const std::string& lower)
{
	for (const std::string& s : list)
		if (s == lower)
			return true;
	return false;
}

ModScriptConHub::ModScriptConHub()
	: m_pImpl(new Impl())
{
}

ModScriptConHub::~ModScriptConHub()
{
	delete m_pImpl;
}

int ModScriptConHub::Register(int nVm, const std::string& name)
{
	if (nVm < 0 || nVm >= MODSCRIPT_CON_VM_COUNT || name.empty())
		return 0;
	const std::string lower = ConLower(name);
	std::lock_guard<std::mutex> guard(m_pImpl->lock);
	if (ConHas(m_pImpl->perVm[nVm], lower))
		return 0;
	int nResult = 1;
	if (!ConHas(m_pImpl->owned, lower))
	{
		if (m_pImpl->owned.size() >= MODSCRIPT_CON_MAX_NAMES)
			return 0;
		m_pImpl->owned.push_back(lower);
		nResult = 2;
	}
	m_pImpl->perVm[nVm].push_back(lower);
	return nResult;
}

void ModScriptConHub::Forget(int nVm, const std::string& name)
{
	if (nVm < 0 || nVm >= MODSCRIPT_CON_VM_COUNT)
		return;
	const std::string lower = ConLower(name);
	std::lock_guard<std::mutex> guard(m_pImpl->lock);
	for (std::vector<std::string>* const pList : { &m_pImpl->owned, &m_pImpl->perVm[nVm] })
	{
		if (!pList->empty() && pList->back() == lower)
			pList->pop_back();
	}
}

bool ModScriptConHub::IsOwned(const std::string& name) const
{
	const std::string lower = ConLower(name);
	std::lock_guard<std::mutex> guard(m_pImpl->lock);
	return ConHas(m_pImpl->owned, lower);
}

bool ModScriptConHub::VmHas(int nVm, const std::string& name) const
{
	if (nVm < 0 || nVm >= MODSCRIPT_CON_VM_COUNT)
		return false;
	const std::string lower = ConLower(name);
	std::lock_guard<std::mutex> guard(m_pImpl->lock);
	return ConHas(m_pImpl->perVm[nVm], lower);
}

void ModScriptConHub::ResetVm(int nVm)
{
	if (nVm < 0 || nVm >= MODSCRIPT_CON_VM_COUNT)
		return;
	std::lock_guard<std::mutex> guard(m_pImpl->lock);
	m_pImpl->perVm[nVm].clear();
	m_pImpl->staged[nVm].clear();
}

void ModScriptConHub::Reset()
{
	std::lock_guard<std::mutex> guard(m_pImpl->lock);
	m_pImpl->owned.clear();
	for (int i = 0; i < MODSCRIPT_CON_VM_COUNT; ++i)
	{
		m_pImpl->perVm[i].clear();
		m_pImpl->staged[i].clear();
	}
	m_pImpl->queue.clear();
}

int ModScriptConHub::OwnedCount() const
{
	std::lock_guard<std::mutex> guard(m_pImpl->lock);
	return static_cast<int>(m_pImpl->owned.size());
}

bool ModScriptConHub::Queue(const std::string& name, const std::vector<std::string>& args)
{
	if (args.size() > MODSCRIPT_CON_MAX_ARGS)
		return false;
	size_t nBytes = name.size();
	for (const std::string& a : args)
		nBytes += 1 + a.size();
	if (nBytes > MODSCRIPT_CON_MAX_LINE)
		return false;
	std::lock_guard<std::mutex> guard(m_pImpl->lock);
	if (m_pImpl->queue.size() >= MODSCRIPT_CON_MAX_QUEUE)
		return false;
	ModScriptConLine_t line;
	line.name = name;
	line.args = args;
	m_pImpl->queue.push_back(std::move(line));
	return true;
}

bool ModScriptConHub::Pop(ModScriptConLine_t& out)
{
	std::lock_guard<std::mutex> guard(m_pImpl->lock);
	if (m_pImpl->queue.empty())
		return false;
	out = std::move(m_pImpl->queue.front());
	m_pImpl->queue.erase(m_pImpl->queue.begin());
	return true;
}

size_t ModScriptConHub::QueuedCount() const
{
	std::lock_guard<std::mutex> guard(m_pImpl->lock);
	return m_pImpl->queue.size();
}

void ModScriptConHub::SetStaged(int nVm, const std::vector<std::string>& args)
{
	if (nVm < 0 || nVm >= MODSCRIPT_CON_VM_COUNT)
		return;
	std::lock_guard<std::mutex> guard(m_pImpl->lock);
	m_pImpl->staged[nVm] = args;
}

std::vector<std::string> ModScriptConHub::Staged(int nVm) const
{
	if (nVm < 0 || nVm >= MODSCRIPT_CON_VM_COUNT)
		return std::vector<std::string>();
	std::lock_guard<std::mutex> guard(m_pImpl->lock);
	return m_pImpl->staged[nVm];
}

void ModScriptConHub::ClearStaged(int nVm)
{
	if (nVm < 0 || nVm >= MODSCRIPT_CON_VM_COUNT)
		return;
	std::lock_guard<std::mutex> guard(m_pImpl->lock);
	m_pImpl->staged[nVm].clear();
}
