//=============================================================================//
//
// Purpose: spike_strip_info on the dedi. See header.
//
// The S30 client reads the grid as index x + 9 * y (x < 9, y < 5): a spike is
// at its parent's abs origin plus the local offset (no rotation), and its
// angles are the local angles in the parent's frame. No parent means both are
// world values.
//
//=============================================================================//
#include "core/stdafx.h"
#include "spike_strip_info.h"
#include "public/dt_common.h"
#include "tier1/convar.h"
#include "game/shared/dt_extend.h"
#include "game/shared/edict_dirty.h"
#include "game/shared/sdk_entity_state.h"
#include "vscript/languages/squirrel_re/include/sqvm.h"
#include "game/shared/vscript_gamedll_defs.h"
#include "vscript/languages/squirrel_re/vsquirrel.h"
#include "game/server/game_globals.h"
#include "game/server/breachable_glass.h"
#include "game/shared/weapon_script_vars.h"
#include <cmath>
#include <cstring>

static constexpr int kGridX = 9;
static constexpr int kGridY = 5;
static constexpr int kCells = kGridX * kGridY;
static constexpr int kMaxInfos = 256;
static constexpr int kMaxEdicts = 0x8000;
static constexpr float kMaxCoord = 131072.0f;

static constexpr ptrdiff_t kEntityServerClass = 0x50;
static constexpr ptrdiff_t kEntityEdict = 0x58;
static constexpr ptrdiff_t kEntityAbsOrigin = 0x450;

// Changeframe slots inside the info_target allocation; every value comes from a proxy.
static constexpr int kOffEnabled = 0x100;
static constexpr int kOffPlayersInStrip = 0x108;
static constexpr int kOffMainSpike = 0x10C;
static constexpr int kOffCreationTime = 0x110;
static constexpr int kOffParents = 0x200;
static constexpr int kOffOffsets = 0x300;
static constexpr int kOffAngles = 0x600;
static_assert(kOffParents + kCells * 4 <= kOffOffsets, "parent slots overlap");
static_assert(kOffOffsets + kCells * 12 <= kOffAngles, "offset slots overlap");
static_assert(kOffAngles + kCells * 12 <= 2784, "slots must stay inside the info_target allocation");

struct SpikeStripInfoState_t
{
	uint32_t handle;
	bool live;
	bool playersInStrip;
	uint64_t enabled;
	uint32_t mainSpike;
	float creationTime;
	uint32_t parents[kCells];
	float offsets[kCells][3];
	float angles[kCells][3];
};

static SpikeStripInfoState_t s_infos[kMaxInfos];
static int16_t s_slotOfEdict[kMaxEdicts];
static const void* s_pInfoClass = nullptr;
static DTExtendProxyFn s_pfnEHandleProxy = nullptr;

static ConVar bridge_spike_strip_info_diag("bridge_spike_strip_info_diag", "1", FCVAR_DEVELOPMENTONLY,
	"[SPIKE-INFO] first encodes and rejected native calls, rate-limited.");

static volatile LONG s_nEncodeLogs = 0;
static int s_nWarnLogs = 0;

static void SpikeStripInfo_Warn(const char* pszNative, const char* pszWhy)
{
	if (bridge_spike_strip_info_diag.GetBool() && s_nWarnLogs++ < 32)
		Warning(eDLL_T::SERVER, "[SPIKE-INFO] %s rejected: %s\n", pszNative, pszWhy);
}

static bool SpikeStripInfo_IsInfo(const void* pEnt)
{
	return pEnt && s_pInfoClass
		&& *reinterpret_cast<const void* const*>(static_cast<const uint8_t*>(pEnt) + kEntityServerClass) == s_pInfoClass;
}

static int SpikeStripInfo_Edict(const void* pEnt)
{
	const int nEdict = *reinterpret_cast<const int16_t*>(static_cast<const uint8_t*>(pEnt) + kEntityEdict);
	return (nEdict >= 0 && nEdict < kMaxEdicts) ? nEdict : -1;
}

static SpikeStripInfoState_t* SpikeStripInfo_Find(const void* pEnt)
{
	if (!pEnt)
		return nullptr;
	const int nEdict = SpikeStripInfo_Edict(pEnt);
	if (nEdict < 0 || s_slotOfEdict[nEdict] <= 0)
		return nullptr;
	SpikeStripInfoState_t& s = s_infos[s_slotOfEdict[nEdict] - 1];
	return (s.live && s.handle == SDKEntityState_GetHandle(pEnt).Raw()) ? &s : nullptr;
}

// The entity's own state, or a fresh one; a slot whose entity is gone is reused.
static SpikeStripInfoState_t* SpikeStripInfo_Acquire(const void* pEnt)
{
	if (SpikeStripInfoState_t* const s = SpikeStripInfo_Find(pEnt))
		return s;
	const int nEdict = SpikeStripInfo_Edict(pEnt);
	if (nEdict < 0)
		return nullptr;
	for (int i = 0; i < kMaxInfos; ++i)
	{
		SpikeStripInfoState_t& s = s_infos[i];
		if (s.live && SDKEntityState_Resolve(SDKEntityHandle(s.handle), ESide::Server))
			continue;
		memset(&s, 0, sizeof(s));
		s.handle = SDKEntityState_GetHandle(pEnt).Raw();
		s.mainSpike = INVALID_EHANDLE_INDEX;
		for (uint32_t& h : s.parents)
			h = INVALID_EHANDLE_INDEX;
		s.live = true;
		s_slotOfEdict[nEdict] = static_cast<int16_t>(i + 1);
		return &s;
	}
	return nullptr;
}

void SpikeStripInfo_LevelShutdown(void)
{
	memset(s_infos, 0, sizeof(s_infos));
	memset(s_slotOfEdict, 0, sizeof(s_slotOfEdict));
}

//-----------------------------------------------------------------------------
// Send proxies
//-----------------------------------------------------------------------------
static int SpikeStripInfo_PropOffset(const void* pProp)
{
	return *reinterpret_cast<const int*>(static_cast<const uint8_t*>(pProp) + SP_OFFSET) & 0xFFFFF;
}

static void SpikeStripInfo_EncodeDiag(const void* pStruct, const SpikeStripInfoState_t* s)
{
	if (bridge_spike_strip_info_diag.GetBool() && InterlockedIncrement(&s_nEncodeLogs) <= 4)
		Msg(eDLL_T::SERVER, "[SPIKE-INFO] encode info=%p state=%d enabled=0x%llx\n",
			pStruct, s ? 1 : 0, s ? static_cast<unsigned long long>(s->enabled) : 0ull);
}

static void __fastcall SpikeStripInfo_EnabledProxy(void* /*pProp*/, void* pStruct,
	void* /*pData*/, void* pOut, int /*iElement*/, int /*objectID*/)
{
	if (!pOut)
		return;
	memset(pOut, 0, 24);
	const SpikeStripInfoState_t* const s = SpikeStripInfo_Find(pStruct);
	SpikeStripInfo_EncodeDiag(pStruct, s);
	if (s)
		*static_cast<uint64_t*>(pOut) = s->enabled;
}

static void __fastcall SpikeStripInfo_PlayersProxy(void* /*pProp*/, void* pStruct,
	void* /*pData*/, void* pOut, int /*iElement*/, int /*objectID*/)
{
	if (!pOut)
		return;
	memset(pOut, 0, 24);
	const SpikeStripInfoState_t* const s = SpikeStripInfo_Find(pStruct);
	if (s)
		*static_cast<int*>(pOut) = s->playersInStrip ? 1 : 0;
}

static void __fastcall SpikeStripInfo_TimeProxy(void* /*pProp*/, void* pStruct,
	void* /*pData*/, void* pOut, int /*iElement*/, int /*objectID*/)
{
	if (!pOut)
		return;
	memset(pOut, 0, 24);
	const SpikeStripInfoState_t* const s = SpikeStripInfo_Find(pStruct);
	if (s)
		*static_cast<float*>(pOut) = s->creationTime;
}

// Handles go through the native EHandle proxy, so the wire packing is the dedi's own.
static void __fastcall SpikeStripInfo_HandleProxy(void* pProp, void* pStruct,
	void* /*pData*/, void* pOut, int iElement, int objectID)
{
	if (!pOut)
		return;
	const SpikeStripInfoState_t* const s = SpikeStripInfo_Find(pStruct);
	uint32_t handle = INVALID_EHANDLE_INDEX;
	if (s)
	{
		const int off = SpikeStripInfo_PropOffset(pProp);
		if (off == kOffMainSpike)
			handle = s->mainSpike;
		else if (off >= kOffParents && off < kOffParents + kCells * 4)
			handle = s->parents[(off - kOffParents) / 4];
	}
	s_pfnEHandleProxy(pProp, pStruct, &handle, pOut, iElement, objectID);
}

static void __fastcall SpikeStripInfo_VectorProxy(void* pProp, void* pStruct,
	void* /*pData*/, void* pOut, int /*iElement*/, int /*objectID*/)
{
	if (!pOut)
		return;
	memset(pOut, 0, 24);
	const SpikeStripInfoState_t* const s = SpikeStripInfo_Find(pStruct);
	if (!s)
		return;
	const int off = SpikeStripInfo_PropOffset(pProp);
	if (off >= kOffOffsets && off < kOffOffsets + kCells * 12)
		memcpy(pOut, s->offsets[(off - kOffOffsets) / 12], 12);
	else if (off >= kOffAngles && off < kOffAngles + kCells * 12)
		memcpy(pOut, s->angles[(off - kOffAngles) / 12], 12);
}

static void* __fastcall SpikeStripInfo_TableProxy(const void* /*pProp*/, const void* pStruct,
	const void* /*pData*/, void* /*pRecipients*/, int /*objectID*/)
{
	return const_cast<void*>(pStruct);
}

//-----------------------------------------------------------------------------
// Send table: flat, seven props, S30 names and order
//-----------------------------------------------------------------------------
static char s_elemNames[kCells][8];

static const uint8_t* SpikeStripInfo_FindProp(const uint8_t* table, const char* name, int depth = 0)
{
	if (!table || depth > 32)
		return nullptr;
	const uint8_t* const props = *reinterpret_cast<const uint8_t* const*>(table + ST_PROPS);
	const int nProps = *reinterpret_cast<const int*>(table + ST_NPROPS);
	if (!props || nProps <= 0 || nProps > 4096)
		return nullptr;
	for (int i = 0; i < nProps; ++i)
	{
		const uint8_t* const p = props + static_cast<size_t>(i) * SP_SIZE;
		const char* const var = *reinterpret_cast<const char* const*>(p + SP_VARNAME);
		if (var && strcmp(var, name) == 0 && *reinterpret_cast<const int*>(p + SP_TYPE) != static_cast<int>(SendPropType::DPT_DataTable))
			return p;
	}
	for (int i = 0; i < nProps; ++i)
	{
		const uint8_t* const p = props + static_cast<size_t>(i) * SP_SIZE;
		if (*reinterpret_cast<const int*>(p + SP_TYPE) == static_cast<int>(SendPropType::DPT_DataTable))
		{
			if (const uint8_t* const found = SpikeStripInfo_FindProp(
				*reinterpret_cast<const uint8_t* const*>(p + SP_CHILDTABLE), name, depth + 1))
				return found;
		}
	}
	return nullptr;
}

static void SpikeStripInfo_InitScalar(uint8_t* dst, const uint8_t* donor, const char* name, SendPropType type,
	int nBits, int flags, int offset, int size, DTExtendProxyFn proxy)
{
	memcpy(dst, donor, SP_SIZE);
	*reinterpret_cast<int*>(dst + SP_TYPE) = static_cast<int>(type);
	if (nBits >= 0)
		*reinterpret_cast<int*>(dst + SP_NBITS) = nBits;
	if (flags >= 0)
		*reinterpret_cast<int*>(dst + SP_FLAGS) = flags;
	*reinterpret_cast<int*>(dst + SP_NELEMENTS) = 1;
	*reinterpret_cast<int*>(dst + SP_OFFSET) = offset;
	*reinterpret_cast<int*>(dst + SP_SIZEOFVAR) = size;
	*reinterpret_cast<const char**>(dst + SP_VARNAME) = name;
	*reinterpret_cast<uint8_t*>(dst + SP_PRIORITY) = 128;
	*reinterpret_cast<uintptr_t*>(dst + SP_CHILDTABLE) = 0;
	*reinterpret_cast<uintptr_t*>(dst + 0x60) = reinterpret_cast<uintptr_t>(proxy);
}

static bool SpikeStripInfo_InitArray(uint8_t* dst, const uint8_t* arrDonor, ClonePool& pool, const char* name,
	const uint8_t* elemDonor, SendPropType type, int nBits, int flags, int base, int stride, DTExtendProxyFn proxy)
{
	uint8_t* const child = static_cast<uint8_t*>(pool.alloc(NR_SENDTABLE_SIZE));
	uint8_t* const elems = static_cast<uint8_t*>(pool.alloc(static_cast<size_t>(kCells) * SP_SIZE));
	const uint8_t* const donorChild = *reinterpret_cast<const uint8_t* const*>(arrDonor + SP_CHILDTABLE);
	if (!child || !elems || !donorChild)
		return false;

	memcpy(child, donorChild, NR_SENDTABLE_SIZE);
	for (int e = 0; e < kCells; ++e)
	{
		SpikeStripInfo_InitScalar(elems + static_cast<size_t>(e) * SP_SIZE, elemDonor, s_elemNames[e], type, nBits, flags,
			base + e * stride, stride, proxy);
	}
	*reinterpret_cast<uint8_t**>(child + ST_PROPS) = elems;
	*reinterpret_cast<int*>(child + ST_NPROPS) = kCells;
	*reinterpret_cast<const char**>(child + ST_NETTABLENAME) = name;
	*reinterpret_cast<uintptr_t*>(child + 0x4C0) = 0;
	*reinterpret_cast<uintptr_t*>(child + 0x508) = 0;

	memcpy(dst, arrDonor, SP_SIZE);
	*reinterpret_cast<const char**>(dst + SP_VARNAME) = name;
	*reinterpret_cast<int*>(dst + SP_OFFSET) = 0;
	*reinterpret_cast<int*>(dst + SP_NELEMENTS) = 1;
	*reinterpret_cast<uint8_t*>(dst + SP_PRIORITY) = 128;
	*reinterpret_cast<uintptr_t*>(dst + SP_CHILDTABLE) = reinterpret_cast<uintptr_t>(child);
	*reinterpret_cast<int*>(dst + SP_FLAGS) |= 0x100;
	*reinterpret_cast<uintptr_t*>(dst + SP_DATATABLEPROXY) = reinterpret_cast<uintptr_t>(&SpikeStripInfo_TableProxy);
	return true;
}

bool SpikeStripInfo_BuildWrapper(uint8_t* wrapperRoot, uint8_t* parentWrapper, ClonePool& pool,
	void** tables, int count, const void* pServerClass)
{
	if (!wrapperRoot || !parentWrapper || !pServerClass)
		return false;

	for (int e = 0; e < kCells; ++e)
		snprintf(s_elemNames[e], sizeof(s_elemNames[e]), "[%04d]", e);

	const uint8_t* const baseEntity = DTExtend_FindTableByName("DT_BaseEntity");
	const uint8_t* const ehandleDonor = baseEntity ? SpikeStripInfo_FindProp(baseEntity, "m_hOwnerEntity") : nullptr;
	const uint8_t* const intDonor = DTExtend_FindCleanTemplateProp(static_cast<int>(SendPropType::DPT_Int));
	const uint8_t* const int64Donor = DTExtend_FindCleanTemplateProp(static_cast<int>(SendPropType::DPT_Int64));
	const uint8_t* const timeDonor = DTExtend_FindCleanTemplateProp(static_cast<int>(SendPropType::DPT_Time));
	const uint8_t* const vectorDonor = DTExtend_FindCleanTemplateProp(static_cast<int>(SendPropType::DPT_Vector));
	const uint8_t* const arrDonor = BreachableGlass_FindInlineArrayDonor(tables, count);
	s_pfnEHandleProxy = ehandleDonor ? *reinterpret_cast<const DTExtendProxyFn*>(ehandleDonor + 0x60) : nullptr;
	if (!ehandleDonor || !s_pfnEHandleProxy || !intDonor || !int64Donor || !timeDonor || !vectorDonor || !arrDonor)
	{
		Warning(eDLL_T::SERVER, "[SPIKE-INFO] donors missing (ehandle %p int %p int64 %p time %p vector %p array %p)\n",
			ehandleDonor, intDonor, int64Donor, timeDonor, vectorDonor, arrDonor);
		return false;
	}

	constexpr int kPropCount = 7;
	uint8_t* const props = static_cast<uint8_t*>(pool.alloc(kPropCount * SP_SIZE));
	if (!props)
		return false;

	// SPROP_UNSIGNED (0x1), SPROP_NOSCALE (0x4).
	SpikeStripInfo_InitScalar(props + 0 * SP_SIZE, int64Donor, "m_enabledLocations", SendPropType::DPT_Int64,
		64, 0x1, kOffEnabled, 8, &SpikeStripInfo_EnabledProxy);
	SpikeStripInfo_InitScalar(props + 1 * SP_SIZE, intDonor, "m_arePlayersInStrip", SendPropType::DPT_Int,
		1, 0x1, kOffPlayersInStrip, 1, &SpikeStripInfo_PlayersProxy);
	SpikeStripInfo_InitScalar(props + 2 * SP_SIZE, ehandleDonor, "m_mainSpike", SendPropType::DPT_Int,
		-1, -1, kOffMainSpike, 4, &SpikeStripInfo_HandleProxy);
	SpikeStripInfo_InitScalar(props + 3 * SP_SIZE, timeDonor, "m_mainSpikeCreationTime", SendPropType::DPT_Time,
		-1, -1, kOffCreationTime, 4, &SpikeStripInfo_TimeProxy);
	if (!SpikeStripInfo_InitArray(props + 4 * SP_SIZE, arrDonor, pool, "m_spikeParents", ehandleDonor,
			SendPropType::DPT_Int, -1, -1, kOffParents, 4, &SpikeStripInfo_HandleProxy)
		|| !SpikeStripInfo_InitArray(props + 5 * SP_SIZE, arrDonor, pool, "m_spikeLocalOffsets", vectorDonor,
			SendPropType::DPT_Vector, 0, 0x4, kOffOffsets, 12, &SpikeStripInfo_VectorProxy)
		|| !SpikeStripInfo_InitArray(props + 6 * SP_SIZE, arrDonor, pool, "m_spikeLocalAngles", vectorDonor,
			SendPropType::DPT_Vector, 0, 0x4, kOffAngles, 12, &SpikeStripInfo_VectorProxy))
	{
		Warning(eDLL_T::SERVER, "[SPIKE-INFO] array build failed\n");
		return false;
	}

	memcpy(wrapperRoot, parentWrapper, NR_SENDTABLE_SIZE);
	*reinterpret_cast<uint8_t**>(wrapperRoot + ST_PROPS) = props;
	*reinterpret_cast<int*>(wrapperRoot + ST_NPROPS) = kPropCount;
	*reinterpret_cast<const char**>(wrapperRoot + ST_NETTABLENAME) = "DT_SpikeStripInfo";
	*reinterpret_cast<uintptr_t*>(wrapperRoot + 0x4C0) = 0;
	*reinterpret_cast<uintptr_t*>(wrapperRoot + 0x508) = 0;
	DTExtend_FixParentTablesInTree(wrapperRoot);

	s_pInfoClass = pServerClass;
	Msg(eDLL_T::SERVER, "[SPIKE-INFO] DT_SpikeStripInfo built flat: %d props, %d grid cells\n", kPropCount, kCells);
	return true;
}

//-----------------------------------------------------------------------------
// Script natives
//-----------------------------------------------------------------------------
static void* SpikeStripInfo_This(HSQUIRRELVM v, const char* pszNative)
{
	SQEntity ent = nullptr;
	if (!v_sq_getentity(v, &ent) || !ent)
		return nullptr;
	if (!SpikeStripInfo_IsInfo(ent))
	{
		SpikeStripInfo_Warn(pszNative, "not a spike_strip_info, or before DispatchSpawn");
		return nullptr;
	}
	return ent;
}

static void* SpikeStripInfo_EntityArg(HSQUIRRELVM v, SQInteger idx)
{
	const SQObjectPtr& o = stack_get(v, idx);
	if (o._type != OT_ENTITY || !o._unVal.pInstance)
		return nullptr;
	void* const pEnt = *reinterpret_cast<void**>(reinterpret_cast<uintptr_t>(o._unVal.pInstance) + 0x50);
	if (!pEnt || SDKEntityState_Resolve(SDKEntityState_GetHandle(pEnt), ESide::Server) != pEnt)
		return nullptr;
	return pEnt;
}

static bool SpikeStripInfo_ReadCell(HSQUIRRELVM v, int* pCell)
{
	SQInteger x = 0, y = 0;
	if (SQ_FAILED(sq_getinteger(v, 2, &x)) || SQ_FAILED(sq_getinteger(v, 3, &y)))
		return false;
	if (x < 0 || x >= kGridX || y < 0 || y >= kGridY)
	{
		*pCell = -1;
		return true;
	}
	*pCell = static_cast<int>(x + kGridX * y);
	return true;
}

static bool SpikeStripInfo_ReadVector(HSQUIRRELVM v, SQInteger idx, float* out)
{
	const SQVector3D* pVec = nullptr;
	if (SQ_FAILED(sq_getvector(v, idx, &pVec)) || !pVec)
		return false;
	const float in[3] = { pVec->x, pVec->y, pVec->z };
	for (int i = 0; i < 3; ++i)
	{
		if (!std::isfinite(in[i]) || fabsf(in[i]) > kMaxCoord)
			return false;
		out[i] = in[i];
	}
	return true;
}

// info.SetMainSpike( entity mainSpike, float creationTime )
static SQRESULT Script_SpikeStripInfo_SetMainSpike(HSQUIRRELVM v)
{
	void* const ent = SpikeStripInfo_This(v, "SetMainSpike");
	SQFloat flTime = 0.0f;
	if (SQ_FAILED(sq_getfloat(v, 3, &flTime)))
		return SQ_ERROR;
	if (!ent)
		SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
	void* const pSpike = SpikeStripInfo_EntityArg(v, 2);
	if (!pSpike || !std::isfinite(flTime) || flTime < 0.0f)
	{
		SpikeStripInfo_Warn("SetMainSpike", "invalid main spike or creation time");
		SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
	}
	SpikeStripInfoState_t* const s = SpikeStripInfo_Acquire(ent);
	if (!s)
	{
		SpikeStripInfo_Warn("SetMainSpike", "no free spike strip slot");
		SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
	}
	s->mainSpike = SDKEntityState_GetHandle(pSpike).Raw();
	s->creationTime = flTime;
	MarkEntityEdictDirty(ent);
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

// info.SetSpike( int x, int y, entity ornull spikeParent, vector localOffset, vector localAngles )
static SQRESULT Script_SpikeStripInfo_SetSpike(HSQUIRRELVM v)
{
	void* const ent = SpikeStripInfo_This(v, "SetSpike");
	int cell = -1;
	if (!SpikeStripInfo_ReadCell(v, &cell))
		return SQ_ERROR;
	float offset[3], angles[3];
	const bool bVectors = SpikeStripInfo_ReadVector(v, 5, offset) && SpikeStripInfo_ReadVector(v, 6, angles);
	if (!ent)
		SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
	if (cell < 0 || !bVectors)
	{
		SpikeStripInfo_Warn("SetSpike", "cell out of the 9 x 5 grid or vector not finite");
		SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
	}
	SpikeStripInfoState_t* const s = SpikeStripInfo_Acquire(ent);
	if (!s)
	{
		SpikeStripInfo_Warn("SetSpike", "no free spike strip slot");
		SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
	}
	void* const pParent = SpikeStripInfo_EntityArg(v, 4);
	s->parents[cell] = pParent ? SDKEntityState_GetHandle(pParent).Raw() : INVALID_EHANDLE_INDEX;
	memcpy(s->offsets[cell], offset, sizeof(offset));
	memcpy(s->angles[cell], angles, sizeof(angles));
	s->enabled |= 1ull << cell;
	MarkEntityEdictDirty(ent);
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

// info.SetSpikeEnabled( int x, int y, bool enabled )
static SQRESULT Script_SpikeStripInfo_SetSpikeEnabled(HSQUIRRELVM v)
{
	void* const ent = SpikeStripInfo_This(v, "SetSpikeEnabled");
	int cell = -1;
	SQBool bEnabled = SQFalse;
	if (!SpikeStripInfo_ReadCell(v, &cell) || SQ_FAILED(sq_getbool(v, 4, &bEnabled)))
		return SQ_ERROR;
	SpikeStripInfoState_t* const s = ent ? SpikeStripInfo_Find(ent) : nullptr;
	if (!s || cell < 0)
	{
		if (ent)
			SpikeStripInfo_Warn("SetSpikeEnabled", "cell out of the grid or no state yet");
		SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
	}
	if (bEnabled)
		s->enabled |= 1ull << cell;
	else
		s->enabled &= ~(1ull << cell);
	MarkEntityEdictDirty(ent);
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

// info.SetArePlayersInStrip( bool )
static SQRESULT Script_SpikeStripInfo_SetArePlayersInStrip(HSQUIRRELVM v)
{
	void* const ent = SpikeStripInfo_This(v, "SetArePlayersInStrip");
	SQBool bIn = SQFalse;
	if (SQ_FAILED(sq_getbool(v, 2, &bIn)))
		return SQ_ERROR;
	SpikeStripInfoState_t* const s = ent ? SpikeStripInfo_Acquire(ent) : nullptr;
	if (s && s->playersInStrip != (bIn != SQFalse))
	{
		s->playersInStrip = bIn != SQFalse;
		MarkEntityEdictDirty(ent);
	}
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT Script_SpikeStripInfo_GetSpikeEnabled(HSQUIRRELVM v)
{
	void* const ent = SpikeStripInfo_This(v, "GetSpikeEnabled");
	int cell = -1;
	if (!SpikeStripInfo_ReadCell(v, &cell))
		return SQ_ERROR;
	const SpikeStripInfoState_t* const s = ent ? SpikeStripInfo_Find(ent) : nullptr;
	sq_pushbool(v, (s && cell >= 0 && (s->enabled >> cell) & 1ull) ? SQTrue : SQFalse);
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static void SpikeStripInfo_PushHandle(HSQUIRRELVM v, uint32_t handle)
{
	void* const pEnt = SDKEntityState_Resolve(SDKEntityHandle(handle), ESide::Server);
	if (pEnt && v_CSquirrelVM_PushEntity_Server)
		v_CSquirrelVM_PushEntity_Server(v, pEnt);
	else
		sq_pushnull(v);
}

static SQRESULT Script_SpikeStripInfo_GetSpikeParent(HSQUIRRELVM v)
{
	void* const ent = SpikeStripInfo_This(v, "GetSpikeParent");
	int cell = -1;
	if (!SpikeStripInfo_ReadCell(v, &cell))
		return SQ_ERROR;
	const SpikeStripInfoState_t* const s = ent ? SpikeStripInfo_Find(ent) : nullptr;
	SpikeStripInfo_PushHandle(v, (s && cell >= 0) ? s->parents[cell] : INVALID_EHANDLE_INDEX);
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

// Parent abs origin plus the local offset, as the client places a spike.
static SQRESULT Script_SpikeStripInfo_GetSpikeAbsPosition(HSQUIRRELVM v)
{
	void* const ent = SpikeStripInfo_This(v, "GetSpikeAbsPosition");
	int cell = -1;
	if (!SpikeStripInfo_ReadCell(v, &cell))
		return SQ_ERROR;
	SQVector3D result = { 0.0f, 0.0f, 0.0f };
	const SpikeStripInfoState_t* const s = ent ? SpikeStripInfo_Find(ent) : nullptr;
	if (s && cell >= 0)
	{
		result.x = s->offsets[cell][0];
		result.y = s->offsets[cell][1];
		result.z = s->offsets[cell][2];
		const uint8_t* const pParent = static_cast<const uint8_t*>(
			SDKEntityState_Resolve(SDKEntityHandle(s->parents[cell]), ESide::Server));
		if (pParent)
		{
			const float* const origin = reinterpret_cast<const float*>(pParent + kEntityAbsOrigin);
			result.x += origin[0];
			result.y += origin[1];
			result.z += origin[2];
		}
	}
	sq_pushvector(v, &result);
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT Script_SpikeStripInfo_GetMainSpike(HSQUIRRELVM v)
{
	void* const ent = SpikeStripInfo_This(v, "GetMainSpike");
	const SpikeStripInfoState_t* const s = ent ? SpikeStripInfo_Find(ent) : nullptr;
	SpikeStripInfo_PushHandle(v, s ? s->mainSpike : INVALID_EHANDLE_INDEX);
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT Script_SpikeStripInfo_GetMainSpikeCreationTime(HSQUIRRELVM v)
{
	void* const ent = SpikeStripInfo_This(v, "GetMainSpikeCreationTime");
	const SpikeStripInfoState_t* const s = ent ? SpikeStripInfo_Find(ent) : nullptr;
	sq_pushfloat(v, s ? s->creationTime : 0.0f);
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT Script_SpikeStripInfo_GetArePlayersInStrip(HSQUIRRELVM v)
{
	void* const ent = SpikeStripInfo_This(v, "GetArePlayersInStrip");
	const SpikeStripInfoState_t* const s = ent ? SpikeStripInfo_Find(ent) : nullptr;
	sq_pushbool(v, (s && s->playersInStrip) ? SQTrue : SQFalse);
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

void SpikeStripInfo_RegisterScriptFunctions(ScriptClassDescriptor_t* entityStruct)
{
	if (!entityStruct)
		return;

	const auto add = [entityStruct](const char* name, const char* scriptName, const char* help,
		const char* ret, const char* params, ScriptFunctionBindingStorageType_t fn)
	{
		entityStruct->AddFunction(name, scriptName, help, ret, params, false, fn);
	};

	add("SetMainSpike", "Script_SpikeStripInfo_SetMainSpike", "spike_strip_info: core spike and its creation time.",
		"void", "entity mainSpike, float creationTime", Script_SpikeStripInfo_SetMainSpike);
	add("SetSpike", "Script_SpikeStripInfo_SetSpike",
		"spike_strip_info: enables grid cell x (0-8), y (0-4) at parent origin + offset, angles in the parent frame.",
		"void", "int x, int y, entity ornull spikeParent, vector localOffset, vector localAngles", Script_SpikeStripInfo_SetSpike);
	add("SetSpikeEnabled", "Script_SpikeStripInfo_SetSpikeEnabled", "spike_strip_info: toggles a grid cell.",
		"void", "int x, int y, bool enabled", Script_SpikeStripInfo_SetSpikeEnabled);
	add("SetArePlayersInStrip", "Script_SpikeStripInfo_SetArePlayersInStrip", "spike_strip_info: enemies inside the strip.",
		"void", "bool inStrip", Script_SpikeStripInfo_SetArePlayersInStrip);
	add("GetSpikeEnabled", "Script_SpikeStripInfo_GetSpikeEnabled", "spike_strip_info: true if the grid cell has a spike.",
		"bool", "int x, int y", Script_SpikeStripInfo_GetSpikeEnabled);
	add("GetSpikeParent", "Script_SpikeStripInfo_GetSpikeParent", "spike_strip_info: the grid cell's parent, or null.",
		"entity", "int x, int y", Script_SpikeStripInfo_GetSpikeParent);
	add("GetSpikeAbsPosition", "Script_SpikeStripInfo_GetSpikeAbsPosition", "spike_strip_info: world position of a grid cell.",
		"vector", "int x, int y", Script_SpikeStripInfo_GetSpikeAbsPosition);
	add("GetMainSpike", "Script_SpikeStripInfo_GetMainSpike", "spike_strip_info: the core spike.",
		"entity", "", Script_SpikeStripInfo_GetMainSpike);
	add("GetMainSpikeCreationTime", "Script_SpikeStripInfo_GetMainSpikeCreationTime", "spike_strip_info: core spike creation time.",
		"float", "", Script_SpikeStripInfo_GetMainSpikeCreationTime);
	add("GetArePlayersInStrip", "Script_SpikeStripInfo_GetArePlayersInStrip", "spike_strip_info: enemies inside the strip.",
		"bool", "", Script_SpikeStripInfo_GetArePlayersInStrip);
}
