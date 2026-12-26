//=============================================================================//
//
// Purpose: sound (Miles event) overrides on the S30 client.
//
// The event table is keyed by a 64-bit hash of the event name. Every play, stop,
// pause and resume builds a command with the event's table index and ends in one
// function, which also derives the key that stops match on. Only that function is
// hooked, so a looping override stops like the stock event does. The hash lookup
// itself is called but never hooked: some callers keep r11 and xmm1 live over it.
//
//=============================================================================//
#include <windows.h>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include "thirdparty/detours/include/detours.h"
#include "mods.h"
#include "s30_log.h"
#include "s30_pattern.h"
#include "sound_overrides.h"

namespace
{
const char* const kPatternEventLookup =
	"4C 8B 05 ?? ?? ?? ?? 48 8D 15 ?? ?? ?? ?? 48 8B C1 25 ?? ?? ?? ?? 8B 14 82 "
	"48 8D 04 52 48 C1 E0 ?? 49 03 C0 48 39 48 ?? 74 ?? 66 0F 1F 44 00 ?? 8B 10 "
	"85 D2 74 ?? 48 8D 04 52 48 C1 E0 ?? 49 03 C0 48 39 48 ?? 75 ?? 8B C2";
// Fills the shared command and calls the command function 0x39 bytes in.
const char* const kPatternDescriptorEmit =
	"48 83 EC ?? 8B 05 ?? ?? ?? ?? 83 F8 ?? 75 ?? 48 B9";

typedef int32_t (__fastcall* EventLookup_t)(uint64_t hash);
typedef int64_t (__fastcall* SoundCommand_t)(int32_t* pCommand);

EventLookup_t v_EventLookup = nullptr;
SoundCommand_t v_SoundCommand = nullptr;
uint8_t* volatile* s_pEventBaseGlobal = nullptr;

constexpr ptrdiff_t kEmitCallOffset = 0x39;
constexpr int kCommandEventIndex = 4; // dword index of the event table index, -1 = none

struct SoundMapEntry_t
{
	uint64_t modHash = 0;
	std::string stock;
	std::string mod;
	std::string modId;
};

SRWLOCK s_mapLock = SRWLOCK_INIT;
std::unordered_map<uint64_t, SoundMapEntry_t> s_map;
volatile unsigned s_nMapVersion = 0xFFFFFFFFu;
volatile bool s_bMapEmpty = true;
std::mutex s_warnMutex;
std::unordered_set<uint64_t> s_warnedMissing;

void Sound_RebuildMap()
{
	std::vector<ModOverrideEntry_t> entries;
	S30Mods_CollectOverrides("sounds", entries, true);
	std::unordered_map<uint64_t, SoundMapEntry_t> next;
	for (const ModOverrideEntry_t& e : entries)
	{
		const uint64_t stockHash = ModOverrides_SoundEventHash(e.key.c_str());
		const uint64_t modHash = ModOverrides_SoundEventHash(e.value.c_str());
		if (!stockHash || !modHash || stockHash == modHash || next.find(stockHash) != next.end())
			continue;
		SoundMapEntry_t entry;
		entry.modHash = modHash;
		entry.stock = e.key;
		entry.mod = e.value;
		entry.modId = e.modId;
		next.emplace(stockHash, std::move(entry));
	}
	s_map.swap(next);
	s_bMapEmpty = s_map.empty();
}

void Sound_EnsureMap()
{
	const unsigned nVersion = S30Mods_OverrideTableVersion();
	AcquireSRWLockShared(&s_mapLock);
	const bool bCurrent = s_nMapVersion == nVersion;
	ReleaseSRWLockShared(&s_mapLock);
	if (bCurrent)
		return;
	AcquireSRWLockExclusive(&s_mapLock);
	if (s_nMapVersion != nVersion)
	{
		Sound_RebuildMap();
		s_nMapVersion = nVersion;
	}
	ReleaseSRWLockExclusive(&s_mapLock);
}

bool Sound_Lookup(uint64_t hash, SoundMapEntry_t& out)
{
	AcquireSRWLockShared(&s_mapLock);
	const auto it = s_map.find(hash);
	const bool bFound = it != s_map.end();
	if (bFound)
		out = it->second;
	ReleaseSRWLockShared(&s_mapLock);
	return bFound;
}

bool Sound_WarnOnce(uint64_t stockHash)
{
	std::lock_guard<std::mutex> lk(s_warnMutex);
	if (s_warnedMissing.find(stockHash) != s_warnedMissing.end() || s_warnedMissing.size() >= 4096)
		return false;
	s_warnedMissing.insert(stockHash);
	return true;
}

void Sound_RefuseMissing(const SoundMapEntry_t& entry, uint64_t stockHash)
{
	if (!Sound_WarnOnce(stockHash))
		return;
	S30Log("[SND-OVERRIDE] '%s' -> '%s' event not in a loaded bank; stock plays\n",
		entry.stock.c_str(), entry.mod.c_str());
	S30Mods_NoteOverride("sounds", entry.stock.c_str(), "mod event not in a loaded bank");
}

uint64_t Sound_RecordHash(int32_t index)
{
	if (!s_pEventBaseGlobal)
		return 0;
	uint64_t hash = 0;
	__try
	{
		const uint8_t* const pBase = *s_pEventBaseGlobal;
		if (!pBase)
			return 0;
		hash = *reinterpret_cast<const uint64_t*>(pBase + 48LL * index + 8);
	}
	__except (EXCEPTION_EXECUTE_HANDLER)
	{
		hash = 0;
	}
	return hash;
}

int64_t __fastcall h_SoundCommand(int32_t* pCommand)
{
	Sound_EnsureMap();
	const int32_t nIndex = pCommand[kCommandEventIndex];
	if (s_bMapEmpty || nIndex < 0)
		return v_SoundCommand(pCommand);

	const uint64_t nHash = Sound_RecordHash(nIndex);
	SoundMapEntry_t entry;
	if (!nHash || !Sound_Lookup(nHash, entry))
		return v_SoundCommand(pCommand);

	const int32_t nModIndex = v_EventLookup(entry.modHash);
	if (nModIndex < 0)
	{
		Sound_RefuseMissing(entry, nHash);
		return v_SoundCommand(pCommand);
	}
	if (S30Mods_DevMode() && Sound_WarnOnce(nHash))
		S30Log("[SND-OVERRIDE] '%s' plays '%s' (%s)\n", entry.stock.c_str(), entry.mod.c_str(), entry.modId.c_str());
	pCommand[kCommandEventIndex] = nModIndex;
	const int64_t nResult = v_SoundCommand(pCommand);
	pCommand[kCommandEventIndex] = nIndex;
	return nResult;
}
} // namespace

bool S30SoundOverrides_Install(void)
{
	int nLookupMatches = 0;
	int nEmitMatches = 0;
	uint8_t* const pLookup = S30Pattern_FindUnique(kPatternEventLookup, &nLookupMatches);
	uint8_t* const pEmit = S30Pattern_FindUnique(kPatternDescriptorEmit, &nEmitMatches);
	if (!pLookup || !pEmit)
	{
		S30Log("[SND-OVERRIDE] event lookup (%d) / descriptor (%d) unresolved -- sound overrides refused\n",
			nLookupMatches, nEmitMatches);
		return false;
	}

	int32_t nBaseDisp = 0;
	memcpy(&nBaseDisp, pLookup + 3, sizeof(nBaseDisp));
	s_pEventBaseGlobal = reinterpret_cast<uint8_t* volatile*>(pLookup + 7 + nBaseDisp);

	if (pEmit[kEmitCallOffset] != 0xE8)
	{
		S30Log("[SND-OVERRIDE] command call not found -- sound overrides refused\n");
		return false;
	}
	int32_t nCallDisp = 0;
	memcpy(&nCallDisp, pEmit + kEmitCallOffset + 1, sizeof(nCallDisp));

	v_EventLookup = reinterpret_cast<EventLookup_t>(pLookup);
	v_SoundCommand = reinterpret_cast<SoundCommand_t>(pEmit + kEmitCallOffset + 5 + nCallDisp);
	uint8_t* const pCommandFn = reinterpret_cast<uint8_t*>(v_SoundCommand);

	DetourTransactionBegin();
	DetourUpdateThread(GetCurrentThread());
	DetourAttach(&reinterpret_cast<PVOID&>(v_SoundCommand), reinterpret_cast<PVOID>(h_SoundCommand));
	const LONG nError = DetourTransactionCommit();
	if (nError != NO_ERROR)
	{
		S30Log("[SND-OVERRIDE] hook attach FAILED (%ld) -- sound overrides refused\n", nError);
		return false;
	}
	S30Log("[SND-OVERRIDE] sound command %p hooked\n", reinterpret_cast<void*>(pCommandFn));
	return true;
}
