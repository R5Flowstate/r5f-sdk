//=============================================================================//
//
// Purpose: see pso_cache_s30.h.
//
// The engine writes psoCache.pso only from its clean shutdown job, so a crash or a
// killed process loses every pipeline compiled that run and the next launch compiles
// them again. A background thread serializes the library under the engine's own lock
// once pipeline creates settle, or at a fixed interval while they keep coming.
//
//=============================================================================//
#include <windows.h>
#include <d3d12.h>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include "concommand.h"
#include "pso_cache.h"
#include "pso_diag.h"
#include "s30_log.h"
#include "s30_pattern.h"

static const char* const s_pszPatternShutdownSave =
	"44 38 25 ?? ?? ?? ?? 4C 8B BC 24 ?? ?? ?? ?? 0F 84 ?? ?? ?? ?? 4C 39 25 ?? ?? ?? ?? 0F 84 ?? ?? ?? ?? "
	"44 38 25 ?? ?? ?? ?? 48 8B 05 ?? ?? ?? ?? 8B 48 5C 89 0D ?? ?? ?? ?? 0F 84";
static const ptrdiff_t kSave_EnabledInsn = 0x0;
static const ptrdiff_t kSave_LibraryInsn = 0x15;
static const ptrdiff_t kSave_CapConVarInsn = 0x29;
static const ptrdiff_t kSave_ConfigDirCall = 0x58;

// Laid out around the library pointer.
static const ptrdiff_t kCtx_Name = -0x40;
static const ptrdiff_t kCtx_Lock = 0x8;
static const ptrdiff_t kCtx_Dirty = 0x1C;

static const ptrdiff_t kConVar_IntValue = 0x5C;

// The engine refuses a file that does not start with these.
static const uint64_t s_fileHeader[3] = { 3, 11468973, 21 };

static const ULONGLONG kPollMs = 1000;
static const ULONGLONG kSettleMs = 8000;
static const ULONGLONG kBurstIntervalMs = 60000;
static const ULONGLONG kRetryMs = 15000;

typedef bool (*GetConfigDir_t)(char* pszOut, int nSize, int nWhich);

static ID3D12PipelineLibrary* volatile* s_ppLibrary = nullptr;
static const volatile uint8_t* s_pEnabled = nullptr;
static uint8_t* const volatile* s_ppCapConVar = nullptr;
static GetConfigDir_t v_GetConfigDir = nullptr;
static float* s_pflLever = nullptr;

static const uint8_t* Rip_Target(const uint8_t* const pInsn, const int nDispOffset, const int nInsnLen)
{
	return pInsn + nInsnLen + *reinterpret_cast<const int32_t*>(pInsn + nDispOffset);
}

bool S30PsoCache_Resolve(void)
{
	int nMatches = 0;
	const uint8_t* const pSave = S30Pattern_FindUnique(s_pszPatternShutdownSave, &nMatches);
	if (!pSave || pSave[kSave_ConfigDirCall] != 0xE8)
	{
		S30Log("[PSO-CACHE] shutdown save unresolved (%d matches) -- cache only saved on clean exit\n", nMatches);
		return false;
	}
	s_pEnabled = Rip_Target(pSave + kSave_EnabledInsn, 3, 7);
	s_ppLibrary = reinterpret_cast<ID3D12PipelineLibrary* volatile*>(
		const_cast<uint8_t*>(Rip_Target(pSave + kSave_LibraryInsn, 3, 7)));
	s_ppCapConVar = reinterpret_cast<uint8_t* const volatile*>(Rip_Target(pSave + kSave_CapConVarInsn, 3, 7));
	v_GetConfigDir = reinterpret_cast<GetConfigDir_t>(const_cast<uint8_t*>(Rip_Target(pSave + kSave_ConfigDirCall, 1, 5)));
	return true;
}

bool S30PsoCache_GetConfigDir(char* pszOut, int nSize, int nWhich)
{
	if (!v_GetConfigDir || !pszOut || nSize <= 0)
		return false;
	pszOut[0] = '\0';
	return v_GetConfigDir(pszOut, nSize, nWhich);
}

void S30PsoCache_RegisterConVars(void)
{
	if (S30ConCommand_RegisterConVar("sdk_pso_cache_autoflush", "1",
		"Save psoCache.pso while the game runs, so a crash or a killed process does not lose compiled pipelines. 0 = only on clean exit."))
		s_pflLever = S30ConCommand_GetFloatSlot("sdk_pso_cache_autoflush");
}

static uint8_t* Ctx_Base(void)
{
	return reinterpret_cast<uint8_t*>(const_cast<ID3D12PipelineLibrary**>(s_ppLibrary));
}

static volatile uint8_t* Ctx_Dirty(void)
{
	return Ctx_Base() + kCtx_Dirty;
}

static bool Cache_BuildPath(char* const pszOut, const size_t nOut)
{
	pszOut[0] = '\0';
	if (!v_GetConfigDir(pszOut, static_cast<int>(nOut), 0))
		return false;
	const char* const pszName = reinterpret_cast<const char*>(Ctx_Base() + kCtx_Name);
	const size_t nUsed = strlen(pszOut);
	if (!pszName[0] || nUsed + strlen(pszName) + 2 > nOut)
		return false;
	snprintf(pszOut + nUsed, nOut - nUsed, "\\%s", pszName);
	return true;
}

static bool Cache_IsLeftoverName(const char* const pszName, const char* const pszCacheName)
{
	const size_t nCache = strlen(pszCacheName);
	if (_strnicmp(pszName, pszCacheName, nCache) != 0)
		return false;
	const char* const pszRest = pszName + nCache;
	if (_stricmp(pszRest, ".tmp") == 0)
		return true;
	const size_t nRest = strlen(pszRest);
	return nRest >= 9 && _stricmp(pszRest + nRest - 9, ".deleteme") == 0;
}

// The engine's own writer renames the live file aside; a scanner holding it leaves the
// aside behind, and a killed process leaves our temp file.
static void Cache_SweepLeftovers(const char* const pszPath)
{
	const char* const pszSlash = strrchr(pszPath, '\\');
	if (!pszSlash)
		return;
	const size_t nDir = static_cast<size_t>(pszSlash - pszPath) + 1;
	char szSearch[MAX_PATH];
	if (snprintf(szSearch, sizeof(szSearch), "%s*", pszPath) >= static_cast<int>(sizeof(szSearch)))
		return;
	WIN32_FIND_DATAA fd;
	const HANDLE hFind = FindFirstFileA(szSearch, &fd);
	if (hFind == INVALID_HANDLE_VALUE)
		return;
	int nSwept = 0;
	do
	{
		if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || !Cache_IsLeftoverName(fd.cFileName, pszSlash + 1))
			continue;
		char szFile[MAX_PATH];
		if (snprintf(szFile, sizeof(szFile), "%.*s%s", static_cast<int>(nDir), pszPath, fd.cFileName) >= static_cast<int>(sizeof(szFile)))
			continue;
		if (DeleteFileA(szFile))
			++nSwept;
	} while (nSwept < 64 && FindNextFileA(hFind, &fd));
	FindClose(hFind);
	if (nSwept)
		S30Log("[PSO-CACHE] removed %d leftover cache files\n", nSwept);
}

static DWORD Cache_WriteAtomic(const char* const pszPath, const void* const pData, const size_t nSize)
{
	const DWORD nAttr = GetFileAttributesA(pszPath);
	if (nAttr != INVALID_FILE_ATTRIBUTES && (nAttr & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)))
		return ERROR_ACCESS_DENIED;

	char szTmp[MAX_PATH + 8];
	if (snprintf(szTmp, sizeof(szTmp), "%s.tmp", pszPath) >= static_cast<int>(sizeof(szTmp)))
		return ERROR_BUFFER_OVERFLOW;

	const HANDLE hFile = CreateFileA(szTmp, GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
	if (hFile == INVALID_HANDLE_VALUE)
		return GetLastError();

	const uint8_t* pCur = static_cast<const uint8_t*>(pData);
	size_t nLeft = nSize;
	while (nLeft)
	{
		const DWORD nChunk = nLeft > 0x100000 ? 0x100000 : static_cast<DWORD>(nLeft);
		DWORD nWrote = 0;
		if (!WriteFile(hFile, pCur, nChunk, &nWrote, nullptr) || nWrote != nChunk)
		{
			const DWORD nError = GetLastError();
			CloseHandle(hFile);
			DeleteFileA(szTmp);
			return nError ? nError : ERROR_WRITE_FAULT;
		}
		pCur += nChunk;
		nLeft -= nChunk;
	}
	CloseHandle(hFile);

	if (MoveFileExA(szTmp, pszPath, MOVEFILE_REPLACE_EXISTING))
		return ERROR_SUCCESS;
	const DWORD nError = GetLastError();
	DeleteFileA(szTmp);
	return nError;
}

// True when the cache on disk now holds everything created so far.
static bool Cache_Flush(const char* const pszPath)
{
	ID3D12PipelineLibrary* const pLibrary = *s_ppLibrary;
	const PSRWLOCK pLock = reinterpret_cast<PSRWLOCK>(Ctx_Base() + kCtx_Lock);
	const ULONGLONG nStart = GetTickCount64();

	AcquireSRWLockExclusive(pLock);
	*Ctx_Dirty() = 0;
	const SIZE_T nBlob = pLibrary->GetSerializedSize();
	const size_t nTotal = sizeof(s_fileHeader) + nBlob;
	const uint64_t nCapBytes = static_cast<uint64_t>(*reinterpret_cast<const int*>(*s_ppCapConVar + kConVar_IntValue)) << 20;
	if (!nBlob || nTotal >= nCapBytes)
	{
		ReleaseSRWLockExclusive(pLock);
		if (nBlob)
			S30Log("[PSO-CACHE] %zu bytes exceeds pso_max_cache_size_MB; not saved\n", nTotal);
		return true;
	}

	uint8_t* const pFile = static_cast<uint8_t*>(malloc(nTotal));
	if (!pFile)
	{
		*Ctx_Dirty() = 1;
		ReleaseSRWLockExclusive(pLock);
		S30Log("[PSO-CACHE] out of memory for %zu bytes\n", nTotal);
		return false;
	}
	memcpy(pFile, s_fileHeader, sizeof(s_fileHeader));
	const HRESULT hr = pLibrary->Serialize(pFile + sizeof(s_fileHeader), nBlob);
	ReleaseSRWLockExclusive(pLock);

	const DWORD nError = SUCCEEDED(hr) ? Cache_WriteAtomic(pszPath, pFile, nTotal) : ERROR_INVALID_DATA;
	free(pFile);

	static bool s_bReported = false;
	if (nError != ERROR_SUCCESS)
	{
		*Ctx_Dirty() = 1;
		S30Log("[PSO-CACHE] save failed: error %lu hr 0x%08lX '%s'\n", nError, static_cast<unsigned long>(hr), pszPath);
		return false;
	}
	if (!s_bReported)
	{
		s_bReported = true;
		S30Log("[PSO-CACHE] saved %zu bytes in %llu ms\n", nTotal, GetTickCount64() - nStart);
	}
	return true;
}

static DWORD WINAPI Cache_Thread(LPVOID)
{
	char szPath[MAX_PATH] = {};
	ULONGLONG nLastFlushMs = 0;
	ULONGLONG nDirtySinceMs = 0;
	ULONGLONG nRetryAtMs = 0;
	for (;;)
	{
		Sleep(static_cast<DWORD>(kPollMs));
		if (s_pflLever && *s_pflLever == 0.f)
			continue;
		if (!*s_pEnabled || !*s_ppLibrary || !*s_ppCapConVar)
			continue;

		if (!szPath[0])
		{
			if (!Cache_BuildPath(szPath, sizeof(szPath)))
			{
				szPath[0] = '\0';
				continue;
			}
			Cache_SweepLeftovers(szPath);
		}

		if (!*Ctx_Dirty())
		{
			nDirtySinceMs = 0;
			continue;
		}

		const ULONGLONG nNowMs = GetTickCount64();
		if (!nDirtySinceMs)
			nDirtySinceMs = nNowMs;
		if (nNowMs < nRetryAtMs)
			continue;

		const ULONGLONG nLastCreateMs = S30PsoDiag_LastCreateMs();
		const ULONGLONG nQuietSinceMs = nLastCreateMs > nDirtySinceMs ? nLastCreateMs : nDirtySinceMs;
		const bool bSettled = nNowMs - nQuietSinceMs >= kSettleMs;
		const bool bOverdue = nNowMs - nDirtySinceMs >= kBurstIntervalMs && nNowMs - nLastFlushMs >= kBurstIntervalMs;
		if (!bSettled && !bOverdue)
			continue;

		nLastFlushMs = nNowMs;
		nDirtySinceMs = 0;
		nRetryAtMs = Cache_Flush(szPath) ? 0 : nNowMs + kRetryMs;
	}
}

void S30PsoCache_Start(void)
{
	if (s_ppLibrary)
		CloseHandle(CreateThread(nullptr, 0, Cache_Thread, nullptr, 0, nullptr));
}
