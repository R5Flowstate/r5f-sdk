//=============================================================================//
//
// Purpose: script netvars for the S30.1 client (+bridge_client_set s30).
//
// The arrays go out in the S30 client's counts, each element the dedi's own slot,
// and every S30 client gets this level's netvar table by name (S2C 'NVD1'), so it
// renumbers its own registrations to the dedi's slots (client bridge_netvars).
//
// Categories and types are numbered differently on the two sides (dedi
// scriptnetdata_client.h; S30 constants registered at 0xB836C4):
//   category  GLOBAL 0/0, PLAYER_GLOBAL 1/2, PLAYER_EXCLUSIVE 2/3 (4 expanded),
//             TITAN_SOUL 3/5, DEATH_BOX 4/6, GLOBAL_NON_REWIND 5/1   (dedi/S30)
//   type      dedi BOOL 0 INT 1 UINT 2 BIG_INT 3 FLOAT_RANGE 4 FR_OVER_TIME 5 TIME 6 ENTITY 7
//             S30  BOOL 0 INT 1 UINT 2 BIG_INT 3 FLOAT_RANGE 4 FR_OVER_TIME 5
//                  FLOAT_HIGH_PRECISION 6 TIME 7 ENTITY 8
// Each type lives in one of five arrays, the same five on both sides:
//   m_bools, m_ranges (INT/UINT/FLOAT_RANGE*), m_int32s (BIG_INT),
//   m_times = S30 m_float32s (TIME, S30 FLOAT_HIGH_PRECISION), m_entities.
// The element encodings match (dedi 0x889B45..0x889B8B, S30 0xB81030: INT a 10-bit
// signed range, UINT a u16, BIG_INT an int32).
//
//=============================================================================//
#include "core/stdafx.h"
#include "game/shared/dt_extend.h"
#include "game/shared/activity_s3_to_s21.h"
#include "game/shared/scriptnetdata_ext.h"
#include "sndc_s30_remap.h"
#include "game/shared/scriptnetdata_limits.h"
#include "game/server/sndc_alloc.h"
#include "common/netmessages.h"
#include "engine/server/server.h"
#include "engine/client/client.h"
#include <vector>
#include <utility>

static const char* const kArrayNames[5] = { "m_bools", "m_ranges", "m_int32s", "m_times", "m_entities" };

//-----------------------------------------------------------------------------
// Reshaped arrays
//-----------------------------------------------------------------------------
static constexpr int kMaxArrays = 64;

struct RemapArray_t
{
	const char* pszTable;
	const uint8_t* pArrayProp;
	int nArray;           // kArrayNames index
	int nS30Count;
	int nDediCount;
	int nTemplateOffset;  // element 0, entity-relative
	int nStride;
	DTExtendProxyFn pfnOriginal;
	volatile LONG nTraced;
	bool bGrown;          // slots past nDediCount are backed once a var registers them
};
static RemapArray_t s_arrays[kMaxArrays];
static int s_nArrays = 0;

// Bytes PLAYER_EXCLUSIVE m_entities moved up for the grown m_times, 0 = not grown.
static int s_nExclusiveEntityShift = 0;
static constexpr int kDediPlayerExclusive = 2; // dedi category
static constexpr int kTimeArray = 3;           // kArrayNames index = dedi internal type
static constexpr int kEntityArray = 4;

// An element past the dedi's array: false / 0 / no entity.
alignas(16) static const uint8_t s_zero[16] = {};
alignas(16) static const uint8_t s_noEntity[16] = { 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
	0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF };

// The element as the encoder would have produced it: the original proxy, or for an
// element with none (m_int32s, m_times) its raw value in the DVariant.
static void SNDCS30_Encode(const RemapArray_t& a, void* pProp, void* pStruct, void* pSource, void* pOut, int iElement, int objectID)
{
	if (a.pfnOriginal)
	{
		a.pfnOriginal(pProp, pStruct, pSource, pOut, iElement, objectID);
		return;
	}
	if (!pOut)
		return;
	memset(pOut, 0, 24);
	memcpy(pOut, pSource, a.nStride <= 8 ? a.nStride : 8);
}

static void SNDCS30_Element(RemapArray_t& a, void* pProp, void* pStruct, void* pData, void* pOut, int iElement, int objectID)
{
	// The encoder hands element k as pData = entity + element 0 + k * stride with
	// iElement k. A call from another context (the PLAYER_EXCLUSIVE table nested in
	// _EXPANDED runs with another struct) is left as it was.
	const ptrdiff_t nRel = static_cast<uint8_t*>(pData) - (static_cast<uint8_t*>(pStruct) + a.nTemplateOffset);
	const bool bOwn = a.nStride > 0 && nRel >= 0 && nRel % a.nStride == 0 && nRel / a.nStride < a.nS30Count;
	if (a.nTraced < 4 && InterlockedIncrement(&a.nTraced) <= 4)
		Msg(eDLL_T::SERVER, "[SNDC-S30] %s.%s element: iElement %d, pData at element %td%s\n",
			a.pszTable, kArrayNames[a.nArray], iElement, a.nStride > 0 ? nRel / a.nStride : -1, bOwn ? "" : " (not this array -- as is)");
	if (!bOwn || nRel / a.nStride < a.nDediCount
		|| (a.bGrown && nRel / a.nStride < SNDCAlloc_RegisteredCount(kDediPlayerExclusive, kTimeArray)))
	{
		SNDCS30_Encode(a, pProp, pStruct, pData, pOut, iElement, objectID);
		return;
	}
	void* const pSource = const_cast<uint8_t*>(a.nArray == 4 ? s_noEntity : s_zero);
	SNDCS30_Encode(a, pProp, pStruct, pSource, pOut, iElement, objectID);
}

template <int N>
static void __fastcall SNDCS30_Proxy(void* pProp, void* pStruct, void* pData, void* pOut, int iElement, int objectID)
{
	SNDCS30_Element(s_arrays[N], pProp, pStruct, pData, pOut, iElement, objectID);
}

template <int... I>
static DTExtendProxyFn SNDCS30_ProxyAt(int n, std::integer_sequence<int, I...>)
{
	static const DTExtendProxyFn table[] = { &SNDCS30_Proxy<I>... };
	return table[n];
}

struct RemapTable_t
{
	const char* pszName;
	int nS30Counts[5];
};
// S30 RecvTable counts (read from the S30.1 client's RecvTables).
static const RemapTable_t kTables[] =
{
	{ "DT_ScriptNetData_SNDC_GLOBAL",                    { 18, 38, 18, 26, 10 } },
	{ "DT_ScriptNetDataGlobal",                          { 18, 38, 18, 26, 10 } },
	{ "DT_ScriptNetDataGlobalNonRewind",                 { 18, 18, 12, 18,  6 } },
	{ "DT_ScriptNetData_SNDC_GLOBAL_NON_REWIND",         { 18, 18, 12, 18,  6 } },
	{ "DT_ScriptNetData_SNDC_PLAYER_GLOBAL",             { 18, 38, 38, 14,  6 } },
	{ "DT_ScriptNetData_SNDC_PLAYER_EXCLUSIVE",          { 36, 30,  8, 22, 24 } },
	{ "DT_ScriptNetData_SNDC_PLAYER_EXCLUSIVE_EXPANDED", { 36, 50,  8, 22, 24 } },
	{ "DT_ScriptNetData_SNDC_TITAN_SOUL",                { 10, 18,  4, 10,  6 } },
	{ "DT_ScriptNetData_SNDC_DEATH_BOX",                 {  5,  4, 14,  3,  3 } },
};

static void SNDCS30_ReshapeTable(uint8_t* pTable, const RemapTable_t& t, int& nReshaped)
{
	uint8_t* const pProps = *reinterpret_cast<uint8_t**>(pTable + ST_PROPS);
	const int nProps = *reinterpret_cast<int*>(pTable + ST_NPROPS);
	if (!pProps || nProps <= 0 || nProps > 4096)
		return;
	for (int i = 1; i < nProps; ++i)
	{
		uint8_t* const pArray = pProps + static_cast<uint64_t>(i) * SP_SIZE;
		if (*reinterpret_cast<int*>(pArray + SP_TYPE) != 5)
			continue;
		const char* const pszName = *reinterpret_cast<const char**>(pArray + SP_VARNAME);
		int nArray = -1;
		for (int a = 0; a < 5 && pszName; ++a)
			if (!strcmp(pszName, kArrayNames[a]))
				nArray = a;
		if (nArray < 0)
			continue;
		// The element template: the preceding prop of the same name (dt_extend's SNDC resize);
		// SendTable_Init links it as the array prop later (null until then).
		uint8_t* const pTemplate = pArray - SP_SIZE;
		const char* const pszTemplate = *reinterpret_cast<const char**>(pTemplate + SP_VARNAME);
		uint8_t* const pLinked = *reinterpret_cast<uint8_t**>(pArray + SP_ARRAYPROP);
		if (!pszTemplate || strcmp(pszTemplate, pszName) || (pLinked && pLinked != pTemplate))
		{
			Warning(eDLL_T::SERVER, "[SNDC-S30] %s.%s: element template not the preceding prop -- left alone\n", t.pszName, pszName);
			continue;
		}
		DTExtendProxyFn pfnOriginal = *reinterpret_cast<DTExtendProxyFn*>(pTemplate + 0x60); // none: raw value
		// A deep-cloned table (PLAYER_EXCLUSIVE_EXPANDED, cloned from PLAYER_EXCLUSIVE by
		// DTExtend_PostApplyS21Overrides) carries the wrapper of the prop it was cloned from.
		for (int s = 0; s < s_nArrays; ++s)
			if (pfnOriginal == SNDCS30_ProxyAt(s, std::make_integer_sequence<int, kMaxArrays>{}))
			{
				pfnOriginal = s_arrays[s].pfnOriginal;
				break;
			}
		bool bShared = false;
		for (int s = 0; s < s_nArrays && !bShared; ++s)
		{
			if (s_arrays[s].pArrayProp != pArray)
				continue;
			bShared = true;
			Warning(eDLL_T::SERVER, "[SNDC-S30] %s.%s is %s's prop -- reshaped once\n", t.pszName, pszName, s_arrays[s].pszTable);
		}
		if (bShared)
			continue;
		if (s_nArrays >= kMaxArrays)
		{
			Warning(eDLL_T::SERVER, "[SNDC-S30] more than %d arrays -- %s.%s left alone\n", kMaxArrays, t.pszName, pszName);
			continue;
		}
		const bool bExclusive = s_nExclusiveEntityShift > 0 && !strncmp(t.pszName, "DT_ScriptNetData_SNDC_PLAYER_EXCLUSIVE", 38);
		if (bExclusive && nArray == kEntityArray)
			*reinterpret_cast<int*>(pTemplate + SP_OFFSET) += s_nExclusiveEntityShift;
		RemapArray_t& a = s_arrays[s_nArrays];
		a.pszTable = t.pszName;
		a.bGrown = bExclusive && nArray == kTimeArray;
		a.pArrayProp = pArray;
		a.nArray = nArray;
		a.nS30Count = t.nS30Counts[nArray];
		a.nDediCount = *reinterpret_cast<int*>(pArray + SP_NELEMENTS);
		a.nTemplateOffset = *reinterpret_cast<int*>(pTemplate + SP_OFFSET);
		a.nStride = *reinterpret_cast<int*>(pArray + SP_ELEMSTRIDE);
		a.pfnOriginal = pfnOriginal;
		a.nTraced = 0;
		if (a.nDediCount > a.nS30Count)
			Warning(eDLL_T::SERVER, "[SNDC-S30] %s.%s: the dedi has %d slots, the S30 client %d -- vars past slot %d do not reach it\n",
				t.pszName, pszName, a.nDediCount, a.nS30Count, a.nS30Count - 1);

		*reinterpret_cast<DTExtendProxyFn*>(pTemplate + 0x60) = SNDCS30_ProxyAt(s_nArrays, std::make_integer_sequence<int, kMaxArrays>{});
		*reinterpret_cast<int*>(pArray + SP_NELEMENTS) = a.nS30Count;
		Msg(eDLL_T::SERVER, "[SNDC-S30] %s.%s: %d -> %d elements (element +%d, stride %d, type %d)%s\n", t.pszName,
			kArrayNames[nArray], a.nDediCount, a.nS30Count, a.nTemplateOffset, a.nStride, *reinterpret_cast<int*>(pTemplate + SP_TYPE),
			a.bGrown ? ", every slot backed" : "");
		++s_nArrays;
		++nReshaped;
	}
}

// The dedi's PLAYER_EXCLUSIVE time array takes the S30 client's slot count: the base
// scripts alone spend most of the stock ten, and a mode's own vars then fail to register.
static void SNDCS30_GrowPlayerExclusiveTimes(void)
{
	static bool s_bTried = false;
	if (s_bTried)
		return;
	s_bTried = true;
	static constexpr int kCanaryBytes = 8; // tail of the entity allocation
	static const char* const s_pszTable = "DT_ScriptNetData_SNDC_PLAYER_EXCLUSIVE";
	int nTimes = 0, nAllocSize = 0;
	for (const RemapTable_t& t : kTables)
		if (!strcmp(t.pszName, s_pszTable))
			nTimes = t.nS30Counts[kTimeArray];
	for (int i = 0; i < kNumSNDCSpecs; ++i)
		if (!strcmp(s_sndcSpecs[i].tableName, s_pszTable))
			nAllocSize = s_sndcSpecs[i].requiredAllocSize;
	if (nTimes > 0 && nAllocSize > 0)
		s_nExclusiveEntityShift = SNDC_GrowPlayerExclusiveTimes(nTimes, nAllocSize - kCanaryBytes);
	if (s_nExclusiveEntityShift > 0)
		SNDCAlloc_SetLimit(kDediPlayerExclusive, kTimeArray, nTimes);
	else
		Warning(eDLL_T::SERVER, "[SNDC-S30] PLAYER_EXCLUSIVE m_times stays at the dedi's stock slots\n");
}

int SNDCS30_ReshapeSendTables(void** ppTables, int nTables, bool bFinal)
{
	if (!Bridge_ClientIsS30())
		return 0;
	SNDCS30_GrowPlayerExclusiveTimes();
	int nReshaped = 0;
	std::vector<uint8_t*> seen;
	auto visit = [&](uint8_t* pTable)
	{
		if (!pTable || !DTExtend_IsSafeToRead(pTable, ST_NETTABLENAME + 8))
			return;
		for (uint8_t* p : seen)
			if (p == pTable)
				return;
		seen.push_back(pTable);
		const char* const pszName = *reinterpret_cast<const char**>(pTable + ST_NETTABLENAME);
		if (!pszName)
			return;
		for (const RemapTable_t& t : kTables)
			if (!strcmp(t.pszName, pszName))
				SNDCS30_ReshapeTable(pTable, t, nReshaped);
	};
	for (int i = 0; i < nTables; ++i)
		visit(static_cast<uint8_t*>(ppTables[i]));
	for (int i = 0; i < s_cachedSendTableCount; ++i)
		visit(reinterpret_cast<uint8_t*>(s_cachedSendTablePtrs[i]));
	// S30 calls the time array m_float32s. Renamed last: the S21 pass in between
	// (PLAYER_EXCLUSIVE_EXPANDED's layout) finds it as m_times.
	if (bFinal)
	{
		static const char* const s_pszFloat32s = "m_float32s";
		for (int i = 0; i < s_nArrays; ++i)
		{
			if (s_arrays[i].nArray != 3)
				continue;
			uint8_t* const pArray = const_cast<uint8_t*>(s_arrays[i].pArrayProp);
			*reinterpret_cast<const char**>(pArray + SP_VARNAME) = s_pszFloat32s;
			*reinterpret_cast<const char**>(pArray - SP_SIZE + SP_VARNAME) = s_pszFloat32s;
		}
	}
	Msg(eDLL_T::SERVER, "[SNDC-S30] %d script netvar arrays in the S30 client's counts (%zu tables visited)\n", nReshaped, seen.size());
	return nReshaped;
}

//-----------------------------------------------------------------------------
// The netvar table, S2C
//-----------------------------------------------------------------------------
// Frame: [u32 'NVD1'][u32 registration id][u16 total][u16 first][u8 n] then n x
// [u8 dedi category][u8 dedi type][u8 slot][u8 second slot][u8 len][name].
static constexpr int kFramePayload = 900;
static constexpr int kMaxName = 96;

struct SentTable_t
{
	const CClient* pClient;
	uint32_t nId;
};
static SentTable_t s_sent[MAX_PLAYERS];

static uint32_t SNDCS30_RegistrationId(int nCount, uint64_t nSum)
{
	return static_cast<uint32_t>(nSum ^ (nSum >> 32)) ^ static_cast<uint32_t>(nCount) * 0x9E3779B1u;
}

static bool SNDCS30_SendTable(CClient* pClient, uint32_t nId)
{
	struct Var_t
	{
		const char* pszName;
		uint8_t nCategory, nType, nSlot, nSlot2;
	};
	std::vector<Var_t> vars;
	for (const ScriptNetDataVar_t& r : ScriptNetData_GetRegisteredVars())
	{
		int nType = -1, nSlot = -1, nSlot2 = -1;
		float flMin = 0.f, flMax = 0.f;
		uint16_t nDefault = 0;
		if (r.name.empty() || r.name.size() > kMaxName
			|| !ScriptNetData_GetVarEntry(r.name.c_str(), r.nCategory, nType, nSlot, nSlot2, flMin, flMax, nDefault)
			|| nType < 0 || nType > 7 || nSlot < 0 || nSlot > 255)
			continue;
		bool bDuplicate = false;
		for (const Var_t& v : vars)
			bDuplicate |= v.nCategory == r.nCategory && !strcmp(v.pszName, r.name.c_str());
		if (!bDuplicate)
			vars.push_back({ r.name.c_str(), static_cast<uint8_t>(r.nCategory), static_cast<uint8_t>(nType),
				static_cast<uint8_t>(nSlot), static_cast<uint8_t>(nType == 5 ? nSlot2 : 0) });
	}
	if (vars.empty() || vars.size() > 0xFFFF)
		return false;

	int nFrames = 0;
	for (size_t nFirst = 0; nFirst < vars.size();)
	{
		uint8_t frame[kFramePayload + 128];
		int off = 0;
		auto put = [&](const void* p, int n)
		{
			memcpy(frame + off, p, n);
			off += n;
		};
		const uint32_t nMagic = BRIDGE_S2C_NETVARTABLE_MAGIC;
		const uint16_t nTotal = static_cast<uint16_t>(vars.size()), nFirst16 = static_cast<uint16_t>(nFirst);
		put(&nMagic, 4);
		put(&nId, 4);
		put(&nTotal, 2);
		put(&nFirst16, 2);
		const int nCountAt = off;
		uint8_t nCount = 0;
		put(&nCount, 1);
		size_t i = nFirst;
		for (; i < vars.size() && nCount < 255; ++i)
		{
			const Var_t& v = vars[i];
			const uint8_t nLen = static_cast<uint8_t>(strlen(v.pszName));
			if (off + 5 + nLen > kFramePayload)
				break;
			put(&v.nCategory, 1);
			put(&v.nType, 1);
			put(&v.nSlot, 1);
			put(&v.nSlot2, 1);
			put(&nLen, 1);
			put(v.pszName, nLen);
			++nCount;
		}
		frame[nCountAt] = nCount;

		NET_ScriptMessage msg;
		msg.InitWrite();
		msg.m_bIsTyped = false;
		msg.m_DataOut.WriteBytes(frame, off);
		if (msg.m_DataOut.IsOverflowed() || !pClient->SendNetMsgEx(&msg, false, true, false))
		{
			Warning(eDLL_T::SERVER, "[SNDC-S30] netvar table to '%s' stopped at var %zu of %zu\n", pClient->GetServerName(), nFirst, vars.size());
			return false;
		}
		nFirst = i;
		++nFrames;
	}
	Msg(eDLL_T::SERVER, "[SNDC-S30] netvar table to '%s': %zu vars in %d frames\n", pClient->GetServerName(), vars.size(), nFrames);
	return true;
}

static uint32_t SNDCS30_CurrentId(void)
{
	uint64_t nSum = 0;
	const int nCount = ScriptNetData_RegisteredSignature(&nSum);
	return nCount ? SNDCS30_RegistrationId(nCount, nSum) : 0;
}

static void SNDCS30_SendIfStale(CClient* pClient, int nSlot, uint32_t nId)
{
	if (!pClient || pClient->IsFakeClient() || !pClient->IsConnected() || !pClient->GetNetChan())
		return;
	SentTable_t& s = s_sent[nSlot];
	if (s.pClient == pClient && s.nId == nId)
		return;
	if (SNDCS30_SendTable(pClient, nId))
	{
		s.pClient = pClient;
		s.nId = nId;
	}
}

void SNDCS30_OnClientConnect(CClient* pClient)
{
	if (!Bridge_ClientIsS30() || !pClient || !g_pServer)
		return;
	const int nMax = (std::min)(g_pServer->GetMaxClients(), static_cast<int>(MAX_PLAYERS));
	for (int i = 0; i < nMax; ++i)
	{
		if (g_pServer->GetClient(i) != pClient)
			continue;
		s_sent[i] = {};
		if (const uint32_t nId = SNDCS30_CurrentId())
			SNDCS30_SendIfStale(pClient, i, nId);
		return;
	}
}

void SNDCS30_Frame(void)
{
	if (!s_nArrays || !g_pServer)
		return;
	// The dedi's registrations change on every level load; clients that stay connected
	// get the new table before their next signon finishes.
	static int s_nFrame = 0;
	if (++s_nFrame & 15)
		return;
	const uint32_t nId = SNDCS30_CurrentId();
	if (!nId)
		return;
	const int nMax = (std::min)(g_pServer->GetMaxClients(), static_cast<int>(MAX_PLAYERS));
	for (int i = 0; i < nMax; ++i)
		SNDCS30_SendIfStale(g_pServer->GetClient(i), i, nId);
}
