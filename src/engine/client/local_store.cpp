//=============================================================================//
//
// Purpose: Small per-install text store for UI scripts. One file per key under
//          platform\cfg\local_store; keys are [a-z0-9_], values are capped and
//          written atomically, so a script can never name a path or fill the disk.
//
//=============================================================================//
#include "core/stdafx.h"
#include "tier0/dbg.h"
#include "tier1/strtools.h"
#include "engine/client/local_store.h"
#include "vscript/vsquirrel_s21.h"
#include "vscript/languages/squirrel_re/include/sqobject.h"
#include "vscript/languages/squirrel_re/include/sqstring.h"

#include <string>

static constexpr size_t LOCAL_STORE_MAX_KEY = 40;
static constexpr size_t LOCAL_STORE_MAX_VALUE = 64u * 1024u;
static constexpr size_t LOCAL_STORE_MAX_FILES = 256;
static constexpr size_t LOCAL_STORE_MAX_TOTAL = 4u * 1024u * 1024u;

static bool LocalStore_ValidKey(const char* pszKey)
{
	const size_t nLen = pszKey ? strlen(pszKey) : 0;
	if (nLen == 0 || nLen > LOCAL_STORE_MAX_KEY)
		return false;
	for (size_t i = 0; i < nLen; ++i)
	{
		const char c = pszKey[i];
		if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_'))
			return false;
	}
	return true;
}

static bool LocalStore_Dir(char* pszOut, size_t nOut)
{
	char szExe[MAX_PATH];
	if (!GetModuleFileNameA(nullptr, szExe, sizeof(szExe)))
		return false;
	char* const slash = strrchr(szExe, '\\');
	if (!slash)
		return false;
	slash[0] = '\0';
	V_snprintf(pszOut, nOut, "%s\\platform\\cfg\\local_store", szExe);
	return true;
}

static bool LocalStore_Path(const char* pszKey, char* pszOut, size_t nOut)
{
	char szDir[MAX_PATH];
	if (!LocalStore_ValidKey(pszKey) || !LocalStore_Dir(szDir, sizeof(szDir)))
		return false;
	V_snprintf(pszOut, nOut, "%s\\%s.txt", szDir, pszKey);
	return true;
}

static bool LocalStore_UiVm(HSQUIRRELVM v)
{
	if (SQVM_GetVMType_S21(v) != eDLL_T::SCRIPT_UI)
	{
		Warning(eDLL_T::CLIENT, "[LOCAL-STORE] refused native on a non-UI VM\n");
		return false;
	}
	return true;
}

static const SQChar* LocalStore_ArgStr(HSQUIRRELVM v, SQInteger idx)
{
	SQObject obj;
	if (SQ_FAILED(sq_getstackobj(v, idx, &obj)) || sq_type(obj) != OT_STRING || !_string(obj))
		return nullptr;
	return _stringval(obj);
}

static bool LocalStore_ReadFile(const char* pszPath, std::string& out)
{
	out.clear();
	HANDLE h = CreateFileA(pszPath, GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
	if (h == INVALID_HANDLE_VALUE)
		return false;

	LARGE_INTEGER li;
	bool bOk = GetFileSizeEx(h, &li) && li.QuadPart >= 0 && li.QuadPart <= static_cast<LONGLONG>(LOCAL_STORE_MAX_VALUE);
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
	V_snprintf(szPattern, sizeof(szPattern), "%s\\*.txt", szDir);

	const char* pszLeaf = strrchr(pszPath, '\\');
	pszLeaf = pszLeaf ? pszLeaf + 1 : pszPath;

	size_t nFiles = 0;
	unsigned long long nBytes = 0;
	bool bExists = false;
	unsigned long long nExisting = 0;

	WIN32_FIND_DATAA fd;
	const HANDLE hFind = FindFirstFileA(szPattern, &fd);
	if (hFind != INVALID_HANDLE_VALUE)
	{
		do
		{
			if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
				continue;
			++nFiles;
			const unsigned long long nSz =
				(static_cast<unsigned long long>(fd.nFileSizeHigh) << 32) | fd.nFileSizeLow;
			nBytes += nSz;
			if (!V_stricmp(fd.cFileName, pszLeaf))
			{
				bExists = true;
				nExisting = nSz;
			}
		} while (FindNextFileA(hFind, &fd));
		FindClose(hFind);
	}

	const unsigned long long nNext = bExists
		? nBytes - nExisting + nIncoming
		: nBytes + nIncoming;
	if (!bExists && nFiles >= LOCAL_STORE_MAX_FILES)
		return false;
	if (nBytes > LOCAL_STORE_MAX_TOTAL || nNext > LOCAL_STORE_MAX_TOTAL)
		return false;
	return true;
}

static bool LocalStore_WriteFile(const char* pszPath, const char* pszText, size_t nLen)
{
	char szDir[MAX_PATH];
	if (!LocalStore_Dir(szDir, sizeof(szDir)))
		return false;
	CreateDirectoryA(szDir, nullptr);

	char szTemp[MAX_PATH];
	V_snprintf(szTemp, sizeof(szTemp), "%s.tmp", pszPath);
	HANDLE h = CreateFileA(szTemp, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
	if (h == INVALID_HANDLE_VALUE)
		return false;

	DWORD nWritten = 0;
	const bool bOk = nLen == 0 || (WriteFile(h, pszText, static_cast<DWORD>(nLen), &nWritten, nullptr) && nWritten == nLen);
	CloseHandle(h);
	if (!bOk || !MoveFileExA(szTemp, pszPath, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
	{
		DeleteFileA(szTemp);
		return false;
	}
	return true;
}

// "" when the key is missing, invalid or unreadable.
static SQRESULT Script_LocalStore_Read(HSQUIRRELVM v)
{
	char szPath[MAX_PATH];
	const SQChar* const pszKey = LocalStore_ArgStr(v, 2);
	std::string text;
	if (LocalStore_UiVm(v) && LocalStore_Path(pszKey, szPath, sizeof(szPath)))
		LocalStore_ReadFile(szPath, text);
	sq_pushstring(v, text.c_str(), static_cast<SQInteger>(text.size()));
	return SQ_OK;
}

static SQRESULT Script_LocalStore_Write(HSQUIRRELVM v)
{
	char szPath[MAX_PATH];
	const SQChar* const pszKey = LocalStore_ArgStr(v, 2);
	const SQChar* const pszText = LocalStore_ArgStr(v, 3);
	const size_t nLen = pszText ? strlen(pszText) : 0;
	bool bOk = false;
	if (LocalStore_UiVm(v) && pszText && nLen <= LOCAL_STORE_MAX_VALUE
		&& LocalStore_Path(pszKey, szPath, sizeof(szPath))
		&& LocalStore_BudgetAllows(szPath, nLen))
		bOk = LocalStore_WriteFile(szPath, pszText, nLen);
	if (!bOk)
		Warning(eDLL_T::CLIENT, "[LOCAL-STORE] write refused or failed for key '%s' (%zu bytes)\n", pszKey ? pszKey : "", nLen);
	sq_pushbool(v, bOk ? SQTrue : SQFalse);
	return SQ_OK;
}

void LocalStore_RegisterUIFunctions(CSquirrelVM* s)
{
	if (!s)
		return;
	if (Script_RegisterFuncTC_S21(s, "LocalStore_Read", (void*)Script_LocalStore_Read, "string", "string key") == SQ_ERROR)
		Warning(eDLL_T::CLIENT, "[S21-REG] LocalStore_Read registration FAILED\n");
	if (Script_RegisterFuncTC_S21(s, "LocalStore_Write", (void*)Script_LocalStore_Write, "bool", "string key, string text") == SQ_ERROR)
		Warning(eDLL_T::CLIENT, "[S21-REG] LocalStore_Write registration FAILED\n");
}
