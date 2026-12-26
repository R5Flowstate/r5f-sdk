//=============================================================================//
//
// Purpose: small per-install text store for UI scripts. One file per key under
// platform\cfg\local_store; keys are [a-z0-9_], values are capped and written
// atomically, so a script can never name a path or fill the disk.
//
//=============================================================================//
#include <windows.h>
#include <cstdio>
#include <cstring>
#include <string>
#include "natives.h"
#include "s30_log.h"
#include "script_natives.h"

static const size_t kMaxKey = 40;
static const size_t kMaxValue = 64u * 1024u;
static const size_t kMaxFiles = 256;
static const unsigned long long kMaxTotal = 4ull * 1024ull * 1024ull;

static bool LocalStore_ValidKey(const std::string& key)
{
	if (key.empty() || key.size() > kMaxKey)
		return false;
	for (const char c : key)
	{
		if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_'))
			return false;
	}
	return true;
}

static bool LocalStore_Dir(char* pszOut, size_t nOut)
{
	char szExe[MAX_PATH];
	const DWORD n = GetModuleFileNameA(nullptr, szExe, sizeof(szExe));
	if (!n || n >= sizeof(szExe))
		return false;
	char* const pSlash = strrchr(szExe, '\\');
	if (!pSlash)
		return false;
	*pSlash = '\0';
	const int nWritten = snprintf(pszOut, nOut, "%s\\platform\\cfg\\local_store", szExe);
	return nWritten > 0 && static_cast<size_t>(nWritten) < nOut;
}

static bool LocalStore_Path(const std::string& key, char* pszOut, size_t nOut)
{
	char szDir[MAX_PATH];
	if (!LocalStore_ValidKey(key) || !LocalStore_Dir(szDir, sizeof(szDir)))
		return false;
	const int n = snprintf(pszOut, nOut, "%s\\%s.txt", szDir, key.c_str());
	return n > 0 && static_cast<size_t>(n) < nOut;
}

static bool LocalStore_ReadFile(const char* pszPath, std::string& out)
{
	out.clear();
	const HANDLE h = CreateFileA(pszPath, GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
	if (h == INVALID_HANDLE_VALUE)
		return false;
	LARGE_INTEGER li;
	bool bOk = GetFileSizeEx(h, &li) && li.QuadPart >= 0 && li.QuadPart <= static_cast<LONGLONG>(kMaxValue);
	if (bOk && li.QuadPart > 0)
	{
		out.resize(static_cast<size_t>(li.QuadPart));
		DWORD nRead = 0;
		bOk = ReadFile(h, &out[0], static_cast<DWORD>(out.size()), &nRead, nullptr) && nRead == out.size();
	}
	CloseHandle(h);
	if (!bOk)
		out.clear();
	return bOk;
}

static bool LocalStore_BudgetAllows(const char* pszPath, size_t nIncoming)
{
	char szDir[MAX_PATH];
	if (!LocalStore_Dir(szDir, sizeof(szDir)))
		return false;
	char szPattern[MAX_PATH];
	snprintf(szPattern, sizeof(szPattern), "%s\\*.txt", szDir);
	const char* pszLeaf = strrchr(pszPath, '\\');
	pszLeaf = pszLeaf ? pszLeaf + 1 : pszPath;

	size_t nFiles = 0;
	unsigned long long nBytes = 0, nExisting = 0;
	bool bExists = false;
	WIN32_FIND_DATAA fd;
	const HANDLE hFind = FindFirstFileA(szPattern, &fd);
	if (hFind != INVALID_HANDLE_VALUE)
	{
		do
		{
			if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
				continue;
			++nFiles;
			const unsigned long long nSize = (static_cast<unsigned long long>(fd.nFileSizeHigh) << 32) | fd.nFileSizeLow;
			nBytes += nSize;
			if (!_stricmp(fd.cFileName, pszLeaf))
			{
				bExists = true;
				nExisting = nSize;
			}
		} while (FindNextFileA(hFind, &fd) && nFiles <= kMaxFiles + 1);
		FindClose(hFind);
	}
	const unsigned long long nNext = bExists ? nBytes - nExisting + nIncoming : nBytes + nIncoming;
	if (!bExists && nFiles >= kMaxFiles)
		return false;
	return nBytes <= kMaxTotal && nNext <= kMaxTotal;
}

static bool LocalStore_WriteFile(const char* pszPath, const std::string& text)
{
	char szDir[MAX_PATH];
	if (!LocalStore_Dir(szDir, sizeof(szDir)))
		return false;
	CreateDirectoryA(szDir, nullptr);
	char szTemp[MAX_PATH];
	snprintf(szTemp, sizeof(szTemp), "%s.tmp", pszPath);
	const HANDLE h = CreateFileA(szTemp, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
	if (h == INVALID_HANDLE_VALUE)
		return false;
	DWORD nWritten = 0;
	const bool bOk = text.empty()
		|| (WriteFile(h, text.data(), static_cast<DWORD>(text.size()), &nWritten, nullptr) && nWritten == text.size());
	CloseHandle(h);
	if (!bOk || !MoveFileExA(szTemp, pszPath, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
	{
		DeleteFileA(szTemp);
		return false;
	}
	return true;
}

// "" when the key is missing, invalid or unreadable.
static int64_t UIScript_LocalStore_Read(HSQUIRRELVM_S30 v)
{
	std::string key, text;
	char szPath[MAX_PATH];
	if (S30Sq_GetStringBounded(v, 1, key, kMaxKey) && LocalStore_Path(key, szPath, sizeof(szPath)))
		LocalStore_ReadFile(szPath, text);
	return S30Sq_ReturnString(v, text.c_str());
}

static int64_t UIScript_LocalStore_Write(HSQUIRRELVM_S30 v)
{
	std::string key, text;
	char szPath[MAX_PATH];
	const bool bKey = S30Sq_GetStringBounded(v, 1, key, kMaxKey);
	const bool bText = S30Sq_GetStringBounded(v, 2, text, kMaxValue);
	bool bOk = false;
	if (bKey && bText && LocalStore_Path(key, szPath, sizeof(szPath)) && LocalStore_BudgetAllows(szPath, text.size()))
		bOk = LocalStore_WriteFile(szPath, text);
	if (!bOk)
		S30Log("[LOCAL-STORE] write refused or failed for key '%s' (%zu bytes)\n", bKey ? key.c_str() : "", text.size());
	return S30Sq_ReturnBool(v, bOk);
}

void S30LocalStore_Register(void)
{
	S30Natives_Add(S30_VM_UI, "LocalStore_Read", "string", "string key", UIScript_LocalStore_Read);
	S30Natives_Add(S30_VM_UI, "LocalStore_Write", "bool", "string key, string text", UIScript_LocalStore_Write);
}
