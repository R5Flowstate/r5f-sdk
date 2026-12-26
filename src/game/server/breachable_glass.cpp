//=============================================================================//
//
// Purpose: Map breachable glass on the dedi. See header.
//
//=============================================================================//
#include "core/stdafx.h"
#include "breachable_glass.h"
#include "baseentity.h"
#include "public/edict.h"
#include "public/dt_common.h"
#include "tier1/convar.h"
#include "game/shared/dt_extend.h"
#include "game/shared/edict_dirty.h"
#include "game/shared/sdk_entity_state.h"
#include "vscript/languages/squirrel_re/include/sqvm.h"
#include "game/shared/vscript_gamedll_defs.h"
#include "vscript/languages/squirrel_re/vsquirrel.h"
#include <cmath>
#include <cstring>

#include "game/server/game_globals.h"
#include "game/server/vscript_server_natives.h"
#include "game/server/vscript_server.h"
#include "game/shared/weapon_script_vars.h"

static constexpr int kMaxPaneId = BREACHABLE_GLASS_MAX_MANAGERS * BREACHABLE_GLASS_PANES_PER_MANAGER;
static constexpr int kMaxTrackedPanes = 1024;
static constexpr int kMaxSphereHits = 64;
// dedi CBaseEntity::m_realmsBitMask (uint64).
static constexpr ptrdiff_t kCBaseEntity_RealmsBitMask = 0xAE8;

class BreachableGlass_EntityFieldAccess : public CBaseEntity
{
public:
	using CBaseEntity::m_iClassname;
	using CBaseEntity::m_ModelName;
};

static const char* BreachableGlass_ClassName(const void* entity)
{
	if (!entity)
		return nullptr;
	return STRING(reinterpret_cast<const BreachableGlass_EntityFieldAccess*>(entity)->m_iClassname);
}

//-----------------------------------------------------------------------------
// Panes: server-only collision brushes, tracked by handle
//-----------------------------------------------------------------------------
static uint32_t s_paneHandles[kMaxTrackedPanes];
static int s_paneCount = 0;
static int s_paneTotal = 0;

struct GlassPaneGeometry
{
	Vector3D shape;
	Vector3D origAngles;
	Vector3D normal;
	Vector3D center;
	bool bGeometry;
};

static GlassPaneGeometry s_paneGeometry[kMaxTrackedPanes];
static float s_flGlassRestoreTime = 0.0f;
static float s_flGlassMaxReinforcedHealth = 0.0f;
static float s_flGlassHealth = 0.0f;

void BreachableGlass_OnDispatchSpawn(uintptr_t entity)
{
	if (!entity)
		return;

	const char* const pszClass = BreachableGlass_ClassName(reinterpret_cast<const void*>(entity));
	if (!pszClass || strcmp(pszClass, "breachable_glass") != 0)
		return;

	void* const pEntity = reinterpret_cast<void*>(entity);
	const char* const pszModel = STRING(reinterpret_cast<const BreachableGlass_EntityFieldAccess*>(pEntity)->m_ModelName);
	++s_paneTotal;

	if (!EdictState_SetTransmitNever(pEntity))
	{
		Warning(eDLL_T::SERVER, "[GLASS] pane model=%s has no edict; left as spawned\n", pszModel ? pszModel : "?");
		return;
	}

	if (s_paneCount < kMaxTrackedPanes)
		s_paneHandles[s_paneCount++] = SDKEntityState_GetHandle(pEntity).m_Index;
	else
		Warning(eDLL_T::SERVER, "[GLASS] pane table full (%d); model=%s is not tracked\n", kMaxTrackedPanes, pszModel ? pszModel : "?");

	Msg(eDLL_T::SERVER, "[GLASS] pane #%d model=%s never transmitted\n", s_paneTotal, pszModel ? pszModel : "?");
}

static int BreachableGlass_TrackedPaneIndex(const void* pEntity)
{
	if (!pEntity)
		return -1;
	const uint32_t handle = SDKEntityState_GetHandle(pEntity).m_Index;
	for (int i = 0; i < s_paneCount; ++i)
	{
		if (s_paneHandles[i] == handle)
			return i;
	}
	return -1;
}

static bool BreachableGlass_IsTrackedPane(const void* pEntity)
{
	return BreachableGlass_TrackedPaneIndex(pEntity) >= 0;
}

static bool BreachableGlass_IsDynamicEntity(const void* pEntity)
{
	const char* const pszClass = BreachableGlass_ClassName(pEntity);
	return pszClass && strcmp(pszClass, "dynamic_breachable_glass") == 0;
}

static const GlassPaneGeometry* BreachableGlass_GeometryForEntity(const void* pEntity)
{
	const int idx = BreachableGlass_TrackedPaneIndex(pEntity);
	if (idx < 0 || !s_paneGeometry[idx].bGeometry)
		return nullptr;
	return &s_paneGeometry[idx];
}

//-----------------------------------------------------------------------------
// Managers: the networked pane health
//-----------------------------------------------------------------------------
struct GlassManagerState
{
	uint32_t handle;
	void* entity;
	uint64_t realms;
	uint16_t health[BREACHABLE_GLASS_PANES_PER_MANAGER];
	uint8_t idx;
	bool live;
};

static GlassManagerState s_glassManagers[BREACHABLE_GLASS_MAX_MANAGERS];

static GlassManagerState* BreachableGlass_ManagerForEntity(const void* pEntity)
{
	if (!pEntity)
		return nullptr;
	const uint32_t handle = SDKEntityState_GetHandle(pEntity).m_Index;
	for (GlassManagerState& m : s_glassManagers)
	{
		if (m.live && m.handle == handle)
			return &m;
	}
	return nullptr;
}

//-----------------------------------------------------------------------------
// Dynamic glass: state keyed by entity handle
//-----------------------------------------------------------------------------
struct DynamicGlassState
{
	uint32_t handle;
	int health;
	Vector3D shape;
	Vector3D normal;
	float deathTime;
	bool live;
};

static constexpr int kMaxDynamicGlass = 256;
static DynamicGlassState s_dynamicGlass[kMaxDynamicGlass];

static DynamicGlassState* BreachableGlass_DynamicForEntity(const void* pEntity)
{
	if (!pEntity)
		return nullptr;
	const uint32_t handle = SDKEntityState_GetHandle(pEntity).m_Index;
	for (DynamicGlassState& s : s_dynamicGlass)
	{
		if (s.live && s.handle == handle)
			return &s;
	}
	return nullptr;
}

// The entity's own entry if it has one, else the first free or stale slot (nullptr when full).
static DynamicGlassState* BreachableGlass_DynamicSlotForEntity(const void* pEntity)
{
	const uint32_t handle = SDKEntityState_GetHandle(pEntity).m_Index;
	DynamicGlassState* pFree = nullptr;
	for (DynamicGlassState& s : s_dynamicGlass)
	{
		if (s.live && s.handle == handle)
			return &s;
		if (!pFree && (!s.live || !SDKEntityState_Resolve(SDKEntityHandle(s.handle), ESide::Server)))
			pFree = &s;
	}
	return pFree;
}

void BreachableGlass_LevelShutdown(void)
{
	memset(s_glassManagers, 0, sizeof(s_glassManagers));
	memset(s_paneGeometry, 0, sizeof(s_paneGeometry));
	memset(s_dynamicGlass, 0, sizeof(s_dynamicGlass));
	s_paneCount = 0;
	s_paneTotal = 0;
}

static void BreachableGlass_ZeroDv(void* pOut)
{
	memset(pOut, 0, 24);
}

static volatile LONG s_nProxyMisses = 0;
static volatile LONG s_nProxyHits = 0;

static void BreachableGlass_ProxyMiss(const char* pszProp, const void* pStruct, int objectID)
{
	if (InterlockedIncrement(&s_nProxyMisses) == 1)
		Warning(eDLL_T::SERVER, "[GLASS] %s proxy: no registered manager at %p (object %d) -- sending zeros\n", pszProp, pStruct, objectID);
}

static void BreachableGlass_ProxyHit(const char* pszProp, const GlassManagerState* m, int objectID)
{
	if (InterlockedIncrement(&s_nProxyHits) == 1)
		Msg(eDLL_T::SERVER, "[GLASS] %s proxy resolved manager idx %u (object %d)\n", pszProp, m->idx, objectID);
}

static void __fastcall BreachableGlass_RealmsProxy(void* /*pProp*/, void* pStruct,
	void* /*pData*/, void* pOut, int /*iElement*/, int objectID)
{
	if (!pOut)
		return;
	BreachableGlass_ZeroDv(pOut);
	const GlassManagerState* const m = BreachableGlass_ManagerForEntity(pStruct);
	if (!m)
		return BreachableGlass_ProxyMiss("realms", pStruct, objectID);
	BreachableGlass_ProxyHit("realms", m, objectID);
	*reinterpret_cast<uint64_t*>(pOut) = m->realms;
}

// Element props carry SP_OFFSET = slot * 2 (the S30 uint16 stride); the value comes from the side table.
static void __fastcall BreachableGlass_HealthProxy(void* pProp, void* pStruct,
	void* /*pData*/, void* pOut, int /*iElement*/, int objectID)
{
	if (!pOut)
		return;
	BreachableGlass_ZeroDv(pOut);
	const GlassManagerState* const m = BreachableGlass_ManagerForEntity(pStruct);
	if (!m)
		return BreachableGlass_ProxyMiss("health", pStruct, objectID);
	const int slot = *reinterpret_cast<const int*>(reinterpret_cast<const uint8_t*>(pProp) + SP_OFFSET) / 2;
	if (slot >= 0 && slot < BREACHABLE_GLASS_PANES_PER_MANAGER)
		*reinterpret_cast<int*>(pOut) = m->health[slot];
}

static void __fastcall BreachableGlass_IndexProxy(void* /*pProp*/, void* pStruct,
	void* /*pData*/, void* pOut, int /*iElement*/, int objectID)
{
	if (!pOut)
		return;
	BreachableGlass_ZeroDv(pOut);
	const GlassManagerState* const m = BreachableGlass_ManagerForEntity(pStruct);
	if (!m)
		return BreachableGlass_ProxyMiss("index", pStruct, objectID);
	*reinterpret_cast<int*>(pOut) = m->idx;
}

// The returned pointer is the struct every element proxy receives. The health slots
// live in the side table keyed by the manager entity, so the subtree resolves on it.
static void* __fastcall BreachableGlass_TableProxy(const void* /*pProp*/, const void* pStruct,
	const void* /*pData*/, void* /*pRecipients*/, int /*objectID*/)
{
	return const_cast<void*>(pStruct);
}

//-----------------------------------------------------------------------------
// Send table: flat, three props, S30 names and order
//-----------------------------------------------------------------------------
static const char* const s_healthElemNames[BREACHABLE_GLASS_PANES_PER_MANAGER] = {
	"[0000]", "[0001]", "[0002]", "[0003]", "[0004]", "[0005]", "[0006]", "[0007]", "[0008]", "[0009]",
	"[0010]", "[0011]", "[0012]", "[0013]", "[0014]", "[0015]", "[0016]", "[0017]", "[0018]", "[0019]",
	"[0020]", "[0021]", "[0022]", "[0023]", "[0024]", "[0025]", "[0026]", "[0027]", "[0028]", "[0029]",
	"[0030]", "[0031]", "[0032]", "[0033]", "[0034]", "[0035]", "[0036]", "[0037]", "[0038]", "[0039]",
	"[0040]", "[0041]", "[0042]", "[0043]", "[0044]", "[0045]", "[0046]", "[0047]", "[0048]", "[0049]",
	"[0050]", "[0051]", "[0052]", "[0053]", "[0054]", "[0055]", "[0056]", "[0057]", "[0058]", "[0059]",
	"[0060]", "[0061]", "[0062]", "[0063]", "[0064]", "[0065]", "[0066]", "[0067]", "[0068]", "[0069]",
	"[0070]", "[0071]", "[0072]", "[0073]", "[0074]", "[0075]", "[0076]", "[0077]", "[0078]", "[0079]",
	"[0080]", "[0081]", "[0082]", "[0083]", "[0084]", "[0085]", "[0086]", "[0087]", "[0088]", "[0089]",
	"[0090]", "[0091]", "[0092]", "[0093]", "[0094]", "[0095]", "[0096]", "[0097]", "[0098]", "[0099]",
};

// An inline array (flag 0x100) whose elements are plain ints: the donor for m_iHealths.
const uint8_t* BreachableGlass_FindInlineArrayDonor(void** tables, int count)
{
	for (int t = 0; tables && t < count; ++t)
	{
		const uint8_t* const table = reinterpret_cast<const uint8_t*>(tables[t]);
		if (!table)
			continue;
		const uint8_t* const props = *reinterpret_cast<const uint8_t* const*>(table + ST_PROPS);
		const int nProps = *reinterpret_cast<const int*>(table + ST_NPROPS);
		for (int i = 0; props && i < nProps && i < 4096; ++i)
		{
			const uint8_t* const p = props + static_cast<uint64_t>(i) * SP_SIZE;
			if (*reinterpret_cast<const int*>(p + SP_TYPE) != static_cast<int>(SendPropType::DPT_DataTable))
				continue;
			if (!(*reinterpret_cast<const int*>(p + SP_FLAGS) & 0x100))
				continue;
			const uint8_t* const child = *reinterpret_cast<const uint8_t* const*>(p + SP_CHILDTABLE);
			if (!child)
				continue;
			const uint8_t* const elems = *reinterpret_cast<const uint8_t* const*>(child + ST_PROPS);
			if (elems && *reinterpret_cast<const int*>(child + ST_NPROPS) > 0
				&& *reinterpret_cast<const int*>(elems + SP_TYPE) == static_cast<int>(SendPropType::DPT_Int))
				return p;
		}
	}
	return nullptr;
}

static void BreachableGlass_InitScalar(uint8_t* dst, const uint8_t* donor, const char* name, int type, int nBits,
	DTExtendProxyFn proxy)
{
	memcpy(dst, donor, SP_SIZE);
	*reinterpret_cast<int*>(dst + SP_TYPE) = type;
	*reinterpret_cast<int*>(dst + SP_NBITS) = nBits;
	*reinterpret_cast<int*>(dst + SP_FLAGS) = (*reinterpret_cast<int*>(dst + SP_FLAGS) & ~0x100) | 1;
	*reinterpret_cast<int*>(dst + SP_NELEMENTS) = 1;
	*reinterpret_cast<int*>(dst + SP_OFFSET) = 0;
	*reinterpret_cast<const char**>(dst + SP_VARNAME) = name;
	*reinterpret_cast<uint8_t*>(dst + SP_PRIORITY) = 128;
	*reinterpret_cast<uintptr_t*>(dst + 0x60) = reinterpret_cast<uintptr_t>(proxy);
}

bool BreachableGlass_BuildManagerWrapper(uint8_t* wrapperRoot, uint8_t* parentWrapper, ClonePool& pool,
	void** tables, int count)
{
	if (!wrapperRoot || !parentWrapper)
		return false;

	const uint8_t* int64Donor = DTExtend_FindPropTemplateInTree(parentWrapper, static_cast<int>(SendPropType::DPT_Int64));
	if (!int64Donor)
		int64Donor = DTExtend_FindCleanTemplateProp(static_cast<int>(SendPropType::DPT_Int64));
	const uint8_t* intDonor = DTExtend_FindPropTemplateInTree(parentWrapper, static_cast<int>(SendPropType::DPT_Int));
	if (!intDonor)
		intDonor = DTExtend_FindCleanTemplateProp(static_cast<int>(SendPropType::DPT_Int));
	const uint8_t* const arrDonor = BreachableGlass_FindInlineArrayDonor(tables, count);
	if (!int64Donor || !intDonor || !arrDonor)
	{
		Warning(eDLL_T::SERVER, "[GLASS] manager table donors missing (int64 %p int %p array %p)\n",
			int64Donor, intDonor, arrDonor);
		return false;
	}

	uint8_t* const props = static_cast<uint8_t*>(pool.alloc(3 * SP_SIZE));
	uint8_t* const child = static_cast<uint8_t*>(pool.alloc(NR_SENDTABLE_SIZE));
	uint8_t* const elems = static_cast<uint8_t*>(pool.alloc(BREACHABLE_GLASS_PANES_PER_MANAGER * SP_SIZE));
	if (!props || !child || !elems)
		return false;

	BreachableGlass_InitScalar(props, int64Donor, "m_realmsBitMask", static_cast<int>(SendPropType::DPT_Int64), 64,
		&BreachableGlass_RealmsProxy);

	const uint8_t* const donorChild = *reinterpret_cast<const uint8_t* const*>(arrDonor + SP_CHILDTABLE);
	memcpy(child, donorChild, NR_SENDTABLE_SIZE);
	for (int e = 0; e < BREACHABLE_GLASS_PANES_PER_MANAGER; ++e)
	{
		uint8_t* const ep = elems + static_cast<uint64_t>(e) * SP_SIZE;
		BreachableGlass_InitScalar(ep, intDonor, s_healthElemNames[e], static_cast<int>(SendPropType::DPT_Int), 16,
			&BreachableGlass_HealthProxy);
		*reinterpret_cast<int*>(ep + SP_OFFSET) = e * 2;
	}
	*reinterpret_cast<uint8_t**>(child + ST_PROPS) = elems;
	*reinterpret_cast<int*>(child + ST_NPROPS) = BREACHABLE_GLASS_PANES_PER_MANAGER;
	*reinterpret_cast<const char**>(child + ST_NETTABLENAME) = "m_iHealths";
	*reinterpret_cast<uintptr_t*>(child + 0x4C0) = 0;
	*reinterpret_cast<uintptr_t*>(child + 0x508) = 0;

	uint8_t* const arr = props + SP_SIZE;
	memcpy(arr, arrDonor, SP_SIZE);
	*reinterpret_cast<const char**>(arr + SP_VARNAME) = "m_iHealths";
	*reinterpret_cast<int*>(arr + SP_OFFSET) = 0;
	*reinterpret_cast<int*>(arr + SP_NELEMENTS) = 1;
	*reinterpret_cast<uint8_t*>(arr + SP_PRIORITY) = 128;
	*reinterpret_cast<uintptr_t*>(arr + SP_CHILDTABLE) = reinterpret_cast<uintptr_t>(child);
	*reinterpret_cast<int*>(arr + SP_FLAGS) |= 0x100;
	*reinterpret_cast<uintptr_t*>(arr + SP_DATATABLEPROXY) = reinterpret_cast<uintptr_t>(&BreachableGlass_TableProxy);

	BreachableGlass_InitScalar(props + 2 * SP_SIZE, intDonor, "m_managerIdx", static_cast<int>(SendPropType::DPT_Int), 8,
		&BreachableGlass_IndexProxy);

	memcpy(wrapperRoot, parentWrapper, NR_SENDTABLE_SIZE);
	*reinterpret_cast<uint8_t**>(wrapperRoot + ST_PROPS) = props;
	*reinterpret_cast<int*>(wrapperRoot + ST_NPROPS) = 3;
	*reinterpret_cast<const char**>(wrapperRoot + ST_NETTABLENAME) = "DT_BreachableGlassManager";
	*reinterpret_cast<uintptr_t*>(wrapperRoot + 0x4C0) = 0;
	*reinterpret_cast<uintptr_t*>(wrapperRoot + 0x508) = 0;

	// Every prop above is a donor copy whose parent table still names the donor's class;
	// the pack resolves the struct base through that table's precalc index.
	DTExtend_FixParentTablesInTree(wrapperRoot);

	Msg(eDLL_T::SERVER, "[GLASS] DT_BreachableGlassManager built flat: m_realmsBitMask, m_iHealths[%d], m_managerIdx\n",
		BREACHABLE_GLASS_PANES_PER_MANAGER);
	return true;
}

static volatile LONG s_nDynamicProxyMisses = 0;

static void BreachableGlass_DynamicProxyMiss(const char* pszProp, const void* pStruct, int objectID)
{
	if (InterlockedIncrement(&s_nDynamicProxyMisses) == 1)
		Warning(eDLL_T::SERVER, "[GLASS] dynamic %s proxy: no state at %p (object %d) -- sending zeros\n", pszProp, pStruct, objectID);
}

static void __fastcall BreachableGlass_DynamicHealthProxy(void* /*pProp*/, void* pStruct,
	void* /*pData*/, void* pOut, int /*iElement*/, int objectID)
{
	if (!pOut)
		return;
	BreachableGlass_ZeroDv(pOut);
	const DynamicGlassState* const s = BreachableGlass_DynamicForEntity(pStruct);
	if (!s)
		return BreachableGlass_DynamicProxyMiss("m_iHealth", pStruct, objectID);
	*reinterpret_cast<int*>(pOut) = s->health;
}

static void __fastcall BreachableGlass_DynamicDeathTimeProxy(void* /*pProp*/, void* pStruct,
	void* /*pData*/, void* pOut, int /*iElement*/, int objectID)
{
	if (!pOut)
		return;
	BreachableGlass_ZeroDv(pOut);
	const DynamicGlassState* const s = BreachableGlass_DynamicForEntity(pStruct);
	if (!s)
		return BreachableGlass_DynamicProxyMiss("m_deathTime", pStruct, objectID);
	*reinterpret_cast<float*>(pOut) = s->deathTime;
}

static void __fastcall BreachableGlass_DynamicShapeProxy(void* /*pProp*/, void* pStruct,
	void* /*pData*/, void* pOut, int /*iElement*/, int objectID)
{
	if (!pOut)
		return;
	BreachableGlass_ZeroDv(pOut);
	const DynamicGlassState* const s = BreachableGlass_DynamicForEntity(pStruct);
	if (!s)
		return BreachableGlass_DynamicProxyMiss("m_shape", pStruct, objectID);
	*reinterpret_cast<Vector3D*>(pOut) = s->shape;
}

static bool BreachableGlass_TreeHasProp(const uint8_t* table, const char* pszName, int depth)
{
	if (!table || depth > 32)
		return false;
	const uint8_t* const props = *reinterpret_cast<const uint8_t* const*>(table + ST_PROPS);
	const int nProps = *reinterpret_cast<const int*>(table + ST_NPROPS);
	if (!props || nProps <= 0 || nProps > 4096)
		return false;
	for (int i = 0; i < nProps; ++i)
	{
		const uint8_t* const prop = props + static_cast<uint64_t>(i) * SP_SIZE;
		const char* const pszProp = *reinterpret_cast<const char* const*>(prop + SP_VARNAME);
		if (pszProp && strcmp(pszProp, pszName) == 0)
			return true;
		if (*reinterpret_cast<const int*>(prop + SP_TYPE) == static_cast<int>(SendPropType::DPT_DataTable)
			&& BreachableGlass_TreeHasProp(*reinterpret_cast<const uint8_t* const*>(prop + SP_CHILDTABLE), pszName, depth + 1))
			return true;
	}
	return false;
}

static constexpr int kSPropNoScale = 0x4;

bool BreachableGlass_BuildDynamicWrapper(uint8_t* wrapperRoot, uint8_t* parentWrapper, ClonePool& pool,
	void** /*tables*/, int /*count*/)
{
	if (!wrapperRoot || !parentWrapper)
		return false;

	const uint8_t* const baseTemplate = DTExtend_FindPropTemplateInTree(parentWrapper,
		static_cast<int>(SendPropType::DPT_DataTable));
	const uint8_t* intDonor = DTExtend_FindPropTemplateInTree(parentWrapper, static_cast<int>(SendPropType::DPT_Int));
	if (!intDonor)
		intDonor = DTExtend_FindCleanTemplateProp(static_cast<int>(SendPropType::DPT_Int));
	const uint8_t* floatDonor = DTExtend_FindPropTemplateInTree(parentWrapper, static_cast<int>(SendPropType::DPT_Float));
	if (!floatDonor)
		floatDonor = DTExtend_FindCleanTemplateProp(static_cast<int>(SendPropType::DPT_Float));
	const uint8_t* vecDonor = DTExtend_FindPropTemplateInTree(parentWrapper, static_cast<int>(SendPropType::DPT_Vector));
	if (!vecDonor)
		vecDonor = DTExtend_FindCleanTemplateProp(static_cast<int>(SendPropType::DPT_Vector));
	if (!baseTemplate || !intDonor || !floatDonor || !vecDonor)
	{
		Warning(eDLL_T::SERVER, "[GLASS] dynamic glass template donors missing (base %p int %p float %p vector %p)\n",
			baseTemplate, intDonor, floatDonor, vecDonor);
		return false;
	}

	const bool bHealthInParent = BreachableGlass_TreeHasProp(parentWrapper, "m_iHealth", 0);
	const int nProps = bHealthInParent ? 3 : 4;
	uint8_t* const props = static_cast<uint8_t*>(pool.alloc(static_cast<size_t>(nProps) * SP_SIZE));
	if (!props)
		return false;
	memset(props, 0, static_cast<size_t>(nProps) * SP_SIZE);

	memcpy(props, baseTemplate, SP_SIZE);
	*reinterpret_cast<int*>(props + SP_TYPE) = static_cast<int>(SendPropType::DPT_DataTable);
	*reinterpret_cast<const char**>(props + SP_VARNAME) = "DT_DynamicBreachableGlass";
	*reinterpret_cast<int*>(props + SP_NELEMENTS) = 1;
	*reinterpret_cast<int*>(props + SP_OFFSET) = 0;
	*reinterpret_cast<uintptr_t*>(props + SP_CHILDTABLE) = reinterpret_cast<uintptr_t>(parentWrapper);

	uint8_t* p = props + SP_SIZE;
	if (!bHealthInParent)
	{
		BreachableGlass_InitScalar(p, intDonor, "m_iHealth", static_cast<int>(SendPropType::DPT_Int), 32,
			&BreachableGlass_DynamicHealthProxy);
		p += SP_SIZE;
	}
	BreachableGlass_InitScalar(p, floatDonor, "m_deathTime", static_cast<int>(SendPropType::DPT_Float), 32,
		&BreachableGlass_DynamicDeathTimeProxy);
	*reinterpret_cast<int*>(p + SP_FLAGS) = kSPropNoScale;
	p += SP_SIZE;
	BreachableGlass_InitScalar(p, vecDonor, "m_shape", static_cast<int>(SendPropType::DPT_Vector), 32,
		&BreachableGlass_DynamicShapeProxy);
	*reinterpret_cast<int*>(p + SP_FLAGS) = kSPropNoScale;

	memcpy(wrapperRoot, parentWrapper, NR_SENDTABLE_SIZE);
	*reinterpret_cast<uint8_t**>(wrapperRoot + ST_PROPS) = props;
	*reinterpret_cast<int*>(wrapperRoot + ST_NPROPS) = nProps;
	*reinterpret_cast<const char**>(wrapperRoot + ST_NETTABLENAME) = "DT_DynamicBreachableGlass";
	*reinterpret_cast<uintptr_t*>(wrapperRoot + 0x4C0) = 0;
	*reinterpret_cast<uintptr_t*>(wrapperRoot + 0x508) = 0;

	DTExtend_FixParentTablesInTree(wrapperRoot);

	Msg(eDLL_T::SERVER, "[GLASS] DT_DynamicBreachableGlass built: m_iHealth %s, m_deathTime, m_shape\n",
		bHealthInParent ? "parent" : "sent");
	return true;
}

//-----------------------------------------------------------------------------
// Script natives
//-----------------------------------------------------------------------------
static GlassManagerState* BreachableGlass_ManagerForPane(SQInteger managedId)
{
	if (managedId < 0 || managedId >= kMaxPaneId)
		return nullptr;
	GlassManagerState& m = s_glassManagers[managedId / BREACHABLE_GLASS_PANES_PER_MANAGER];
	return m.live ? &m : nullptr;
}

SQRESULT Script_RegisterBreachableGlassManager(HSQUIRRELVM v)
{
	SQEntity ent = nullptr;
	if (!v_sq_getentity(v, &ent))
		return SQ_ERROR;

	SQInteger idx = 0;
	if (SQ_FAILED(sq_getinteger(v, 2, &idx)))
		return SQ_ERROR;

	const char* const pszClass = BreachableGlass_ClassName(ent);
	if (!pszClass || strcmp(pszClass, "breachable_glass_manager") != 0)
	{
		Warning(eDLL_T::SERVER, "[GLASS] RegisterBreachableGlassManager on a '%s' -- rejected\n", pszClass ? pszClass : "?");
		SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
	}
	if (idx < 0 || idx >= BREACHABLE_GLASS_MAX_MANAGERS || s_glassManagers[idx].live)
	{
		Warning(eDLL_T::SERVER, "[GLASS] manager idx %lld out of range or already registered -- rejected\n",
			static_cast<long long>(idx));
		SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
	}

	GlassManagerState& m = s_glassManagers[idx];
	memset(&m, 0, sizeof(m));
	m.handle = SDKEntityState_GetHandle(ent).m_Index;
	m.entity = ent;
	m.realms = ~0ull;
	m.idx = static_cast<uint8_t>(idx);
	m.live = true;
	MarkEntityEdictDirty(ent);

	Msg(eDLL_T::SERVER, "[GLASS] manager idx %lld registered (handle 0x%08X)\n", static_cast<long long>(idx), m.handle);
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

SQRESULT Script_IsBreachableGlassPane(HSQUIRRELVM v)
{
	SQEntity ent = nullptr;
	if (!v_sq_getentity(v, &ent))
		return SQ_ERROR;
	sq_pushbool(v, BreachableGlass_IsTrackedPane(ent) ? SQTrue : SQFalse);
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static bool BreachableGlass_IsFiniteVector(const Vector3D& vec)
{
	return std::isfinite(vec.x) && std::isfinite(vec.y) && std::isfinite(vec.z);
}

static bool BreachableGlass_ReadVector(HSQUIRRELVM v, const SQInteger idx, Vector3D& out)
{
	const SQVector3D* pVec = nullptr;
	if (SQ_FAILED(sq_getvector(v, idx, &pVec)) || !pVec)
		return false;
	out = Vector3D(pVec->x, pVec->y, pVec->z);
	return true;
}

SQRESULT Script_IsBreachableGlass(HSQUIRRELVM v)
{
	SQEntity ent = nullptr;
	if (!v_sq_getentity(v, &ent))
		return SQ_ERROR;
	sq_pushbool(v, (BreachableGlass_IsTrackedPane(ent) || BreachableGlass_IsDynamicEntity(ent)) ? SQTrue : SQFalse);
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

SQRESULT Script_IsDynamicBreachableGlass(HSQUIRRELVM v)
{
	SQEntity ent = nullptr;
	if (!v_sq_getentity(v, &ent))
		return SQ_ERROR;
	sq_pushbool(v, BreachableGlass_IsDynamicEntity(ent) ? SQTrue : SQFalse);
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT BreachableGlass_PushPaneVector(HSQUIRRELVM v, const SQEntity ent, const char* const pszMethod,
	const Vector3D GlassPaneGeometry::* const pMember)
{
	const GlassPaneGeometry* const pGeometry = BreachableGlass_GeometryForEntity(ent);
	static int s_nNoGeometry = 0;
	if (!pGeometry && s_nNoGeometry++ < 16)
		Warning(eDLL_T::SERVER, "[GLASS] %s on an entity with no pane geometry\n", pszMethod);
	const Vector3D zero(0.0f, 0.0f, 0.0f);
	const Vector3D& vec = pGeometry ? pGeometry->*pMember : zero;
	const SQVector3D out(vec.x, vec.y, vec.z);
	sq_pushvector(v, &out);
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

SQRESULT Script_GetBreachGlassShape(HSQUIRRELVM v)
{
	SQEntity ent = nullptr;
	if (!v_sq_getentity(v, &ent))
		return SQ_ERROR;
	return BreachableGlass_PushPaneVector(v, ent, "GetBreachGlassShape", &GlassPaneGeometry::shape);
}

SQRESULT Script_GetBreachGlassOriginalAngles(HSQUIRRELVM v)
{
	SQEntity ent = nullptr;
	if (!v_sq_getentity(v, &ent))
		return SQ_ERROR;
	return BreachableGlass_PushPaneVector(v, ent, "GetBreachGlassOriginalAngles", &GlassPaneGeometry::origAngles);
}

SQRESULT Script_GetBreachGlassNormal(HSQUIRRELVM v)
{
	SQEntity ent = nullptr;
	if (!v_sq_getentity(v, &ent))
		return SQ_ERROR;
	return BreachableGlass_PushPaneVector(v, ent, "GetBreachGlassNormal", &GlassPaneGeometry::normal);
}

static SQRESULT BreachableGlass_PushDynamicVector(HSQUIRRELVM v, const SQEntity ent, const char* const pszMethod,
	const Vector3D DynamicGlassState::* const pMember)
{
	const DynamicGlassState* const pState = BreachableGlass_DynamicForEntity(ent);
	static int s_nNoState = 0;
	if (!pState && s_nNoState++ < 16)
		Warning(eDLL_T::SERVER, "[GLASS] %s on dynamic glass with no state set\n", pszMethod);
	const Vector3D zero(0.0f, 0.0f, 0.0f);
	const Vector3D& vec = pState ? pState->*pMember : zero;
	const SQVector3D out(vec.x, vec.y, vec.z);
	sq_pushvector(v, &out);
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

SQRESULT Script_GetDynamicBreachGlassShape(HSQUIRRELVM v)
{
	SQEntity ent = nullptr;
	if (!v_sq_getentity(v, &ent))
		return SQ_ERROR;
	return BreachableGlass_PushDynamicVector(v, ent, "GetDynamicBreachGlassShape", &DynamicGlassState::shape);
}

SQRESULT Script_GetDynamicBreachGlassNormal(HSQUIRRELVM v)
{
	SQEntity ent = nullptr;
	if (!v_sq_getentity(v, &ent))
		return SQ_ERROR;
	return BreachableGlass_PushDynamicVector(v, ent, "GetDynamicBreachGlassNormal", &DynamicGlassState::normal);
}

SQRESULT ServerScript_BreachableGlass_SetPaneHealth(HSQUIRRELVM v)
{
	SQInteger managedId = 0, health = 0;
	if (SQ_FAILED(sq_getinteger(v, 2, &managedId)) || SQ_FAILED(sq_getinteger(v, 3, &health)))
		return SQ_ERROR;

	GlassManagerState* const m = BreachableGlass_ManagerForPane(managedId);
	if (!m)
	{
		static int s_nReject = 0;
		if (s_nReject++ < 16)
			Warning(eDLL_T::SERVER, "[GLASS] SetPaneHealth id %lld has no registered manager -- rejected\n",
				static_cast<long long>(managedId));
		SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
	}

	const uint16_t value = static_cast<uint16_t>(health < 0 ? 0 : (health > 0xFFFF ? 0xFFFF : health));
	uint16_t& slot = m->health[managedId % BREACHABLE_GLASS_PANES_PER_MANAGER];
	if (slot != value)
	{
		static int s_nWrites = 0;
		if (s_nWrites < 64 || value == 0 || slot == 0)
		{
			++s_nWrites;
			Msg(eDLL_T::SERVER, "[GLASS] pane %lld health %u -> %u\n", static_cast<long long>(managedId), slot, value);
		}
		slot = value;
		MarkEntityEdictDirty(m->entity);
	}
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

SQRESULT ServerScript_BreachableGlass_GetPaneHealth(HSQUIRRELVM v)
{
	SQInteger managedId = 0;
	if (SQ_FAILED(sq_getinteger(v, 2, &managedId)))
		return SQ_ERROR;
	const GlassManagerState* const m = BreachableGlass_ManagerForPane(managedId);
	sq_pushinteger(v, m ? m->health[managedId % BREACHABLE_GLASS_PANES_PER_MANAGER] : 0);
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

SQRESULT ServerScript_BreachableGlass_RegisterPaneGeometry(HSQUIRRELVM v)
{
	void* const pPane = ServerScript_EntityPtrFromStackIdx(v, 2);
	Vector3D shape, origAngles, normal, center;
	if (!BreachableGlass_ReadVector(v, 3, shape) || !BreachableGlass_ReadVector(v, 4, origAngles)
		|| !BreachableGlass_ReadVector(v, 5, normal) || !BreachableGlass_ReadVector(v, 6, center))
		return SQ_ERROR;

	const int idx = BreachableGlass_TrackedPaneIndex(pPane);
	const bool bFinite = BreachableGlass_IsFiniteVector(shape) && BreachableGlass_IsFiniteVector(origAngles)
		&& BreachableGlass_IsFiniteVector(normal) && BreachableGlass_IsFiniteVector(center);
	if (idx < 0 || !bFinite)
	{
		static int s_nReject = 0;
		if (s_nReject++ < 16)
			Warning(eDLL_T::SERVER, "[GLASS] RegisterPaneGeometry rejected: not a tracked pane or a non-finite vector\n");
		SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
	}

	static int s_nLogs = 0;
	if (s_nLogs++ < 32)
		Msg(eDLL_T::SERVER, "[GLASS] pane geometry 0x%08X shape (%.1f %.1f %.1f) normal (%.2f %.2f %.2f)\n",
			s_paneHandles[idx], shape.x, shape.y, shape.z, normal.x, normal.y, normal.z);

	s_paneGeometry[idx] = GlassPaneGeometry{ shape, origAngles, normal, center, true };
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

SQRESULT ServerScript_BreachableGlass_SetDynamicState(HSQUIRRELVM v)
{
	void* const pGlass = ServerScript_EntityPtrFromStackIdx(v, 2);
	SQInteger health = 0;
	SQFloat deathTime = 0.0f;
	Vector3D shape, normal;
	if (SQ_FAILED(sq_getinteger(v, 3, &health)) || !BreachableGlass_ReadVector(v, 4, shape)
		|| !BreachableGlass_ReadVector(v, 5, normal) || SQ_FAILED(sq_getfloat(v, 6, &deathTime)))
		return SQ_ERROR;

	const bool bValid = BreachableGlass_IsDynamicEntity(pGlass) && BreachableGlass_IsFiniteVector(shape)
		&& BreachableGlass_IsFiniteVector(normal) && std::isfinite(deathTime);
	if (!bValid)
	{
		static int s_nReject = 0;
		if (s_nReject++ < 16)
			Warning(eDLL_T::SERVER, "[GLASS] SetDynamicState rejected: not dynamic glass or a non-finite value\n");
		SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
	}

	DynamicGlassState* const pState = BreachableGlass_DynamicSlotForEntity(pGlass);
	if (!pState)
	{
		static int s_nFull = 0;
		if (s_nFull++ < 16)
			Warning(eDLL_T::SERVER, "[GLASS] dynamic glass table full (%d) -- rejected\n", kMaxDynamicGlass);
		SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
	}

	const uint32_t handle = SDKEntityState_GetHandle(pGlass).m_Index;
	const int value = static_cast<int>(health < 0 ? 0 : (health > 0x7FFFFFFF ? 0x7FFFFFFF : health));
	const bool bChanged = !(pState->live && pState->handle == handle) || pState->health != value
		|| pState->deathTime != deathTime || !(pState->shape == shape) || !(pState->normal == normal);
	if (bChanged)
	{
		pState->handle = handle;
		pState->health = value;
		pState->shape = shape;
		pState->normal = normal;
		pState->deathTime = deathTime;
		pState->live = true;
		MarkEntityEdictDirty(pGlass);

		static int s_nWrites = 0;
		if (s_nWrites++ < 64 || value == 0)
			Msg(eDLL_T::SERVER, "[GLASS] dynamic glass 0x%08X health %d deathTime %.1f\n", handle, value, deathTime);
	}
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static uint64_t BreachableGlass_RealmsMask(const void* pEntity)
{
	uint64_t mask = 0;
	memcpy(&mask, reinterpret_cast<const uint8_t*>(pEntity) + kCBaseEntity_RealmsBitMask, sizeof(mask));
	return mask;
}

struct GlassSphereHit
{
	float distSq;
	void* ent;
};

static bool BreachableGlass_RealmAccepts(const void* pEntity, const SQInteger realm)
{
	return realm < 0 || realm >= 64 || (BreachableGlass_RealmsMask(pEntity) & (1ull << realm)) != 0;
}

static void BreachableGlass_InsertSphereHit(GlassSphereHit* const pHits, int& nHits, const float distSq,
	void* const ent)
{
	if (nHits == kMaxSphereHits && distSq >= pHits[nHits - 1].distSq)
		return;
	int at = nHits < kMaxSphereHits ? nHits++ : nHits - 1;
	for (; at > 0 && pHits[at - 1].distSq > distSq; --at)
		pHits[at] = pHits[at - 1];
	pHits[at] = GlassSphereHit{ distSq, ent };
}

static bool BreachableGlass_OriginOf(void* const pEntity, Vector3D& out)
{
	if (!pEntity || !v_CBaseEntity_GetAbsOrigin)
		return false;
	const float* const pOrigin = reinterpret_cast<const float*>(
		v_CBaseEntity_GetAbsOrigin(reinterpret_cast<CBaseEntity*>(pEntity)));
	if (!pOrigin)
		return false;
	out = Vector3D(pOrigin[0], pOrigin[1], pOrigin[2]);
	return true;
}

static int BreachableGlass_CollectInSphere(const Vector3D& pos, const float radius, const SQInteger realm,
	GlassSphereHit* const pHits)
{
	const float radiusSq = radius * radius;
	int nHits = 0;
	for (int i = 0; i < s_paneCount; ++i)
	{
		const GlassPaneGeometry& geo = s_paneGeometry[i];
		if (!geo.bGeometry)
			continue;
		const float distSq = (geo.center - pos).LengthSqr();
		if (distSq > radiusSq)
			continue;
		void* const ent = SDKEntityState_Resolve(SDKEntityHandle(s_paneHandles[i]), ESide::Server);
		if (!ent || !BreachableGlass_RealmAccepts(ent, realm))
			continue;
		BreachableGlass_InsertSphereHit(pHits, nHits, distSq, ent);
	}
	for (const DynamicGlassState& s : s_dynamicGlass)
	{
		if (!s.live)
			continue;
		void* const ent = SDKEntityState_Resolve(SDKEntityHandle(s.handle), ESide::Server);
		Vector3D origin;
		if (!ent || !BreachableGlass_IsDynamicEntity(ent) || !BreachableGlass_OriginOf(ent, origin))
			continue;
		const float distSq = (origin - pos).LengthSqr();
		if (distSq > radiusSq || !BreachableGlass_RealmAccepts(ent, realm))
			continue;
		BreachableGlass_InsertSphereHit(pHits, nHits, distSq, ent);
	}
	return nHits;
}

SQRESULT ServerScript_GetBreachGlassInSphere(HSQUIRRELVM v)
{
	Vector3D pos;
	SQFloat radius = 0.0f;
	SQInteger realm = -1;
	if (!BreachableGlass_ReadVector(v, 2, pos) || SQ_FAILED(sq_getfloat(v, 3, &radius)))
		return SQ_ERROR;
	if (sq_gettop(v) >= 4 && SQ_FAILED(sq_getinteger(v, 4, &realm)))
		return SQ_ERROR;

	GlassSphereHit hits[kMaxSphereHits];
	int nHits = 0;
	if (BreachableGlass_IsFiniteVector(pos) && std::isfinite(radius) && radius >= 0.0f)
		nHits = BreachableGlass_CollectInSphere(pos, radius, realm, hits);

	sq_newarray(v, 0);
	for (int i = 0; i < nHits; ++i)
	{
		if (!v_CSquirrelVM_PushEntity_Server || !hits[i].ent)
			continue;
		v_CSquirrelVM_PushEntity_Server(v, hits[i].ent);
		sq_arrayappend(v, -2);
	}
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

SQRESULT ServerScript_BreachGlass_UpdateTunings(HSQUIRRELVM v)
{
	SQFloat restoreTime = 0.0f, maxReinforcedHealth = 0.0f, health = 0.0f;
	if (SQ_FAILED(sq_getfloat(v, 2, &restoreTime)) || SQ_FAILED(sq_getfloat(v, 3, &maxReinforcedHealth))
		|| SQ_FAILED(sq_getfloat(v, 4, &health)))
		return SQ_ERROR;
	if (!std::isfinite(restoreTime) || !std::isfinite(maxReinforcedHealth) || !std::isfinite(health))
	{
		static int s_nReject = 0;
		if (s_nReject++ < 16)
			Warning(eDLL_T::SERVER, "[GLASS] UpdateTunings rejected: non-finite value\n");
		SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
	}
	s_flGlassRestoreTime = restoreTime;
	s_flGlassMaxReinforcedHealth = maxReinforcedHealth;
	s_flGlassHealth = health;
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static void CC_BreachableGlass_Status(const CCommand& args)
{
	int dontSend = 0, resolved = 0;
	for (int i = 0; i < s_paneCount; ++i)
	{
		void* const ent = SDKEntityState_Resolve(SDKEntityHandle(s_paneHandles[i]), ESide::Server);
		if (!ent)
			continue;
		++resolved;
		volatile SHORT* const pState = EdictState_Word(ent);
		if (pState && (static_cast<uint16_t>(*pState) & EDICT_STATE_TRANSMIT_NEVER))
			++dontSend;
	}
	int managers = 0;
	for (const GlassManagerState& m : s_glassManagers)
		managers += m.live ? 1 : 0;
	Msg(eDLL_T::SERVER, "[GLASS] %d panes (%d live, %d never transmitted), %d managers registered, proxy hits %ld misses %ld\n",
		s_paneTotal, resolved, dontSend, managers, s_nProxyHits, s_nProxyMisses);
	Msg(eDLL_T::SERVER, "[GLASS] tunings restoreTime %.1f maxReinforcedHealth %.1f health %.1f\n",
		s_flGlassRestoreTime, s_flGlassMaxReinforcedHealth, s_flGlassHealth);
	for (int i = 0; i < s_paneCount; ++i)
	{
		const GlassPaneGeometry& geo = s_paneGeometry[i];
		if (!geo.bGeometry)
		{
			Msg(eDLL_T::SERVER, "[GLASS] pane 0x%08X geometry unset\n", s_paneHandles[i]);
			continue;
		}
		Msg(eDLL_T::SERVER, "[GLASS] pane 0x%08X shape (%.1f %.1f %.1f) normal (%.2f %.2f %.2f) center (%.1f %.1f %.1f)\n",
			s_paneHandles[i], geo.shape.x, geo.shape.y, geo.shape.z, geo.normal.x, geo.normal.y, geo.normal.z,
			geo.center.x, geo.center.y, geo.center.z);
	}
	for (const DynamicGlassState& s : s_dynamicGlass)
	{
		if (!s.live)
			continue;
		const bool bResolved = SDKEntityState_Resolve(SDKEntityHandle(s.handle), ESide::Server) != nullptr;
		Msg(eDLL_T::SERVER, "[GLASS] dynamic 0x%08X %s health %d deathTime %.1f shape (%.1f %.1f %.1f) normal (%.2f %.2f %.2f)\n",
			s.handle, bResolved ? "resolved" : "unresolved", s.health, s.deathTime,
			s.shape.x, s.shape.y, s.shape.z, s.normal.x, s.normal.y, s.normal.z);
	}
}

static ConCommand sv_glass_status("sv_glass_status", CC_BreachableGlass_Status,
	"Print the breachable glass pane and manager state.", FCVAR_DEVELOPMENTONLY);
