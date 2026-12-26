//=============================================================================//
//
// Purpose: loads the SDK paks and the paks named in paks\Win64\preload.rson
// once the engine's common paks are in, and keeps them loaded across level changes.
//
// The list is the S21 preload format: Paks: [ "a.rpak" "b.rpak" ]. Entries are
// flat file names under paks\Win64. "Paks" may reference only assets of the boot paks
// (startup, common_early, ui): an unresolved asset reference is fatal on S30. Paks
// that use common or common_mp assets go in "LevelPaks", issued once common_mp is in;
// the level does not finish loading until they have. They stay across map changes and unload
// right before common_mp/common do. "Paks" are issued from the pak job frame
// on the main thread, after the job reports every queued slot loaded, so they
// stream behind common/lobby the same way the S21 preload does. A pak the engine
// drops (unload-all at shutdown) is issued again the next time the job is done.
//
//=============================================================================//
#include <windows.h>
#include <intrin.h>
#include <cstdint>
#include <cstdio>
#include <cctype>
#include <cstring>
#include <iterator>
#include <string>
#include <vector>
#include "thirdparty/detours/include/detours.h"
#include "pak_preload.h"
#include "mods.h"
#include "rig_extend.h"
#include "s30_log.h"
#include "s30_pattern.h"

// Pak job frame entry; the byte store at +0x2E clears the job-done flag.
static const char* const s_pszPatternJobFrame =
	"48 81 EC D8 00 00 00 F3 0F 10 05 ?? ?? ?? ?? 0F 2E 05 ?? ?? ?? ?? 8B 05 ?? ?? ?? ?? 7A 17 75 15 83 3D ?? ?? ?? ?? 00 74 0C 83 F8 02 7D 07 C6 05 ?? ?? ?? ?? 00";
static const ptrdiff_t JOB_DONE_STORE = 0x2E;  // mov byte ptr [rip+disp32], 0

// Queue-slot load call: allocator lea, LoadAsync call, then the pak info table lea.
static const char* const s_pszPatternSlotLoad =
	"41 B1 04 88 5C 24 20 4C 8D 05 ?? ?? ?? ?? 33 D2 48 8B CE E8 ?? ?? ?? ?? 89 07 EB 06 C7 07 FF FF FF FF 8B 17 83 FA FF 0F 84 ?? ?? ?? ?? 8B C2 25 FF 01 00 00 48 69 C8 68 01 00 00 48 8D 05 ?? ?? ?? ??";
static const ptrdiff_t SLOT_ALLOC_LEA = 0x07;
static const ptrdiff_t SLOT_LOAD_CALL = 0x13;
static const ptrdiff_t SLOT_INFO_LEA = 0x3B;

// Blocks until a pak is loaded, helping the pak jobs on the calling thread. On a failed
// load it unloads the pak and returns false.
static const char* const s_pszPatternPakWait =
	"40 53 48 83 EC 50 48 89 6C 24 60 8B C1 48 89 74 24 48 48 85 D2 48 89 7C 24 40 48 8D 35 ?? ?? ?? ?? 48 0F 45 F2 4C 89 74 24 38 25 FF 01 00 00";

static const size_t kPakInfoStride = 0x168;
static const uint32_t kPakInfoMask = 0x1FF;
static const uint32_t kPakInvalid = 0xFFFFFFFFu;
static const int kStatusLoaded = 10;
static const int kStatusError = 14;

// Engine arguments for a standalone pak (the script and localization loaders use the same).
static const char kLoadType = 1;
static const char kLoadLogChannel = 9;
static const char kLoadFlags = 0x11;

static const size_t kMaxListBytes = 64 * 1024;
static const size_t kMaxPaks = 32;
static const size_t kMaxNameLen = 128;

// Always loaded when present: the Flowstate RUIs and their module.
static const char* const s_pszSdkPaks[] =
{
	"ui_fs.rpak",
};

typedef int64_t (*PakJobFrame_t)(void* a1, void* a2, void* a3, void* a4);
typedef uint32_t (*PakLoadAsync_t)(const char* pszName, char nType, void* pAllocator, char nLogChannel, char nFlags);
typedef bool (*PakWaitAsync_t)(uint32_t nHandle, void (*pfnEachPass)(void));

struct PakInfoHead_t
{
	uint32_t nHandle;
	int nStatus;
};

// Level precache step loop: slot table lea, then the per-slot step call. The engine walks
// ten slots in order (0 common, 1 common_mp, ..., 7-9 the map) and the level is ready once
// every step reports done.
static const char* const s_pszPatternSlotStep =
	"48 8D 35 ?? ?? ?? ?? 66 90 80 3D ?? ?? ?? ?? 00 0F 84 ?? ?? ?? ?? 0F B6 13 48 63 C7 48 8D 0C C0 48 C1 E1 05 48 03 CE E8 ?? ?? ?? ?? FF C7 88 05";
static const ptrdiff_t STEP_SLOTS_LEA = 0x00;
static const ptrdiff_t STEP_CALL = 0x27;
static const size_t kSlotStride = 0x120;
static const int kSlotCommonMp = 1;
static const int kSlotLast = 9;

// Level teardown: the job frame unloads slots 9 down to 0, one at a time, and waits each
// frame until the requested pak is gone before it moves on.
static const char* const s_pszPatternSlotUnload =
	"40 38 7B 02 0F 84 ?? ?? ?? ?? 40 38 3B 0F 85 ?? ?? ?? ?? 8B 4B FC BA 01 00 00 00 E8 ?? ?? ?? ?? 8B 83 18 01 00 00";
static const ptrdiff_t UNLOAD_CALL = 0x1B;
static const ptrdiff_t UNLOAD_RETURN = 0x20;
static const uint32_t kStatusUnloadedMask = 0xC001; // statuses 0, 14 and 15: nothing left to wait for
static const ULONGLONG kHoldTimeoutMs = 10000;

struct PreloadPak_t
{
	std::string name;
	uint32_t nHandle;
	int nReported;
	bool bLevel; // needs common/common_mp: loads with the level, never before UI init
	bool bUnloading = false;
};

typedef bool (*PakSlotStep_t)(uint32_t* pSlot, char nFlags);
static PakSlotStep_t v_PakSlotStep = nullptr;
static uint8_t* s_pSlots = nullptr;
static bool s_bHoldLogged = false;

typedef void (*PakUnload_t)(uint32_t nHandle, int bQueue);
static PakUnload_t v_PakUnload = nullptr;
static const void* s_pSlotUnloadReturn = nullptr;
static uint32_t s_nHeldSlotPak = 0xFFFFFFFFu;
static ULONGLONG s_nHeldSince = 0;

static PakJobFrame_t v_PakJobFrame = nullptr;
static PakLoadAsync_t v_PakLoadAsync = nullptr;
static PakWaitAsync_t v_PakWaitAsync = nullptr;
static void* s_pAllocator = nullptr;
static const uint8_t* s_pPakInfo = nullptr;
static const volatile uint8_t* s_pbJobDone = nullptr;
static std::vector<PreloadPak_t> s_paks;
static bool s_bIssued = false;

static const size_t kMaxExtraPaks = 8;
enum ExtraState_e
{
	EXTRA_QUEUED,
	EXTRA_ISSUED,
	EXTRA_LOADED,
	EXTRA_GONE,
};
struct ExtraPak_t
{
	std::string name;
	uint32_t nHandle;
	int eState;
};
static SRWLOCK s_extraLock = SRWLOCK_INIT;
static std::vector<ExtraPak_t> s_extra; // under s_extraLock
static std::string s_dir;

static const uint8_t* PakPreload_Rel32(const uint8_t* pInsn, int nDispOffset, int nInsnLen)
{
	return pInsn + nInsnLen + *reinterpret_cast<const int32_t*>(pInsn + nDispOffset);
}

// Flat pak file name only: no separators, drive letters or "..".
static bool PakPreload_IsFlatName(const std::string& name)
{
	if (name.empty() || name.size() >= kMaxNameLen)
		return false;
	for (size_t i = 0; i < name.size(); ++i)
	{
		const unsigned char c = static_cast<unsigned char>(name[i]);
		if (c == '.' && i + 1 < name.size() && name[i + 1] == '.')
			return false;
		if (!isalnum(c) && c != '_' && c != '.' && c != '(' && c != ')' && c != '-')
			return false;
	}
	return true;
}

// Collects the entries of the array named pszKey, quoted or bare as RSON allows (mod lists
// use bare names, the dedi reads both); // comments are skipped.
static bool PakPreload_Parse(const std::string& text, const char* const pszKey, std::vector<std::string>& out)
{
	std::string clean;
	clean.reserve(text.size());
	for (size_t i = 0; i < text.size(); ++i)
	{
		if (text[i] == '/' && i + 1 < text.size() && text[i + 1] == '/')
		{
			while (i < text.size() && text[i] != '\n')
				++i;
			continue;
		}
		clean += text[i];
	}

	const size_t nKeyLen = strlen(pszKey);
	size_t nKey = clean.find(pszKey);
	while (nKey != std::string::npos && nKey > 0 && (isalnum(static_cast<unsigned char>(clean[nKey - 1])) || clean[nKey - 1] == '_'))
		nKey = clean.find(pszKey, nKey + nKeyLen);
	if (nKey == std::string::npos)
		return false;
	const size_t nOpen = clean.find('[', nKey);
	const size_t nClose = nOpen == std::string::npos ? std::string::npos : clean.find(']', nOpen);
	if (nClose == std::string::npos)
		return false;

	for (size_t i = nOpen + 1; i < nClose; ++i)
	{
		const char c = clean[i];
		if (c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == ',')
			continue;
		if (c == '"')
		{
			const size_t nEnd = clean.find('"', i + 1);
			if (nEnd == std::string::npos || nEnd > nClose)
				return false;
			out.emplace_back(clean.substr(i + 1, nEnd - i - 1));
			i = nEnd;
			continue;
		}
		size_t nEnd = i;
		while (nEnd < nClose && !strchr(" \t\r\n,\"", clean[nEnd]))
			++nEnd;
		out.emplace_back(clean.substr(i, nEnd - i));
		i = nEnd - 1;
	}
	return true;
}

static const PakInfoHead_t* PakPreload_Info(uint32_t nHandle)
{
	return reinterpret_cast<const PakInfoHead_t*>(s_pPakInfo + kPakInfoStride * (nHandle & kPakInfoMask));
}

static void PakPreload_PumpExtra(void)
{
	AcquireSRWLockExclusive(&s_extraLock);
	for (ExtraPak_t& pak : s_extra)
	{
		if (pak.eState == EXTRA_QUEUED)
		{
			pak.nHandle = v_PakLoadAsync(pak.name.c_str(), kLoadType, s_pAllocator, kLoadLogChannel, kLoadFlags);
			pak.eState = pak.nHandle == kPakInvalid ? EXTRA_GONE : EXTRA_ISSUED;
			S30Log("[PAK-PRELOAD] extra %s -> handle %d\n", pak.name.c_str(), static_cast<int>(pak.nHandle));
			continue;
		}
		if (pak.eState == EXTRA_GONE)
			continue;
		const PakInfoHead_t* const pInfo = PakPreload_Info(pak.nHandle);
		if (pInfo->nHandle != pak.nHandle || pInfo->nStatus == kStatusError)
		{
			S30Log("[PAK-PRELOAD] extra %s %s\n", pak.name.c_str(), pInfo->nHandle != pak.nHandle ? "was unloaded" : "FAILED to load");
			pak.eState = EXTRA_GONE;
		}
		else if (pak.eState == EXTRA_ISSUED && pInfo->nStatus == kStatusLoaded)
		{
			S30Log("[PAK-PRELOAD] extra %s loaded\n", pak.name.c_str());
			pak.eState = EXTRA_LOADED;
		}
	}
	ReleaseSRWLockExclusive(&s_extraLock);
}

static void PakPreload_Pump(void)
{
	if (!*s_pbJobDone)
		return;
	PakPreload_PumpExtra();

	if (!s_bIssued)
	{
		s_bIssued = true;
		for (PreloadPak_t& pak : s_paks)
		{
			if (pak.bLevel)
				continue;
			pak.nHandle = v_PakLoadAsync(pak.name.c_str(), kLoadType, s_pAllocator, kLoadLogChannel, kLoadFlags);
			pak.nReported = 0;
			S30Log("[PAK-PRELOAD] %s -> handle %d\n", pak.name.c_str(), static_cast<int>(pak.nHandle));
		}
		return;
	}

	bool bDropped = false;
	for (PreloadPak_t& pak : s_paks)
	{
		if (pak.bLevel || pak.nHandle == kPakInvalid)
			continue;
		const PakInfoHead_t* const pInfo = PakPreload_Info(pak.nHandle);
		if (pInfo->nHandle != pak.nHandle)
		{
			S30Log("[PAK-PRELOAD] %s (handle %d) was unloaded by the engine\n", pak.name.c_str(), static_cast<int>(pak.nHandle));
			pak.nHandle = kPakInvalid;
			bDropped = true;
			continue;
		}
		if (pInfo->nStatus == pak.nReported)
			continue;
		if (pInfo->nStatus == kStatusLoaded)
			S30Log("[PAK-PRELOAD] %s loaded\n", pak.name.c_str());
		else if (pInfo->nStatus == kStatusError)
			S30Log("[PAK-PRELOAD] %s FAILED to load (status %d)\n", pak.name.c_str(), pInfo->nStatus);
		else
			continue;
		pak.nReported = pInfo->nStatus;
	}
	if (bDropped)
		s_bIssued = false;
}

bool S30PakPreload_WaitSdkPaks(void)
{
	if (!v_PakLoadAsync || !v_PakWaitAsync)
		return false;
	s_bIssued = true;
	for (PreloadPak_t& pak : s_paks)
	{
		if (pak.bLevel || (pak.nHandle != kPakInvalid && PakPreload_Info(pak.nHandle)->nHandle == pak.nHandle))
			continue;
		pak.nHandle = v_PakLoadAsync(pak.name.c_str(), kLoadType, s_pAllocator, kLoadLogChannel, kLoadFlags);
		pak.nReported = 0;
		S30Log("[PAK-PRELOAD] %s -> handle %d (before UI init)\n", pak.name.c_str(), static_cast<int>(pak.nHandle));
	}

	bool bAllLoaded = true;
	for (PreloadPak_t& pak : s_paks)
	{
		if (pak.bLevel)
			continue;
		if (pak.nHandle == kPakInvalid)
		{
			bAllLoaded = false;
			continue;
		}
		if (v_PakWaitAsync(pak.nHandle, nullptr))
			continue;
		S30Log("[PAK-PRELOAD] %s FAILED to load before UI init\n", pak.name.c_str());
		pak.nHandle = kPakInvalid;
		bAllLoaded = false;
	}
	return bAllLoaded;
}

// Level paks: issued once common_mp is in, and the last slot does not report done until
// each of them has loaded or failed, so the level waits for them like for its own paks.
static bool PakPreload_LevelStep(const uint32_t* const pSlot, const bool bDone)
{
	const ptrdiff_t nOffset = reinterpret_cast<const uint8_t*>(pSlot) - s_pSlots;
	if (nOffset == kSlotCommonMp * static_cast<ptrdiff_t>(kSlotStride) && bDone && *pSlot != kPakInvalid)
	{
		for (PreloadPak_t& pak : s_paks)
		{
			if (!pak.bLevel)
				continue;
			if (pak.nHandle != kPakInvalid && PakPreload_Info(pak.nHandle)->nHandle == pak.nHandle)
				continue;
			if (pak.nHandle != kPakInvalid)
				S30Log("[PAK-PRELOAD] level %s (handle %d) was unloaded by the engine\n", pak.name.c_str(), static_cast<int>(pak.nHandle));
			else if (pak.nReported == kStatusError)
				continue;
			pak.nHandle = v_PakLoadAsync(pak.name.c_str(), kLoadType, s_pAllocator, kLoadLogChannel, kLoadFlags);
			pak.nReported = 0;
			pak.bUnloading = false;
			s_bHoldLogged = false;
			S30Log("[PAK-PRELOAD] level %s -> handle %d (after common_mp)\n", pak.name.c_str(), static_cast<int>(pak.nHandle));
		}
		return bDone;
	}
	if (nOffset != kSlotLast * static_cast<ptrdiff_t>(kSlotStride) || !bDone)
		return bDone;

	bool bPending = false;
	for (PreloadPak_t& pak : s_paks)
	{
		if (!pak.bLevel || pak.nHandle == kPakInvalid)
			continue;
		const PakInfoHead_t* const pInfo = PakPreload_Info(pak.nHandle);
		if (pInfo->nHandle != pak.nHandle)
			continue;
		if (pInfo->nStatus == kStatusLoaded || pInfo->nStatus == kStatusError)
		{
			if (pInfo->nStatus != pak.nReported)
				S30Log(pInfo->nStatus == kStatusLoaded ? "[PAK-PRELOAD] level %s loaded\n" : "[PAK-PRELOAD] level %s FAILED to load\n", pak.name.c_str());
			pak.nReported = pInfo->nStatus;
			if (pInfo->nStatus == kStatusError)
				pak.nHandle = kPakInvalid;
			continue;
		}
		bPending = true;
		if (!s_bHoldLogged)
		{
			s_bHoldLogged = true;
			S30Log("[PAK-PRELOAD] level load waits for %s\n", pak.name.c_str());
		}
	}
	return !bPending;
}

static bool PakPreload_IsBusy(const uint32_t nHandle)
{
	if (nHandle == kPakInvalid)
		return false;
	const PakInfoHead_t* const pInfo = PakPreload_Info(nHandle);
	return pInfo->nHandle == nHandle && ((1u << (pInfo->nStatus & 31)) & kStatusUnloadedMask) == 0;
}

// SDK level paks go one at a time, last listed first: a later one may use assets of an
// earlier one, and unloading a pak whose assets another still uses faults in the engine.
// Returns true while one of them is still loaded.
static bool PakPreload_UnloadNextLevelPak(const uint32_t nForSlotPak)
{
	for (auto it = s_paks.rbegin(); it != s_paks.rend(); ++it)
	{
		PreloadPak_t& pak = *it;
		if (!pak.bLevel || !PakPreload_IsBusy(pak.nHandle))
			continue;
		if (!pak.bUnloading)
		{
			pak.bUnloading = true;
			S30Log("[PAK-PRELOAD] level %s unloads before the level's pak %d\n", pak.name.c_str(), static_cast<int>(nForSlotPak));
			v_PakUnload(pak.nHandle, 1);
		}
		return true;
	}
	return false;
}

static bool PakPreload_IsCommonSlotPak(const uint32_t nHandle)
{
	for (int nSlot = 0; nSlot <= kSlotCommonMp; ++nSlot)
	{
		if (*reinterpret_cast<const uint32_t*>(s_pSlots + kSlotStride * nSlot) == nHandle)
			return true;
	}
	return false;
}

// SDK level paks live exactly as long as common/common_mp: virtual models copy raw sequence
// pointers out of them (rig extend) and keep those across map changes. When the teardown reaches
// a common slot, that pak is held back until the SDK level paks are gone.
static void h_PakUnload(uint32_t nHandle, int bQueue)
{
	if (_ReturnAddress() == s_pSlotUnloadReturn && s_nHeldSlotPak == kPakInvalid && PakPreload_IsCommonSlotPak(nHandle)
		&& PakPreload_UnloadNextLevelPak(nHandle))
	{
		s_nHeldSlotPak = nHandle;
		s_nHeldSince = GetTickCount64();
		return;
	}
	v_PakUnload(nHandle, bQueue);
}

static void PakPreload_ReleaseHeldSlot(void)
{
	if (s_nHeldSlotPak == kPakInvalid)
		return;
	const bool bBusy = PakPreload_UnloadNextLevelPak(s_nHeldSlotPak);
	const bool bTimedOut = GetTickCount64() - s_nHeldSince > kHoldTimeoutMs;
	if (bBusy && !bTimedOut)
		return;
	if (bBusy)
		S30Log("[PAK-PRELOAD] SDK level paks still unloading after %llu ms -- the level's paks go on without them\n",
			static_cast<unsigned long long>(kHoldTimeoutMs));
	for (PreloadPak_t& pak : s_paks)
	{
		if (!pak.bLevel || pak.nHandle == kPakInvalid || PakPreload_IsBusy(pak.nHandle))
			continue;
		pak.nHandle = kPakInvalid;
		pak.nReported = 0;
		pak.bUnloading = false;
	}
	const uint32_t nHeld = s_nHeldSlotPak;
	s_nHeldSlotPak = kPakInvalid;
	v_PakUnload(nHeld, 1);
}

static bool h_PakSlotStep(uint32_t* pSlot, char nFlags)
{
	return PakPreload_LevelStep(pSlot, v_PakSlotStep(pSlot, nFlags));
}

static int64_t h_PakJobFrame(void* a1, void* a2, void* a3, void* a4)
{
	S30RigExtend_Poll();
	PakPreload_ReleaseHeldSlot();
	PakPreload_Pump();
	// Callers read rcx after this call (LTCG), so the original must be the tail call.
	return v_PakJobFrame(a1, a2, a3, a4);
}

static bool PakPreload_ReadList(const std::string& dir, std::vector<std::string>& names, std::vector<std::string>& levelNames)
{
	const std::string path = dir + "preload.rson";
	FILE* pFile = nullptr;
	if (fopen_s(&pFile, path.c_str(), "rb") || !pFile)
	{
		S30Log("[PAK-PRELOAD] no %s -- nothing to preload\n", path.c_str());
		return false;
	}
	std::string text;
	char buf[4096];
	size_t n;
	while ((n = fread(buf, 1, sizeof(buf), pFile)) > 0 && text.size() <= kMaxListBytes)
		text.append(buf, n);
	fclose(pFile);
	if (text.size() > kMaxListBytes)
	{
		S30Log("[PAK-PRELOAD] %s is larger than %zu bytes -- refused\n", path.c_str(), kMaxListBytes);
		return false;
	}
	const bool bPaks = PakPreload_Parse(text, "Paks", names);
	const bool bLevel = PakPreload_Parse(text, "LevelPaks", levelNames);
	if (!bPaks && !bLevel)
	{
		S30Log("[PAK-PRELOAD] %s has no \"Paks\" or \"LevelPaks\" array of strings -- refused\n", path.c_str());
		return false;
	}
	return true;
}

bool S30PakPreload_Install(void)
{
	char szExe[MAX_PATH];
	const DWORD nLen = GetModuleFileNameA(nullptr, szExe, MAX_PATH);
	if (!nLen || nLen >= MAX_PATH)
		return false;
	*strrchr(szExe, '\\') = '\0';
	const std::string dir = std::string(szExe) + "\\paks\\Win64\\";

	std::vector<std::string> names(std::begin(s_pszSdkPaks), std::end(s_pszSdkPaks));
	std::vector<std::string> dirs(names.size(), dir);
	std::vector<bool> levels(names.size(), false);
	auto addList = [&](const std::vector<std::string>& list, const std::string& from, const bool bLevel) {
		for (const std::string& name : list)
		{
			names.push_back(name);
			dirs.push_back(from);
			levels.push_back(bLevel);
		}
	};
	if (strstr(GetCommandLineA(), "-s30_nopreload"))
		S30Log("[PAK-PRELOAD] -s30_nopreload: preload.rson ignored, SDK paks still load\n");
	else
	{
		std::vector<std::string> rootNames, rootLevel;
		PakPreload_ReadList(dir, rootNames, rootLevel);
		addList(rootNames, dir, false);
		addList(rootLevel, dir, true);
		// An enabled mod preloads its own "<namespace>__*" paks; the mod pak hook serves them from the mod.
		for (const S30Mod_t* const pMod : S30Mods_Resolved())
		{
			if (!pMod || !pMod->enabled)
				continue;
			const std::string modDir = S30Mods_InstallRoot() + pMod->basePath + "paks\\Win64\\";
			std::vector<std::string> modNames, modLevel;
			if (GetFileAttributesA((modDir + "preload.rson").c_str()) == INVALID_FILE_ATTRIBUTES
				|| !PakPreload_ReadList(modDir, modNames, modLevel))
				continue;
			const std::string prefix = pMod->nameSpace + "__";
			// A list with no "LevelPaks" is the S21 format, whose "Paks" load after common there;
			// before UI init their material snapshots and shaders do not resolve yet (fatal on S30).
			const bool bS21Format = modLevel.empty();
			if (bS21Format && !modNames.empty())
				S30Log("[PAK-PRELOAD] mod '%s' lists only \"Paks\" (S21 format): they load with common_mp\n", pMod->id.c_str());
			for (int nList = 0; nList < 2; ++nList)
			{
				std::vector<std::string> owned;
				for (const std::string& name : nList ? modLevel : modNames)
				{
					if (_strnicmp(name.c_str(), prefix.c_str(), prefix.size()) != 0)
					{
						S30Log("[PAK-PRELOAD] mod '%s' may only preload %s* paks; refused \"%.128s\"\n",
							pMod->id.c_str(), prefix.c_str(), name.c_str());
						continue;
					}
					owned.push_back(name);
				}
				addList(owned, modDir, nList != 0 || bS21Format);
			}
		}
	}
	for (size_t i = 0; i < names.size(); ++i)
	{
		const std::string& name = names[i];
		if (s_paks.size() >= kMaxPaks)
		{
			S30Log("[PAK-PRELOAD] more than %zu paks listed; rest skipped\n", kMaxPaks);
			break;
		}
		if (!PakPreload_IsFlatName(name))
		{
			S30Log("[PAK-PRELOAD] refused \"%.128s\" (flat file names only)\n", name.c_str());
			continue;
		}
		bool bDuplicate = false;
		for (const PreloadPak_t& pak : s_paks)
			bDuplicate |= _stricmp(pak.name.c_str(), name.c_str()) == 0;
		if (bDuplicate)
			continue;
		if (GetFileAttributesA((dirs[i] + name).c_str()) == INVALID_FILE_ATTRIBUTES)
		{
			S30Log("[PAK-PRELOAD] %s listed but not in %s -- skipped\n", name.c_str(), dirs[i].c_str());
			continue;
		}
		s_paks.push_back({ name, kPakInvalid, 0, levels[i] });
	}
	s_dir = dir;
	if (s_paks.empty())
		S30Log("[PAK-PRELOAD] no SDK pak and no preload.rson pak on disk -- only extra requests will load\n");

	int nJob = 0, nSlot = 0;
	uint8_t* const pJob = S30Pattern_FindUnique(s_pszPatternJobFrame, &nJob);
	const uint8_t* const pSlot = S30Pattern_FindUnique(s_pszPatternSlotLoad, &nSlot);
	int nWait = 0;
	v_PakWaitAsync = reinterpret_cast<PakWaitAsync_t>(S30Pattern_FindUnique(s_pszPatternPakWait, &nWait));
	if (!v_PakWaitAsync)
		S30Log("[PAK-PRELOAD] pak wait unresolved (%d matches); UI init will not wait for SDK paks\n", nWait);
	if (!pJob || !pSlot)
	{
		S30Log("[PAK-PRELOAD] pak job frame (%d matches) or slot load (%d matches) unresolved -- %zu paks NOT preloaded\n",
			nJob, nSlot, s_paks.size());
		return false;
	}
	// mov byte ptr [rip+disp32], 0 is 7 bytes with the disp32 at +2.
	s_pbJobDone = PakPreload_Rel32(pJob + JOB_DONE_STORE, 2, 7);
	s_pAllocator = const_cast<uint8_t*>(PakPreload_Rel32(pSlot + SLOT_ALLOC_LEA, 3, 7));
	v_PakLoadAsync = reinterpret_cast<PakLoadAsync_t>(const_cast<uint8_t*>(PakPreload_Rel32(pSlot + SLOT_LOAD_CALL, 1, 5)));
	s_pPakInfo = PakPreload_Rel32(pSlot + SLOT_INFO_LEA, 3, 7);

	int nStep = 0;
	uint8_t* const pStep = S30Pattern_FindUnique(s_pszPatternSlotStep, &nStep);
	size_t nLevel = 0;
	for (const PreloadPak_t& pak : s_paks)
		nLevel += pak.bLevel ? 1 : 0;
	if (strstr(GetCommandLineA(), "-s30_nolevelstep"))
		S30Log("[PAK-PRELOAD] -s30_nolevelstep: level slot step NOT hooked -- %zu level paks will NOT load\n", nLevel);
	else if (pStep)
	{
		s_pSlots = const_cast<uint8_t*>(PakPreload_Rel32(pStep + STEP_SLOTS_LEA, 3, 7));
		v_PakSlotStep = reinterpret_cast<PakSlotStep_t>(const_cast<uint8_t*>(PakPreload_Rel32(pStep + STEP_CALL, 1, 5)));
		int nUnload = 0;
		const uint8_t* const pUnload = S30Pattern_FindUnique(s_pszPatternSlotUnload, &nUnload);
		if (pUnload)
		{
			v_PakUnload = reinterpret_cast<PakUnload_t>(const_cast<uint8_t*>(PakPreload_Rel32(pUnload + UNLOAD_CALL, 1, 5)));
			s_pSlotUnloadReturn = pUnload + UNLOAD_RETURN;
		}
		else if (nLevel)
			S30Log("[PAK-PRELOAD] level teardown unload unresolved (%d matches) -- level paks may unload after an asset they use\n", nUnload);
	}
	else if (nLevel)
		S30Log("[PAK-PRELOAD] level slot step unresolved (%d matches) -- %zu level paks will NOT load\n", nStep, nLevel);

	v_PakJobFrame = reinterpret_cast<PakJobFrame_t>(pJob);
	DetourTransactionBegin();
	DetourUpdateThread(GetCurrentThread());
	DetourAttach(&reinterpret_cast<PVOID&>(v_PakJobFrame), h_PakJobFrame);
	if (v_PakSlotStep)
		DetourAttach(&reinterpret_cast<PVOID&>(v_PakSlotStep), h_PakSlotStep);
	if (v_PakUnload)
		DetourAttach(&reinterpret_cast<PVOID&>(v_PakUnload), h_PakUnload);
	const LONG nError = DetourTransactionCommit();
	if (v_PakSlotStep)
		S30Log("[PAK-PRELOAD] level slot step 0x%llX, slots 0x%llX: %zu level paks wait for common_mp%s\n",
			static_cast<unsigned long long>(S30Pattern_Rva(pStep + STEP_CALL)),
			static_cast<unsigned long long>(S30Pattern_Rva(s_pSlots)), nLevel,
			v_PakUnload ? " and unload before the level's paks" : "");
	S30Log("[PAK-PRELOAD] job frame 0x%llX, LoadAsync 0x%llX, info 0x%llX: %zu paks %s\n",
		static_cast<unsigned long long>(S30Pattern_Rva(pJob)),
		static_cast<unsigned long long>(S30Pattern_Rva(reinterpret_cast<const void*>(v_PakLoadAsync))),
		static_cast<unsigned long long>(S30Pattern_Rva(s_pPakInfo)),
		s_paks.size(), nError == NO_ERROR ? "queued" : "-- hook FAILED");
	return nError == NO_ERROR;
}

//-----------------------------------------------------------------------------
// Extra paks requested at run time
//-----------------------------------------------------------------------------
bool S30PakPreload_RequestExtra(const char* pszFlatName)
{
	const std::string name = pszFlatName ? pszFlatName : "";
	if (!v_PakLoadAsync || !PakPreload_IsFlatName(name))
		return false;
	if (GetFileAttributesA((s_dir + name).c_str()) == INVALID_FILE_ATTRIBUTES)
		return false;
	for (const PreloadPak_t& pak : s_paks)
	{
		if (!_stricmp(pak.name.c_str(), name.c_str()))
			return false;
	}
	bool bOk = false;
	AcquireSRWLockExclusive(&s_extraLock);
	ExtraPak_t* pSlot = nullptr;
	size_t nActive = 0;
	for (ExtraPak_t& pak : s_extra)
	{
		if (pak.eState != EXTRA_GONE)
			++nActive;
		if (!_stricmp(pak.name.c_str(), name.c_str()))
			pSlot = &pak;
	}
	if (pSlot && pSlot->eState == EXTRA_GONE)
	{
		pSlot->eState = EXTRA_QUEUED;
		pSlot->nHandle = kPakInvalid;
		bOk = true;
	}
	else if (!pSlot && nActive < kMaxExtraPaks)
	{
		for (size_t i = 0; i < s_extra.size(); ++i)
		{
			if (s_extra[i].eState == EXTRA_GONE)
			{
				s_extra.erase(s_extra.begin() + static_cast<ptrdiff_t>(i));
				break;
			}
		}
		if (s_extra.size() < kMaxExtraPaks)
		{
			s_extra.push_back({ name, kPakInvalid, EXTRA_QUEUED });
			bOk = true;
		}
	}
	ReleaseSRWLockExclusive(&s_extraLock);
	return bOk;
}

int S30PakPreload_ExtraStatus(const char* pszFlatName)
{
	int nStatus = -1;
	AcquireSRWLockShared(&s_extraLock);
	for (const ExtraPak_t& pak : s_extra)
	{
		if (pszFlatName && !_stricmp(pak.name.c_str(), pszFlatName))
			nStatus = pak.eState == EXTRA_LOADED ? 1 : pak.eState == EXTRA_GONE ? -1 : 0;
	}
	ReleaseSRWLockShared(&s_extraLock);
	return nStatus;
}

int S30PakPreload_ExtraActive(void)
{
	int n = 0;
	AcquireSRWLockShared(&s_extraLock);
	for (const ExtraPak_t& pak : s_extra)
		n += pak.eState != EXTRA_GONE ? 1 : 0;
	ReleaseSRWLockShared(&s_extraLock);
	return n;
}
