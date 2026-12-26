//=============================================================================//
//
// Purpose: DT_LocalPlayerExclusive.m_touchingSlipTriggers* for the S30 client.
//
// The S30 client predicts slip from a list it fills on trigger StartTouch: up
// to 6 entries of { trigger origin, slip direction, speed, acceleration },
// one per distinct trigger origin. The dedi keeps its own list of trigger
// handles in the player; these props publish that list in the client's shape
// so the predicted values have a server record to restore and compare.
//
//=============================================================================//
#include "core/stdafx.h"
#include "slip_touch_wire.h"
#include "public/dt_common.h"
#include "tier1/convar.h"
#include "game/shared/dt_extend.h"
#include "game/shared/edict_dirty.h"
#include "game/shared/sdk_entity_state.h"
#include "game/shared/activity_s3_to_s21.h"
#include "tier0/commandline.h"
#include <cstring>

// CPlayer (server half): EHANDLE list filled by CTriggerSlip::StartTouch, int64 count.
static constexpr ptrdiff_t kPlayerSlipHandles = 26992;
static constexpr ptrdiff_t kPlayerSlipCount = 27056;
static constexpr int kPlayerSlipCapacity = 16;

// CTriggerSlip (server half).
static constexpr ptrdiff_t kSlipDirection = 3296;
static constexpr ptrdiff_t kSlipSpeed = 3308;
static constexpr ptrdiff_t kSlipAcceleration = 3312;
static constexpr int kSlipMinAlloc = 3316;

static constexpr ptrdiff_t kEntityServerClass = 0x50;
static constexpr ptrdiff_t kEntityAbsOrigin = 0x450;

// The client's list size.
static constexpr int kWireSlots = 6;

// Changeframe slots inside the dedi's own slip list; the proxies never read them.
static constexpr int kOffOrigin = static_cast<int>(kPlayerSlipHandles);
static constexpr int kOffDirection = kOffOrigin + kWireSlots;
static constexpr int kOffSpeed = kOffDirection + kWireSlots;
static constexpr int kOffAcceleration = kOffSpeed + kWireSlots;
static constexpr int kOffCount = kOffAcceleration + kWireSlots;
static_assert(kOffCount + 4 <= kPlayerSlipCount + 8, "changeframe slots must stay inside the slip list");

static ConVar bridge_slip_touch_wire("bridge_slip_touch_wire", "1", FCVAR_RELEASE,
	"Publish the player's touching slip triggers to the S30 client (read once at SendTable init).");

static ConVar bridge_slip_touch_wire_diag("bridge_slip_touch_wire_diag", "1", FCVAR_DEVELOPMENTONLY,
	"[SLIP-WIRE] first encodes and list changes, rate-limited.");

static bool s_bBuilt = false;
static volatile LONG s_nDiagLines = 0;

struct SlipEntry_t
{
	float origin[3];
	float direction[3];
	float speed;
	float acceleration;
};

static bool SlipTouchWire_IsSlipTrigger(const uint8_t* pEnt)
{
	const uint8_t* const pClass = *reinterpret_cast<const uint8_t* const*>(pEnt + kEntityServerClass);
	if (!pClass)
		return false;
	const char* const pszName = *reinterpret_cast<const char* const*>(pClass);
	if (!pszName || !strstr(pszName, "TriggerSlip"))
		return false;
	return *reinterpret_cast<const int*>(pClass + FACT_ALLOCSIZE) >= kSlipMinAlloc;
}

bool SlipTouchWire_IsSlipTriggerEntity(const void* pEnt)
{
	return pEnt && SlipTouchWire_IsSlipTrigger(static_cast<const uint8_t*>(pEnt));
}

// The client's list: dedi touch order, one entry per distinct origin, at most 6.
static int SlipTouchWire_Collect(const void* pPlayer, SlipEntry_t* pOut)
{
	if (!pPlayer)
		return 0;
	const uint8_t* const p = static_cast<const uint8_t*>(pPlayer);
	int64_t nHandles = *reinterpret_cast<const int64_t*>(p + kPlayerSlipCount);
	if (nHandles <= 0)
		return 0;
	if (nHandles > kPlayerSlipCapacity)
		nHandles = kPlayerSlipCapacity;

	const uint32_t* const pHandles = reinterpret_cast<const uint32_t*>(p + kPlayerSlipHandles);
	int n = 0;
	for (int64_t i = 0; i < nHandles && n < kWireSlots; ++i)
	{
		const uint8_t* const pTrig = static_cast<const uint8_t*>(
			SDKEntityState_Resolve(SDKEntityHandle(pHandles[i]), ESide::Server));
		if (!pTrig || !SlipTouchWire_IsSlipTrigger(pTrig))
			continue;

		const float* const origin = reinterpret_cast<const float*>(pTrig + kEntityAbsOrigin);
		bool bDuplicate = false;
		for (int k = 0; k < n; ++k)
		{
			if (pOut[k].origin[0] == origin[0] && pOut[k].origin[1] == origin[1] && pOut[k].origin[2] == origin[2])
			{
				bDuplicate = true;
				break;
			}
		}
		if (bDuplicate)
			continue;

		SlipEntry_t& e = pOut[n++];
		memcpy(e.origin, origin, sizeof(e.origin));
		memcpy(e.direction, pTrig + kSlipDirection, sizeof(e.direction));
		e.speed = *reinterpret_cast<const float*>(pTrig + kSlipSpeed);
		e.acceleration = *reinterpret_cast<const float*>(pTrig + kSlipAcceleration);
	}
	return n;
}

static int SlipTouchWire_Slot(const void* pProp, int nBase)
{
	return (*reinterpret_cast<const int*>(static_cast<const uint8_t*>(pProp) + SP_OFFSET) & 0xFFFFF) - nBase;
}

static void SlipTouchWire_Diag(const void* pPlayer, int nCount)
{
	if (!bridge_slip_touch_wire_diag.GetBool() || nCount <= 0)
		return;
	if (InterlockedIncrement(&s_nDiagLines) <= 8)
		Msg(eDLL_T::SERVER, "[SLIP-WIRE] encode player=%p entries=%d\n", pPlayer, nCount);
}

static void __fastcall SlipTouchWire_VectorProxy(void* pProp, void* pStruct,
	void* /*pData*/, void* pOut, int /*iElement*/, int /*objectID*/)
{
	if (!pOut)
		return;
	memset(pOut, 0, 24);
	SlipEntry_t entries[kWireSlots];
	const int n = SlipTouchWire_Collect(pStruct, entries);
	const int off = *reinterpret_cast<const int*>(static_cast<const uint8_t*>(pProp) + SP_OFFSET) & 0xFFFFF;
	const bool bOrigin = off < kOffDirection;
	const int slot = SlipTouchWire_Slot(pProp, bOrigin ? kOffOrigin : kOffDirection);
	if (slot < 0 || slot >= n)
		return;
	memcpy(pOut, bOrigin ? entries[slot].origin : entries[slot].direction, 12);
}

static void __fastcall SlipTouchWire_FloatProxy(void* pProp, void* pStruct,
	void* /*pData*/, void* pOut, int /*iElement*/, int /*objectID*/)
{
	if (!pOut)
		return;
	memset(pOut, 0, 24);
	SlipEntry_t entries[kWireSlots];
	const int n = SlipTouchWire_Collect(pStruct, entries);
	const int off = *reinterpret_cast<const int*>(static_cast<const uint8_t*>(pProp) + SP_OFFSET) & 0xFFFFF;
	const bool bSpeed = off < kOffAcceleration;
	const int slot = SlipTouchWire_Slot(pProp, bSpeed ? kOffSpeed : kOffAcceleration);
	if (slot < 0 || slot >= n)
		return;
	*static_cast<float*>(pOut) = bSpeed ? entries[slot].speed : entries[slot].acceleration;
}

static void __fastcall SlipTouchWire_CountProxy(void* /*pProp*/, void* pStruct,
	void* /*pData*/, void* pOut, int /*iElement*/, int /*objectID*/)
{
	if (!pOut)
		return;
	memset(pOut, 0, 24);
	SlipEntry_t entries[kWireSlots];
	const int n = SlipTouchWire_Collect(pStruct, entries);
	SlipTouchWire_Diag(pStruct, n);
	*static_cast<int*>(pOut) = n;
}

//-----------------------------------------------------------------------------
// Send table
//-----------------------------------------------------------------------------
static const char* const s_elemNames[kWireSlots] = { "[0000]", "[0001]", "[0002]", "[0003]", "[0004]", "[0005]" };

static void SlipTouchWire_InitScalar(uint8_t* dst, const uint8_t* donor, const char* name, SendPropType type,
	int nBits, int flags, int offset, int size, DTExtendProxyFn proxy)
{
	memcpy(dst, donor, SP_SIZE);
	*reinterpret_cast<int*>(dst + SP_TYPE) = static_cast<int>(type);
	*reinterpret_cast<int*>(dst + SP_NBITS) = nBits;
	*reinterpret_cast<int*>(dst + SP_FLAGS) = flags;
	*reinterpret_cast<int*>(dst + SP_NELEMENTS) = 1;
	*reinterpret_cast<int*>(dst + SP_OFFSET) = offset;
	*reinterpret_cast<int*>(dst + SP_SIZEOFVAR) = size;
	*reinterpret_cast<const char**>(dst + SP_VARNAME) = name;
	*reinterpret_cast<uintptr_t*>(dst + SP_CHILDTABLE) = 0;
	*reinterpret_cast<uintptr_t*>(dst + 0x60) = reinterpret_cast<uintptr_t>(proxy);
}

// Array parent cloned from a native inline array of the same table; element offsets are absolute.
static bool SlipTouchWire_InitArray(uint8_t* dst, const uint8_t* arrDonor, const uint8_t* elemDonor, const char* name,
	SendPropType type, int flags, int base, int size, DTExtendProxyFn proxy)
{
	const uint8_t* const donorChild = *reinterpret_cast<const uint8_t* const*>(arrDonor + SP_CHILDTABLE);
	uint8_t* const child = static_cast<uint8_t*>(malloc(NR_SENDTABLE_SIZE));
	uint8_t* const elems = static_cast<uint8_t*>(malloc(kWireSlots * SP_SIZE));
	if (!donorChild || !child || !elems)
	{
		free(child);
		free(elems);
		return false;
	}
	memcpy(child, donorChild, NR_SENDTABLE_SIZE);
	for (int e = 0; e < kWireSlots; ++e)
	{
		SlipTouchWire_InitScalar(elems + static_cast<size_t>(e) * SP_SIZE, elemDonor, s_elemNames[e], type, 0, flags,
			base + e, size, proxy);
	}
	*reinterpret_cast<uint8_t**>(child + ST_PROPS) = elems;
	*reinterpret_cast<int*>(child + ST_NPROPS) = kWireSlots;
	*reinterpret_cast<const char**>(child + ST_NETTABLENAME) = name;
	*reinterpret_cast<uintptr_t*>(child + 0x4C0) = 0;
	*reinterpret_cast<uintptr_t*>(child + 0x508) = 0;

	memcpy(dst, arrDonor, SP_SIZE);
	*reinterpret_cast<const char**>(dst + SP_VARNAME) = name;
	*reinterpret_cast<int*>(dst + SP_OFFSET) = 0;
	*reinterpret_cast<int*>(dst + SP_NELEMENTS) = 1;
	*reinterpret_cast<uintptr_t*>(dst + SP_CHILDTABLE) = reinterpret_cast<uintptr_t>(child);
	return true;
}

static const uint8_t* SlipTouchWire_FindProp(const uint8_t* table, const char* name)
{
	const uint8_t* const props = *reinterpret_cast<const uint8_t* const*>(table + ST_PROPS);
	const int nProps = *reinterpret_cast<const int*>(table + ST_NPROPS);
	for (int i = 0; props && i < nProps && i < 4096; ++i)
	{
		const uint8_t* const p = props + static_cast<size_t>(i) * SP_SIZE;
		const char* const var = *reinterpret_cast<const char* const*>(p + SP_VARNAME);
		if (var && strcmp(var, name) == 0)
			return p;
	}
	return nullptr;
}

void SlipTouchWire_Build(void** /*tables*/, int /*count*/)
{
	const char* pszLaunch = nullptr;
	const bool bEnabled = CommandLine()->CheckParm("+bridge_slip_touch_wire", &pszLaunch)
		? (!pszLaunch || pszLaunch[0] != '0') : bridge_slip_touch_wire.GetBool();
	if (s_bBuilt || !Bridge_ClientIsS30() || !bEnabled)
	{
		if (!bEnabled)
			Warning(eDLL_T::SERVER, "[SLIP-WIRE] disabled at launch -- touching slip triggers not published\n");
		return;
	}

	uint8_t* const table = DTExtend_FindTableByName("DT_LocalPlayerExclusive");
	if (!table)
	{
		Warning(eDLL_T::SERVER, "[SLIP-WIRE] DT_LocalPlayerExclusive not found -- touching slip triggers not published\n");
		return;
	}
	if (SlipTouchWire_FindProp(table, "m_touchingSlipTriggersCount"))
		return;

	// m_playAnimationNext: the table's own inline int array (flag 0x100), the array shape donor.
	const uint8_t* const arrDonor = SlipTouchWire_FindProp(table, "m_playAnimationNext");
	const uint8_t* const scalarDonor = DTExtend_FindCleanTemplateProp(static_cast<int>(SendPropType::DPT_Int));
	if (!arrDonor || *reinterpret_cast<const int*>(arrDonor + SP_TYPE) != static_cast<int>(SendPropType::DPT_DataTable)
		|| !(*reinterpret_cast<const int*>(arrDonor + SP_FLAGS) & 0x100) || !scalarDonor)
	{
		Warning(eDLL_T::SERVER, "[SLIP-WIRE] donors missing (array %p scalar %p) -- touching slip triggers not published\n",
			arrDonor, scalarDonor);
		return;
	}

	constexpr int kNew = 5;
	uint8_t* const oldProps = *reinterpret_cast<uint8_t**>(table + ST_PROPS);
	const int nOld = *reinterpret_cast<int*>(table + ST_NPROPS);
	uint8_t* const props = static_cast<uint8_t*>(malloc(static_cast<size_t>(nOld + kNew) * SP_SIZE));
	if (!oldProps || nOld <= 0 || !props)
	{
		free(props);
		return;
	}
	memcpy(props, oldProps, static_cast<size_t>(nOld) * SP_SIZE);

	// SPROP_NOSCALE (0x4): the client copies these straight from the trigger's own full-precision fields.
	constexpr int kNoScale = 0x4;
	uint8_t* const add = props + static_cast<size_t>(nOld) * SP_SIZE;
	const bool bOk =
		SlipTouchWire_InitArray(add + 0 * SP_SIZE, arrDonor, scalarDonor, "m_touchingSlipTriggersOrigin",
			SendPropType::DPT_Vector, kNoScale, kOffOrigin, 12, &SlipTouchWire_VectorProxy)
		&& SlipTouchWire_InitArray(add + 1 * SP_SIZE, arrDonor, scalarDonor, "m_touchingSlipTriggersDirection",
			SendPropType::DPT_Vector, kNoScale, kOffDirection, 12, &SlipTouchWire_VectorProxy)
		&& SlipTouchWire_InitArray(add + 2 * SP_SIZE, arrDonor, scalarDonor, "m_touchingSlipTriggersSpeed",
			SendPropType::DPT_Float, kNoScale, kOffSpeed, 4, &SlipTouchWire_FloatProxy)
		&& SlipTouchWire_InitArray(add + 3 * SP_SIZE, arrDonor, scalarDonor, "m_touchingSlipTriggersAcceleration",
			SendPropType::DPT_Float, kNoScale, kOffAcceleration, 4, &SlipTouchWire_FloatProxy);
	if (!bOk)
	{
		Warning(eDLL_T::SERVER, "[SLIP-WIRE] array build failed -- touching slip triggers not published\n");
		free(props);
		return;
	}
	SlipTouchWire_InitScalar(add + 4 * SP_SIZE, scalarDonor, "m_touchingSlipTriggersCount", SendPropType::DPT_Int,
		3, 1, kOffCount, 4, &SlipTouchWire_CountProxy);

	*reinterpret_cast<uint8_t**>(table + ST_PROPS) = props;
	*reinterpret_cast<int*>(table + ST_NPROPS) = nOld + kNew;
	DTExtend_FixParentTablesInTree(table);
	s_bBuilt = true;
	Msg(eDLL_T::SERVER, "[SLIP-WIRE] DT_LocalPlayerExclusive: m_touchingSlipTriggers{Origin,Direction,Speed,Acceleration}[%d] + Count appended (%d -> %d props)\n",
		kWireSlots, nOld, nOld + kNew);
}

//-----------------------------------------------------------------------------
// Dirty tracking
//-----------------------------------------------------------------------------
void SlipTouchWire_AfterFullWalkMove(void* ctx)
{
	if (!s_bBuilt || !ctx)
		return;
	void* const pPlayer = *reinterpret_cast<void**>(static_cast<uint8_t*>(ctx) + 0x08);
	if (!pPlayer)
		return;

	// Dirty while touching and on the tick the list empties; the edict index keys the last state.
	static uint8_t s_lastNonEmpty[0x8000] = {};
	const int16_t nEdict = *reinterpret_cast<const int16_t*>(static_cast<const uint8_t*>(pPlayer) + 0x58);
	if (nEdict < 0)
		return;
	const bool bNonEmpty = *reinterpret_cast<const int64_t*>(static_cast<const uint8_t*>(pPlayer) + kPlayerSlipCount) > 0;
	if (bNonEmpty || s_lastNonEmpty[nEdict])
		MarkEntityEdictDirty(pPlayer);
	s_lastNonEmpty[nEdict] = bNonEmpty ? 1 : 0;
}
