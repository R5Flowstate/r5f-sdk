//=============================================================================//
//
// Purpose: DEDI aim trainer storage. Scenarios, playlists and benchmarks are read
// from platform/aimtrainer and, read-only, from mods/<folder>/aimtrainer. History,
// stats and the online-board export are written under platform/aimtrainer. Paths
// are relative to the working directory.
//
//=============================================================================//
#include "core/stdafx.h"
#include "tier0/dbg.h"
#include "game/shared/vscript_gamedll_defs.h"
#include "vscript/vscript.h"
#include "vscript/languages/squirrel_re/include/sqvm.h"
#include "vscript/languages/squirrel_re/include/squirrel.h"
#include "vscript/languages/squirrel_re/include/sqstring.h"
#include "vscript/languages/squirrel_re/vsquirrel.h"
#include "game/server/vscript_server.h"
#include "aimtrainer_store.h"

#include <algorithm>
#include <climits>
#include <cstring>
#include <ctime>
#include <fstream>
#include <set>
#include <string>
#include <vector>

static constexpr size_t kAimTFileCap = 64 * 1024;
static constexpr size_t kAimTLineCap = 1024;
static constexpr size_t kAimTTailMax = 200;
// kAimTTailMax lines at the line cap, plus one partial line at the window head.
static constexpr size_t kAimTTailWindow = 256 * 1024;
static constexpr size_t kAimTListMax = 512;
static constexpr size_t kAimTHistoryRotate = 1024 * 1024;
static constexpr size_t kAimTIdMax = 64;
static constexpr size_t kAimTWarnKeysMax = 256;
static constexpr char kAimTModPrefix[] = "mod.";
// Stored times count seconds from 2026-01-01T00:00:00Z, which keeps them inside a 32-bit SQInteger until 2094.
static constexpr time_t kAimTEpochUnix = 1767225600;

// Authored kinds take plain names (no spaces) and are also read from mod folders.
// Generated kinds take any safe name. A zero nMaxFiles or nMaxBytes means no budget.
struct AimTKind_t
{
	const char* pszName;
	const char* pszExt;
	bool bAuthored;
	size_t nMaxFiles;
	unsigned long long nMaxBytes;
};

static const AimTKind_t s_AimTKinds[] =
{
	{ "scenarios", ".r5sce", true, 256, 8ull * 1024 * 1024 },
	{ "playlists", ".r5pl", true, 256, 8ull * 1024 * 1024 },
	{ "benchmarks", ".r5bm", true, 256, 8ull * 1024 * 1024 },
	{ "history", ".csv", false, 256, 8ull * 1024 * 1024 },
	{ "stats", ".csv", false, 1000, 32ull * 1024 * 1024 },
	{ "export", ".txt", false, 16, 1024ull * 1024 },
};

//-----------------------------------------------------------------------------
// Purpose: reads a string argument without raising a VM error. Refuses
// embedded NUL bytes, because the natives handle these as C strings.
//-----------------------------------------------------------------------------
static bool AimTStore_GetString(HSQUIRRELVM v, SQInteger nIdx, const SQChar*& psz, size_t& nLen)
{
	if (sq_gettop(v) < nIdx)
		return false;

	SQObjectPtr& obj = stack_get(v, nIdx);
	if (sq_type(obj) != OT_STRING)
		return false;

	psz = obj._unVal.pString->_val;
	nLen = static_cast<size_t>(obj._unVal.pString->_len);
	return strlen(psz) == nLen;
}

static bool AimTStore_GetInteger(HSQUIRRELVM v, SQInteger nIdx, SQInteger& n)
{
	if (sq_gettop(v) < nIdx)
		return false;

	const SQObjectPtr& obj = stack_get(v, nIdx);
	if (sq_type(obj) != OT_INTEGER)
		return false;

	n = obj._unVal.nInteger;
	return true;
}

static const AimTKind_t* AimTStore_FindKind(const SQChar* pszKind)
{
	if (!pszKind)
		return nullptr;

	for (const AimTKind_t& kind : s_AimTKinds)
	{
		if (!strcmp(pszKind, kind.pszName))
			return &kind;
	}
	return nullptr;
}

//-----------------------------------------------------------------------------
// Purpose: true the first time a key is seen, so a repeated condition warns once.
// The set is cleared at its bound, which keeps memory bounded.
//-----------------------------------------------------------------------------
static bool AimTStore_FirstWarning(const std::string& szKey)
{
	static std::set<std::string> s_szWarned;
	if (s_szWarned.size() >= kAimTWarnKeysMax)
		s_szWarned.clear();
	return s_szWarned.insert(szKey).second;
}

//-----------------------------------------------------------------------------
// Purpose: CON, PRN, AUX, NUL, COM0-9 and LPT0-9 are devices to Windows with or
// without an extension, so they are never valid names.
//-----------------------------------------------------------------------------
static bool AimTStore_IsDeviceName(const char* pszName, size_t nLen)
{
	size_t nBase = 0;
	while (nBase < nLen && pszName[nBase] != '.')
		++nBase;
	while (nBase > 0 && pszName[nBase - 1] == ' ')
		--nBase;
	if (nBase < 3 || nBase > 4)
		return false;

	char szBase[5] = {};
	memcpy(szBase, pszName, nBase);

	static const char* const s_aszDeviceNames[] =
	{
		"CON", "PRN", "AUX", "NUL",
		"COM0", "COM1", "COM2", "COM3", "COM4", "COM5", "COM6", "COM7", "COM8", "COM9",
		"LPT0", "LPT1", "LPT2", "LPT3", "LPT4", "LPT5", "LPT6", "LPT7", "LPT8", "LPT9",
	};
	for (const char* pszDevice : s_aszDeviceNames)
	{
		if (!_stricmp(szBase, pszDevice))
			return true;
	}
	return false;
}

static bool AimTStore_IsSafeName(const char* pszName, size_t nLen, bool bAllowSpace)
{
	if (nLen == 0 || nLen > kAimTIdMax)
		return false;
	if (pszName[0] == '.' || pszName[0] == ' ' || pszName[nLen - 1] == '.' || pszName[nLen - 1] == ' ')
		return false;

	for (size_t i = 0; i < nLen; ++i)
	{
		const char c = pszName[i];
		const bool bAlnum = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9');
		const bool bSpace = bAllowSpace && c == ' ';
		if (!bAlnum && c != '_' && c != '-' && c != '.' && !bSpace)
			return false;
		if (c == '.' && i + 1 < nLen && pszName[i + 1] == '.')
			return false;
	}
	return !AimTStore_IsDeviceName(pszName, nLen);
}

static bool AimTStore_IsSafeFolder(const char* pszFolder, size_t nLen)
{
	return !memchr(pszFolder, '.', nLen) && AimTStore_IsSafeName(pszFolder, nLen, false);
}

//-----------------------------------------------------------------------------
// Purpose: file path for a store id. For authored kinds, mod.<folder>.<name>
// addresses a read-only mod entry, so their local names never start with mod.
//-----------------------------------------------------------------------------
static bool AimTStore_ResolvePath(const AimTKind_t& kind, const char* pszId, bool bWrite, char* pszOut, size_t nOut)
{
	constexpr size_t nPrefix = sizeof(kAimTModPrefix) - 1;
	if (!kind.bAuthored || strncmp(pszId, kAimTModPrefix, nPrefix) != 0)
	{
		if (!AimTStore_IsSafeName(pszId, strlen(pszId), !kind.bAuthored))
			return false;
		V_snprintf(pszOut, nOut, "platform\\aimtrainer\\%s\\%s%s", kind.pszName, pszId, kind.pszExt);
		return true;
	}

	if (bWrite)
		return false;

	const char* const pszRest = pszId + nPrefix;
	const char* const pszSplit = strchr(pszRest, '.');
	if (!pszSplit)
		return false;

	const size_t nFolder = static_cast<size_t>(pszSplit - pszRest);
	const char* const pszName = pszSplit + 1;
	if (!AimTStore_IsSafeFolder(pszRest, nFolder) || !AimTStore_IsSafeName(pszName, strlen(pszName), false))
		return false;

	char szFolder[kAimTIdMax + 1];
	memcpy(szFolder, pszRest, nFolder);
	szFolder[nFolder] = '\0';
	V_snprintf(pszOut, nOut, "mods\\%s\\aimtrainer\\%s\\%s%s", szFolder, kind.pszName, pszName, kind.pszExt);
	return true;
}

static bool AimTStore_FileSize(const char* pszPath, unsigned long long& nSize)
{
	WIN32_FILE_ATTRIBUTE_DATA attr;
	if (!GetFileAttributesExA(pszPath, GetFileExInfoStandard, &attr))
		return false;
	if (attr.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
		return false;

	nSize = (static_cast<unsigned long long>(attr.nFileSizeHigh) << 32) | attr.nFileSizeLow;
	return true;
}

static bool AimTStore_ReadWhole(const char* pszPath, std::string& out)
{
	unsigned long long nSize = 0;
	if (!AimTStore_FileSize(pszPath, nSize))
		return false;
	if (nSize > kAimTFileCap)
	{
		if (AimTStore_FirstWarning("read:" + std::string(pszPath)))
			Warning(eDLL_T::SERVER, "[AIMT-STORE] read refused: '%s' is %llu bytes (cap %zu)\n", pszPath, nSize, kAimTFileCap);
		return false;
	}

	std::ifstream in(pszPath, std::ios::binary);
	if (!in.is_open())
		return false;

	out.resize(static_cast<size_t>(nSize));
	if (nSize > 0)
	{
		in.read(&out[0], static_cast<std::streamsize>(nSize));
		if (in.gcount() != static_cast<std::streamsize>(nSize))
		{
			Warning(eDLL_T::SERVER, "[AIMT-STORE] read failed for '%s'\n", pszPath);
			out.clear();
			return false;
		}
	}
	return true;
}

static bool AimTStore_WriteAll(HANDLE hFile, const char* pData, size_t nLen)
{
	size_t nDone = 0;
	while (nDone < nLen)
	{
		const DWORD nChunk = static_cast<DWORD>(std::min<size_t>(nLen - nDone, 1024 * 1024));
		DWORD nWritten = 0;
		if (!WriteFile(hFile, pData + nDone, nChunk, &nWritten, nullptr) || nWritten == 0)
			return false;
		nDone += nWritten;
	}
	return true;
}

//-----------------------------------------------------------------------------
// Purpose: writes a temp file, flushes it, then moves it over the target, so a
// kill or power loss keeps the previous file.
//-----------------------------------------------------------------------------
static bool AimTStore_WriteAtomic(const char* pszPath, const char* pszText, size_t nLen)
{
	char szTmp[MAX_PATH];
	V_snprintf(szTmp, sizeof(szTmp), "%s.tmp", pszPath);

	const HANDLE hFile = CreateFileA(szTmp, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
	if (hFile == INVALID_HANDLE_VALUE)
	{
		Warning(eDLL_T::SERVER, "[AIMT-STORE] write open failed for '%s' (err=%lu)\n", szTmp, GetLastError());
		return false;
	}

	const bool bWritten = AimTStore_WriteAll(hFile, pszText, nLen) && FlushFileBuffers(hFile) != FALSE;
	const bool bClosed = CloseHandle(hFile) != FALSE;
	if (!bWritten || !bClosed)
	{
		DeleteFileA(szTmp);
		Warning(eDLL_T::SERVER, "[AIMT-STORE] write failed for '%s'\n", szTmp);
		return false;
	}

	if (!MoveFileExA(szTmp, pszPath, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
	{
		const DWORD nErr = GetLastError();
		DeleteFileA(szTmp);
		Warning(eDLL_T::SERVER, "[AIMT-STORE] MoveFileEx failed for '%s' (err=%lu)\n", pszPath, nErr);
		return false;
	}
	return true;
}

static bool AimTStore_MakeDir(const char* pszDir)
{
	if (CreateDirectoryA(pszDir, nullptr))
		return true;

	const DWORD nErr = GetLastError();
	if (nErr == ERROR_ALREADY_EXISTS)
		return true;

	Warning(eDLL_T::SERVER, "[AIMT-STORE] mkdir failed for '%s' (err=%lu)\n", pszDir, nErr);
	return false;
}

static bool AimTStore_EnsureDir(const AimTKind_t& kind)
{
	char szDir[MAX_PATH];
	V_snprintf(szDir, sizeof(szDir), "platform\\aimtrainer\\%s", kind.pszName);
	return AimTStore_MakeDir("platform") && AimTStore_MakeDir("platform\\aimtrainer") && AimTStore_MakeDir(szDir);
}

//-----------------------------------------------------------------------------
// Purpose: appends a line. A file that would pass the rotate size moves to
// "<path>.1" first, which keeps one previous generation. A failed append is
// truncated back to its starting size, so no partial row is left behind.
//-----------------------------------------------------------------------------
static bool AimTStore_AppendLine(const char* pszPath, const char* pszLine, size_t nLen)
{
	unsigned long long nSize = 0;
	if (AimTStore_FileSize(pszPath, nSize) && nSize + nLen + 1 > kAimTHistoryRotate)
	{
		char szRotated[MAX_PATH];
		V_snprintf(szRotated, sizeof(szRotated), "%s.1", pszPath);
		if (!MoveFileExA(pszPath, szRotated, MOVEFILE_REPLACE_EXISTING))
		{
			const DWORD nErr = GetLastError();
			Warning(eDLL_T::SERVER, "[AIMT-STORE] rotate failed for '%s' (err=%lu)\n", pszPath, nErr);
			return false;
		}
	}

	const HANDLE hFile = CreateFileA(pszPath, GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
	if (hFile == INVALID_HANDLE_VALUE)
	{
		Warning(eDLL_T::SERVER, "[AIMT-STORE] append open failed for '%s' (err=%lu)\n", pszPath, GetLastError());
		return false;
	}

	const LARGE_INTEGER nZero = {};
	LARGE_INTEGER nStart = {};
	const bool bSeeked = SetFilePointerEx(hFile, nZero, &nStart, FILE_END) != FALSE;

	std::string szRow(pszLine, nLen);
	szRow += '\n';
	const bool bWritten = bSeeked && AimTStore_WriteAll(hFile, szRow.data(), szRow.size());
	if (!bWritten && bSeeked)
	{
		if (!SetFilePointerEx(hFile, nStart, nullptr, FILE_BEGIN) || !SetEndOfFile(hFile))
			Warning(eDLL_T::SERVER, "[AIMT-STORE] truncate failed for '%s'; the file may end in a partial row\n", pszPath);
	}

	const bool bClosed = CloseHandle(hFile) != FALSE;
	if (!bWritten || !bClosed)
	{
		Warning(eDLL_T::SERVER, "[AIMT-STORE] append failed for '%s'\n", pszPath);
		return false;
	}
	return true;
}

//-----------------------------------------------------------------------------
// Purpose: last complete lines of a file, oldest first. Only the tail window is
// read; its head fragment and lines over the line cap are skipped.
//-----------------------------------------------------------------------------
static void AimTStore_TailLines(const char* pszPath, size_t nMax, std::vector<std::string>& out)
{
	unsigned long long nSize = 0;
	if (!AimTStore_FileSize(pszPath, nSize) || nSize == 0)
		return;

	std::ifstream in(pszPath, std::ios::binary);
	if (!in.is_open())
		return;

	const size_t nWindow = (nSize < kAimTTailWindow) ? static_cast<size_t>(nSize) : kAimTTailWindow;
	const bool bHeadFragment = nSize > nWindow;
	std::string data(nWindow, '\0');
	in.seekg(static_cast<std::streamoff>(nSize - nWindow), std::ios::beg);
	in.read(&data[0], static_cast<std::streamsize>(nWindow));
	if (in.gcount() != static_cast<std::streamsize>(nWindow))
	{
		Warning(eDLL_T::SERVER, "[AIMT-STORE] tail read failed for '%s'\n", pszPath);
		return;
	}

	bool bLongLine = false;
	size_t nEnd = data.size();
	while (nEnd > 0 && out.size() < nMax)
	{
		size_t nStart = nEnd;
		while (nStart > 0 && data[nStart - 1] != '\n')
			--nStart;

		size_t nLen = nEnd - nStart;
		if (nLen > 0 && data[nEnd - 1] == '\r')
			--nLen;

		const bool bFragment = bHeadFragment && nStart == 0;
		if (nLen > 0 && !bFragment)
		{
			if (nLen <= kAimTLineCap)
				out.emplace_back(data, nStart, nLen);
			else
				bLongLine = true;
		}
		nEnd = (nStart > 0) ? nStart - 1 : 0;
	}

	if (bLongLine && AimTStore_FirstWarning("long:" + std::string(pszPath)))
		Warning(eDLL_T::SERVER, "[AIMT-STORE] skipped lines over %zu bytes in '%s'\n", kAimTLineCap, pszPath);
	std::reverse(out.begin(), out.end());
}

static void AimTStore_ListDir(const char* pszDir, const AimTKind_t& kind, const std::string& szPrefix, std::vector<std::string>& out, size_t nMax)
{
	char szPattern[MAX_PATH];
	V_snprintf(szPattern, sizeof(szPattern), "%s\\*%s", pszDir, kind.pszExt);

	WIN32_FIND_DATAA fd;
	const HANDLE hFind = FindFirstFileA(szPattern, &fd);
	if (hFind == INVALID_HANDLE_VALUE)
		return;

	const size_t nExt = strlen(kind.pszExt);
	bool bMore = true;
	while (bMore && out.size() < nMax)
	{
		const size_t nFile = strlen(fd.cFileName);
		const bool bFile = !(fd.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT));
		if (bFile && nFile > nExt && !_stricmp(fd.cFileName + nFile - nExt, kind.pszExt))
		{
			const size_t nName = nFile - nExt;
			const bool bReserved = kind.bAuthored && szPrefix.empty() && strncmp(fd.cFileName, kAimTModPrefix, sizeof(kAimTModPrefix) - 1) == 0;
			if (bReserved || !AimTStore_IsSafeName(fd.cFileName, nName, !kind.bAuthored))
			{
				if (AimTStore_FirstWarning(std::string(pszDir) + "\\" + fd.cFileName))
					Warning(eDLL_T::SERVER, "[AIMT-STORE] skipped '%s' in '%s'\n", fd.cFileName, pszDir);
			}
			else
			{
				out.push_back(szPrefix + std::string(fd.cFileName, nName));
			}
		}
		bMore = FindNextFileA(hFind, &fd) != FALSE;
	}
	FindClose(hFind);
}

static void AimTStore_ListFolders(const char* pszRoot, std::vector<std::string>& out)
{
	char szPattern[MAX_PATH];
	V_snprintf(szPattern, sizeof(szPattern), "%s\\*", pszRoot);

	WIN32_FIND_DATAA fd;
	const HANDLE hFind = FindFirstFileA(szPattern, &fd);
	if (hFind == INVALID_HANDLE_VALUE)
		return;

	bool bMore = true;
	while (bMore)
	{
		const bool bDir = (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) && !(fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT);
		const bool bDots = !strcmp(fd.cFileName, ".") || !strcmp(fd.cFileName, "..");
		if (bDir && !bDots)
		{
			const size_t nLen = strlen(fd.cFileName);
			if (AimTStore_IsSafeFolder(fd.cFileName, nLen))
				out.emplace_back(fd.cFileName, nLen);
			else if (AimTStore_FirstWarning("folder:" + std::string(fd.cFileName)))
				Warning(eDLL_T::SERVER, "[AIMT-STORE] skipped mod folder '%s'\n", fd.cFileName);
		}
		bMore = FindNextFileA(hFind, &fd) != FALSE;
	}
	FindClose(hFind);
	std::sort(out.begin(), out.end());
}

struct AimTStoredFile_t
{
	std::string szName;
	unsigned long long nSize;
	unsigned long long nWritten;
};

//-----------------------------------------------------------------------------
// Purpose: deletes the oldest files of a bounded kind until the incoming file
// fits. The file being replaced is not counted.
//-----------------------------------------------------------------------------
static bool AimTStore_EnforceBudget(const AimTKind_t& kind, const char* pszPath, size_t nIncoming)
{
	if (kind.nMaxFiles == 0)
		return true;

	const char* pszLeaf = strrchr(pszPath, '\\');
	pszLeaf = pszLeaf ? pszLeaf + 1 : pszPath;

	char szDir[MAX_PATH];
	V_snprintf(szDir, sizeof(szDir), "platform\\aimtrainer\\%s", kind.pszName);
	char szPattern[MAX_PATH];
	V_snprintf(szPattern, sizeof(szPattern), "%s\\*%s", szDir, kind.pszExt);

	std::vector<AimTStoredFile_t> files;
	unsigned long long nTotal = 0;

	WIN32_FIND_DATAA fd;
	const HANDLE hFind = FindFirstFileA(szPattern, &fd);
	if (hFind != INVALID_HANDLE_VALUE)
	{
		const size_t nExt = strlen(kind.pszExt);
		bool bMore = true;
		while (bMore)
		{
			const size_t nFile = strlen(fd.cFileName);
			const bool bFile = !(fd.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT));
			if (bFile && nFile > nExt && !_stricmp(fd.cFileName + nFile - nExt, kind.pszExt) && _stricmp(fd.cFileName, pszLeaf) != 0)
			{
				AimTStoredFile_t stored;
				stored.szName = fd.cFileName;
				stored.nSize = (static_cast<unsigned long long>(fd.nFileSizeHigh) << 32) | fd.nFileSizeLow;
				stored.nWritten = (static_cast<unsigned long long>(fd.ftLastWriteTime.dwHighDateTime) << 32) | fd.ftLastWriteTime.dwLowDateTime;
				nTotal += stored.nSize;
				files.push_back(stored);
			}
			bMore = FindNextFileA(hFind, &fd) != FALSE;
		}
		FindClose(hFind);
	}

	std::sort(files.begin(), files.end(), [](const AimTStoredFile_t& a, const AimTStoredFile_t& b)
	{
		return a.nWritten < b.nWritten;
	});

	size_t nFirst = 0;
	while (nFirst < files.size() && (files.size() - nFirst + 1 > kind.nMaxFiles || nTotal + nIncoming > kind.nMaxBytes))
	{
		const AimTStoredFile_t& oldest = files[nFirst];
		char szOldest[MAX_PATH];
		V_snprintf(szOldest, sizeof(szOldest), "%s\\%s", szDir, oldest.szName.c_str());
		if (!DeleteFileA(szOldest))
		{
			Warning(eDLL_T::SERVER, "[AIMT-STORE] budget prune failed for '%s' (err=%lu)\n", szOldest, GetLastError());
			return false;
		}
		nTotal -= oldest.nSize;
		++nFirst;
	}
	return true;
}

static void AimTStore_DoListFiles(HSQUIRRELVM v)
{
	const SQChar* pszKind = nullptr;
	size_t nKind = 0;
	const AimTKind_t* const pKind = AimTStore_GetString(v, 2, pszKind, nKind) ? AimTStore_FindKind(pszKind) : nullptr;
	sq_newarray(v, 0);
	if (!pKind)
	{
		Warning(eDLL_T::SERVER, "[AIMT-STORE] list rejected: unknown kind or invalid argument\n");
		return;
	}

	std::vector<std::string> names;
	char szLocal[MAX_PATH];
	V_snprintf(szLocal, sizeof(szLocal), "platform\\aimtrainer\\%s", pKind->pszName);
	AimTStore_ListDir(szLocal, *pKind, std::string(), names, kAimTListMax);
	std::sort(names.begin(), names.end());

	if (pKind->bAuthored)
	{
		std::vector<std::string> folders;
		AimTStore_ListFolders("mods", folders);
		for (const std::string& folder : folders)
		{
			if (names.size() >= kAimTListMax)
				break;

			char szDir[MAX_PATH];
			V_snprintf(szDir, sizeof(szDir), "mods\\%s\\aimtrainer\\%s", folder.c_str(), pKind->pszName);

			std::vector<std::string> found;
			AimTStore_ListDir(szDir, *pKind, "mod." + folder + ".", found, kAimTListMax - names.size());
			std::sort(found.begin(), found.end());
			names.insert(names.end(), found.begin(), found.end());
		}
	}

	for (const std::string& name : names)
	{
		sq_pushstring(v, name.data(), static_cast<SQInteger>(name.size()));
		sq_arrayappend(v, -2);
	}
}

static void AimTStore_DoReadFile(HSQUIRRELVM v)
{
	std::string text;
	const SQChar* pszKind = nullptr;
	size_t nKind = 0;
	const SQChar* pszId = nullptr;
	size_t nId = 0;
	const AimTKind_t* const pKind = AimTStore_GetString(v, 2, pszKind, nKind) ? AimTStore_FindKind(pszKind) : nullptr;

	char szPath[MAX_PATH];
	if (!pKind)
		Warning(eDLL_T::SERVER, "[AIMT-STORE] read rejected: unknown kind\n");
	else if (!AimTStore_GetString(v, 3, pszId, nId) || !AimTStore_ResolvePath(*pKind, pszId, false, szPath, sizeof(szPath)))
		Warning(eDLL_T::SERVER, "[AIMT-STORE] read rejected: invalid id\n");
	else
		AimTStore_ReadWhole(szPath, text);

	sq_pushstring(v, text.data(), static_cast<SQInteger>(text.size()));
}

static bool AimTStore_DoWriteFile(HSQUIRRELVM v)
{
	const SQChar* pszKind = nullptr;
	const SQChar* pszId = nullptr;
	const SQChar* pszText = nullptr;
	size_t nKind = 0;
	size_t nId = 0;
	size_t nText = 0;
	const AimTKind_t* const pKind = AimTStore_GetString(v, 2, pszKind, nKind) ? AimTStore_FindKind(pszKind) : nullptr;
	if (!pKind || !AimTStore_GetString(v, 3, pszId, nId) || !AimTStore_GetString(v, 4, pszText, nText))
	{
		Warning(eDLL_T::SERVER, "[AIMT-STORE] write rejected: unknown kind or invalid argument\n");
		return false;
	}

	char szPath[MAX_PATH];
	if (!AimTStore_ResolvePath(*pKind, pszId, true, szPath, sizeof(szPath)))
	{
		Warning(eDLL_T::SERVER, "[AIMT-STORE] write rejected: invalid id for %s\n", pKind->pszName);
		return false;
	}

	if (nText > kAimTFileCap)
	{
		Warning(eDLL_T::SERVER, "[AIMT-STORE] write rejected: text over %zu bytes\n", kAimTFileCap);
		return false;
	}

	return AimTStore_EnsureDir(*pKind) && AimTStore_EnforceBudget(*pKind, szPath, nText) && AimTStore_WriteAtomic(szPath, pszText, nText);
}

static bool AimTStore_DoAppendLine(HSQUIRRELVM v)
{
	const SQChar* pszKind = nullptr;
	const SQChar* pszId = nullptr;
	const SQChar* pszLine = nullptr;
	size_t nKind = 0;
	size_t nId = 0;
	size_t nLine = 0;
	const AimTKind_t* const pKind = AimTStore_GetString(v, 2, pszKind, nKind) ? AimTStore_FindKind(pszKind) : nullptr;
	if (!pKind || !AimTStore_GetString(v, 3, pszId, nId) || !AimTStore_GetString(v, 4, pszLine, nLine))
	{
		Warning(eDLL_T::SERVER, "[AIMT-STORE] append rejected: unknown kind or invalid argument\n");
		return false;
	}

	if (nLine > kAimTLineCap || strpbrk(pszLine, "\r\n"))
	{
		Warning(eDLL_T::SERVER, "[AIMT-STORE] append rejected: line over %zu bytes or with a line break\n", kAimTLineCap);
		return false;
	}

	char szPath[MAX_PATH];
	if (!AimTStore_ResolvePath(*pKind, pszId, true, szPath, sizeof(szPath)))
	{
		Warning(eDLL_T::SERVER, "[AIMT-STORE] append rejected: invalid id for %s\n", pKind->pszName);
		return false;
	}

	unsigned long long nExisting = 0;
	AimTStore_FileSize(szPath, nExisting);
	if (nExisting > ULLONG_MAX - static_cast<unsigned long long>(nLine) - 1ull)
	{
		Warning(eDLL_T::SERVER, "[AIMT-STORE] append rejected: %s size overflow\n", pKind->pszName);
		return false;
	}

	const unsigned long long nIncoming = nExisting + static_cast<unsigned long long>(nLine) + 1ull;
	if (pKind->nMaxBytes != 0 && nIncoming > pKind->nMaxBytes)
	{
		Warning(eDLL_T::SERVER, "[AIMT-STORE] append rejected: %s would exceed %llu bytes\n",
			pKind->pszName, pKind->nMaxBytes);
		return false;
	}

	return AimTStore_EnsureDir(*pKind)
		&& AimTStore_EnforceBudget(*pKind, szPath, static_cast<size_t>(nIncoming))
		&& AimTStore_AppendLine(szPath, pszLine, nLine);
}

static void AimTStore_DoReadLines(HSQUIRRELVM v)
{
	const SQChar* pszKind = nullptr;
	const SQChar* pszId = nullptr;
	size_t nKind = 0;
	size_t nId = 0;
	SQInteger nRequest = 0;
	const AimTKind_t* const pKind = AimTStore_GetString(v, 2, pszKind, nKind) ? AimTStore_FindKind(pszKind) : nullptr;
	const bool bId = AimTStore_GetString(v, 3, pszId, nId);
	const bool bRequest = AimTStore_GetInteger(v, 4, nRequest);
	sq_newarray(v, 0);
	if (!pKind || !bId || !bRequest)
	{
		Warning(eDLL_T::SERVER, "[AIMT-STORE] tail rejected: unknown kind, invalid id or non-integer count\n");
		return;
	}
	if (nRequest <= 0)
		return;

	char szPath[MAX_PATH];
	if (!AimTStore_ResolvePath(*pKind, pszId, false, szPath, sizeof(szPath)))
	{
		Warning(eDLL_T::SERVER, "[AIMT-STORE] tail rejected: invalid id for %s\n", pKind->pszName);
		return;
	}

	const size_t nMax = (nRequest > static_cast<SQInteger>(kAimTTailMax)) ? kAimTTailMax : static_cast<size_t>(nRequest);
	std::vector<std::string> lines;
	AimTStore_TailLines(szPath, nMax, lines);
	for (const std::string& line : lines)
	{
		sq_pushstring(v, line.data(), static_cast<SQInteger>(line.size()));
		sq_arrayappend(v, -2);
	}
}

static SQRESULT ServerScript_AimT_ListFiles(HSQUIRRELVM v)
{
	AimTStore_DoListFiles(v);
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT ServerScript_AimT_ReadFile(HSQUIRRELVM v)
{
	AimTStore_DoReadFile(v);
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT ServerScript_AimT_WriteFile(HSQUIRRELVM v)
{
	sq_pushbool(v, AimTStore_DoWriteFile(v));
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT ServerScript_AimT_AppendLine(HSQUIRRELVM v)
{
	sq_pushbool(v, AimTStore_DoAppendLine(v));
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT ServerScript_AimT_ReadLines(HSQUIRRELVM v)
{
	AimTStore_DoReadLines(v);
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT ServerScript_AimT_GetUnixTimeUTC(HSQUIRRELVM v)
{
	// Clamps rather than wraps: SQInteger is 32-bit on this build.
	const time_t tSince = std::max<time_t>(time(nullptr) - kAimTEpochUnix, 0);
	sq_pushinteger(v, static_cast<SQInteger>(std::min<time_t>(tSince, LONG_MAX)));
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

void AimTrainerStore_RegisterServerFunctions(CSquirrelVM* s)
{
	DEFINE_SERVER_SCRIPTFUNC_NAMED(s, AimT_ListFiles, "Lists entries of a kind (scenarios, playlists, history, stats) without extension. Mod entries are named mod.<folder>.<name>.", "array< string >", "string kind", false);
	DEFINE_SERVER_SCRIPTFUNC_NAMED(s, AimT_ReadFile, "Reads an aim trainer file. Empty string when missing or refused.", "string", "string kind, string id", false);
	DEFINE_SERVER_SCRIPTFUNC_NAMED(s, AimT_WriteFile, "Atomically writes an aim trainer file. Mod entries are refused.", "bool", "string kind, string id, string text", false);
	DEFINE_SERVER_SCRIPTFUNC_NAMED(s, AimT_AppendLine, "Appends one line to an aim trainer file. The file rotates past 1 MB.", "bool", "string kind, string id, string line", false);
	DEFINE_SERVER_SCRIPTFUNC_NAMED(s, AimT_ReadLines, "Returns the last lines of an aim trainer file, oldest first, at most 200.", "array< string >", "string kind, string id, int maxTail", false);
	DEFINE_SERVER_SCRIPTFUNC_NAMED(s, AimT_GetUnixTimeUTC, "Seconds since 2026-01-01 00:00:00 UTC.", "int", "", false);
}
