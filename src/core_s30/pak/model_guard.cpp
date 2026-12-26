//=============================================================================//
//
// Purpose: pins malformed studio bodyparts so the bodygroup walk never divides
// by zero or selects a negative submodel, and refuses pose parameter indices
// outside the pose array.
//
// A bodypart with several submodels is selected as (body / base) % submodels.
// A base of 0 faults on the divide and a negative base selects a negative index.
// Model files come from paks and mods, so each bodypart table is checked when
// its studio data is bound, before any walk reads it.
//
// A sequence's pose index goes through its group's map unchecked and then indexes
// the pose array and the pose description table. Sequences come from the same files.
//
//=============================================================================//
#include <windows.h>
#include <cstdint>
#include <cstring>
#include "thirdparty/detours/include/detours.h"
#include "model_guard.h"
#include "s30_log.h"
#include "s30_pattern.h"

// Studio bind: stores the studio header at +8 of the studio data.
static const char* const s_pszPatternStudioBind =
	"48 89 5C 24 10 48 89 6C 24 18 57 48 83 EC 20 33 FF 4C 89 41 08 48 89 79 10 8B EA "
	"89 79 30 48 8B D9 48 89 B9 60 18 00 00 4D 85 C0";

static const uintptr_t kStudioBodypartCount = 154;   // uint16
static const uintptr_t kStudioBodypartOffset = 156;  // uint16, scaled by 16 when its low bit is set
static const uintptr_t kBodypartRecordSize = 16;
static const uintptr_t kBodypartBase = 4;            // int32 divisor
static const uintptr_t kBodypartModels = 8;          // uint16 submodel count
static const int kMaxLoggedPins = 8;

// Pose blend input for one sequence dimension.
static const char* const s_pszPatternLocalPose =
	"48 89 5C 24 10 48 89 6C 24 18 57 41 56 41 57 48 83 EC 50 4C 0F BF B4 24 90 00 00 00 49 8B F8";

static const uintptr_t kStudioHdr_Header = 0x8;
static const uintptr_t kStudioHdr_VirtualModel = 0x10;
static const uintptr_t kVirtualModel_PoseCount = 0x6;   // uint16
static const uintptr_t kVirtualModel_Sequences = 0x10;
static const uintptr_t kVirtualModel_Groups = 0x28;
static const uintptr_t kVirtualSeq_Stride = 16;
static const uintptr_t kVirtualSeq_Group = 4;           // int16
static const uintptr_t kVirtualGroup_Stride = 72;
static const uintptr_t kVirtualGroup_PoseMap = 0x28;    // uint16*
static const uintptr_t kHeader_LocalPoseCount = 162;    // uint16
static const uintptr_t kSeqDesc_PoseIndex = 0x2C;       // int16[2]
static const uint16_t kPoseInvalid = 0xFFFF;
static const int kPoseArraySize = 24;

typedef int64_t (*LocalPose_t)(const uint8_t* pStudio, const float* pPoseValues, const uint8_t* pSeqDesc,
	int16_t nSequence, int16_t nLocalIndex, float* pflSetting);
static LocalPose_t v_LocalPose = nullptr;
static volatile LONG s_nPoseLogBudget = 8;

typedef void (*StudioBind_t)(uintptr_t pStudioData, int nViewId, uint8_t* pStudioHdr, uintptr_t pModelCache);
static StudioBind_t v_StudioBind = nullptr;

static uintptr_t BodypartTableOffset(const uint16_t nField)
{
	return static_cast<uintptr_t>(nField & 0xFFFE) << (4 * (nField & 1));
}

struct ReadableRegion_s
{
	uintptr_t nBase;
	uintptr_t nEnd;
	ULONGLONG nExpireMs;
};

static const int kRegionCacheSlots = 16;
static const ULONGLONG kRegionCacheLifetimeMs = 5000;
static thread_local ReadableRegion_s t_regionCache[kRegionCacheSlots];
static thread_local int t_nRegionCacheNext = 0;

// True when [pBegin, pBegin + nBytes) lies inside one committed, readable region.
// VirtualQuery costs milliseconds inside a large pak allocation and studio binds are a
// per-frame hot path, so it runs once per region, not per bind. A cached region can be
// seconds stale; it only bounds offsets into a header the engine reads right after this.
static bool IsReadableRange(const void* pBegin, const uintptr_t nBytes)
{
	const uintptr_t nAddr = reinterpret_cast<uintptr_t>(pBegin);
	const ULONGLONG nNowMs = GetTickCount64();
	for (int i = 0; i < kRegionCacheSlots; ++i)
	{
		const ReadableRegion_s& region = t_regionCache[i];
		if (nNowMs < region.nExpireMs && nAddr >= region.nBase && nAddr < region.nEnd)
			return nAddr + nBytes <= region.nEnd;
	}

	MEMORY_BASIC_INFORMATION mbi = {};
	if (!VirtualQuery(pBegin, &mbi, sizeof(mbi)) || mbi.State != MEM_COMMIT)
		return false;
	if (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD))
		return false;
	const uintptr_t nEnd = reinterpret_cast<uintptr_t>(mbi.BaseAddress) + mbi.RegionSize;
	ReadableRegion_s& slot = t_regionCache[t_nRegionCacheNext];
	t_nRegionCacheNext = (t_nRegionCacheNext + 1) % kRegionCacheSlots;
	slot.nBase = reinterpret_cast<uintptr_t>(mbi.BaseAddress);
	slot.nEnd = nEnd;
	slot.nExpireMs = nNowMs + kRegionCacheLifetimeMs;
	return nAddr + nBytes <= nEnd;
}

static bool StoreBytes(uint8_t* pDst, const void* pSrc, const size_t nBytes)
{
	MEMORY_BASIC_INFORMATION mbi = {};
	if (!VirtualQuery(pDst, &mbi, sizeof(mbi)))
		return false;
	const DWORD nWritable = PAGE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY;
	if (mbi.Protect & nWritable)
	{
		memcpy(pDst, pSrc, nBytes);
		return true;
	}
	DWORD nOld = 0;
	if (!VirtualProtect(pDst, nBytes, PAGE_READWRITE, &nOld))
		return false;
	memcpy(pDst, pSrc, nBytes);
	VirtualProtect(pDst, nBytes, nOld, &nOld);
	return true;
}

static void CheckBodyparts(uint8_t* pHdr)
{
	if (!IsReadableRange(pHdr, kStudioBodypartOffset + sizeof(uint16_t)))
		return;
	const uint16_t nParts = *reinterpret_cast<const uint16_t*>(pHdr + kStudioBodypartCount);
	if (!nParts)
		return;
	const uintptr_t nTable = BodypartTableOffset(*reinterpret_cast<const uint16_t*>(pHdr + kStudioBodypartOffset));
	if (!IsReadableRange(pHdr, nTable + static_cast<uintptr_t>(nParts) * kBodypartRecordSize))
	{
		const uint16_t nNone = 0;
		if (StoreBytes(pHdr + kStudioBodypartCount, &nNone, sizeof(nNone)))
			S30Log("[MODEL-GUARD] studio %p: bodypart table not readable (%u entries) -- bodygroups dropped\n", pHdr, nParts);
		else
			S30Log("[MODEL-GUARD] studio %p: bodypart table not readable and not writable -- bodygroup walk unguarded\n", pHdr);
		return;
	}

	int nPinned = 0;
	for (uint16_t i = 0; i < nParts; ++i)
	{
		uint8_t* const pRec = pHdr + nTable + static_cast<uintptr_t>(i) * kBodypartRecordSize;
		const int32_t nBase = *reinterpret_cast<const int32_t*>(pRec + kBodypartBase);
		const uint16_t nModels = *reinterpret_cast<const uint16_t*>(pRec + kBodypartModels);
		if (nModels <= 1 || nBase > 0)
			continue;

		++nPinned;
		if (nPinned <= kMaxLoggedPins)
			S30Log("[MODEL-GUARD] studio %p bodypart %u: base %d with %u submodels -- pinned to submodel 0\n",
				pHdr, i, nBase, nModels);
		const int32_t nOneBase = 1;
		const uint16_t nOneModel = 1;
		if (!StoreBytes(pRec + kBodypartBase, &nOneBase, sizeof(nOneBase)) ||
			!StoreBytes(pRec + kBodypartModels, &nOneModel, sizeof(nOneModel)))
		{
			S30Log("[MODEL-GUARD] studio %p bodypart %u: pin not written\n", pHdr, i);
		}
	}
	if (nPinned > kMaxLoggedPins)
		S30Log("[MODEL-GUARD] studio %p: %d bodyparts pinned (log capped)\n", pHdr, nPinned);
}

static void h_StudioBind(uintptr_t pStudioData, int nViewId, uint8_t* pStudioHdr, uintptr_t pModelCache)
{
	if (pStudioHdr)
		CheckBodyparts(pStudioHdr);
	v_StudioBind(pStudioData, nViewId, pStudioHdr, pModelCache);
}

// The index the engine is about to use, or -1 when it would read out of bounds.
// kPoseInvalid is a legal answer: the engine treats it as "no parameter".
static int LocalPose_SharedIndex(const uint8_t* const pStudio, const int nRaw, const int nSequence, int* const pnCount)
{
	const uintptr_t nVirtual = *reinterpret_cast<const uintptr_t*>(pStudio + kStudioHdr_VirtualModel);
	if (!nVirtual)
	{
		const uintptr_t nHeader = *reinterpret_cast<const uintptr_t*>(pStudio + kStudioHdr_Header);
		*pnCount = nHeader ? *reinterpret_cast<const uint16_t*>(nHeader + kHeader_LocalPoseCount) : 0;
		return nRaw < 0 ? -1 : nRaw;
	}

	*pnCount = *reinterpret_cast<const uint16_t*>(nVirtual + kVirtualModel_PoseCount);
	if (nRaw < 0)
		return -1;
	const uintptr_t nSequences = *reinterpret_cast<const uintptr_t*>(nVirtual + kVirtualModel_Sequences);
	const uintptr_t nGroups = *reinterpret_cast<const uintptr_t*>(nVirtual + kVirtualModel_Groups);
	if (!nSequences || !nGroups)
		return -1;
	const int nGroup = *reinterpret_cast<const int16_t*>(nSequences + kVirtualSeq_Stride * static_cast<intptr_t>(nSequence) + kVirtualSeq_Group);
	if (nGroup < 0)
		return -1;
	const uintptr_t nMap = *reinterpret_cast<const uintptr_t*>(nGroups + kVirtualGroup_Stride * nGroup + kVirtualGroup_PoseMap);
	if (!nMap)
		return -1;
	return *reinterpret_cast<const uint16_t*>(nMap + sizeof(uint16_t) * nRaw);
}

static int64_t h_LocalPose(const uint8_t* pStudio, const float* pPoseValues, const uint8_t* pSeqDesc,
	int16_t nSequence, int16_t nLocalIndex, float* pflSetting)
{
	const int nRaw = *reinterpret_cast<const int16_t*>(pSeqDesc + kSeqDesc_PoseIndex + sizeof(int16_t) * nLocalIndex);
	if (static_cast<uint16_t>(nRaw) == kPoseInvalid)
		return v_LocalPose(pStudio, pPoseValues, pSeqDesc, nSequence, nLocalIndex, pflSetting);

	int nCount = 0;
	const int nShared = LocalPose_SharedIndex(pStudio, nRaw, nSequence, &nCount);
	if (nShared == kPoseInvalid)
		return v_LocalPose(pStudio, pPoseValues, pSeqDesc, nSequence, nLocalIndex, pflSetting);

	const int nLimit = nCount < kPoseArraySize ? nCount : kPoseArraySize;
	if (nShared >= 0 && nShared < nLimit)
		return v_LocalPose(pStudio, pPoseValues, pSeqDesc, nSequence, nLocalIndex, pflSetting);

	if (InterlockedDecrement(&s_nPoseLogBudget) >= 0)
		S30Log("[MODEL-GUARD] blocked pose index: local %d shared %d of %d, sequence %d dimension %d\n",
			nRaw, nShared, nCount, nSequence, nLocalIndex);
	*pflSetting = 0.f;
	return 0;
}

bool S30ModelGuard_Install(void)
{
	int nPoseMatches = 0;
	if (uint8_t* const pPose = S30Pattern_FindUnique(s_pszPatternLocalPose, &nPoseMatches))
	{
		v_LocalPose = reinterpret_cast<LocalPose_t>(pPose);
		DetourTransactionBegin();
		DetourUpdateThread(GetCurrentThread());
		DetourAttach(&reinterpret_cast<PVOID&>(v_LocalPose), h_LocalPose);
		const LONG nPoseError = DetourTransactionCommit();
		S30Log("[MODEL-GUARD] pose blend 0x%llX %s\n",
			static_cast<unsigned long long>(S30Pattern_Rva(pPose)), nPoseError == NO_ERROR ? "hooked" : "FAILED");
	}
	else
		S30Log("[MODEL-GUARD] pose blend unresolved (%d matches) -- pose indices unguarded\n", nPoseMatches);

	int nMatches = 0;
	uint8_t* const pFunc = S30Pattern_FindUnique(s_pszPatternStudioBind, &nMatches);
	if (!pFunc)
	{
		S30Log("[MODEL-GUARD] studio bind unresolved (%d matches) -- bodygroup walk unguarded\n", nMatches);
		return false;
	}

	v_StudioBind = reinterpret_cast<StudioBind_t>(pFunc);
	DetourTransactionBegin();
	DetourUpdateThread(GetCurrentThread());
	DetourAttach(&reinterpret_cast<PVOID&>(v_StudioBind), h_StudioBind);
	const LONG nError = DetourTransactionCommit();
	S30Log("[MODEL-GUARD] studio bind 0x%llX %s\n",
		static_cast<unsigned long long>(S30Pattern_Rva(pFunc)), nError == NO_ERROR ? "hooked" : "FAILED");
	return nError == NO_ERROR;
}
