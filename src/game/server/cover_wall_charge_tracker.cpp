//=============================================================================//
//
// Purpose: prop_cover_wall_charge_tracker on the dedi. See header.
//
//=============================================================================//
#include "core/stdafx.h"
#include "cover_wall_charge_tracker.h"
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
#include <cmath>
#include <cstring>

static constexpr ptrdiff_t kEntityServerClass = 0x50;
static constexpr ptrdiff_t kEntityEdict = 0x58;
static constexpr int kMaxTrackers = 256;
static constexpr int kMaxEdicts = 0x8000;

// Changeframe slots inside the prop_dynamic allocation; the values come from the proxy.
static constexpr int kOffFrac = 0x100;

struct ChargeTrackerState_t
{
	uint32_t handle;
	bool live;
	float frac[COVER_WALL_CHARGE_SLOTS];
};

static ChargeTrackerState_t s_trackers[kMaxTrackers];
static int16_t s_slotOfEdict[kMaxEdicts];
static const void* s_pTrackerClass = nullptr;
static int s_nWarnLogs = 0;
static volatile LONG s_nEncodeLogs = 0;

static ConVar bridge_cover_wall_charge_diag("bridge_cover_wall_charge_diag", "1", FCVAR_DEVELOPMENTONLY,
	"[WALL-CHARGE] build result, first encodes and rejected native calls, rate-limited.");

static bool CoverWallChargeTracker_Is(const void* pEnt)
{
	return pEnt && s_pTrackerClass
		&& *reinterpret_cast<const void* const*>(static_cast<const uint8_t*>(pEnt) + kEntityServerClass) == s_pTrackerClass;
}

static int CoverWallChargeTracker_Edict(const void* pEnt)
{
	const int nEdict = *reinterpret_cast<const int16_t*>(static_cast<const uint8_t*>(pEnt) + kEntityEdict);
	return (nEdict >= 0 && nEdict < kMaxEdicts) ? nEdict : -1;
}

static ChargeTrackerState_t* CoverWallChargeTracker_Find(const void* pEnt)
{
	if (!pEnt)
		return nullptr;
	const int nEdict = CoverWallChargeTracker_Edict(pEnt);
	if (nEdict < 0 || s_slotOfEdict[nEdict] <= 0)
		return nullptr;
	ChargeTrackerState_t& s = s_trackers[s_slotOfEdict[nEdict] - 1];
	return (s.live && s.handle == SDKEntityState_GetHandle(pEnt).Raw()) ? &s : nullptr;
}

static ChargeTrackerState_t* CoverWallChargeTracker_Acquire(const void* pEnt)
{
	if (ChargeTrackerState_t* const s = CoverWallChargeTracker_Find(pEnt))
		return s;
	const int nEdict = CoverWallChargeTracker_Edict(pEnt);
	if (nEdict < 0)
		return nullptr;
	for (int i = 0; i < kMaxTrackers; ++i)
	{
		ChargeTrackerState_t& s = s_trackers[i];
		if (s.live && SDKEntityState_Resolve(SDKEntityHandle(s.handle), ESide::Server))
			continue;
		memset(&s, 0, sizeof(s));
		s.handle = SDKEntityState_GetHandle(pEnt).Raw();
		s.live = true;
		s_slotOfEdict[nEdict] = static_cast<int16_t>(i + 1);
		return &s;
	}
	return nullptr;
}

void CoverWallChargeTracker_LevelShutdown(void)
{
	memset(s_trackers, 0, sizeof(s_trackers));
	memset(s_slotOfEdict, 0, sizeof(s_slotOfEdict));
}

//-----------------------------------------------------------------------------
// Send table
//-----------------------------------------------------------------------------
static void __fastcall CoverWallChargeTracker_FracProxy(void* pProp, void* pStruct,
	void* /*pData*/, void* pOut, int /*iElement*/, int /*objectID*/)
{
	if (!pOut)
		return;
	memset(pOut, 0, 24);
	const ChargeTrackerState_t* const s = CoverWallChargeTracker_Find(pStruct);
	if (bridge_cover_wall_charge_diag.GetBool() && InterlockedIncrement(&s_nEncodeLogs) <= 4)
		Msg(eDLL_T::SERVER, "[WALL-CHARGE] encode tracker=%p state=%d\n", pStruct, s ? 1 : 0);
	if (!s)
		return;
	const int slot = ((*reinterpret_cast<const int*>(static_cast<const uint8_t*>(pProp) + SP_OFFSET) & 0xFFFFF) - kOffFrac) / 4;
	if (slot >= 0 && slot < COVER_WALL_CHARGE_SLOTS)
		*static_cast<float*>(pOut) = s->frac[slot];
}

static void* __fastcall CoverWallChargeTracker_TableProxy(const void* /*pProp*/, const void* pStruct,
	const void* /*pData*/, void* /*pRecipients*/, int /*objectID*/)
{
	return const_cast<void*>(pStruct);
}

static void CoverWallChargeTracker_InitDataTable(uint8_t* dst, const uint8_t* dataTableTemplate, const char* name,
	uint8_t* child)
{
	if (dataTableTemplate)
		memcpy(dst, dataTableTemplate, SP_SIZE);
	else
		memset(dst, 0, SP_SIZE);
	*reinterpret_cast<int*>(dst + SP_TYPE) = static_cast<int>(SendPropType::DPT_DataTable);
	*reinterpret_cast<const char**>(dst + SP_VARNAME) = name;
	*reinterpret_cast<int*>(dst + SP_NELEMENTS) = 1;
	*reinterpret_cast<int*>(dst + SP_OFFSET) = 0;
	*reinterpret_cast<uint8_t*>(dst + SP_PRIORITY) = 128;
	*reinterpret_cast<uintptr_t*>(dst + SP_CHILDTABLE) = reinterpret_cast<uintptr_t>(child);
}

bool CoverWallChargeTracker_BuildWrapper(uint8_t* wrapperRoot, uint8_t* parentWrapper, ClonePool& pool,
	void** tables, int count, const void* pServerClass)
{
	if (!wrapperRoot || !parentWrapper || !pServerClass)
		return false;

	static const char* const kElemNames[COVER_WALL_CHARGE_SLOTS] = {
		"[0000]", "[0001]", "[0002]", "[0003]", "[0004]", "[0005]",
	};

	const uint8_t* const dataTableTemplate = DTExtend_FindPropTemplateInTree(
		parentWrapper, static_cast<int>(SendPropType::DPT_DataTable));
	const uint8_t* const floatDonor = DTExtend_FindCleanTemplateProp(static_cast<int>(SendPropType::DPT_Float));
	const uint8_t* const arrDonor = BreachableGlass_FindInlineArrayDonor(tables, count);
	const uint8_t* const donorChild = arrDonor ? *reinterpret_cast<const uint8_t* const*>(arrDonor + SP_CHILDTABLE) : nullptr;
	if (!dataTableTemplate || !floatDonor || !donorChild)
	{
		Warning(eDLL_T::SERVER, "[WALL-CHARGE] donors missing (datatable %p float %p array %p) -- DT_CoverWallChargeTracker not built\n",
			dataTableTemplate, floatDonor, arrDonor);
		return false;
	}

	uint8_t* const fracProps = static_cast<uint8_t*>(pool.alloc(COVER_WALL_CHARGE_SLOTS * SP_SIZE));
	uint8_t* const fracTable = static_cast<uint8_t*>(pool.alloc(NR_SENDTABLE_SIZE));
	uint8_t* const rootProps = static_cast<uint8_t*>(pool.alloc(2 * SP_SIZE));
	uint8_t* const perTeamTable = DTExtend_AllocSyntheticTable("DT_PerTeamNetworkedProp", 1);
	if (!fracProps || !fracTable || !rootProps || !perTeamTable)
		return false;

	// SPROP_NOSCALE (0x4). Absolute element offsets: the inline array resolves on the entity.
	for (int i = 0; i < COVER_WALL_CHARGE_SLOTS; ++i)
	{
		uint8_t* const dst = fracProps + static_cast<size_t>(i) * SP_SIZE;
		memcpy(dst, floatDonor, SP_SIZE);
		*reinterpret_cast<int*>(dst + SP_TYPE) = static_cast<int>(SendPropType::DPT_Float);
		*reinterpret_cast<int*>(dst + SP_NBITS) = 0;
		*reinterpret_cast<int*>(dst + SP_FLAGS) = 0x4;
		*reinterpret_cast<int*>(dst + SP_NELEMENTS) = 1;
		*reinterpret_cast<int*>(dst + SP_OFFSET) = kOffFrac + i * static_cast<int>(sizeof(float));
		*reinterpret_cast<int*>(dst + SP_SIZEOFVAR) = static_cast<int>(sizeof(float));
		*reinterpret_cast<const char**>(dst + SP_VARNAME) = kElemNames[i];
		*reinterpret_cast<uint8_t*>(dst + SP_PRIORITY) = 128;
		*reinterpret_cast<uintptr_t*>(dst + SP_CHILDTABLE) = 0;
		*reinterpret_cast<uintptr_t*>(dst + 0x60) = reinterpret_cast<uintptr_t>(&CoverWallChargeTracker_FracProxy);
	}
	memcpy(fracTable, donorChild, NR_SENDTABLE_SIZE);
	*reinterpret_cast<uint8_t**>(fracTable + ST_PROPS) = fracProps;
	*reinterpret_cast<int*>(fracTable + ST_NPROPS) = COVER_WALL_CHARGE_SLOTS;
	*reinterpret_cast<const char**>(fracTable + ST_NETTABLENAME) = "m_chargeFrac";
	*reinterpret_cast<uintptr_t*>(fracTable + 0x4C0) = 0;
	*reinterpret_cast<uintptr_t*>(fracTable + 0x508) = 0;

	CoverWallChargeTracker_InitDataTable(*reinterpret_cast<uint8_t**>(perTeamTable + ST_PROPS), dataTableTemplate,
		"DT_PerTeamNetworkedProp", parentWrapper);
	CoverWallChargeTracker_InitDataTable(rootProps, dataTableTemplate, "DT_CoverWallChargeTracker", perTeamTable);

	uint8_t* const fracArray = rootProps + SP_SIZE;
	memcpy(fracArray, arrDonor, SP_SIZE);
	*reinterpret_cast<const char**>(fracArray + SP_VARNAME) = "m_chargeFrac";
	*reinterpret_cast<int*>(fracArray + SP_OFFSET) = 0;
	*reinterpret_cast<int*>(fracArray + SP_NELEMENTS) = 1;
	*reinterpret_cast<uint8_t*>(fracArray + SP_PRIORITY) = 128;
	*reinterpret_cast<uintptr_t*>(fracArray + SP_CHILDTABLE) = reinterpret_cast<uintptr_t>(fracTable);
	*reinterpret_cast<int*>(fracArray + SP_FLAGS) |= 0x100;
	*reinterpret_cast<uintptr_t*>(fracArray + SP_DATATABLEPROXY) = reinterpret_cast<uintptr_t>(&CoverWallChargeTracker_TableProxy);

	memcpy(wrapperRoot, parentWrapper, NR_SENDTABLE_SIZE);
	*reinterpret_cast<uint8_t**>(wrapperRoot + ST_PROPS) = rootProps;
	*reinterpret_cast<int*>(wrapperRoot + ST_NPROPS) = 2;
	*reinterpret_cast<const char**>(wrapperRoot + ST_NETTABLENAME) = "DT_CoverWallChargeTracker";
	*reinterpret_cast<uintptr_t*>(wrapperRoot + 0x4C0) = 0;
	*reinterpret_cast<uintptr_t*>(wrapperRoot + 0x508) = 0;
	DTExtend_FixParentTablesInTree(wrapperRoot);

	s_pTrackerClass = pServerClass;
	Msg(eDLL_T::SERVER, "[WALL-CHARGE] DT_CoverWallChargeTracker built: DT_PerTeamNetworkedProp -> DT_DynamicProp, m_chargeFrac[%d]\n",
		COVER_WALL_CHARGE_SLOTS);
	return true;
}

//-----------------------------------------------------------------------------
// Script natives
//-----------------------------------------------------------------------------
static void* CoverWallChargeTracker_This(HSQUIRRELVM v, const char* pszNative)
{
	SQEntity ent = nullptr;
	if (!v_sq_getentity(v, &ent) || !ent)
		return nullptr;
	if (!CoverWallChargeTracker_Is(ent))
	{
		if (bridge_cover_wall_charge_diag.GetBool() && s_nWarnLogs++ < 32)
			Warning(eDLL_T::SERVER, "[WALL-CHARGE] %s on an entity that is not a prop_cover_wall_charge_tracker\n", pszNative);
		return nullptr;
	}
	return ent;
}

// tracker.GetChargeFracByIndex( int squadIndex )
static SQRESULT Script_CoverWallCharge_GetChargeFracByIndex(HSQUIRRELVM v)
{
	void* const ent = CoverWallChargeTracker_This(v, "GetChargeFracByIndex");
	SQInteger idx = 0;
	if (SQ_FAILED(sq_getinteger(v, 2, &idx)))
		return SQ_ERROR;
	const ChargeTrackerState_t* const s = ent ? CoverWallChargeTracker_Find(ent) : nullptr;
	sq_pushfloat(v, (s && idx >= 0 && idx < COVER_WALL_CHARGE_SLOTS) ? s->frac[idx] : 0.0f);
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

// tracker.SetChargeFracByIndex( int squadIndex, float frac ), frac clamped to 0..1
static SQRESULT Script_CoverWallCharge_SetChargeFracByIndex(HSQUIRRELVM v)
{
	void* const ent = CoverWallChargeTracker_This(v, "SetChargeFracByIndex");
	SQInteger idx = 0;
	SQFloat flFrac = 0.0f;
	if (SQ_FAILED(sq_getinteger(v, 2, &idx)) || SQ_FAILED(sq_getfloat(v, 3, &flFrac)))
		return SQ_ERROR;
	if (!ent)
		SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
	if (idx < 0 || idx >= COVER_WALL_CHARGE_SLOTS || !std::isfinite(flFrac))
	{
		if (bridge_cover_wall_charge_diag.GetBool() && s_nWarnLogs++ < 32)
			Warning(eDLL_T::SERVER, "[WALL-CHARGE] SetChargeFracByIndex rejected: index %lld / value not finite\n",
				static_cast<long long>(idx));
		SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
	}
	ChargeTrackerState_t* const s = CoverWallChargeTracker_Acquire(ent);
	if (!s)
	{
		if (bridge_cover_wall_charge_diag.GetBool() && s_nWarnLogs++ < 32)
			Warning(eDLL_T::SERVER, "[WALL-CHARGE] SetChargeFracByIndex rejected: no free tracker slot\n");
		SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
	}
	const float flClamped = flFrac < 0.0f ? 0.0f : (flFrac > 1.0f ? 1.0f : flFrac);
	if (s->frac[idx] != flClamped)
	{
		s->frac[idx] = flClamped;
		MarkEntityEdictDirty(ent);
	}
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

void CoverWallChargeTracker_RegisterScriptFunctions(ScriptClassDescriptor_t* entityStruct)
{
	if (!entityStruct)
		return;
	entityStruct->AddFunction("GetChargeFracByIndex", "Script_CoverWallCharge_GetChargeFracByIndex",
		"Amped wall charge of a squad slot (0-5), 0 to 1.", "float", "int index", false,
		Script_CoverWallCharge_GetChargeFracByIndex);
	entityStruct->AddFunction("SetChargeFracByIndex", "Script_CoverWallCharge_SetChargeFracByIndex",
		"Sets the amped wall charge of a squad slot (0-5), clamped to 0 to 1.", "void", "int index, float frac", false,
		Script_CoverWallCharge_SetChargeFracByIndex);
}
