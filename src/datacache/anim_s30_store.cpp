//=============================================================================//
//
// Purpose: anim_s30_store.h implementation. See that header.
//
// platform/anim_s30.bin is mapped read-only and validated once. A sequence
// is matched to its record by aseq guid: the resident aseq head holds the
// seqdesc pointer the virtual model hands to CalcAnimation, so a pointer ->
// record map is rebuilt whenever the pak set changes, and every hit is
// re-checked against the resident head before it is used.
//
//=============================================================================//
#include "core/stdafx.h"
#include "tier0/dbg.h"
#include "tier0/memaddr.h"
#include "tier0/module.h"
#include "tier1/convar.h"
#include "rtech/pak/pakstate.h"
#include "anim_s30_codec.h"
#include "anim_s30_store.h"

#include <atomic>
#include <unordered_map>
#include <vector>

static ConVar sv_anim_s30_decode("sv_anim_s30_decode", "1", FCVAR_RELEASE,
	"Pose S30-sourced sequences with the S30 codec from platform/anim_s30.bin. 0 = stock v7 decode.");

static constexpr const char* kStorePath = "platform/anim_s30.bin";
static constexpr uint32_t kStoreMagic = 'A03S'; // "S30A"
static constexpr uint32_t kStoreVersion = 1;
static constexpr uint32_t kMaxAnimsPerSeq = 1024;
static constexpr uint32_t kMaxNoInterp = 64;

struct StoreHeader_t
{
	uint32_t magic;
	uint32_t version;
	uint32_t numSeqs;
	uint32_t reserved;
	uint64_t seqTableOffset;
	uint64_t fileSize;
};
static_assert(sizeof(StoreHeader_t) == 32);

struct StoreSeq_t
{
	uint64_t guid;
	uint64_t animsOffset;
	uint64_t blendsOffset;      // u16 anim index per blend, groupSize[0] * groupSize[1]
	uint64_t noInterpOffset;
	uint64_t extnOffset;
	uint64_t boneFlagsOffset;   // u32 per rig bone, or 0
	uint32_t extnSize;
	uint16_t numAnims;
	uint8_t groupSize[2];
	uint16_t numNoInterp;
	uint16_t numBones;
	uint32_t reserved;
};
static_assert(sizeof(StoreSeq_t) == 64);

struct StoreAnim_t
{
	int32_t flags;
	int32_t numFrames;
	uint16_t sectionFrames;
	uint16_t stallFrames;
	uint32_t numSections;
	uint64_t sectionTableOffset;
	uint64_t dataOffset;
	uint32_t dataSize;
	uint32_t reserved;
};
static_assert(sizeof(StoreAnim_t) == 40);

struct StoreNoInterp_t
{
	uint32_t firstFrame;
	uint32_t lastFrame;
	uint64_t weightsOffset;     // float per rig bone, or 0
};
static_assert(sizeof(StoreNoInterp_t) == 16);

struct SeqRuntime_t
{
	uint64_t guid;
	int numBones;
	uint8_t groupSize[2];
	const uint16_t* blends;
	const uint32_t* boneFlags;
	std::vector<AnimS30::Anim_t> anims;
	std::vector<AnimS30::NoInterpRange_t> ranges;
	const uint8_t* extn = nullptr; // shared by every anim of the sequence
	uint32_t extnSize = 0;
	std::atomic<bool> warned;
	std::atomic<bool> extnQueued{ false };
};

static HANDLE s_hFile = INVALID_HANDLE_VALUE;
static HANDLE s_hMapping = nullptr;
static const uint8_t* s_pView = nullptr;
static uint64_t s_viewSize = 0;
static std::vector<SeqRuntime_t> s_seqs;

static SRWLOCK s_lock = SRWLOCK_INIT;
static std::unordered_map<const void*, int> s_seqByDesc;
static uint64_t s_pakSignature = ~0ull;

static INIT_ONCE s_loadOnce = INIT_ONCE_STATIC_INIT;
static std::atomic<int64_t> s_nDecoded{ 0 };
static std::atomic<int64_t> s_nFallback{ 0 };
static thread_local float t_flCycleOverride = -1.0f;
static thread_local int t_nCycleOverrideSeq = -1;
static std::atomic<bool> s_bAnnounced{ false };

// CalcAnimation for virtual-model sequences. a5 and a10 are
// passed through untouched; the stock body reads neither.
static char(*v_CalcAnimationVirtual)(void* pVModel, void* pHdr, void* pPos, void* pQ, void* pScale,
	int64_t a5, int nSeq, int nBlendX, int nBlendY, float flCycle, int64_t a10, const uint8_t* pBoneSet);
static void* (*v_StudioHdr_GetGroupHdr)(void* pHdr, int nGroup);
static const uint8_t* (*v_StudioHdr_GetAnimDesc)(void* pHdr, int nSeq, int nBlendX, int nBlendY);

static bool Store_InRange(const uint64_t offset, const uint64_t size)
{
	return offset <= s_viewSize && size <= s_viewSize - offset;
}

static void Store_Close(void)
{
	s_seqs.clear();
	if (s_pView)
		UnmapViewOfFile(s_pView);
	if (s_hMapping)
		CloseHandle(s_hMapping);
	if (s_hFile != INVALID_HANDLE_VALUE)
		CloseHandle(s_hFile);
	s_pView = nullptr;
	s_hMapping = nullptr;
	s_hFile = INVALID_HANDLE_VALUE;
	s_viewSize = 0;
}

// Fills one runtime record; false when any offset or count leaves the file.
static bool Store_BuildSeq(const StoreSeq_t& rec, SeqRuntime_t& seq)
{
	const uint32_t numBlends = static_cast<uint32_t>(rec.groupSize[0]) * rec.groupSize[1];
	if (!rec.guid || !numBlends || !rec.numAnims || rec.numAnims > kMaxAnimsPerSeq
		|| !rec.numBones || rec.numBones > AnimS30::MAX_RIG_BONES || rec.numNoInterp > kMaxNoInterp)
		return false;
	if (!Store_InRange(rec.blendsOffset, numBlends * sizeof(uint16_t))
		|| !Store_InRange(rec.animsOffset, uint64_t(rec.numAnims) * sizeof(StoreAnim_t))
		|| !Store_InRange(rec.noInterpOffset, uint64_t(rec.numNoInterp) * sizeof(StoreNoInterp_t))
		|| !Store_InRange(rec.extnOffset, rec.extnSize))
		return false;
	if (rec.boneFlagsOffset && !Store_InRange(rec.boneFlagsOffset, rec.numBones * sizeof(uint32_t)))
		return false;

	seq.guid = rec.guid;
	seq.numBones = rec.numBones;
	seq.groupSize[0] = rec.groupSize[0];
	seq.groupSize[1] = rec.groupSize[1];
	seq.blends = reinterpret_cast<const uint16_t*>(s_pView + rec.blendsOffset);
	seq.boneFlags = rec.boneFlagsOffset ? reinterpret_cast<const uint32_t*>(s_pView + rec.boneFlagsOffset) : nullptr;
	for (uint32_t i = 0; i < numBlends; ++i)
	{
		if (seq.blends[i] >= rec.numAnims)
			return false;
	}

	const StoreNoInterp_t* ni = reinterpret_cast<const StoreNoInterp_t*>(s_pView + rec.noInterpOffset);
	seq.ranges.reserve(rec.numNoInterp);
	for (uint32_t i = 0; i < rec.numNoInterp; ++i)
	{
		if (ni[i].weightsOffset && !Store_InRange(ni[i].weightsOffset, rec.numBones * sizeof(float)))
			return false;
		seq.ranges.push_back({ ni[i].firstFrame, ni[i].lastFrame,
			ni[i].weightsOffset ? reinterpret_cast<const float*>(s_pView + ni[i].weightsOffset) : nullptr });
	}

	const uint8_t* const pExtn = rec.extnSize ? s_pView + rec.extnOffset : nullptr;
	seq.extn = pExtn;
	seq.extnSize = rec.extnSize;
	const StoreAnim_t* anims = reinterpret_cast<const StoreAnim_t*>(s_pView + rec.animsOffset);
	seq.anims.reserve(rec.numAnims);
	for (uint32_t i = 0; i < rec.numAnims; ++i)
	{
		const StoreAnim_t& a = anims[i];
		if (a.numFrames < 1 || !Store_InRange(a.dataOffset, a.dataSize)
			|| !Store_InRange(a.sectionTableOffset, uint64_t(a.numSections) * sizeof(int32_t)))
			return false;

		AnimS30::Anim_t anim = {};
		anim.flags = a.flags;
		anim.numFrames = a.numFrames;
		anim.sectionFrames = a.sectionFrames;
		anim.stallFrames = a.stallFrames;
		anim.data = a.dataSize ? s_pView + a.dataOffset : nullptr;
		anim.dataSize = a.dataSize;
		anim.sectionTable = reinterpret_cast<const int32_t*>(s_pView + a.sectionTableOffset);
		anim.numSections = a.numSections;
		anim.extn = pExtn;
		anim.extnSize = rec.extnSize;
		anim.noInterp = seq.ranges.empty() ? nullptr : seq.ranges.data();
		anim.numNoInterp = static_cast<uint32_t>(seq.ranges.size());
		seq.anims.push_back(anim);
	}
	return true;
}

// A decode that touches a page still on disk stalls the server frame for the read,
// and a frame over the host clamp (0.1 s) loses that server time for good. Fault in
// the data of the sequences resident paks can play, off the frame, at background
// I/O priority so level loading wins.
static DWORD WINAPI Store_Warm(LPVOID pParam)
{
	std::vector<WIN32_MEMORY_RANGE_ENTRY>* const pRanges = static_cast<std::vector<WIN32_MEMORY_RANGE_ENTRY>*>(pParam);
	SetThreadPriority(GetCurrentThread(), THREAD_MODE_BACKGROUND_BEGIN);
	// Background mode also gives every page this thread faults in very low memory
	// priority, the first the standby list gives away; keep the I/O low, not the pages.
	MEMORY_PRIORITY_INFORMATION memPriority = { MEMORY_PRIORITY_NORMAL };
	SetThreadInformation(GetCurrentThread(), ThreadMemoryPriority, &memPriority, sizeof(memPriority));
	const ULONGLONG nStartMs = GetTickCount64();

	PrefetchVirtualMemory(GetCurrentProcess(), pRanges->size(), pRanges->data(), 0);

	uint64_t nBytes = 0;
	uint32_t nSum = 0;
	for (const WIN32_MEMORY_RANGE_ENTRY& range : *pRanges)
	{
		const uint8_t* const p = static_cast<const uint8_t*>(range.VirtualAddress);
		for (SIZE_T off = 0; off < range.NumberOfBytes; off += 4096)
			nSum += *reinterpret_cast<const volatile uint8_t*>(p + off);
		nSum += *reinterpret_cast<const volatile uint8_t*>(p + range.NumberOfBytes - 1);
		nBytes += range.NumberOfBytes;
	}

	SetThreadPriority(GetCurrentThread(), THREAD_MODE_BACKGROUND_END);
	Msg(eDLL_T::SERVER, "[ANIM-S30] warmed %zu ranges, %llu KB in %llu ms (%08X)\n",
		pRanges->size(), nBytes >> 10, GetTickCount64() - nStartMs, nSum);
	delete pRanges;
	return 0;
}

// Extension blocks (later sections of long sequences) total about two thirds of
// the file, so they are not warmed up front: the first decode of a sequence queues
// its block and this thread reads it while the sequence plays its first sections.
static constexpr size_t kExtnQueueMax = 4096;
static SRWLOCK s_extnLock = SRWLOCK_INIT;
static std::vector<WIN32_MEMORY_RANGE_ENTRY> s_extnQueue;
static HANDLE s_hExtnEvent = nullptr;
static std::atomic<int64_t> s_nExtnQueued{ 0 };
static std::atomic<int64_t> s_nExtnDropped{ 0 };

static DWORD WINAPI Store_ExtnWarmThread(LPVOID)
{
	SetThreadPriority(GetCurrentThread(), THREAD_MODE_BACKGROUND_BEGIN);
	MEMORY_PRIORITY_INFORMATION memPriority = { MEMORY_PRIORITY_NORMAL };
	SetThreadInformation(GetCurrentThread(), ThreadMemoryPriority, &memPriority, sizeof(memPriority));

	std::vector<WIN32_MEMORY_RANGE_ENTRY> batch;
	batch.reserve(kExtnQueueMax);
	uint32_t nSum = 0;
	for (;;)
	{
		WaitForSingleObject(s_hExtnEvent, INFINITE);
		AcquireSRWLockExclusive(&s_extnLock);
		batch.swap(s_extnQueue);
		ReleaseSRWLockExclusive(&s_extnLock);

		PrefetchVirtualMemory(GetCurrentProcess(), batch.size(), batch.data(), 0);
		for (const WIN32_MEMORY_RANGE_ENTRY& range : batch)
		{
			const uint8_t* const p = static_cast<const uint8_t*>(range.VirtualAddress);
			for (SIZE_T off = 0; off < range.NumberOfBytes; off += 4096)
				nSum += *reinterpret_cast<const volatile uint8_t*>(p + off);
			nSum += *reinterpret_cast<const volatile uint8_t*>(p + range.NumberOfBytes - 1);
		}
		batch.clear();
	}
	return nSum;
}

static void Store_StartExtnWarm(void)
{
	s_extnQueue.reserve(kExtnQueueMax);
	s_hExtnEvent = CreateEventA(nullptr, FALSE, FALSE, nullptr);
	const HANDLE hThread = s_hExtnEvent ? CreateThread(nullptr, 0, Store_ExtnWarmThread, nullptr, 0, nullptr) : nullptr;
	if (hThread)
	{
		CloseHandle(hThread);
		return;
	}
	Warning(eDLL_T::SERVER, "[ANIM-S30] extension warm thread not started (error %lu) -- long sequences read the disk on the frame\n",
		GetLastError());
	if (s_hExtnEvent)
		CloseHandle(s_hExtnEvent);
	s_hExtnEvent = nullptr;
}

// Any thread that decodes; O(1), once per sequence.
static void Store_QueueExtnWarm(SeqRuntime_t& seq)
{
	if (!seq.extn || !seq.extnSize || !s_hExtnEvent || seq.extnQueued.load(std::memory_order_relaxed)
		|| seq.extnQueued.exchange(true))
		return;

	bool bQueued = false;
	AcquireSRWLockExclusive(&s_extnLock);
	if (s_extnQueue.size() < kExtnQueueMax)
	{
		s_extnQueue.push_back({ const_cast<uint8_t*>(seq.extn), static_cast<SIZE_T>(seq.extnSize) });
		bQueued = true;
	}
	ReleaseSRWLockExclusive(&s_extnLock);

	if (!bQueued)
	{
		seq.extnQueued.store(false, std::memory_order_relaxed);
		s_nExtnDropped.fetch_add(1, std::memory_order_relaxed);
		return;
	}
	s_nExtnQueued.fetch_add(1, std::memory_order_relaxed);
	SetEvent(s_hExtnEvent);
}

static void Store_WarmBound(const std::vector<int>& bound)
{
	std::vector<WIN32_MEMORY_RANGE_ENTRY>* const pRanges = new (std::nothrow) std::vector<WIN32_MEMORY_RANGE_ENTRY>();
	if (!pRanges)
		return;

	for (const int i : bound)
	{
		const SeqRuntime_t& seq = s_seqs[i];
		const SIZE_T nBoneBytes = static_cast<SIZE_T>(seq.numBones) * sizeof(float);
		if (seq.boneFlags)
			pRanges->push_back({ const_cast<uint32_t*>(seq.boneFlags), static_cast<SIZE_T>(seq.numBones) * sizeof(uint32_t) });
		for (const AnimS30::NoInterpRange_t& range : seq.ranges)
		{
			if (range.boneWeights)
				pRanges->push_back({ const_cast<float*>(range.boneWeights), nBoneBytes });
		}

		for (const AnimS30::Anim_t& anim : seq.anims)
		{
			if (anim.data && anim.dataSize)
				pRanges->push_back({ const_cast<uint8_t*>(anim.data), static_cast<SIZE_T>(anim.dataSize) });
			if (anim.numSections)
				pRanges->push_back({ const_cast<int32_t*>(anim.sectionTable), anim.numSections * sizeof(int32_t) });
		}
	}

	if (pRanges->empty())
	{
		delete pRanges;
		return;
	}

	const HANDLE hWarm = CreateThread(nullptr, 0, Store_Warm, pRanges, 0, nullptr);
	if (hWarm)
	{
		CloseHandle(hWarm);
		return;
	}
	Warning(eDLL_T::SERVER, "[ANIM-S30] warm thread not started (error %lu) -- the first decode of each sequence reads the disk on the frame\n",
		GetLastError());
	delete pRanges;
}

static BOOL CALLBACK Store_Load(PINIT_ONCE, PVOID, PVOID*)
{
	s_hFile = CreateFileA(kStorePath, GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
	if (s_hFile == INVALID_HANDLE_VALUE)
	{
		Warning(eDLL_T::SERVER, "[ANIM-S30] %s not found -- S30 sequences keep the v7 decode\n", kStorePath);
		return TRUE;
	}

	LARGE_INTEGER size = {};
	GetFileSizeEx(s_hFile, &size);
	s_viewSize = static_cast<uint64_t>(size.QuadPart);
	s_hMapping = s_viewSize >= sizeof(StoreHeader_t) ? CreateFileMappingA(s_hFile, nullptr, PAGE_READONLY, 0, 0, nullptr) : nullptr;
	s_pView = s_hMapping ? static_cast<const uint8_t*>(MapViewOfFile(s_hMapping, FILE_MAP_READ, 0, 0, 0)) : nullptr;
	if (!s_pView)
	{
		Warning(eDLL_T::SERVER, "[ANIM-S30] could not map %s (%llu bytes)\n", kStorePath, s_viewSize);
		Store_Close();
		return TRUE;
	}

	const StoreHeader_t* hdr = reinterpret_cast<const StoreHeader_t*>(s_pView);
	if (hdr->magic != kStoreMagic || hdr->version != kStoreVersion || hdr->fileSize != s_viewSize
		|| !Store_InRange(hdr->seqTableOffset, uint64_t(hdr->numSeqs) * sizeof(StoreSeq_t)))
	{
		Warning(eDLL_T::SERVER, "[ANIM-S30] %s: bad header (magic %08X version %u) -- ignored\n",
			kStorePath, hdr->magic, hdr->version);
		Store_Close();
		return TRUE;
	}

	// Validation touches pages all over the file; one sequential read beats a seek per record on a hard disk.
	const ULONGLONG nPrefetchStartMs = GetTickCount64();
	WIN32_MEMORY_RANGE_ENTRY whole = { const_cast<uint8_t*>(s_pView), static_cast<SIZE_T>(s_viewSize) };
	const BOOL bPrefetched = PrefetchVirtualMemory(GetCurrentProcess(), 1, &whole, 0);

	const StoreSeq_t* recs = reinterpret_cast<const StoreSeq_t*>(s_pView + hdr->seqTableOffset);
	s_seqs = std::vector<SeqRuntime_t>(hdr->numSeqs);
	size_t numAnims = 0;
	for (uint32_t i = 0; i < hdr->numSeqs; ++i)
	{
		if (!Store_BuildSeq(recs[i], s_seqs[i]))
		{
			Warning(eDLL_T::SERVER, "[ANIM-S30] %s: record %u (guid %016llX) out of bounds -- file ignored\n",
				kStorePath, i, recs[i].guid);
			Store_Close();
			return TRUE;
		}
		numAnims += s_seqs[i].anims.size();
	}

	Msg(eDLL_T::SERVER, "[ANIM-S30] %s: %u sequences, %zu anims, %llu bytes, loaded in %llu ms (prefetch %s)\n",
		kStorePath, hdr->numSeqs, numAnims, s_viewSize, GetTickCount64() - nPrefetchStartMs, bPrefetched ? "ok" : "failed");
	Store_StartExtnWarm();
	return TRUE;
}

static uint64_t Store_PakSignature(void)
{
	if (!g_pakGlobals)
		return 0;
	return (static_cast<uint64_t>(static_cast<uint16_t>(g_pakGlobals->loadedPakCount)) << 32)
		| static_cast<uint32_t>(g_pakGlobals->lastAssetTrackerIndex);
}

// Caller holds the lock exclusively.
static void Store_Rebind(const uint64_t signature)
{
	s_pakSignature = signature;
	s_seqByDesc.clear();
	std::vector<int> bound;
	for (size_t i = 0; i < s_seqs.size(); ++i)
	{
		const void* const pHead = Pak_FindLoadedHead(s_seqs[i].guid);
		if (!pHead)
			continue;
		const void* const pSeqDesc = *reinterpret_cast<const void* const*>(pHead);
		if (pSeqDesc)
		{
			s_seqByDesc[pSeqDesc] = static_cast<int>(i);
			bound.push_back(static_cast<int>(i));
		}
	}
	DevMsg(eDLL_T::SERVER, "[ANIM-S30] bound %zu of %zu sequences to resident aseq assets\n", bound.size(), s_seqs.size());
	Store_WarmBound(bound);
}

static bool Store_IsResident(const SeqRuntime_t& seq, const void* const pSeqDesc)
{
	const void* const pHead = Pak_FindLoadedHead(seq.guid);
	return pHead && *reinterpret_cast<const void* const*>(pHead) == pSeqDesc;
}

static SeqRuntime_t* Store_FindSeq(const void* const pSeqDesc)
{
	AcquireSRWLockShared(&s_lock);
	auto it = s_seqByDesc.find(pSeqDesc);
	SeqRuntime_t* pSeq = it != s_seqByDesc.end() ? &s_seqs[it->second] : nullptr;
	const bool bStale = s_pakSignature != Store_PakSignature();
	ReleaseSRWLockShared(&s_lock);

	if (pSeq && Store_IsResident(*pSeq, pSeqDesc))
		return pSeq;
	if (!bStale)
		return nullptr;

	AcquireSRWLockExclusive(&s_lock);
	const uint64_t signature = Store_PakSignature();
	if (s_pakSignature != signature)
		Store_Rebind(signature);
	it = s_seqByDesc.find(pSeqDesc);
	pSeq = it != s_seqByDesc.end() ? &s_seqs[it->second] : nullptr;
	ReleaseSRWLockExclusive(&s_lock);

	return pSeq && Store_IsResident(*pSeq, pSeqDesc) ? pSeq : nullptr;
}

static void Store_WarnOnce(SeqRuntime_t& seq, const char* const pszWhy, const int a, const int b)
{
	if (!seq.warned.exchange(true))
		Warning(eDLL_T::SERVER, "[ANIM-S30] seq %016llX: %s (%d vs %d) -- stock decode\n", seq.guid, pszWhy, a, b);
}

// Group studio header layout (dedi): numbones +0xA0, linear bone block +0x194.
// Linear bone block: flags +0x4, pos +0xC, quat +0x10, euler +0x14 (int offsets).
// Virtual model group (0xF0 B): model->group bone map +0x10, group->model +0x30.
static bool Store_Decode(void* pVModel, void* pHdr, void* pPos, void* pQ, void* pScale,
	int nSeq, int nBlendX, int nBlendY, float flCycle, const uint8_t* pBoneSet)
{
	if (!pVModel || !pBoneSet || nSeq < 0 || nBlendX < 0 || nBlendY < 0)
		return false;

	const uintptr_t vm = reinterpret_cast<uintptr_t>(pVModel);
	const uintptr_t seqEntry = *reinterpret_cast<const uintptr_t*>(vm + 0x8) + 24 * static_cast<uintptr_t>(nSeq);
	const int nGroup = *reinterpret_cast<const int*>(seqEntry);
	const void* const pSeqDesc = *reinterpret_cast<const void* const*>(seqEntry + 0x8);

	SeqRuntime_t* const pSeq = Store_FindSeq(pSeqDesc);
	if (!pSeq)
		return false;
	Store_QueueExtnWarm(*pSeq);

	const int x = nBlendX >= pSeq->groupSize[0] ? pSeq->groupSize[0] - 1 : nBlendX;
	const int y = nBlendY >= pSeq->groupSize[1] ? pSeq->groupSize[1] - 1 : nBlendY;
	const AnimS30::Anim_t& anim = pSeq->anims[pSeq->blends[x + y * pSeq->groupSize[0]]];

	const uint8_t* const pDesc = v_StudioHdr_GetAnimDesc(pHdr, nSeq, nBlendX, nBlendY);
	const int nV7Frames = pDesc ? *reinterpret_cast<const int*>(pDesc + 0x10) : -1; // v7 animdesc numframes
	if (nV7Frames != anim.numFrames)
	{
		Store_WarnOnce(*pSeq, "frame count differs from the resident v7 anim", anim.numFrames, nV7Frames);
		return false;
	}

	const uintptr_t grpHdr = reinterpret_cast<uintptr_t>(v_StudioHdr_GetGroupHdr(pHdr, nGroup));
	if (!grpHdr)
		return false;
	const int nBones = *reinterpret_cast<const int*>(grpHdr + 0xA0);
	if (nBones != pSeq->numBones)
	{
		Store_WarnOnce(*pSeq, "rig bone count differs", pSeq->numBones, nBones);
		return false;
	}

	// Converted rigs carry no linear bone block; their base pose lives in the
	// 184-byte bone records (bone index +0xA4): pos +0x20, quat +0x2C, euler +0x3C.
	thread_local AnimS30::Vec3_t s_basePos[AnimS30::MAX_RIG_BONES];
	thread_local AnimS30::Quat_t s_baseQuat[AnimS30::MAX_RIG_BONES];
	thread_local AnimS30::Vec3_t s_baseRot[AnimS30::MAX_RIG_BONES];
	AnimS30::Rig_t rig = { nBones, s_basePos, s_baseQuat, s_baseRot, pSeq->boneFlags };

	const int lbOffset = *reinterpret_cast<const int*>(grpHdr + 0x194);
	if (lbOffset)
	{
		const uintptr_t lb = grpHdr + lbOffset;
		const auto lbArray = [lb](const ptrdiff_t field) { return reinterpret_cast<const void*>(lb + *reinterpret_cast<const int*>(lb + field)); };
		rig.pos = static_cast<const AnimS30::Vec3_t*>(lbArray(0xC));
		rig.quat = static_cast<const AnimS30::Quat_t*>(lbArray(0x10));
		rig.rot = static_cast<const AnimS30::Vec3_t*>(lbArray(0x14));
	}
	else
	{
		const int boneIndex = *reinterpret_cast<const int*>(grpHdr + 0xA4);
		if (!boneIndex)
			return false;
		const uint8_t* const pBones = reinterpret_cast<const uint8_t*>(grpHdr + boneIndex);
		for (int i = 0; i < nBones; ++i)
		{
			const uint8_t* const pBone = pBones + 184 * i;
			memcpy(&s_basePos[i], pBone + 0x20, sizeof(AnimS30::Vec3_t));
			memcpy(&s_baseQuat[i], pBone + 0x2C, sizeof(AnimS30::Quat_t));
			memcpy(&s_baseRot[i], pBone + 0x3C, sizeof(AnimS30::Vec3_t));
		}
	}

	const uintptr_t grp = *reinterpret_cast<const uintptr_t*>(vm + 0x68) + 0xF0 * static_cast<uintptr_t>(nGroup);
	const int* const pModelToGroup = *reinterpret_cast<const int* const*>(grp + 0x10);
	const int* const pGroupToModel = *reinterpret_cast<const int* const*>(grp + 0x30);
	if (!pModelToGroup || !pGroupToModel)
		return false;

	// Bone set: u8 model bone list, count +0x100, model bone bit mask +0x104.
	const AnimS30::BoneSet_t bones =
	{
		pGroupToModel,
		pModelToGroup,
		pBoneSet,
		*reinterpret_cast<const int*>(pBoneSet + 0x100),
		reinterpret_cast<const uint32_t*>(pBoneSet + 0x104),
	};
	const AnimS30::Pose_t pose =
	{
		static_cast<AnimS30::Vec3_t*>(pPos),
		static_cast<AnimS30::Quat_t*>(pQ),
		static_cast<AnimS30::Vec3_t*>(pScale),
	};

	if (!AnimS30::CalcAnimation(rig, anim, flCycle, bones, pose))
	{
		Store_WarnOnce(*pSeq, "S30 section data walked out of bounds", anim.flags, anim.numFrames);
		return false;
	}

	if (!s_bAnnounced.exchange(true))
		Msg(eDLL_T::SERVER, "[ANIM-S30] first S30 decode: seq %016llX cycle %.3f\n", pSeq->guid, flCycle);
	return true;
}

static char Hook_CalcAnimationVirtual(void* pVModel, void* pHdr, void* pPos, void* pQ, void* pScale,
	int64_t a5, int nSeq, int nBlendX, int nBlendY, float flCycle, int64_t a10, const uint8_t* pBoneSet)
{
	if (t_flCycleOverride >= 0.0f && nSeq == t_nCycleOverrideSeq)
		flCycle = t_flCycleOverride;
	if (sv_anim_s30_decode.GetBool())
	{
		InitOnceExecuteOnce(&s_loadOnce, Store_Load, nullptr, nullptr);
		if (s_pView)
		{
			if (Store_Decode(pVModel, pHdr, pPos, pQ, pScale, nSeq, nBlendX, nBlendY, flCycle, pBoneSet))
			{
				++s_nDecoded;
				return 1;
			}
			++s_nFallback;
		}
	}
	return v_CalcAnimationVirtual(pVModel, pHdr, pPos, pQ, pScale, a5, nSeq, nBlendX, nBlendY, flCycle, a10, pBoneSet);
}

void AnimS30_SetCycleOverride(const float flCycle, const int nSequence)
{
	t_flCycleOverride = flCycle;
	t_nCycleOverrideSeq = nSequence;
}

static void AnimS30_Status_f(void)
{
	AcquireSRWLockShared(&s_lock);
	const size_t bound = s_seqByDesc.size();
	ReleaseSRWLockShared(&s_lock);
	Msg(eDLL_T::SERVER, "[ANIM-S30] %s: %zu sequences loaded, %zu bound; %lld S30 decodes, %lld stock (no record or rejected); "
		"%lld extension blocks warmed on first use, %lld dropped\n",
		s_pView ? kStorePath : "(not loaded)", s_seqs.size(), bound, s_nDecoded.load(), s_nFallback.load(),
		s_nExtnQueued.load(), s_nExtnDropped.load());
}

static ConCommand anim_s30_status("anim_s30_status", AnimS30_Status_f,
	"Show the S30 anim store and decode counters.", FCVAR_DEVELOPMENTONLY);

//-----------------------------------------------------------------------------
void VAnimS30Decode::GetAdr(void) const
{
	LogFunAdr("CalcAnimationVirtual", v_CalcAnimationVirtual);
	LogFunAdr("StudioHdr_GetGroupHdr", v_StudioHdr_GetGroupHdr);
	LogFunAdr("StudioHdr_GetAnimDesc", v_StudioHdr_GetAnimDesc);
}

void VAnimS30Decode::GetFun(void) const
{
	// Per-anim CalcAnimation on the virtual model path.
	Module_FindPattern(g_GameDll,
		"48 8B C4 4C 89 48 20 4C 89 40 18 48 89 50 10 53 56 57 41 54 41 55 41 56 41 57 48 81 EC 60 0C 00 00")
		.GetPtr(v_CalcAnimationVirtual);
	// Cached studio header of a virtual model group.
	Module_FindPattern(g_GameDll,
		"48 89 5C 24 08 57 48 83 EC 20 48 8B 41 40 48 8B D9 48 63 FA 44 8B 00 44 39 41 38")
		.GetPtr(v_StudioHdr_GetGroupHdr);
	// Animdesc of a sequence blend.
	Module_FindPattern(g_GameDll,
		"48 89 5C 24 08 48 89 74 24 10 57 48 83 EC 20 41 8B F8 41 8B D9 4C 8B 41 10 48 8B F1 4D 85 C0 0F 85")
		.GetPtr(v_StudioHdr_GetAnimDesc);

	if (!v_CalcAnimationVirtual || !v_StudioHdr_GetGroupHdr || !v_StudioHdr_GetAnimDesc)
		Warning(eDLL_T::SERVER, "[ANIM-S30] pattern unresolved -- S30 decode disabled\n");
}

void VAnimS30Decode::Detour(const bool bAttach) const
{
	if (v_CalcAnimationVirtual && v_StudioHdr_GetGroupHdr && v_StudioHdr_GetAnimDesc)
		DetourSetup(&v_CalcAnimationVirtual, &Hook_CalcAnimationVirtual, bAttach);
}
