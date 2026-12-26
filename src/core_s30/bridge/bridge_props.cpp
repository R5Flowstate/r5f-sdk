//=============================================================================//
//
// Purpose: the dedi's netvars S30 re-typed, adapted on the S30 client (docs/20).
//
// The lenient matcher puts an unmatched SendProp on a dummy RecvProp of its own
// type (bridge_netchan); for the props below an adapter RecvProp of the same send
// type takes its place, so the stream decodes as before, and its proxy writes the
// value into S30's field. S30 decoders call proxy(info, pStruct, pOut): the value
// at info+32, pStruct the owner's object (the root table, i.e. the entity).
//
//   m_bIsPlayerOverheating / m_playerOverheatValue / m_timeLastGeneratedPlayer-
//     Overheat: S3 Int / Float / Time -> S30 DataTables of 3 at +6464 (bytes) /
//     +6468 / +6480 (floats); S30's natives read element 0.
//   m_nResetEventsParity (any BaseAnimating table): S3 counter bumped by
//     ResetSequence -> S30 m_nResetEventsStartTime, the reset's time (Float,
//     C_BaseAnimating +0xD98). S30's sequence transitioner (0xB91010, called with
//     this +0xB50 and +0xD98) restarts a sequence equal to the playing one only
//     when that time is later than the last restart it saw; left at 0 a same-
//     sequence restart (melee swing, sprint/walk cycle) pops with no blend and its
//     events do not reset. Use the original m_animStartTime receive proxy's
//     converted result in the same entity decode as the parity change. The
//     presented animation at +0xE4C can still be the preceding one at that point.
//     Commit before the prediction copy (0x814D90) and event pass (0x7E2490).
//
//=============================================================================//
#include <windows.h>
#include <cstdint>
#include <cstring>
#include "thirdparty/detours/include/detours.h"
#include "bridge_props.h"
#include "s30_log.h"
#include "s30_pattern.h"

static const int RT_PROPS = 0x08;
static const int RT_NPROPS = 0x10;
static const int RP_TYPE = 0x00;
static const int RP_OFFSET = 0x04;
static const int RP_DATATABLE = 0x20;
static const int RP_TYPE_DATATABLE = 10;
static const int RP_NAME = 0x28;
static const int RP_ARRAY_ELEMENT = 0x38;
static const int RP_PROXY = 0x48;
static const int RP_SIZE = 0x80;
static const int SP_NAME = 64;
static const int DECODE_VALUE = 32;

static const int BCC_OVERHEATING = 6464;
static const int BCC_OVERHEAT_VALUE = 6468;
static const int BCC_OVERHEAT_TIME = 6480;
static const int BA_RESET_EVENTS_TIME = 0xD98;

typedef void (*RecvProxy_t)(const uint8_t* pInfo, uint8_t* pStruct, void* pOut);

//-----------------------------------------------------------------------------
// Decoder census
//-----------------------------------------------------------------------------
static const int SP_NBITS = 0x04;

//-----------------------------------------------------------------------------
// Camo index: every reader indexes the camo skin table with the networked value
// unchecked (only script SetCamo checks the range), so a hostile server reads
// out of the table. The decoder's m_camoIndex RecvProp is swapped for a copy
// whose proxy stores 0 for an index past the live skin count.
//-----------------------------------------------------------------------------
// mov rax,[camo skins] / cmp edx,[rax+10h] / jb / lea rcx,"Tried to set camo out of valid range" / jmp / ... mov [rcx+0D90h],edx
static const char* const s_pszPatternSetCamo =
	"48 8B 05 ?? ?? ?? ?? 3B 50 10 72 ?? 48 8D 0D ?? ?? ?? ?? E9 ?? ?? ?? ?? 48 8B 01 89 91 90 0D 00 00";
static const uint8_t* const* s_ppCamoSkins = nullptr;
static const int CAMO_SKIN_COUNT = 0x10;
static const int RP_FIELD_SIZE = 0x0C;
static uint8_t s_camoProps[8][RP_SIZE];
static const uint8_t* s_camoSources[8];
static int s_nCamoProps = 0;
static bool s_bCamoResolved = false;

static void Props_CamoProxy(const uint8_t* pInfo, uint8_t* pStruct, void* pOut)
{
	(void)pStruct;
	int nIndex = *reinterpret_cast<const int*>(pInfo + DECODE_VALUE);
	const uint8_t* const pSkins = s_ppCamoSkins ? *s_ppCamoSkins : nullptr;
	if (nIndex < 0 || !pSkins || static_cast<uint32_t>(nIndex) >= *reinterpret_cast<const uint32_t*>(pSkins + CAMO_SKIN_COUNT))
	{
		static volatile LONG s_nClamped = 0;
		if (nIndex && InterlockedIncrement(&s_nClamped) <= 8)
			S30Log("[PROPS] camo index %d past the skin table -- 0\n", nIndex);
		nIndex = 0;
	}
	*static_cast<int*>(pOut) = nIndex;
}

static uint8_t* Props_CamoProp(const uint8_t* pSource)
{
	for (int i = 0; i < s_nCamoProps; ++i)
	{
		if (s_camoSources[i] == pSource)
			return s_camoProps[i];
	}
	if (s_nCamoProps == ARRAYSIZE(s_camoProps))
		return nullptr;
	uint8_t* const p = s_camoProps[s_nCamoProps];
	memcpy(p, pSource, RP_SIZE);
	*reinterpret_cast<void**>(p + RP_PROXY) = reinterpret_cast<void*>(&Props_CamoProxy);
	s_camoSources[s_nCamoProps++] = pSource;
	return p;
}

static void Props_BindAnimStart(uint8_t* pDecoder);

static void Props_ClampCamo(uint8_t* pDecoder)
{
	if (!s_bCamoResolved)
	{
		s_bCamoResolved = true;
		int nMatches = 0;
		const uint8_t* const p = S30Pattern_FindUnique(s_pszPatternSetCamo, &nMatches);
		if (p)
			s_ppCamoSkins = reinterpret_cast<const uint8_t* const*>(p + 7 + *reinterpret_cast<const int32_t*>(p + 3));
		S30Log("[PROPS] camo skin table %s (%d matches)\n", s_ppCamoSkins ? "resolved" : "UNRESOLVED -- camo index unchecked", nMatches);
	}
	if (!s_ppCamoSkins)
		return;
	uint8_t** const ppProps = *reinterpret_cast<uint8_t***>(pDecoder + 0x4080);
	const int nProps = *reinterpret_cast<const int*>(pDecoder + 0x4098);
	for (int i = 0; ppProps && i < nProps; ++i)
	{
		const uint8_t* const pProp = ppProps[i];
		const char* const pszName = pProp ? *reinterpret_cast<const char* const*>(pProp + RP_NAME) : nullptr;
		if (!pszName || strcmp(pszName, "m_camoIndex") || *reinterpret_cast<const int*>(pProp + RP_TYPE) != 0
			|| *reinterpret_cast<const int*>(pProp + RP_FIELD_SIZE) != 4
			|| *reinterpret_cast<void* const*>(pProp + RP_PROXY) == reinterpret_cast<void*>(&Props_CamoProxy))
			continue;
		uint8_t* const pClamped = Props_CamoProp(pProp);
		if (pClamped)
			ppProps[i] = pClamped;
	}
}

void S30Props_OnDecoder(uint8_t* pDecoder)
{
	Props_ClampCamo(pDecoder);
	Props_BindAnimStart(pDecoder);

	uint8_t* const* const ppSend = *reinterpret_cast<uint8_t* const* const*>(pDecoder + 0x18);
	const uint8_t* const pRoot = *reinterpret_cast<uint8_t* const*>(pDecoder);
	const int nProps = *reinterpret_cast<const int*>(pDecoder + 0x4098);
	if (!ppSend || !pRoot)
		return;
	const char* const pszTable = *reinterpret_cast<const char* const*>(pRoot + 0x4C8);
	for (int i = 0; i < nProps; ++i)
	{
		uint8_t* const pSend = ppSend[i];
		const char* const pszName = pSend ? *reinterpret_cast<const char* const*>(pSend + SP_NAME) : nullptr;
		// A model index below 14 bits wraps the precache entries past 8191 (16384 on both sides).
		if (pszName && *reinterpret_cast<const int*>(pSend) == 0 && strstr(pszName, "ModelIndex")
			&& *reinterpret_cast<const int*>(pSend + SP_NBITS) < 14)
			S30LogFile("[PROPS] %s.%s: model index sent in %d bits\n", pszTable ? pszTable : "?", pszName,
				*reinterpret_cast<const int*>(pSend + SP_NBITS));
	}
}

//-----------------------------------------------------------------------------
// Animation event resets
//-----------------------------------------------------------------------------
struct ResetParity_t
{
	uint8_t* pEntity;
	int nParity;
};
static ResetParity_t s_resetParity[4096]; // open addressing by entity pointer
struct ResetDecode_t
{
	uint8_t* pEntity;
	float flStart;
};
static thread_local ResetDecode_t* t_pDecode = nullptr;

// Two native m_animStartTime RecvProps (0x7D2503, 0xADA242). Use a private
// copy in each decoder, leaving the native table and proxy conversion intact.
struct AnimStartProp_t
{
	const uint8_t* pSource;
	RecvProxy_t original;
	alignas(8) uint8_t prop[RP_SIZE];
};
static AnimStartProp_t s_animStart[2];

template<int N>
static void Props_AnimStart(const uint8_t* pInfo, uint8_t* pStruct, void* pOut)
{
	s_animStart[N].original(pInfo, pStruct, pOut);
	if (t_pDecode && pOut)
		t_pDecode->flStart = *static_cast<const float*>(pOut);
}

static void Props_BindAnimStart(uint8_t* pDecoder)
{
	uint8_t** const ppProps = *reinterpret_cast<uint8_t***>(pDecoder + 0x4080);
	const int nProps = *reinterpret_cast<const int*>(pDecoder + 0x4098);
	for (int i = 0; ppProps && i < nProps; ++i)
	{
		const uint8_t* const rp = ppProps[i];
		if (!rp || *reinterpret_cast<const int*>(rp + RP_TYPE) != 9 ||
			*reinterpret_cast<const int*>(rp + RP_OFFSET) != 8)
			continue;
		const char* const name = *reinterpret_cast<const char* const*>(rp + RP_NAME);
		const auto fn = *reinterpret_cast<const RecvProxy_t*>(rp + RP_PROXY);
		if (!name || strcmp(name, "m_animStartTime") || !fn ||
			fn == &Props_AnimStart<0> || fn == &Props_AnimStart<1>)
			continue;
		for (int n = 0; n < 2; ++n)
		{
			AnimStartProp_t& a = s_animStart[n];
			if (a.pSource && a.pSource != rp)
				continue;
			if (!a.pSource)
			{
				a.pSource = rp;
				a.original = fn;
				memcpy(a.prop, rp, 0x68); // native RecvProp size
				*reinterpret_cast<RecvProxy_t*>(a.prop + RP_PROXY) = n ? &Props_AnimStart<1> : &Props_AnimStart<0>;
			}
			ppProps[i] = a.prop;
			break;
		}
	}
}

// Entities decode on job threads, so a free slot is claimed.
static ResetParity_t* Props_ResetSlot(uint8_t* pEntity, bool& bKnown)
{
	const size_t nSlots = sizeof(s_resetParity) / sizeof(s_resetParity[0]);
	size_t i = (reinterpret_cast<uintptr_t>(pEntity) >> 4) % nSlots;
	for (size_t n = 0; n < nSlots; ++n, i = (i + 1) % nSlots)
	{
		void* const pOwner = InterlockedCompareExchangePointer(
			reinterpret_cast<void* volatile*>(&s_resetParity[i].pEntity), pEntity, nullptr);
		if (pOwner && pOwner != pEntity)
			continue;
		bKnown = pOwner != nullptr;
		return &s_resetParity[i];
	}
	return nullptr;
}

// The reset time only ever moves forward: the transitioner compares it to the last one.
static void Props_StampReset(uint8_t* pEntity, float flStart)
{
	float& flReset = *reinterpret_cast<float*>(pEntity + BA_RESET_EVENTS_TIME);
	if (flStart > flReset)
		flReset = flStart;
}

static void Props_ResetEventsParity(const uint8_t* pInfo, uint8_t* pStruct, void*)
{
	const int nParity = *reinterpret_cast<const int*>(pInfo + DECODE_VALUE);
	bool bKnown = false;
	ResetParity_t* const pSlot = Props_ResetSlot(pStruct, bKnown);
	if (!pSlot)
		return;
	if (bKnown && pSlot->nParity != nParity && t_pDecode)
		t_pDecode->pEntity = pStruct;
	pSlot->nParity = nParity;
}

// RecvTable_Decode (0x2EE790): one entity's received props, proxies included. The
// arguments past the object id are passed on as whole stack slots.
static const char* const s_pszPatternDecodeEntity =
	"48 89 4C 24 08 55 53 56 57 41 54 41 55 41 56 41 57 48 8D AC 24 ?? ?? ?? ?? B8 F8 1E 00 00 E8";
typedef int (*DecodeEntity_t)(void* pFrame, void* pReader, void* pTable, int nObjectId, uint64_t a5, uint64_t a6,
	uint64_t a7, uint64_t a8, uint64_t a9, uint64_t a10, uint64_t a11, uint64_t a12);
static DecodeEntity_t v_DecodeEntity = nullptr;

static int h_DecodeEntity(void* pFrame, void* pReader, void* pTable, int nObjectId, uint64_t a5, uint64_t a6,
	uint64_t a7, uint64_t a8, uint64_t a9, uint64_t a10, uint64_t a11, uint64_t a12)
{
	ResetDecode_t current{};
	ResetDecode_t* const outer = t_pDecode;
	t_pDecode = &current;
	const int nResult = v_DecodeEntity(pFrame, pReader, pTable, nObjectId, a5, a6, a7, a8, a9, a10, a11, a12);
	t_pDecode = outer;
	if (current.pEntity && current.flStart > 0.0f)
		Props_StampReset(current.pEntity, current.flStart);
	return nResult;
}

// The entities are gone with the decoders, and their addresses get reused.
void S30Props_ResetDecoders(void)
{
	s_nCamoProps = 0;
	memset(s_resetParity, 0, sizeof(s_resetParity));
}

bool S30Props_Install(void)
{
	int nMatches = 0;
	v_DecodeEntity = reinterpret_cast<DecodeEntity_t>(S30Pattern_FindUnique(s_pszPatternDecodeEntity, &nMatches));
	if (!v_DecodeEntity)
	{
		S30Log("[PROPS] entity decode unresolved (matches=%d) -- animation event resets off\n", nMatches);
		return false;
	}
	DetourTransactionBegin();
	DetourUpdateThread(GetCurrentThread());
	DetourAttach(&reinterpret_cast<PVOID&>(v_DecodeEntity), h_DecodeEntity);
	const LONG nError = DetourTransactionCommit();
	S30Log("[PROPS] entity decode %s (commit %ld)\n", nError == NO_ERROR ? "hooked" : "FAILED -- animation event resets off", nError);
	return nError == NO_ERROR;
}

//-----------------------------------------------------------------------------
// Overheat
//-----------------------------------------------------------------------------

static void Props_Overheating(const uint8_t* pInfo, uint8_t* pStruct, void*)
{
	pStruct[BCC_OVERHEATING] = *reinterpret_cast<const int*>(pInfo + DECODE_VALUE) != 0;
}

static void Props_OverheatValue(const uint8_t* pInfo, uint8_t* pStruct, void*)
{
	*reinterpret_cast<float*>(pStruct + BCC_OVERHEAT_VALUE) = *reinterpret_cast<const float*>(pInfo + DECODE_VALUE);
}

static void Props_OverheatTime(const uint8_t* pInfo, uint8_t* pStruct, void*)
{
	*reinterpret_cast<float*>(pStruct + BCC_OVERHEAT_TIME) = *reinterpret_cast<const float*>(pInfo + DECODE_VALUE);
}

//-----------------------------------------------------------------------------
// Adapter table
//-----------------------------------------------------------------------------
struct PropAdapter_t
{
	const char* pszField; // S30's field the proxy writes
	const char* pszProp;
	int nSendType;
	RecvProxy_t pfnProxy;
	uint8_t prop[RP_SIZE];
};
static PropAdapter_t s_adapters[] =
{
	{ "m_bIsPlayerOverheating", "m_bIsPlayerOverheating", 0, &Props_Overheating, {} },
	{ "m_playerOverheatValue", "m_playerOverheatValue", 1, &Props_OverheatValue, {} },
	{ "m_timeLastGeneratedPlayerOverheat", "m_timeLastGeneratedPlayerOverheat", 9, &Props_OverheatTime, {} },
	{ "m_nResetEventsStartTime", "m_nResetEventsParity", 0, &Props_ResetEventsParity, {} },
};

// The proxies write fixed entity offsets. The server names the props, so a class that
// does not own the field, which may be smaller than the offset, must not get one.
static bool Props_TableOwnsField(const uint8_t* pTable, const char* pszField, int nDepth)
{
	if (!pTable || nDepth > 16)
		return false;
	const uint8_t* const* const ppRecv = *reinterpret_cast<const uint8_t* const* const*>(pTable + RT_PROPS);
	const int nRecv = *reinterpret_cast<const int*>(pTable + RT_NPROPS);
	for (int i = 0; ppRecv && i < nRecv && i < 0x4000; ++i)
	{
		const uint8_t* const rp = ppRecv[i];
		if (!rp)
			continue;
		const char* const pszName = *reinterpret_cast<const char* const*>(rp + RP_NAME);
		if (pszName && !_stricmp(pszName, pszField))
			return true;
		// Base tables sit at offset 0; anything deeper is not relative to the entity.
		if (*reinterpret_cast<const int*>(rp + RP_TYPE) == RP_TYPE_DATATABLE && *reinterpret_cast<const int*>(rp + RP_OFFSET) == 0
			&& Props_TableOwnsField(*reinterpret_cast<const uint8_t* const*>(rp + RP_DATATABLE), pszField, nDepth + 1))
			return true;
	}
	return false;
}

uint8_t* S30Props_Adapter(uint8_t* pRootTable, const uint8_t* pSendProp)
{
	if (!pSendProp)
		return nullptr;
	const char* const pszProp = *reinterpret_cast<const char* const*>(pSendProp + SP_NAME);
	const int nType = *reinterpret_cast<const int*>(pSendProp);
	for (PropAdapter_t& a : s_adapters)
	{
		if (nType != a.nSendType || !pszProp || _stricmp(a.pszProp, pszProp) || !Props_TableOwnsField(pRootTable, a.pszField, 0))
			continue;
		if (!*reinterpret_cast<const char* const*>(a.prop + RP_NAME))
		{
			*reinterpret_cast<int*>(a.prop + RP_TYPE) = a.nSendType;
			*reinterpret_cast<const char**>(a.prop + RP_NAME) = a.pszProp;
			*reinterpret_cast<uint8_t**>(a.prop + RP_ARRAY_ELEMENT) = a.prop;
			*reinterpret_cast<void**>(a.prop + RP_PROXY) = reinterpret_cast<void*>(a.pfnProxy);
		}
		return a.prop;
	}
	return nullptr;
}
