//=============================================================================//
//
// Purpose
//
// $NoKeywords: $
//=============================================================================//
#include "core/stdafx.h"
#include "public/studio.h"
#include "game/shared/animation.h"
#include "tier1/cvar.h"

static ConVar sdk_log_seq_lookup("sdk_log_seq_lookup", "0",
	FCVAR_DEVELOPMENTONLY,
	"Log every server-side CBaseAnimating::LookupSequence: model, requested "
	"name, resolved index and label, virtual model presence, inline seq count.");

static ConVar sdk_log_seq_lookup_filter("sdk_log_seq_lookup_filter", "door",
	FCVAR_RELEASE,
	"Substring the model name must contain for [SEQ-LOOKUP] to log. Empty "
	"logs every lookup, which is very heavy.");

// Label of sequence nSeq, or nullptr. Virtual model: seq wrapper array at +0x08 (stride 24,
// seqdesc* at +8), count at +0x20. Local: studiohdr localseq table, stride 208. Label index at +4.
static const char* SeqLabelOrNull(const CStudioHdr* pStudio, const int nSeq)
{
	if (!pStudio || nSeq < 0)
		return nullptr;

	const uintptr_t base = reinterpret_cast<uintptr_t>(pStudio);
	const studiohdr_t* const pHdr = *reinterpret_cast<studiohdr_t* const*>(base + 0x08);
	const uintptr_t vm = *reinterpret_cast<const uintptr_t*>(base + 0x10);
	uintptr_t seqdesc = 0;

	if (vm)
	{
		const uintptr_t arr = *reinterpret_cast<const uintptr_t*>(vm + 0x08);
		if (nSeq >= *reinterpret_cast<const int*>(vm + 0x20) || !arr)
			return nullptr;
		seqdesc = *reinterpret_cast<const uintptr_t*>(arr + 24 * nSeq + 8);
	}
	else if (pHdr)
	{
		if (nSeq >= pHdr->numlocalseq)
			return nullptr;
		seqdesc = reinterpret_cast<uintptr_t>(pHdr) + pHdr->localseqindex + 208 * nSeq;
	}

	if (!seqdesc)
		return nullptr;

	return reinterpret_cast<const char*>(seqdesc + *reinterpret_cast<const int*>(seqdesc + 4));
}

static int SeqCount(const CStudioHdr* pStudio)
{
	const uintptr_t base = reinterpret_cast<uintptr_t>(pStudio);
	const uintptr_t vm = *reinterpret_cast<const uintptr_t*>(base + 0x10);
	if (vm)
		return *reinterpret_cast<const int*>(vm + 0x20);

	const studiohdr_t* const pHdr = *reinterpret_cast<studiohdr_t* const*>(base + 0x08);
	return pHdr ? pHdr->numlocalseq : 0;
}

// True when label "a/b/<pszName>.rseq" (any case) names pszName.
static bool SeqLabelStemEquals(const char* pszLabel, const char* pszName, const size_t nNameLen)
{
	const char* pszStem = pszLabel;
	for (const char* c = pszLabel; *c; ++c)
	{
		if (*c == '/' || *c == '\\')
			pszStem = c + 1;
	}

	static constexpr char s_szExt[] = ".rseq";
	static constexpr size_t s_nExtLen = sizeof(s_szExt) - 1;

	const size_t nStemLen = V_strlen(pszStem);
	if (nStemLen != nNameLen + s_nExtLen)
		return false;

	return V_strnicmp(pszStem, pszName, static_cast<int>(nNameLen)) == 0
		&& V_stricmp(pszStem + nNameLen, s_szExt) == 0;
}

// Converted sequences are labelled with their asset path while scripts play them by bare
// name, and the label scan is an exact compare; resolve the bare name against label stems.
// Direct-mapped cache, entries re-validated on read, so a freed model only costs a rescan.
struct SeqStemCacheEntry_t
{
	const void* pKey;
	uint32_t nNameHash;
	int nSeq;
};

static constexpr int SEQ_STEM_CACHE_SIZE = 1024;
static SeqStemCacheEntry_t s_SeqStemCache[SEQ_STEM_CACHE_SIZE];
static SRWLOCK s_SeqStemCacheLock = SRWLOCK_INIT;

static int LookupSequenceByLabelStem(const CStudioHdr* pStudio, const char* pszName)
{
	if (!pszName || !pszName[0])
		return -1;

	uint32_t nHash = 2166136261u;
	size_t nNameLen = 0;
	for (const char* c = pszName; *c; ++c, ++nNameLen)
	{
		if (*c == '/' || *c == '\\' || *c == '.')
			return -1; // paths and file names take the engine's own .rseq route
		nHash = (nHash ^ static_cast<uint8_t>(*c | 0x20)) * 16777619u;
	}

	const uintptr_t base = reinterpret_cast<uintptr_t>(pStudio);
	const void* const pKey = *reinterpret_cast<const void* const*>(base + 0x10)
		? *reinterpret_cast<const void* const*>(base + 0x10)
		: *reinterpret_cast<const void* const*>(base + 0x08);

	SeqStemCacheEntry_t& slot = s_SeqStemCache[(nHash ^ (reinterpret_cast<uintptr_t>(pKey) >> 4)) & (SEQ_STEM_CACHE_SIZE - 1)];

	AcquireSRWLockShared(&s_SeqStemCacheLock);
	const SeqStemCacheEntry_t cached = slot;
	ReleaseSRWLockShared(&s_SeqStemCacheLock);

	if (cached.pKey == pKey && cached.nNameHash == nHash)
	{
		if (cached.nSeq < 0)
			return -1;

		const char* const pszLabel = SeqLabelOrNull(pStudio, cached.nSeq);
		if (pszLabel && SeqLabelStemEquals(pszLabel, pszName, nNameLen))
			return cached.nSeq;
	}

	int nFound = -1;
	const int nCount = SeqCount(pStudio);
	for (int i = 0; i < nCount; ++i)
	{
		const char* const pszLabel = SeqLabelOrNull(pStudio, i);
		if (pszLabel && SeqLabelStemEquals(pszLabel, pszName, nNameLen))
		{
			nFound = i;
			break;
		}
	}

	AcquireSRWLockExclusive(&s_SeqStemCacheLock);
	slot = { pKey, nHash, nFound };
	ReleaseSRWLockExclusive(&s_SeqStemCacheLock);

	return nFound;
}

//-----------------------------------------------------------------------------
// Last lookup stage: reached only when the label and activity scans both missed.
//-----------------------------------------------------------------------------
int CStudioHdr::LookupSequence(CStudioHdr* pStudio, const char* pszName)
{
	if (!pStudio->m_pMDLCache)
		return -1; // animations are unavailable for missing dynamic props! (mdl/error.rmdl).

	const int nSeq = CStudioHdr__LookupSequence(pStudio, pszName);
	if (nSeq >= 0)
		return nSeq;

	return LookupSequenceByLabelStem(pStudio, pszName);
}

// Server entity: CStudioHdr* at +0xFD8. virtualmodel_t: seq wrapper array at
// +0x08 (stride 24, seqdesc* at +8), count at +0x20. seqdesc label index at +4.
static const char* SeqLabel(const CStudioHdr* pStudio, const int nSeq)
{
	if (!pStudio || nSeq < 0)
		return "-";

	const uintptr_t base = reinterpret_cast<uintptr_t>(pStudio);
	const studiohdr_t* const pHdr = *reinterpret_cast<studiohdr_t* const*>(base + 0x08);
	const uintptr_t vm = *reinterpret_cast<const uintptr_t*>(base + 0x10);
	uintptr_t seqdesc = 0;

	if (vm)
	{
		const int nCount = *reinterpret_cast<const int*>(vm + 0x20);
		const uintptr_t arr = *reinterpret_cast<const uintptr_t*>(vm + 0x08);
		if (nSeq >= nCount || !arr)
			return "?vm";
		seqdesc = *reinterpret_cast<const uintptr_t*>(arr + 24 * nSeq + 8);
	}
	else if (pHdr)
	{
		if (nSeq >= pHdr->numlocalseq)
			return "?local";
		seqdesc = reinterpret_cast<uintptr_t>(pHdr) + pHdr->localseqindex + 208 * nSeq;
	}

	if (!seqdesc)
		return "(null seqdesc)";

	return reinterpret_cast<const char*>(seqdesc + *reinterpret_cast<const int*>(seqdesc + 4));
}

int Hook_CBaseAnimating_LookupSequence(void* pEntity, const char* pszName)
{
	const int nResult = CBaseAnimating__LookupSequence(pEntity, pszName);

	if (!sdk_log_seq_lookup.GetBool() || !pEntity)
		return nResult;

	const CStudioHdr* const pStudio = *reinterpret_cast<CStudioHdr* const*>(
		reinterpret_cast<uintptr_t>(pEntity) + 0xFD8);
	const studiohdr_t* const pHdr = pStudio ? pStudio->GetRenderHdr() : nullptr;
	const char* const pszModel = pHdr ? pHdr->name : "?";
	const char* const pszFilter = sdk_log_seq_lookup_filter.GetString();

	if (pszFilter && pszFilter[0] && !V_strstr(pszModel, pszFilter))
		return nResult;

	const uintptr_t vm = pStudio
		? *reinterpret_cast<const uintptr_t*>(reinterpret_cast<uintptr_t>(pStudio) + 0x10) : 0;

	Warning(eDLL_T::SERVER,
		"[SEQ-LOOKUP] ent=%p model='%s' name='%s' -> %d label='%s' virtual=%d vmseqs=%d numlocalseq=%d\n",
		pEntity, pszModel, pszName ? pszName : "(null)", nResult, SeqLabel(pStudio, nResult),
		vm ? 1 : 0, vm ? *reinterpret_cast<const int*>(vm + 0x20) : -1,
		pHdr ? pHdr->numlocalseq : -1);

	return nResult;
}

void VAnimation::Detour(const bool bAttach) const
{
	DetourSetup(&CStudioHdr__LookupSequence, &CStudioHdr::LookupSequence, bAttach);
	if (CBaseAnimating__LookupSequence)
		DetourSetup(&CBaseAnimating__LookupSequence, &Hook_CBaseAnimating_LookupSequence, bAttach);
}
