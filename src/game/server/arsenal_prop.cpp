//=============================================================================//
//
// Purpose: Arsenal Stations on the dedi. See header.
//
//=============================================================================//
#include "core/stdafx.h"
#include "arsenal_prop.h"
#include "baseentity.h"
#include "public/dt_common.h"
#include "tier1/convar.h"
#include "game/shared/dt_extend.h"
#include "game/shared/edict_dirty.h"
#include "vscript/languages/squirrel_re/include/sqvm.h"
#include "game/shared/vscript_gamedll_defs.h"
#include "vscript/languages/squirrel_re/vsquirrel.h"
#include "mathlib/mathlib.h"
#include <cmath>
#include <cstring>

#include "game/server/game_globals.h"
#include "game/server/vscript_server_natives.h"
#include "game/server/vscript_server.h"
#include "game/server/breachable_glass.h"

static constexpr int kMaxItems = 10;
static constexpr int kMinItems = 4; // the client's rack layout divides by zero under 4 items
static constexpr int kMaxSpecialItems = 4;
static constexpr int kConsoleCount = 2;
static constexpr float kUseCheckDistance = 105.0f;
static constexpr ptrdiff_t kEntity_ServerClass = 0x50;

#pragma pack(push, 1)
struct ArsenalState_t
{
	float itemRespawnDuration;
	float itemRespawnEndTime[kMaxItems];
	float specialItemDuration[kMaxSpecialItems];
	uint8_t specialItemIndex[kMaxSpecialItems];
	float consolePos[kConsoleCount][3];
	float consoleObbMins[3];
	float consoleObbMaxs[3];
	float consoleMaxInteractAngle;
	uint32_t reserved[4]; // m_nBody goes out through the native prop
	uint8_t specialItemCount;
	uint8_t ammoType;
	uint8_t itemCount;
	uint8_t groupNumber;
	uint8_t consoleIsBusy[kConsoleCount];
	uint8_t pad[2];
	// Server only: entity axes and cos(max angle), fixed when the geometry is set.
	float axisX[3];
	float axisY[3];
	float axisZ[3];
	float cosMaxAngle;
};
#pragma pack(pop)
static_assert(offsetof(ArsenalState_t, itemRespawnEndTime) == 0x4);
static_assert(offsetof(ArsenalState_t, specialItemDuration) == 0x2C);
static_assert(offsetof(ArsenalState_t, specialItemIndex) == 0x3C);
static_assert(offsetof(ArsenalState_t, consolePos) == 0x40);
static_assert(offsetof(ArsenalState_t, consoleObbMins) == 0x58);
static_assert(offsetof(ArsenalState_t, consoleObbMaxs) == 0x64);
static_assert(offsetof(ArsenalState_t, consoleMaxInteractAngle) == 0x70);
static_assert(offsetof(ArsenalState_t, specialItemCount) == 0x84);
static_assert(sizeof(ArsenalState_t) <= ARSENAL_STATE_SIZE);

static const void* s_pArsenalClass = nullptr;
static bool s_bWrapperBuilt = false;

static ConVar bridge_arsenal_diag("bridge_arsenal_diag", "1", FCVAR_DEVELOPMENTONLY,
	"[ARSENAL] rate-limited use rejects and bad native calls.");

static ArsenalState_t* Arsenal_State(const void* entity)
{
	return reinterpret_cast<ArsenalState_t*>(const_cast<uint8_t*>(
		reinterpret_cast<const uint8_t*>(entity) + ARSENAL_STATE_OFFSET));
}

bool ArsenalProp_IsArsenal(const void* entity)
{
	if (!entity || !s_pArsenalClass)
		return false;
	return *reinterpret_cast<const void* const*>(
		reinterpret_cast<const uint8_t*>(entity) + kEntity_ServerClass) == s_pArsenalClass;
}

void ArsenalProp_OnCreate(uintptr_t entity)
{
	if (entity)
		memset(reinterpret_cast<void*>(entity + ARSENAL_STATE_OFFSET), 0, ARSENAL_STATE_SIZE);
}

static void Arsenal_MarkDirty(const void* entity)
{
	MarkEntityEdictDirty(const_cast<void*>(entity));
}

//-----------------------------------------------------------------------------
// Send proxies: raw fields read from the entity at the prop's offset
//-----------------------------------------------------------------------------
static const uint8_t* Arsenal_ProxySrc(const void* pProp, const void* pStruct)
{
	const int offset = *reinterpret_cast<const int*>(reinterpret_cast<const uint8_t*>(pProp) + SP_OFFSET) & 0xFFFFF;
	return reinterpret_cast<const uint8_t*>(pStruct) + offset;
}

static void __fastcall Arsenal_ByteProxy(void* pProp, void* pStruct,
	void* /*pData*/, void* pOut, int /*iElement*/, int /*objectID*/)
{
	if (!pOut)
		return;
	memset(pOut, 0, 24);
	if (pStruct)
		*reinterpret_cast<int*>(pOut) = *Arsenal_ProxySrc(pProp, pStruct);
}

static void __fastcall Arsenal_FloatProxy(void* pProp, void* pStruct,
	void* /*pData*/, void* pOut, int /*iElement*/, int /*objectID*/)
{
	if (!pOut)
		return;
	memset(pOut, 0, 24);
	if (pStruct)
		*reinterpret_cast<float*>(pOut) = *reinterpret_cast<const float*>(Arsenal_ProxySrc(pProp, pStruct));
}

static void __fastcall Arsenal_VectorProxy(void* pProp, void* pStruct,
	void* /*pData*/, void* pOut, int /*iElement*/, int /*objectID*/)
{
	if (!pOut)
		return;
	memset(pOut, 0, 24);
	if (pStruct)
		memcpy(pOut, Arsenal_ProxySrc(pProp, pStruct), 12);
}

// Elements carry absolute entity offsets, so the array subtree resolves on the entity.
static void* __fastcall Arsenal_TableProxy(const void* /*pProp*/, const void* pStruct,
	const void* /*pData*/, void* /*pRecipients*/, int /*objectID*/)
{
	return const_cast<void*>(pStruct);
}

//-----------------------------------------------------------------------------
// Send table
//-----------------------------------------------------------------------------
static const char* const s_elemNames[kMaxItems] = {
	"[0000]", "[0001]", "[0002]", "[0003]", "[0004]", "[0005]", "[0006]", "[0007]", "[0008]", "[0009]",
};

// A native prop by name, walking base-class tables only: sub-object tables have their own struct base.
static const uint8_t* Arsenal_FindNativeProp(const uint8_t* table, const char* name, int depth = 0)
{
	if (!table || depth > 32)
		return nullptr;
	const uint8_t* const props = *reinterpret_cast<const uint8_t* const*>(table + ST_PROPS);
	const int nProps = *reinterpret_cast<const int*>(table + ST_NPROPS);
	if (!props || nProps <= 0 || nProps > 4096)
		return nullptr;

	for (int i = 0; i < nProps; ++i)
	{
		const uint8_t* const p = props + static_cast<uint64_t>(i) * SP_SIZE;
		const char* const var = *reinterpret_cast<const char* const*>(p + SP_VARNAME);
		if (var && strcmp(var, name) == 0 && !(*reinterpret_cast<const int*>(p + SP_FLAGS) & 0xC0))
			return p;
	}
	for (int i = 0; i < nProps; ++i)
	{
		const uint8_t* const p = props + static_cast<uint64_t>(i) * SP_SIZE;
		if (*reinterpret_cast<const int*>(p + SP_TYPE) != static_cast<int>(SendPropType::DPT_DataTable))
			continue;
		if ((*reinterpret_cast<const int*>(p + SP_OFFSET) & 0xFFFFF) != 0)
			continue;
		const uint8_t* const child = *reinterpret_cast<const uint8_t* const*>(p + SP_CHILDTABLE);
		if (const uint8_t* const found = Arsenal_FindNativeProp(child, name, depth + 1))
			return found;
	}
	return nullptr;
}

static const uint8_t* Arsenal_FindNoScaleFloat(const uint8_t* table, int depth = 0)
{
	if (!table || depth > 32)
		return nullptr;
	const uint8_t* const props = *reinterpret_cast<const uint8_t* const*>(table + ST_PROPS);
	const int nProps = *reinterpret_cast<const int*>(table + ST_NPROPS);
	if (!props || nProps <= 0 || nProps > 4096)
		return nullptr;
	for (int i = 0; i < nProps; ++i)
	{
		const uint8_t* const p = props + static_cast<uint64_t>(i) * SP_SIZE;
		const int type = *reinterpret_cast<const int*>(p + SP_TYPE);
		if (type == static_cast<int>(SendPropType::DPT_Float) && *reinterpret_cast<const int*>(p + SP_NBITS) >= 32
			&& !(*reinterpret_cast<const int*>(p + SP_FLAGS) & 0xC0))
			return p;
		if (type == static_cast<int>(SendPropType::DPT_DataTable))
		{
			if (const uint8_t* const found = Arsenal_FindNoScaleFloat(
				*reinterpret_cast<const uint8_t* const*>(p + SP_CHILDTABLE), depth + 1))
				return found;
		}
	}
	return nullptr;
}

// The world-coordinate vector the zipline rest positions use: full precision, no scale.
static const uint8_t* Arsenal_FindWorldVectorDonor(void)
{
	const uint8_t* const zipline = DTExtend_FindTableByName("DT_Zipline");
	const uint8_t* const arr = zipline ? Arsenal_FindNativeProp(zipline, "m_ziplineRestPositions") : nullptr;
	const uint8_t* const child = arr ? *reinterpret_cast<const uint8_t* const*>(arr + SP_CHILDTABLE) : nullptr;
	const uint8_t* const elems = child ? *reinterpret_cast<const uint8_t* const*>(child + ST_PROPS) : nullptr;
	if (!elems || *reinterpret_cast<const int*>(elems + SP_TYPE) != static_cast<int>(SendPropType::DPT_Vector))
		return nullptr;
	return elems;
}

static void Arsenal_InitRaw(uint8_t* dst, const uint8_t* donor, const char* name, int offset, int size,
	DTExtendProxyFn proxy)
{
	memcpy(dst, donor, SP_SIZE);
	*reinterpret_cast<int*>(dst + SP_FLAGS) &= ~0x100;
	*reinterpret_cast<int*>(dst + SP_NELEMENTS) = 1;
	*reinterpret_cast<int*>(dst + SP_OFFSET) = offset;
	*reinterpret_cast<int*>(dst + SP_SIZEOFVAR) = size;
	*reinterpret_cast<const char**>(dst + SP_VARNAME) = name;
	*reinterpret_cast<uint8_t*>(dst + SP_PRIORITY) = 128;
	if (proxy)
		*reinterpret_cast<uintptr_t*>(dst + 0x60) = reinterpret_cast<uintptr_t>(proxy);
}

static void Arsenal_InitByte(uint8_t* dst, const uint8_t* intDonor, const char* name, int offset, int nBits)
{
	Arsenal_InitRaw(dst, intDonor, name, offset, 1, &Arsenal_ByteProxy);
	*reinterpret_cast<int*>(dst + SP_TYPE) = static_cast<int>(SendPropType::DPT_Int);
	*reinterpret_cast<int*>(dst + SP_NBITS) = nBits;
	*reinterpret_cast<int*>(dst + SP_FLAGS) |= 1; // unsigned
}

// Inline array: flat donor shape, S30 element order, absolute element offsets.
static bool Arsenal_InitArray(uint8_t* dst, const uint8_t* arrDonor, ClonePool& pool, const char* name, int count,
	int baseOffset, int stride, const uint8_t* elemDonor, DTExtendProxyFn proxy, int forcedByteBits)
{
	uint8_t* const child = static_cast<uint8_t*>(pool.alloc(NR_SENDTABLE_SIZE));
	uint8_t* const elems = static_cast<uint8_t*>(pool.alloc(static_cast<size_t>(count) * SP_SIZE));
	if (!child || !elems)
		return false;

	const uint8_t* const donorChild = *reinterpret_cast<const uint8_t* const*>(arrDonor + SP_CHILDTABLE);
	memcpy(child, donorChild, NR_SENDTABLE_SIZE);
	for (int e = 0; e < count; ++e)
	{
		uint8_t* const ep = elems + static_cast<uint64_t>(e) * SP_SIZE;
		if (forcedByteBits > 0)
			Arsenal_InitByte(ep, elemDonor, s_elemNames[e], baseOffset + e * stride, forcedByteBits);
		else
			Arsenal_InitRaw(ep, elemDonor, s_elemNames[e], baseOffset + e * stride, stride, proxy);
	}
	*reinterpret_cast<uint8_t**>(child + ST_PROPS) = elems;
	*reinterpret_cast<int*>(child + ST_NPROPS) = count;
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
	*reinterpret_cast<uintptr_t*>(dst + SP_DATATABLEPROXY) = reinterpret_cast<uintptr_t>(&Arsenal_TableProxy);
	return true;
}

static bool Arsenal_StateRangeIsFree(void)
{
	const int begin = ARSENAL_STATE_OFFSET;
	const int end = ARSENAL_STATE_OFFSET + ARSENAL_STATE_SIZE;
	static const char* const s_baseTables[] = { "DT_BaseEntity", "DT_BaseAnimating", "DT_BreakableProp", "DT_DynamicProp" };

	bool bFree = true;
	for (int i = 0; i < s_assignedCount; ++i)
	{
		const AssignedOffset& a = s_assigned[i];
		if (!a.resolved || !a.tableName || a.offset < begin || a.offset >= end)
			continue;
		for (const char* const base : s_baseTables)
		{
			if (strcmp(a.tableName, base) == 0)
			{
				Warning(eDLL_T::SERVER, "[ARSENAL] state range overlaps appended prop %s.%s at 0x%X\n",
					a.tableName, a.propName ? a.propName : "?", a.offset);
				bFree = false;
			}
		}
	}
	return bFree;
}

bool ArsenalProp_BuildWrapper(uint8_t* wrapperRoot, uint8_t* parentWrapper, ClonePool& pool,
	void** tables, int count, const void* pServerClass)
{
	if (!wrapperRoot || !parentWrapper || !pServerClass)
		return false;
	if (!Arsenal_StateRangeIsFree())
		return false;

	struct NativeProp_t { const char* source; const char* wire; };
	static const NativeProp_t s_head[] = {
		{ "m_cellX", "m_cellX" }, { "m_cellY", "m_cellY" }, { "m_cellZ", "m_cellZ" },
		{ "m_localOrigin", "m_localOrigin" }, { "m_localAngles", "m_localAngles" },
		{ "m_nModelIndex", "m_nModelIndex" }, { "m_nSkin", "m_nSkin" }, { "m_skinMod", "m_skinMod" },
		{ "m_scriptNameIndex", "m_scriptNameIndex" }, { "m_fadeDist", "m_fadeDist" },
		{ "m_iSignifierName", "m_iSignifierName" }, { "m_CollisionGroup", "m_CollisionGroup" },
		{ "m_Collision", "m_Collision" },
	};
	static const NativeProp_t s_mid[] = {
		{ "m_usableType", "m_usableType" }, { "m_usablePriority", "m_usablePriority" },
		{ "m_usableDistanceOverride", "m_usableDistanceOverride" }, { "m_usableFOV", "m_usableFOV" },
		{ "m_usePromptSize", "m_usePromptSize" }, { "m_realmsBitMask", "m_realmsBitMask" },
		{ "m_nBody", "m_serverBody" }, { "m_phaseShiftFlags", "m_phaseShiftFlags" },
	};

	constexpr int kPropCount = 37;
	uint8_t* const props = static_cast<uint8_t*>(pool.alloc(kPropCount * SP_SIZE));
	if (!props)
		return false;

	int n = 0;
	const auto copyNative = [&](const NativeProp_t& np) -> bool
	{
		const uint8_t* const src = Arsenal_FindNativeProp(parentWrapper, np.source);
		if (!src)
		{
			Warning(eDLL_T::SERVER, "[ARSENAL] native prop %s not in the parent tree\n", np.source);
			return false;
		}
		uint8_t* const dst = props + static_cast<uint64_t>(n++) * SP_SIZE;
		memcpy(dst, src, SP_SIZE);
		*reinterpret_cast<const char**>(dst + SP_VARNAME) = np.wire;
		return true;
	};

	for (const NativeProp_t& np : s_head)
	{
		if (!copyNative(np))
			return false;
	}

	// Sent by DT_ScriptProp, not the prop_dynamic chain; its backing field is on the base entity.
	{
		const uint8_t* const scriptProp = DTExtend_FindTableByName("DT_ScriptProp");
		const uint8_t* const src = scriptProp ? Arsenal_FindNativeProp(scriptProp, "m_minimapData") : nullptr;
		const uint8_t* const srcChild = src ? *reinterpret_cast<const uint8_t* const*>(src + SP_CHILDTABLE) : nullptr;
		uint8_t* const clonedChild = srcChild ? DeepCloneSendTable(srcChild, pool) : nullptr;
		if (!clonedChild)
		{
			Warning(eDLL_T::SERVER, "[ARSENAL] m_minimapData donor missing\n");
			return false;
		}
		uint8_t* const dst = props + static_cast<uint64_t>(n++) * SP_SIZE;
		memcpy(dst, src, SP_SIZE);
		*reinterpret_cast<uintptr_t*>(dst + SP_CHILDTABLE) = reinterpret_cast<uintptr_t>(clonedChild);
	}

	for (const NativeProp_t& np : s_mid)
	{
		if (!copyNative(np))
			return false;
	}

	const uint8_t* const intDonor = DTExtend_FindCleanTemplateProp(static_cast<int>(SendPropType::DPT_Int));
	const uint8_t* const timeDonor = DTExtend_FindCleanTemplateProp(static_cast<int>(SendPropType::DPT_Time));
	const uint8_t* const floatDonor = Arsenal_FindNoScaleFloat(parentWrapper);
	const uint8_t* const vectorDonor = Arsenal_FindWorldVectorDonor();
	const uint8_t* const arrDonor = BreachableGlass_FindInlineArrayDonor(tables, count);
	if (!intDonor || !timeDonor || !floatDonor || !vectorDonor || !arrDonor)
	{
		Warning(eDLL_T::SERVER, "[ARSENAL] donors missing (int %p time %p float %p vector %p array %p)\n",
			intDonor, timeDonor, floatDonor, vectorDonor, arrDonor);
		return false;
	}

	const auto next = [&]() -> uint8_t* { return props + static_cast<uint64_t>(n++) * SP_SIZE; };
	const auto off = [](size_t member) -> int { return ARSENAL_STATE_OFFSET + static_cast<int>(member); };

	Arsenal_InitRaw(next(), floatDonor, "m_itemRespawnDuration", off(offsetof(ArsenalState_t, itemRespawnDuration)),
		sizeof(float), &Arsenal_FloatProxy);
	if (!Arsenal_InitArray(next(), arrDonor, pool, "m_itemRespawnEndTime", kMaxItems,
			off(offsetof(ArsenalState_t, itemRespawnEndTime)), sizeof(float), timeDonor, nullptr, 0)
		|| !Arsenal_InitArray(next(), arrDonor, pool, "m_specialItemDuration", kMaxSpecialItems,
			off(offsetof(ArsenalState_t, specialItemDuration)), sizeof(float), floatDonor, &Arsenal_FloatProxy, 0)
		|| !Arsenal_InitArray(next(), arrDonor, pool, "m_specialItemIndex", kMaxSpecialItems,
			off(offsetof(ArsenalState_t, specialItemIndex)), 1, intDonor, nullptr, 8))
	{
		return false;
	}

	Arsenal_InitRaw(next(), vectorDonor, "m_consolePos0", off(offsetof(ArsenalState_t, consolePos)),
		12, &Arsenal_VectorProxy);
	Arsenal_InitRaw(next(), vectorDonor, "m_consolePos1", off(offsetof(ArsenalState_t, consolePos) + 12),
		12, &Arsenal_VectorProxy);
	Arsenal_InitRaw(next(), vectorDonor, "m_consoleObbMins", off(offsetof(ArsenalState_t, consoleObbMins)),
		12, &Arsenal_VectorProxy);
	Arsenal_InitRaw(next(), vectorDonor, "m_consoleObbMaxs", off(offsetof(ArsenalState_t, consoleObbMaxs)),
		12, &Arsenal_VectorProxy);
	Arsenal_InitRaw(next(), floatDonor, "m_consoleMaxInteractAngle", off(offsetof(ArsenalState_t, consoleMaxInteractAngle)),
		sizeof(float), &Arsenal_FloatProxy);

	Arsenal_InitByte(next(), intDonor, "m_specialItemCount", off(offsetof(ArsenalState_t, specialItemCount)), 8);
	Arsenal_InitByte(next(), intDonor, "m_ammoType", off(offsetof(ArsenalState_t, ammoType)), 8);
	Arsenal_InitByte(next(), intDonor, "m_itemCount", off(offsetof(ArsenalState_t, itemCount)), 8);
	Arsenal_InitByte(next(), intDonor, "m_groupNumber", off(offsetof(ArsenalState_t, groupNumber)), 8);
	Arsenal_InitByte(next(), intDonor, "m_consoleIsBusy0", off(offsetof(ArsenalState_t, consoleIsBusy)), 1);
	Arsenal_InitByte(next(), intDonor, "m_consoleIsBusy1", off(offsetof(ArsenalState_t, consoleIsBusy) + 1), 1);

	if (n != kPropCount)
	{
		Warning(eDLL_T::SERVER, "[ARSENAL] built %d props, the client table has %d\n", n, kPropCount);
		return false;
	}

	memcpy(wrapperRoot, parentWrapper, NR_SENDTABLE_SIZE);
	*reinterpret_cast<uint8_t**>(wrapperRoot + ST_PROPS) = props;
	*reinterpret_cast<int*>(wrapperRoot + ST_NPROPS) = kPropCount;
	*reinterpret_cast<const char**>(wrapperRoot + ST_NETTABLENAME) = "DT_ArsenalProp";
	*reinterpret_cast<uintptr_t*>(wrapperRoot + 0x4C0) = 0;
	*reinterpret_cast<uintptr_t*>(wrapperRoot + 0x508) = 0;

	// Donor copies still name their source class; the pack resolves the struct base through the parent table.
	DTExtend_FixParentTablesInTree(wrapperRoot);

	s_pArsenalClass = pServerClass;
	s_bWrapperBuilt = true;
	Msg(eDLL_T::SERVER, "[ARSENAL] DT_ArsenalProp built flat: %d props\n", n);
	return true;
}

//-----------------------------------------------------------------------------
// Use test
//-----------------------------------------------------------------------------
static inline float Arsenal_Dot(const float* a, const float* b)
{
	return a[0] * b[0] + a[1] * b[1] + a[2] * b[2];
}

// Segment start + t * delta, t in [0,1], against the box at center with the given axes.
static bool Arsenal_RayHitsObb(const float* start, const float* delta, const float* center,
	const ArsenalState_t* s)
{
	const float rel[3] = { start[0] - center[0], start[1] - center[1], start[2] - center[2] };
	const float* const axes[3] = { s->axisX, s->axisY, s->axisZ };

	float tMin = 0.0f;
	float tMax = 1.0f;
	for (int i = 0; i < 3; ++i)
	{
		const float o = Arsenal_Dot(rel, axes[i]);
		const float d = Arsenal_Dot(delta, axes[i]);
		const float lo = s->consoleObbMins[i];
		const float hi = s->consoleObbMaxs[i];
		if (d == 0.0f)
		{
			if (o < lo || o > hi)
				return false;
			continue;
		}
		float t0 = (lo - o) / d;
		float t1 = (hi - o) / d;
		if (t0 > t1)
		{
			const float tmp = t0;
			t0 = t1;
			t1 = tmp;
		}
		if (t0 > tMin)
			tMin = t0;
		if (t1 < tMax)
			tMax = t1;
		if (tMin > tMax)
			return false;
	}
	return true;
}

enum ArsenalUseReject_t
{
	ARSENAL_USE_OK,
	ARSENAL_USE_NO_CONSOLE_FACING,
	ARSENAL_USE_MISSED_OBB,
};

bool ArsenalProp_CanUse(const void* entity, const Vector3D& eyePos, const QAngle& eyeAngles)
{
	const ArsenalState_t* const s = Arsenal_State(entity);
	const float eye[3] = { eyePos.x, eyePos.y, eyePos.z };

	Vector3D forward;
	AngleVectors(eyeAngles, &forward);
	const float delta[3] = { forward.x * kUseCheckDistance, forward.y * kUseCheckDistance, forward.z * kUseCheckDistance };

	ArsenalUseReject_t reject = ARSENAL_USE_NO_CONSOLE_FACING;
	float dots[kConsoleCount] = {};
	for (int console = 0; console < kConsoleCount; ++console)
	{
		if (s->consoleIsBusy[console])
			continue;
		const float* const pos = s->consolePos[console];
		const float to[3] = { pos[0] - eye[0], pos[1] - eye[1], pos[2] - eye[2] };
		const float len = sqrtf(Arsenal_Dot(to, to));
		const float inv = 1.0f / (len > FLT_MIN ? len : FLT_MIN);
		const float sign = console == 0 ? 1.0f : -1.0f;
		const float dot = sign * inv * Arsenal_Dot(to, s->axisY);
		dots[console] = dot;
		if (dot <= s->cosMaxAngle)
			continue;

		if (Arsenal_RayHitsObb(eye, delta, pos, s))
		{
			static int s_nOffered = 0;
			if (bridge_arsenal_diag.GetBool() && s_nOffered < 32)
			{
				++s_nOffered;
				Msg(eDLL_T::SERVER, "[ARSENAL] use offered: console %d\n", console);
			}
			return true;
		}
		reject = ARSENAL_USE_MISSED_OBB;
	}

	if (bridge_arsenal_diag.GetBool())
	{
		static int s_nLogged = 0;
		if (s_nLogged < 32)
		{
			++s_nLogged;
			Msg(eDLL_T::SERVER, "[ARSENAL] use rejected: %s; eye %.0f %.0f %.0f, facing %.2f %.2f, needs over %.2f, consoles %.0f %.0f %.0f / %.0f %.0f %.0f, busy %d %d\n",
				reject == ARSENAL_USE_MISSED_OBB ? "aim missed the console box" : "no free console faces the eye",
				eye[0], eye[1], eye[2], dots[0], dots[1], s->cosMaxAngle,
				s->consolePos[0][0], s->consolePos[0][1], s->consolePos[0][2],
				s->consolePos[1][0], s->consolePos[1][1], s->consolePos[1][2],
				s->consoleIsBusy[0] ? 1 : 0, s->consoleIsBusy[1] ? 1 : 0);
		}
	}
	return false;
}

//-----------------------------------------------------------------------------
// Script natives
//-----------------------------------------------------------------------------
static ArsenalState_t* Arsenal_StateForNative(HSQUIRRELVM v, const char* pszNative, const void** ppEnt)
{
	SQEntity ent = nullptr;
	if (!v_sq_getentity(v, &ent) || !ent)
		return nullptr;
	if (!ArsenalProp_IsArsenal(ent))
	{
		static int s_nLogged = 0;
		if (s_nLogged++ < 16)
			Warning(eDLL_T::SERVER, "[ARSENAL] %s on a non-arsenal entity, or before DispatchSpawn\n", pszNative);
		return nullptr;
	}
	if (ppEnt)
		*ppEnt = ent;
	return Arsenal_State(ent);
}

static void Arsenal_NativeWarn(const char* pszNative, const char* pszWhy)
{
	static int s_nLogged = 0;
	if (s_nLogged++ < 32)
		Warning(eDLL_T::SERVER, "[ARSENAL] %s rejected: %s\n", pszNative, pszWhy);
}

static bool Arsenal_ReadVector(HSQUIRRELVM v, SQInteger idx, float* out)
{
	const SQVector3D* pVec = nullptr;
	if (SQ_FAILED(sq_getvector(v, idx, &pVec)) || !pVec)
		return false;
	if (!std::isfinite(pVec->x) || !std::isfinite(pVec->y) || !std::isfinite(pVec->z))
		return false;
	out[0] = pVec->x;
	out[1] = pVec->y;
	out[2] = pVec->z;
	return true;
}

#define ARSENAL_BYTE_ACCESSORS(GetName, SetName, field, maxValue) \
	static SQRESULT Script_##GetName(HSQUIRRELVM v) \
	{ \
		const ArsenalState_t* const s = Arsenal_StateForNative(v, #GetName, nullptr); \
		sq_pushinteger(v, s ? static_cast<SQInteger>(s->field) : 0); \
		SCRIPT_CHECK_AND_RETURN(v, SQ_OK); \
	} \
	static SQRESULT Script_##SetName(HSQUIRRELVM v) \
	{ \
		const void* ent = nullptr; \
		ArsenalState_t* const s = Arsenal_StateForNative(v, #SetName, &ent); \
		SQInteger value = 0; \
		if (SQ_FAILED(sq_getinteger(v, 2, &value))) \
			return SQ_ERROR; \
		if (s) \
		{ \
			if (value < 0 || value > (maxValue)) \
				Arsenal_NativeWarn(#SetName, "value out of range"); \
			else \
			{ \
				s->field = static_cast<uint8_t>(value); \
				Arsenal_MarkDirty(ent); \
			} \
		} \
		SCRIPT_CHECK_AND_RETURN(v, SQ_OK); \
	}

ARSENAL_BYTE_ACCESSORS(GetAmmoType, SetAmmoType, ammoType, 255)
ARSENAL_BYTE_ACCESSORS(GetGroupNumber, SetGroupNumber, groupNumber, 255)

static SQRESULT Script_GetItemCount(HSQUIRRELVM v)
{
	const ArsenalState_t* const s = Arsenal_StateForNative(v, "GetItemCount", nullptr);
	sq_pushinteger(v, s ? static_cast<SQInteger>(s->itemCount) : 0);
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT Script_SetItemCount(HSQUIRRELVM v)
{
	const void* ent = nullptr;
	ArsenalState_t* const s = Arsenal_StateForNative(v, "SetItemCount", &ent);
	SQInteger value = 0;
	if (SQ_FAILED(sq_getinteger(v, 2, &value)))
		return SQ_ERROR;
	if (s)
	{
		if (value < kMinItems || value > kMaxItems)
			Arsenal_NativeWarn("SetItemCount", "count outside 4..10");
		else
		{
			s->itemCount = static_cast<uint8_t>(value);
			Arsenal_MarkDirty(ent);
		}
	}
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT Script_GetItemRespawnDuration(HSQUIRRELVM v)
{
	const ArsenalState_t* const s = Arsenal_StateForNative(v, "GetItemRespawnDuration", nullptr);
	SQInteger idx = 0;
	if (SQ_FAILED(sq_getinteger(v, 2, &idx)))
		return SQ_ERROR;
	float result = 0.0f;
	if (s && idx >= 0 && idx < s->itemCount)
	{
		result = s->itemRespawnDuration;
		for (int i = 0; i < s->specialItemCount && i < kMaxSpecialItems; ++i)
		{
			if (s->specialItemIndex[i] == idx)
			{
				result = s->specialItemDuration[i];
				break;
			}
		}
	}
	sq_pushfloat(v, result);
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT Script_SetItemRespawnDuration(HSQUIRRELVM v)
{
	const void* ent = nullptr;
	ArsenalState_t* const s = Arsenal_StateForNative(v, "SetItemRespawnDuration", &ent);
	SQFloat value = 0.0f;
	if (SQ_FAILED(sq_getfloat(v, 2, &value)))
		return SQ_ERROR;
	if (s)
	{
		if (!std::isfinite(value) || value < 0.0f)
			Arsenal_NativeWarn("SetItemRespawnDuration", "bad duration");
		else
		{
			s->itemRespawnDuration = value;
			Arsenal_MarkDirty(ent);
		}
	}
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT Script_GetItemRespawnEndTime(HSQUIRRELVM v)
{
	const ArsenalState_t* const s = Arsenal_StateForNative(v, "GetItemRespawnEndTime", nullptr);
	SQInteger idx = 0;
	if (SQ_FAILED(sq_getinteger(v, 2, &idx)))
		return SQ_ERROR;
	sq_pushfloat(v, (s && idx >= 0 && idx < s->itemCount) ? s->itemRespawnEndTime[idx] : 0.0f);
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT Script_SetItemRespawnEndTime(HSQUIRRELVM v)
{
	const void* ent = nullptr;
	ArsenalState_t* const s = Arsenal_StateForNative(v, "SetItemRespawnEndTime", &ent);
	SQInteger idx = 0;
	SQFloat value = 0.0f;
	if (SQ_FAILED(sq_getinteger(v, 2, &idx)) || SQ_FAILED(sq_getfloat(v, 3, &value)))
		return SQ_ERROR;
	if (s)
	{
		if (idx < 0 || idx >= s->itemCount || !std::isfinite(value))
			Arsenal_NativeWarn("SetItemRespawnEndTime", "bad slot or time");
		else
		{
			s->itemRespawnEndTime[idx] = value;
			Arsenal_MarkDirty(ent);
		}
	}
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT Script_SetSpecialItem(HSQUIRRELVM v)
{
	const void* ent = nullptr;
	ArsenalState_t* const s = Arsenal_StateForNative(v, "SetSpecialItem", &ent);
	SQInteger idx = 0;
	SQFloat duration = 0.0f;
	if (SQ_FAILED(sq_getinteger(v, 2, &idx)) || SQ_FAILED(sq_getfloat(v, 3, &duration)))
		return SQ_ERROR;
	if (s)
	{
		if (idx < 0 || idx >= kMaxItems || !std::isfinite(duration) || duration < 0.0f
			|| s->specialItemCount >= kMaxSpecialItems)
		{
			Arsenal_NativeWarn("SetSpecialItem", "bad slot, duration, or the 4 special slots are full");
		}
		else
		{
			s->specialItemIndex[s->specialItemCount] = static_cast<uint8_t>(idx);
			s->specialItemDuration[s->specialItemCount] = duration;
			++s->specialItemCount;
			Arsenal_MarkDirty(ent);
		}
	}
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT Script_ClearSpecialItems(HSQUIRRELVM v)
{
	const void* ent = nullptr;
	ArsenalState_t* const s = Arsenal_StateForNative(v, "ClearSpecialItems", &ent);
	if (s)
	{
		s->specialItemCount = 0;
		Arsenal_MarkDirty(ent);
	}
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT Script_SetConsoleGeometry(HSQUIRRELVM v)
{
	const void* ent = nullptr;
	ArsenalState_t* const s = Arsenal_StateForNative(v, "SetConsoleGeometry", &ent);
	float pos0[3], pos1[3], mins[3], maxs[3], angles[3];
	SQFloat maxAngle = 0.0f;
	if (!Arsenal_ReadVector(v, 2, pos0) || !Arsenal_ReadVector(v, 3, pos1) || !Arsenal_ReadVector(v, 4, mins)
		|| !Arsenal_ReadVector(v, 5, maxs) || SQ_FAILED(sq_getfloat(v, 6, &maxAngle))
		|| !Arsenal_ReadVector(v, 7, angles))
	{
		Arsenal_NativeWarn("SetConsoleGeometry", "bad or non-finite arguments");
		SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
	}
	if (s && std::isfinite(maxAngle))
	{
		memcpy(s->consolePos[0], pos0, sizeof(pos0));
		memcpy(s->consolePos[1], pos1, sizeof(pos1));
		memcpy(s->consoleObbMins, mins, sizeof(mins));
		memcpy(s->consoleObbMaxs, maxs, sizeof(maxs));
		s->consoleMaxInteractAngle = maxAngle;
		s->cosMaxAngle = static_cast<float>(cos(maxAngle / 180.0f * 3.141592653589793));

		// Entity transform columns: X forward, Y left, Z up.
		Vector3D forward, right, up;
		AngleVectors(QAngle(angles[0], angles[1], angles[2]), &forward, &right, &up);
		s->axisX[0] = forward.x; s->axisX[1] = forward.y; s->axisX[2] = forward.z;
		s->axisY[0] = -right.x;  s->axisY[1] = -right.y;  s->axisY[2] = -right.z;
		s->axisZ[0] = up.x;      s->axisZ[1] = up.y;      s->axisZ[2] = up.z;
		Arsenal_MarkDirty(ent);
	}
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT Script_GetClosestConsolePosition(HSQUIRRELVM v)
{
	const ArsenalState_t* const s = Arsenal_StateForNative(v, "GetClosestConsolePosition", nullptr);
	float from[3] = { 0.0f, 0.0f, 0.0f };
	if (!Arsenal_ReadVector(v, 2, from))
		Arsenal_NativeWarn("GetClosestConsolePosition", "bad position");

	SQVector3D result = { 0.0f, 0.0f, 0.0f };
	if (s)
	{
		const float* const p0 = s->consolePos[0];
		const float* const p1 = s->consolePos[1];
		const float a[3] = { p0[0] - from[0], p0[1] - from[1], p0[2] - from[2] };
		const float b[3] = { p1[0] - from[0], p1[1] - from[1], p1[2] - from[2] };
		const float* const closest = Arsenal_Dot(b, b) <= Arsenal_Dot(a, a) ? p1 : p0;
		result.x = closest[0];
		result.y = closest[1];
		result.z = closest[2];
	}
	sq_pushvector(v, &result);
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT Script_IsConsoleBusy(HSQUIRRELVM v)
{
	const ArsenalState_t* const s = Arsenal_StateForNative(v, "IsConsoleBusy", nullptr);
	SQInteger idx = 0;
	if (SQ_FAILED(sq_getinteger(v, 2, &idx)))
		return SQ_ERROR;
	sq_pushbool(v, (s && idx >= 0 && idx < kConsoleCount && s->consoleIsBusy[idx]) ? SQTrue : SQFalse);
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT Script_SetConsoleBusy(HSQUIRRELVM v)
{
	const void* ent = nullptr;
	ArsenalState_t* const s = Arsenal_StateForNative(v, "SetConsoleBusy", &ent);
	SQInteger idx = 0;
	SQBool busy = SQFalse;
	if (SQ_FAILED(sq_getinteger(v, 2, &idx)) || SQ_FAILED(sq_getbool(v, 3, &busy)))
		return SQ_ERROR;
	if (s)
	{
		if (idx < 0 || idx >= kConsoleCount)
			Arsenal_NativeWarn("SetConsoleBusy", "console index out of range");
		else
		{
			s->consoleIsBusy[idx] = busy ? 1 : 0;
			Arsenal_MarkDirty(ent);
		}
	}
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

void ArsenalProp_RegisterScriptFunctions(ScriptClassDescriptor_t* entityStruct)
{
	if (!entityStruct)
		return;

	const auto add = [entityStruct](const char* name, const char* scriptName, const char* help,
		const char* ret, const char* params, ScriptFunctionBindingStorageType_t fn)
	{
		entityStruct->AddFunction(name, scriptName, help, ret, params, false, fn);
	};

	add("GetAmmoType", "Script_GetAmmoType", "Arsenal ammo type.", "int", "", Script_GetAmmoType);
	add("SetAmmoType", "Script_SetAmmoType", "Sets the arsenal ammo type.", "void", "int ammoType", Script_SetAmmoType);
	add("GetGroupNumber", "Script_GetGroupNumber", "Arsenal group number.", "int", "", Script_GetGroupNumber);
	add("SetGroupNumber", "Script_SetGroupNumber", "Sets the arsenal group number.", "void", "int group", Script_SetGroupNumber);
	add("GetItemCount", "Script_GetItemCount", "Arsenal item slots.", "int", "", Script_GetItemCount);
	add("SetItemCount", "Script_SetItemCount", "Sets the arsenal item slots, 4 to 10.", "void", "int count", Script_SetItemCount);
	add("GetItemRespawnDuration", "Script_GetItemRespawnDuration", "Respawn duration of an arsenal slot.", "float", "int index", Script_GetItemRespawnDuration);
	add("SetItemRespawnDuration", "Script_SetItemRespawnDuration", "Default respawn duration of the arsenal slots.", "void", "float duration", Script_SetItemRespawnDuration);
	add("GetItemRespawnEndTime", "Script_GetItemRespawnEndTime", "Respawn end time of an arsenal slot.", "float", "int index", Script_GetItemRespawnEndTime);
	add("SetItemRespawnEndTime", "Script_SetItemRespawnEndTime", "Sets the respawn end time of an arsenal slot.", "void", "int index, float endTime", Script_SetItemRespawnEndTime);
	add("SetSpecialItem", "Script_SetSpecialItem", "Gives an arsenal slot its own respawn duration, up to 4.", "void", "int index, float duration", Script_SetSpecialItem);
	add("ClearSpecialItems", "Script_ClearSpecialItems", "Clears the arsenal per-slot respawn durations.", "void", "", Script_ClearSpecialItems);
	add("SetConsoleGeometry", "Script_SetConsoleGeometry", "Sets the arsenal consoles: world positions, box, max interact angle, entity angles.", "void",
		"vector pos0, vector pos1, vector mins, vector maxs, float maxInteractAngle, vector angles", Script_SetConsoleGeometry);
	add("GetClosestConsolePosition", "Script_GetClosestConsolePosition", "Closest arsenal console to a position.", "vector", "vector position", Script_GetClosestConsolePosition);
	add("IsConsoleBusy", "Script_IsConsoleBusy", "True if an arsenal console is in use.", "bool", "int console", Script_IsConsoleBusy);
	add("SetConsoleBusy", "Script_SetConsoleBusy", "Marks an arsenal console in use.", "void", "int console, bool busy", Script_SetConsoleBusy);
}
