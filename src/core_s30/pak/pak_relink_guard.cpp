//=============================================================================//
//
// Purpose: see pak_relink_guard_s30.h.
//
// The drain relinks entries whose block count reached 0 and repeats until all are
// done. A pak with a reference cycle or a self-use keeps an entry above 0, so the
// loop spins with the pak lock held and the game hangs. Paks come from mods, so
// that is reachable from a file. A pass that relinks nothing reports the stuck
// guids, then stuck entries are forced through.
//
//=============================================================================//
#include <windows.h>
#include <climits>
#include <cstdint>
#include <cstring>
#include "pak_relink_guard.h"
#include "s30_image.h"
#include "s30_log.h"
#include "s30_pattern.h"

static const ptrdiff_t kWork_IsUnload = 0x8;
static const ptrdiff_t kWork_Entries = 0x410;   // pointer
static const ptrdiff_t kEntry_Stride = 80;
static const ptrdiff_t kEntry_Guid = 8;
static const ptrdiff_t kEntry_BlockCount = 16;
static const int64_t kBlockCount_Relinked = -1234;
// Stall rounds that break one entry each before falling back to breaking all.
static const unsigned kBreakOneRounds = 64;
static const unsigned kMaxListedGuids = 32;

struct DrainState_t
{
	const uint8_t* pWork;
	unsigned nLastDone;
	unsigned nStallRounds;
	unsigned nForced;
	bool bReported;
};

static thread_local DrainState_t t_drain = { nullptr, UINT_MAX, 0, 0, false };

static int64_t* Entry_BlockCount(uint8_t* const pEntries, const unsigned i)
{
	return reinterpret_cast<int64_t*>(pEntries + kEntry_Stride * i + kEntry_BlockCount);
}

static void Drain_Report(const uint8_t* const pWork, uint8_t* const pEntries, const unsigned nCount)
{
	unsigned nStuck = 0;
	for (unsigned i = 0; i < nCount; ++i)
	{
		if (*Entry_BlockCount(pEntries, i) != kBlockCount_Relinked)
			++nStuck;
	}
	S30Log("[PAK-RELINK] drain stalled (%s): %u of %u assets can never relink, a loaded pak has a reference "
		"cycle or self-use. Forcing them through so the game does not hang.\n",
		*reinterpret_cast<const int64_t*>(pWork + kWork_IsUnload) ? "unload" : "load", nStuck, nCount);

	unsigned nListed = 0;
	for (unsigned i = 0; i < nCount && nListed < kMaxListedGuids; ++i)
	{
		const int64_t nBlocks = *Entry_BlockCount(pEntries, i);
		if (nBlocks == kBlockCount_Relinked)
			continue;
		S30Log("[PAK-RELINK]   stuck guid 0x%016llX blocks=%lld\n",
			*reinterpret_cast<const unsigned long long*>(pEntries + kEntry_Stride * i + kEntry_Guid),
			static_cast<long long>(nBlocks));
		++nListed;
	}
	if (nStuck > nListed)
		S30Log("[PAK-RELINK]   ... %u more not listed\n", nStuck - nListed);
}

// Called at the end of every drain pass. True runs another pass, false leaves the drain.
static bool Drain_OnPassEnd(const uint8_t* const pWork, const unsigned nDone, const unsigned nCount)
{
	if (nDone == nCount)
	{
		if (t_drain.bReported)
			S30Log("[PAK-RELINK] stalled drain finished: %u assets forced over %u rounds\n",
				t_drain.nForced, t_drain.nStallRounds);
		t_drain = { nullptr, UINT_MAX, 0, 0, false };
		return false;
	}

	if (t_drain.pWork != pWork)
		t_drain = { pWork, UINT_MAX, 0, 0, false };

	if (nDone != t_drain.nLastDone)
	{
		t_drain.nLastDone = nDone;
		return true;
	}

	uint8_t* const pEntries = *reinterpret_cast<uint8_t* const*>(pWork + kWork_Entries);
	if (!pEntries)
	{
		t_drain = { nullptr, UINT_MAX, 0, 0, false };
		return false;
	}

	if (!t_drain.bReported)
	{
		Drain_Report(pWork, pEntries, nCount);
		t_drain.bReported = true;
	}

	// Each stall round relinks at least one entry, so this only trips on a work area
	// that is not laid out as expected.
	if (++t_drain.nStallRounds > nCount + kBreakOneRounds + 4)
	{
		S30Log("[PAK-RELINK] giving up after %u rounds: %u of %u assets left unrelinked\n",
			t_drain.nStallRounds, nCount - nDone, nCount);
		t_drain = { nullptr, UINT_MAX, 0, 0, false };
		return false;
	}

	// One entry at a time keeps the rest draining in dependency order.
	const bool bBreakAll = t_drain.nStallRounds > kBreakOneRounds;
	for (unsigned i = 0; i < nCount; ++i)
	{
		int64_t* const pBlocks = Entry_BlockCount(pEntries, i);
		if (*pBlocks == kBlockCount_Relinked || *pBlocks == 0)
			continue;
		*pBlocks = 0;
		++t_drain.nForced;
		if (!bBreakAll)
			break;
	}
	return true;
}

bool S30PakRelinkGuard_Install(void)
{
	// count reload, pass cursor step and bound, then "cmp done,count / jnz passStart"
	// ahead of the lock release. The work area is in r15.
	int nMatches = 0;
	uint8_t* const pHit = S30Pattern_FindUnique(
		"41 8B 87 4C 04 00 00 FF C3 89 9C 24 98 00 00 00 3B D8 0F 82 ?? ?? ?? ?? "
		"3B F8 0F 85 ?? ?? ?? ?? 49 83 7F 08 00", &nMatches);
	if (!pHit)
	{
		S30Log("[PAK-RELINK] drain tail unresolved (%d matches) -- stall guard off\n", nMatches);
		return false;
	}

	uint8_t* const pSite = pHit + 24;
	const size_t kSiteLen = 8;
	uint8_t* const pResume = pSite + kSiteLen;
	const uint8_t* const pPassStart = pResume + *reinterpret_cast<const int32_t*>(pSite + 4);

	uint8_t* const pStub = S30Image_AllocNear(0x1000, PAGE_READWRITE);
	if (!pStub)
	{
		S30Log("[PAK-RELINK] no stub memory near the drain -- stall guard off\n");
		return false;
	}

	// The pass start reads r10/r11 and eax stays the count, so every volatile is kept.
	// rsp is 16-aligned at the site; 7 pushes + 0x28 keeps it aligned at the call.
	static const uint8_t s_head[] =
	{
		0x50, 0x51, 0x52,                   // push rax, rcx, rdx
		0x41, 0x50, 0x41, 0x51,             // push r8, r9
		0x41, 0x52, 0x41, 0x53,             // push r10, r11
		0x48, 0x83, 0xEC, 0x28,             // sub rsp, 28h
		0x4C, 0x89, 0xF9,                   // mov rcx, r15
		0x89, 0xFA,                         // mov edx, edi
		0x41, 0x89, 0xC0,                   // mov r8d, eax
		0x48, 0xB8,                         // mov rax, imm64
	};
	static const uint8_t s_tail[] =
	{
		0xFF, 0xD0,                         // call rax
		0x48, 0x83, 0xC4, 0x28,             // add rsp, 28h
		0x84, 0xC0,                         // test al, al
		0x41, 0x5B, 0x41, 0x5A,             // pop r11, r10
		0x41, 0x59, 0x41, 0x58,             // pop r9, r8
		0x5A, 0x59, 0x58,                   // pop rdx, rcx, rax
	};

	size_t n = 0;
	memcpy(pStub + n, s_head, sizeof(s_head));
	n += sizeof(s_head);
	const uintptr_t nFn = reinterpret_cast<uintptr_t>(&Drain_OnPassEnd);
	memcpy(pStub + n, &nFn, sizeof(nFn));
	n += sizeof(nFn);
	memcpy(pStub + n, s_tail, sizeof(s_tail));
	n += sizeof(s_tail);

	pStub[n++] = 0x0F;
	pStub[n++] = 0x85;                      // jnz passStart
	const int32_t nRelPass = static_cast<int32_t>(pPassStart - (pStub + n + 4));
	memcpy(pStub + n, &nRelPass, sizeof(nRelPass));
	n += sizeof(nRelPass);

	pStub[n++] = 0xE9;                      // jmp past the site
	const int32_t nRelBack = static_cast<int32_t>(pResume - (pStub + n + 4));
	memcpy(pStub + n, &nRelBack, sizeof(nRelBack));
	n += sizeof(nRelBack);

	DWORD nOld = 0;
	if (!VirtualProtect(pStub, 0x1000, PAGE_EXECUTE_READ, &nOld))
	{
		VirtualFree(pStub, 0, MEM_RELEASE);
		S30Log("[PAK-RELINK] stub protection failed -- stall guard off\n");
		return false;
	}
	FlushInstructionCache(GetCurrentProcess(), pStub, n);

	uint8_t jump[kSiteLen] = { 0xE9, 0, 0, 0, 0, 0x90, 0x90, 0x90 };
	const int32_t nRelStub = static_cast<int32_t>(pStub - (pSite + 5));
	memcpy(jump + 1, &nRelStub, sizeof(nRelStub));
	if (!VirtualProtect(pSite, kSiteLen, PAGE_EXECUTE_READWRITE, &nOld))
	{
		S30Log("[PAK-RELINK] site protection failed -- stall guard off\n");
		return false;
	}
	memcpy(pSite, jump, kSiteLen);
	VirtualProtect(pSite, kSiteLen, nOld, &nOld);
	FlushInstructionCache(GetCurrentProcess(), pSite, kSiteLen);

	S30Log("[PAK-RELINK] drain guard installed at 0x%llX\n", static_cast<unsigned long long>(S30Pattern_Rva(pSite)));
	return true;
}
