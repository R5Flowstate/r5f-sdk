//=============================================================================//
//
// Purpose: media/*.bik videos shipped by mods.
//
// Bink opens a video by the full path the filesystem resolves for it, and the
// RTK video behavior first asks whether the file exists. Both only know the
// game's own folders; a media/*.bik they lack comes from the enabled mod that
// owns the name. The game's own file always wins.
//
//=============================================================================//
#include <windows.h>
#include <cstdint>
#include <cstring>
#include <string>
#include "thirdparty/detours/include/detours.h"
#include "mods.h"
#include "media_disk.h"
#include "s30_log.h"
#include "s30_pattern.h"

static const char* const s_pszPatternRelativeToFull =
	"48 89 5C 24 ?? 48 89 74 24 ?? 48 89 54 24 ?? 55 57 41 56 48 8D AC 24";
static const char* const s_pszPatternFileExists =
	"48 89 54 24 ?? 55 53 56 57 48 8D AC 24";

typedef const char* (*RelativeToFull_t)(void* pThis, const char* pszName, const char* pszPathId, char* pszOut, int64_t nOutSize);
typedef bool (*FileExists_t)(void* pThis, const char* pszName, const char* pszPathId);
static RelativeToFull_t v_RelativeToFull = nullptr;
static FileExists_t v_FileExists = nullptr;
static volatile LONG s_nServed = 0;

static bool MediaDisk_IsVideo(const char* pszName)
{
	if (!pszName || (_strnicmp(pszName, "media/", 6) && _strnicmp(pszName, "media\\", 6)))
		return false;
	const size_t nLen = strnlen(pszName, MAX_PATH);
	return nLen < MAX_PATH && nLen > 10 && !_stricmp(pszName + nLen - 4, ".bik");
}

static const char* h_RelativeToFull(void* pThis, const char* pszName, const char* pszPathId, char* pszOut, int64_t nOutSize)
{
	const char* const pszFull = v_RelativeToFull(pThis, pszName, pszPathId, pszOut, nOutSize);
	if (pszFull || !pszOut || nOutSize <= 0 || !MediaDisk_IsVideo(pszName))
		return pszFull;
	std::string file;
	const S30Mod_t* const pMod = S30Mods_FindOwnedFile(pszName, file);
	if (!pMod || file.size() >= static_cast<size_t>(nOutSize))
		return nullptr;
	memcpy(pszOut, file.c_str(), file.size() + 1);
	if (InterlockedIncrement(&s_nServed) <= 32)
		S30Log("[MEDIA-DISK] %s from %s\n", pszName, pMod->id.c_str());
	return pszOut;
}

static bool h_FileExists(void* pThis, const char* pszName, const char* pszPathId)
{
	if (v_FileExists(pThis, pszName, pszPathId))
		return true;
	std::string file;
	return MediaDisk_IsVideo(pszName) && S30Mods_FindOwnedFile(pszName, file);
}

void S30MediaDisk_Install(void)
{
	int nMatches = 0;
	v_RelativeToFull = reinterpret_cast<RelativeToFull_t>(S30Pattern_FindUnique(s_pszPatternRelativeToFull, &nMatches));
	v_FileExists = reinterpret_cast<FileExists_t>(S30Pattern_FindUnique(s_pszPatternFileExists, &nMatches));
	if (!v_RelativeToFull || !v_FileExists)
	{
		S30Log("[MEDIA-DISK] filesystem path lookup unresolved -- mod videos will not play\n");
		return;
	}
	DetourTransactionBegin();
	DetourUpdateThread(GetCurrentThread());
	DetourAttach(&reinterpret_cast<PVOID&>(v_RelativeToFull), h_RelativeToFull);
	DetourAttach(&reinterpret_cast<PVOID&>(v_FileExists), h_FileExists);
	const LONG nError = DetourTransactionCommit();
	S30Log("[MEDIA-DISK] mod media/*.bik videos %s\n", nError == NO_ERROR ? "on" : "-- hook FAILED");
}
