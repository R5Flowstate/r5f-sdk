//=============================================================================//
//
// Purpose: CProp_Portal client class for the S30 client.
//
//=============================================================================//
#include <windows.h>
#include <cmath>
#include <cstdint>
#include <cstring>
#include "portal_class.h"
#include "concommand.h"
#include "s30_image.h"
#include "classvar.h"
#include "s30_entity.h"
#include "s30_log.h"
#include "script_natives.h"
#include "sceneview.h"

namespace {

// Client addresses, RVA from the image base, measured on the S30 client.
constexpr uintptr_t kRvaClassListHead = 0x2801718;       // ClientClass list head
constexpr uintptr_t kRvaDonorTable = 0x14251CE20 - 0x140000000;   // DT_DynamicProp RecvTable
constexpr uintptr_t kRvaDynamicPropCtor = 0x140928BD0 - 0x140000000;
constexpr uintptr_t kRvaNetworkableVtable = 0x141895B88 - 0x140000000; // vptr the constructor stores
constexpr uintptr_t kRvaRecvTableInit = 0x140605500 - 0x140000000;
constexpr uintptr_t kRvaAllocatorGlobal = 0x3F83BE0;     // qword: allocator object
constexpr uintptr_t kRvaAllocatorFactory = 0x5C0F90;
constexpr uintptr_t kRvaScopeEnter = 0x5CD190;
constexpr uintptr_t kRvaNoProfileFlag = 0x2802699;       // byte

constexpr int kTebTlsPointer = 0x58;                    // TEB: ThreadLocalStoragePointer (x64)
constexpr int kTlsBlockDepth = 204;                     // scope depth counter in the module's TLS block
constexpr int kRecvPropBytes = 0x68;
constexpr int kRecvTableBytes = 0x500;
constexpr int kDonorProps = 4;
constexpr int kPortalProps = 5;
constexpr int kAllProps = kDonorProps + kPortalProps;
constexpr int kDonorPropsOffset = 0x08;                 // RecvTable: props array
constexpr int kDonorCountOffset = 0x10;                 // RecvTable: prop count
constexpr int kDecoderOffset = 0x4C0;
constexpr int kInitFlagOffset = 0x4D1;
constexpr int kRecvPropType = 0x00;
constexpr int kRecvPropOffset = 0x04;
constexpr int kRecvPropChild = 0x20;
constexpr int kRecvPropName = 0x28;

constexpr int kPortalFieldOffset = 0x1680;              // donor allocation size; portal fields follow it
constexpr int kPortalAllocSize = 0x1690;
constexpr int kPortalNetVtableEntries = 24;
constexpr int kNetworkableClassSlot = 3;
constexpr int kInitVirtualSlot = 37;                    // object vfunc +296
constexpr int kAllocVirtualSlot = 1;                    // allocator vfunc +8

const char* const kNetworkName = "CProp_Portal";
const char* const kTableName = "DT_Prop_Portal";
const char* const kPortalNames[kPortalProps] = {
	"m_hLinkedPortal", "m_bActivated", "m_bIsPortal2", "m_fNetworkHalfWidth", "m_fNetworkHalfHeight"
};
const int kPortalOffsets[kPortalProps] = { 0, 4, 5, 8, 12 };

float* s_pflEnable = nullptr;
uint8_t s_portalClass[48] = {};
uint8_t s_portalTable[kRecvTableBytes] = {};
uint8_t s_portalProps[kAllProps * kRecvPropBytes] = {};
uintptr_t s_portalNetVtable[kPortalNetVtableEntries] = {};
bool s_bLinked = false;

constexpr int kLinkedHandleOffset = kPortalFieldOffset;   // m_hLinkedPortal: entity handle
constexpr int kActiveOffset = kPortalFieldOffset + 4;     // m_bActivated: byte
constexpr int kIsPortal2Offset = kPortalFieldOffset + 5;  // m_bIsPortal2: byte (orange)
constexpr int kPortalCap = 16;

struct PortalSlot_t
{
	uint8_t* pObject;
	uint32_t nHandle;
};

PortalSlot_t s_portals[kPortalCap] = {};

uint32_t MakeHandle(const int nEntIndex, const unsigned nSerial)
{
	return (static_cast<uint32_t>(nSerial) << 16) | (static_cast<uint32_t>(nEntIndex) & 0xFFFF);
}

void TrackPortal(uint8_t* const pObject, const int nEntIndex, const unsigned nSerial)
{
	for (PortalSlot_t& slot : s_portals)
	{
		if (!slot.pObject)
		{
			slot.pObject = pObject;
			slot.nHandle = MakeHandle(nEntIndex, nSerial);
			return;
		}
	}
	S30Log("[PORTAL-CL] portal registry full (%d) -- entity %d not tracked\n", kPortalCap, nEntIndex);
}

// Drops every slot whose entity is no longer the one the handle table holds for it.
void PrunePortals(void)
{
	for (PortalSlot_t& slot : s_portals)
	{
		if (slot.pObject && S30Entity_FromHandle(slot.nHandle) != slot.pObject)
			slot.pObject = nullptr;
	}
}

PortalSlot_t* FindPortal(const uint32_t nHandle)
{
	for (PortalSlot_t& slot : s_portals)
	{
		if (slot.pObject && slot.nHandle == nHandle)
			return &slot;
	}
	return nullptr;
}

float* s_pflViews = nullptr;
int s_offAbsOrigin = -1;
int s_offAbsAngles = -1;

bool Readable(const void* p, size_t n);

// Finds a named prop in a recv table and its child tables; *pOffset is the object offset.
bool FindPropOffset(const uint8_t* const pTable, const char* const pszName, int* const pOffset, const int nDepth)
{
	if (nDepth > 6 || !Readable(pTable, kRecvTableBytes))
		return false;
	const uint8_t* const pArray = *reinterpret_cast<const uint8_t* const*>(pTable + kDonorPropsOffset);
	const int nProps = *reinterpret_cast<const int*>(pTable + kDonorCountOffset);
	if (!pArray || nProps <= 0 || nProps > 512 || !Readable(pArray, static_cast<size_t>(nProps) * kRecvPropBytes))
		return false;
	for (int i = 0; i < nProps; ++i)
	{
		const uint8_t* const p = pArray + static_cast<size_t>(i) * kRecvPropBytes;
		const char* const pName = *reinterpret_cast<const char* const*>(p + kRecvPropName);
		if (*reinterpret_cast<const int*>(p + kRecvPropType) != 10 && pName && !strcmp(pName, pszName))
		{
			*pOffset = *reinterpret_cast<const int*>(p + kRecvPropOffset);
			return true;
		}
	}
	for (int i = 0; i < nProps; ++i)
	{
		const uint8_t* const p = pArray + static_cast<size_t>(i) * kRecvPropBytes;
		const uint8_t* const pChild = *reinterpret_cast<const uint8_t* const*>(p + kRecvPropChild);
		if (pChild && FindPropOffset(pChild, pszName, pOffset, nDepth + 1))
			return true;
	}
	return false;
}

// Source AngleVectors convention: forward, left (= -right), up. Angles are pitch, yaw, roll in degrees.
void AngleAxes(const float* const pAngles, float* const pFwd, float* const pLeft, float* const pUp)
{
	const float kDeg = 3.14159265358979f / 180.0f;
	const float sp = sinf(pAngles[0] * kDeg), cp = cosf(pAngles[0] * kDeg);
	const float sy = sinf(pAngles[1] * kDeg), cy = cosf(pAngles[1] * kDeg);
	const float sr = sinf(pAngles[2] * kDeg), cr = cosf(pAngles[2] * kDeg);
	pFwd[0] = cp * cy;
	pFwd[1] = cp * sy;
	pFwd[2] = -sp;
	pLeft[0] = sr * sp * cy + cr * -sy;
	pLeft[1] = sr * sp * sy + cr * cy;
	pLeft[2] = sr * cp;
	pUp[0] = cr * sp * cy + -sr * -sy;
	pUp[1] = cr * sp * sy + -sr * cy;
	pUp[2] = cr * cp;
}

// Maps a direction from portal A's frame to portal B's frame, through the 180 degree
// flip about the up axis that a see-through pair applies.
void MapDirection(const float* const v, const float* const aFwd, const float* const aLeft, const float* const aUp,
	const float* const bFwd, const float* const bLeft, const float* const bUp, float* const out)
{
	const float lx = v[0] * aFwd[0] + v[1] * aFwd[1] + v[2] * aFwd[2];
	const float ly = v[0] * aLeft[0] + v[1] * aLeft[1] + v[2] * aLeft[2];
	const float lz = v[0] * aUp[0] + v[1] * aUp[1] + v[2] * aUp[2];
	for (int k = 0; k < 3; ++k)
		out[k] = -lx * bFwd[k] + -ly * bLeft[k] + lz * bUp[k];
}

void MapPoint(const float* const p, const float* const aOrigin, const float* const aFwd, const float* const aLeft,
	const float* const aUp, const float* const bOrigin, const float* const bFwd, const float* const bLeft,
	const float* const bUp, float* const out)
{
	const float d[3] = { p[0] - aOrigin[0], p[1] - aOrigin[1], p[2] - aOrigin[2] };
	MapDirection(d, aFwd, aLeft, aUp, bFwd, bLeft, bUp, out);
	for (int k = 0; k < 3; ++k)
		out[k] += bOrigin[k];
}

// Scene-setup provider: logs the portal set whenever a portal's handle, link or
// active flag changes. Bounded by the registry size.
void PortalTick(void)
{
	if (!s_bLinked)
		return;
	PrunePortals();

	uint32_t nSignature = 2166136261u;
	for (const PortalSlot_t& slot : s_portals)
	{
		if (!slot.pObject)
			continue;
		const uint32_t nLinked = *reinterpret_cast<const uint32_t*>(slot.pObject + kLinkedHandleOffset);
		const uint32_t nWords[3] = { slot.nHandle, nLinked, slot.pObject[kActiveOffset] };
		for (const uint32_t nWord : nWords)
			nSignature = (nSignature ^ nWord) * 16777619u;
	}

	static uint32_t s_nLoggedSignature = 0;
	if (nSignature == s_nLoggedSignature)
		return;
	s_nLoggedSignature = nSignature;

	for (const PortalSlot_t& slot : s_portals)
	{
		if (!slot.pObject)
			continue;
		const uint32_t nLinked = *reinterpret_cast<const uint32_t*>(slot.pObject + kLinkedHandleOffset);
		const PortalSlot_t* const pPartner = FindPortal(nLinked);
		S30Log("[PORTAL-CL] portal %u/%u active %d -> %s\n", slot.nHandle & 0xFFFF, slot.nHandle >> 16,
			slot.pObject[kActiveOffset], pPartner ? "linked" : "no live partner");
	}
}

typedef void* (__fastcall* CtorFn_t)(void* pMemory);
typedef void(__fastcall* InitFn_t)(void* pObject, int nEntIndex, unsigned nSerial, int bFlag);
typedef void(__fastcall* RecvTableInitFn_t)(void* pTable, void* pProps, int nProps, const char* pszName);
typedef uintptr_t(__fastcall* AllocatorFactory_t)(int nMode);
typedef void(__fastcall* ScopeEnterFn_t)(int nScope);

uintptr_t Base(void)
{
	return S30Image_Base();
}

uint8_t* Global(const uintptr_t nRva)
{
	return reinterpret_cast<uint8_t*>(Base() + nRva);
}

bool Readable(const void* p, const size_t n)
{
	if (!p)
		return false;
	MEMORY_BASIC_INFORMATION mbi = {};
	if (!VirtualQuery(p, &mbi, sizeof(mbi)) || mbi.State != MEM_COMMIT)
		return false;
	const uintptr_t lo = reinterpret_cast<uintptr_t>(mbi.BaseAddress);
	const uintptr_t hi = lo + mbi.RegionSize;
	return reinterpret_cast<uintptr_t>(p) >= lo && reinterpret_cast<uintptr_t>(p) + n <= hi
		&& (mbi.Protect & (PAGE_READONLY | PAGE_READWRITE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_WRITECOPY)) != 0;
}

// Walks a RecvTable's props and their child tables for the three exemplars the
// portal fields copy their layout from.
struct Exemplars_t
{
	const uint8_t* pInt;
	const uint8_t* pFloat;
	const uint8_t* pInt32;
};

void FindExemplars(const uint8_t* const pTable, Exemplars_t& ex, const int nDepth)
{
	if (nDepth > 6 || !Readable(pTable, kRecvTableBytes))
		return;
	const uint8_t* const pArray = *reinterpret_cast<const uint8_t* const*>(pTable + kDonorPropsOffset);
	const int nProps = *reinterpret_cast<const int*>(pTable + kDonorCountOffset);
	if (!pArray || nProps <= 0 || nProps > 512 || !Readable(pArray, static_cast<size_t>(nProps) * kRecvPropBytes))
		return;

	for (int i = 0; i < nProps; ++i)
	{
		const uint8_t* const p = pArray + static_cast<size_t>(i) * kRecvPropBytes;
		const int nType = *reinterpret_cast<const int*>(p + kRecvPropType);
		const char* const pszName = *reinterpret_cast<const char* const*>(p + kRecvPropName);
		if (nType == 0 && !ex.pInt)
			ex.pInt = p;
		if (nType == 0 && pszName && !strcmp(pszName, "m_iTeamNum") && !ex.pInt32)
			ex.pInt32 = p;
		if (nType == 1 && !ex.pFloat)
			ex.pFloat = p;
	}
	for (int i = 0; i < nProps; ++i)
	{
		const uint8_t* const p = pArray + static_cast<size_t>(i) * kRecvPropBytes;
		const uint8_t* const pChild = *reinterpret_cast<const uint8_t* const*>(p + kRecvPropChild);
		if (pChild)
			FindExemplars(pChild, ex, nDepth + 1);
	}
}

// Installed as the networkable's GetClientClass.
void* __fastcall PortalGetClientClass(void* /*pThis*/)
{
	return s_portalClass;
}

// CreateFn: the CDynamicProp allocation path with the portal fields' room added.
void* __fastcall PortalCreate(const int nEntIndex, const unsigned nSerial)
{
	ScopeEnterFn_t pScopeEnter = reinterpret_cast<ScopeEnterFn_t>(Base() + kRvaScopeEnter);
	pScopeEnter(14);

	void* pResult = nullptr;
	uintptr_t* const pAllocGlobal = reinterpret_cast<uintptr_t*>(Global(kRvaAllocatorGlobal));
	if (!*pAllocGlobal)
		*pAllocGlobal = reinterpret_cast<AllocatorFactory_t>(Base() + kRvaAllocatorFactory)(0);
	if (*pAllocGlobal)
	{
		typedef void* (__fastcall* AllocFn_t)(uintptr_t pThis, size_t nBytes);
		const uintptr_t pAllocator = *pAllocGlobal;
		const AllocFn_t pAlloc = reinterpret_cast<AllocFn_t>((*reinterpret_cast<uintptr_t* const*>(pAllocator))[kAllocVirtualSlot]);
		void* const pMemory = pAlloc(pAllocator, kPortalAllocSize);
		if (pMemory)
		{
			memset(pMemory, 0, kPortalAllocSize);
			void* const pObject = reinterpret_cast<CtorFn_t>(Base() + kRvaDynamicPropCtor)(pMemory);
			if (pObject)
			{
				InitFn_t pInit = reinterpret_cast<InitFn_t>((*reinterpret_cast<uintptr_t* const*>(pObject))[kInitVirtualSlot]);
				pInit(pObject, nEntIndex, nSerial, 1);
				uint8_t* const pNetworkable = static_cast<uint8_t*>(pObject) + 0x18;
				*reinterpret_cast<uintptr_t*>(pNetworkable) = reinterpret_cast<uintptr_t>(s_portalNetVtable);
				pResult = pNetworkable;
				TrackPortal(static_cast<uint8_t*>(pObject), nEntIndex, nSerial);
			}
		}
	}

	if (!*reinterpret_cast<const uint8_t*>(Base() + kRvaNoProfileFlag))
	{
		uint8_t* const pTlsArray = *reinterpret_cast<uint8_t* const*>(reinterpret_cast<const uint8_t*>(NtCurrentTeb()) + kTebTlsPointer);
		uint8_t* const pTlsBlock = *reinterpret_cast<uint8_t* const*>(pTlsArray);
		--*reinterpret_cast<int*>(pTlsBlock + kTlsBlockDepth);
	}
	static bool s_bLoggedCreate = false;
	if (pResult && !s_bLoggedCreate)
	{
		s_bLoggedCreate = true;
		S30Log("[PORTAL-CL] CProp_Portal created (entity %d, serial %u)\n", nEntIndex, nSerial);
	}
	return pResult;
}

// Builds the portal recv table: the CDynamicProp props, then the five portal fields
// copied from matching exemplars. Returns false (and logs) if the layout is not the one measured.
bool BuildTable(void)
{
	const uint8_t* const pDonorTable = Global(kRvaDonorTable);
	if (!Readable(pDonorTable, kRecvTableBytes))
		return false;
	const uint8_t* const pDonorProps = *reinterpret_cast<const uint8_t* const*>(pDonorTable + kDonorPropsOffset);
	const int nDonorProps = *reinterpret_cast<const int*>(pDonorTable + kDonorCountOffset);
	if (nDonorProps != kDonorProps || !Readable(pDonorProps, kDonorProps * kRecvPropBytes))
	{
		S30Log("[PORTAL-CL] DT_DynamicProp table layout differs (props %p, count %d) -- class not linked\n",
			static_cast<const void*>(pDonorProps), nDonorProps);
		return false;
	}

	Exemplars_t ex = {};
	FindExemplars(pDonorTable, ex, 0);
	if (!ex.pInt || !ex.pFloat || !ex.pInt32)
	{
		S30Log("[PORTAL-CL] exemplars missing (int=%p float=%p int32=%p) -- class not linked\n",
			static_cast<const void*>(ex.pInt), static_cast<const void*>(ex.pFloat), static_cast<const void*>(ex.pInt32));
		return false;
	}

	memcpy(s_portalProps, pDonorProps, kDonorProps * kRecvPropBytes);
	for (int k = 0; k < kPortalProps; ++k)
	{
		uint8_t* const dst = s_portalProps + static_cast<size_t>(kDonorProps + k) * kRecvPropBytes;
		const uint8_t* const src = k == 0 ? ex.pInt32 : (k < 3 ? ex.pInt : ex.pFloat);
		memcpy(dst, src, kRecvPropBytes);
		*reinterpret_cast<const char**>(dst + kRecvPropName) = kPortalNames[k];
		*reinterpret_cast<int*>(dst + kRecvPropOffset) = kPortalFieldOffset + kPortalOffsets[k];
	}

	memcpy(s_portalTable, pDonorTable, kRecvTableBytes);
	memset(s_portalTable + kDecoderOffset, 0, 8);
	s_portalTable[kInitFlagOffset] = 0;

	RecvTableInitFn_t pInit = reinterpret_cast<RecvTableInitFn_t>(Base() + kRvaRecvTableInit);
	pInit(s_portalTable, s_portalProps, kAllProps, kTableName);

	if (*reinterpret_cast<void* const*>(s_portalTable + kDonorPropsOffset) != s_portalProps
		|| *reinterpret_cast<const int*>(s_portalTable + kDonorCountOffset) != kAllProps)
	{
		S30Log("[PORTAL-CL] recv table init did not take the expected layout -- class not linked\n");
		return false;
	}
	return true;
}

void BuildClass(void)
{
	memset(s_portalClass, 0, sizeof(s_portalClass));
	*reinterpret_cast<uintptr_t*>(s_portalClass + 0x00) = reinterpret_cast<uintptr_t>(&PortalCreate);
	*reinterpret_cast<const char**>(s_portalClass + 0x10) = kNetworkName;
	*reinterpret_cast<uint8_t**>(s_portalClass + 0x18) = s_portalTable;
	*reinterpret_cast<int*>(s_portalClass + 0x28) = -1;
	*reinterpret_cast<int*>(s_portalClass + 0x2C) = kPortalAllocSize;

	const uintptr_t* const pDonorVtable = reinterpret_cast<const uintptr_t*>(Global(kRvaNetworkableVtable));
	memcpy(s_portalNetVtable, pDonorVtable, sizeof(s_portalNetVtable));
	s_portalNetVtable[kNetworkableClassSlot] = reinterpret_cast<uintptr_t>(&PortalGetClientClass);
}

// Script values: GetLocalClientPlayer hands out the local player's value. Its tag is the
// entity tag, and its instance keeps the entity pointer at +0x50; both are checked at first use.
constexpr uintptr_t kRvaLocalPlayerValue = 0x4009578;
constexpr uint64_t kSqObjectMask = 0x1FFFFFFFFFFFull;
constexpr uint64_t kSqRefCounted = 0x4800000000000000ull;
constexpr uint64_t kSqTypeNull = 2;
constexpr int kSqInstanceEntity = 0x50;
constexpr int kSqRefCount = 0x10;
constexpr int kScriptValueSlot = 6;                    // entity vfunc +48: its script value

uint64_t s_nEntityTag = 0;
bool s_bEntityLayoutOk = false;
bool s_bLoggedLayout = false;
bool s_bLoggedNoValue = false;

// The entity pointer of a script entity argument, 0 when the argument is not one.
uintptr_t ScriptEntityArg(HSQUIRRELVM_S30 v, const int nArg)
{
	const uint64_t nLocal = *reinterpret_cast<const uint64_t*>(Base() + kRvaLocalPlayerValue);
	if (!nLocal)
		return 0;
	s_nEntityTag = nLocal >> 59;
	const uintptr_t pLocal = S30ClassVar_LocalPlayer();
	if (!s_bLoggedLayout && pLocal)
	{
		s_bLoggedLayout = true;
		const uintptr_t pLocalInstance = static_cast<uintptr_t>((nLocal & kSqObjectMask) << 3);
		s_bEntityLayoutOk = *reinterpret_cast<const uintptr_t*>(pLocalInstance + kSqInstanceEntity) == pLocal;
		S30Log("[PORTAL-SQ] entity value check: tag %llu, instance +0x50 %s the local player\n",
			static_cast<unsigned long long>(s_nEntityTag), s_bEntityLayoutOk ? "is" : "is NOT");
	}
	const uint64_t nValue = S30Sq_RawArg(v, nArg);
	if (!s_bEntityLayoutOk || (nValue >> 59) != s_nEntityTag)
		return 0;
	const uintptr_t pInstance = static_cast<uintptr_t>((nValue & kSqObjectMask) << 3);
	return *reinterpret_cast<const uintptr_t*>(pInstance + kSqInstanceEntity);
}

PortalSlot_t* FindByObject(const uintptr_t pObject)
{
	for (PortalSlot_t& slot : s_portals)
	{
		if (slot.pObject && reinterpret_cast<uintptr_t>(slot.pObject) == pObject)
			return &slot;
	}
	return nullptr;
}

int64_t ClientScript_PortalIsPortal(HSQUIRRELVM_S30 v)
{
	const uintptr_t pEnt = ScriptEntityArg(v, 1);
	return S30Sq_ReturnBool(v, pEnt != 0 && FindByObject(pEnt) != nullptr);
}

int64_t ClientScript_PortalGetLinked(HSQUIRRELVM_S30 v)
{
	const uintptr_t pEnt = ScriptEntityArg(v, 1);
	const PortalSlot_t* const pA = pEnt ? FindByObject(pEnt) : nullptr;
	const PortalSlot_t* const pB = pA ? FindPortal(*reinterpret_cast<const uint32_t*>(pA->pObject + kLinkedHandleOffset))
		: nullptr;
	if (!pB)
		return S30Sq_ReturnRaw(v, kSqTypeNull << 59);

	typedef uint64_t(__fastcall* ScriptValueFn_t)(void* pThis);
	void* const pVtable = *reinterpret_cast<void* const*>(pB->pObject);
	const ScriptValueFn_t pScriptValue = reinterpret_cast<ScriptValueFn_t>(
		reinterpret_cast<void* const*>(pVtable)[kScriptValueSlot]);
	const uint64_t nValue = pScriptValue(pB->pObject);
	if (!nValue || (nValue >> 59) != s_nEntityTag)
	{
		if (!s_bLoggedNoValue)
		{
			s_bLoggedNoValue = true;
			S30Log("[PORTAL-SQ] linked portal has no script entity value; Portal_GetLinked returns null\n");
		}
		return S30Sq_ReturnRaw(v, kSqTypeNull << 59);
	}
	if (nValue >= kSqRefCounted)
		++*reinterpret_cast<uint32_t*>(static_cast<uintptr_t>((nValue & kSqObjectMask) << 3) + kSqRefCount);
	return S30Sq_ReturnRaw(v, nValue);
}

// Requests one sceneview slot per linked pair: the main camera carried through
// the entry portal into the exit portal's frame.
void PortalViews(void)
{
	if (!s_pflViews || *s_pflViews < 0.5f || s_offAbsOrigin < 0 || s_offAbsAngles < 0)
		return;
	float mainOrigin[3] = {};
	float mainFwd[3] = {};
	float mainUp[3] = {};
	float tanX = 0.0f;
	int nWidth = 0;
	int nHeight = 0;
	if (!S30SceneView_MainCamera(mainOrigin, mainFwd, mainUp, &tanX, &nWidth, &nHeight))
		return;
	const float mainLeft[3] = { mainUp[1] * mainFwd[2] - mainUp[2] * mainFwd[1],
		mainUp[2] * mainFwd[0] - mainUp[0] * mainFwd[2], mainUp[0] * mainFwd[1] - mainUp[1] * mainFwd[0] };

	for (const PortalSlot_t& a : s_portals)
	{
		if (!a.pObject)
			continue;
		const PortalSlot_t* const pB = FindPortal(*reinterpret_cast<const uint32_t*>(a.pObject + kLinkedHandleOffset));
		if (!pB || !a.pObject[kActiveOffset] || !pB->pObject[kActiveOffset])
			continue;
		const int nSlot = a.pObject[kIsPortal2Offset] ? S30PORTAL_VIEW_SLOT_ORANGE : S30PORTAL_VIEW_SLOT_BLUE;

		float aOrigin[3];
		float aAngles[3];
		float bOrigin[3];
		float bAngles[3];
		memcpy(aOrigin, a.pObject + s_offAbsOrigin, sizeof(aOrigin));
		memcpy(aAngles, a.pObject + s_offAbsAngles, sizeof(aAngles));
		memcpy(bOrigin, pB->pObject + s_offAbsOrigin, sizeof(bOrigin));
		memcpy(bAngles, pB->pObject + s_offAbsAngles, sizeof(bAngles));
		float aFwd[3], aLeft[3], aUp[3], bFwd[3], bLeft[3], bUp[3];
		AngleAxes(aAngles, aFwd, aLeft, aUp);
		AngleAxes(bAngles, bFwd, bLeft, bUp);

		float origin[3], fwd[3], up[3], left[3];
		MapPoint(mainOrigin, aOrigin, aFwd, aLeft, aUp, bOrigin, bFwd, bLeft, bUp, origin);
		MapDirection(mainFwd, aFwd, aLeft, aUp, bFwd, bLeft, bUp, fwd);
		MapDirection(mainUp, aFwd, aLeft, aUp, bFwd, bLeft, bUp, up);
		MapDirection(mainLeft, aFwd, aLeft, aUp, bFwd, bLeft, bUp, left);

		const float kRadToDeg = 180.0f / 3.14159265358979f;
		const float flSinPitch = fminf(fmaxf(-fwd[2], -1.0f), 1.0f);
		const float angles[3] = { asinf(flSinPitch) * kRadToDeg, atan2f(fwd[1], fwd[0]) * kRadToDeg,
			atan2f(left[2], up[2]) * kRadToDeg };

		if (!S30SceneView_Request(nSlot, origin, angles, tanX, nullptr, nullptr, false))
		{
			S30Log("[PORTAL-VIEW] slot %d request refused (sceneview at its active limit)\n", nSlot);
			continue;
		}
		static bool s_bLoggedSlot[S30SCENEVIEW_MAX_SLOTS] = {};
		if (!s_bLoggedSlot[nSlot])
		{
			s_bLoggedSlot[nSlot] = true;
			S30Log("[PORTAL-VIEW] slot %d: view through %u/%u from %u/%u origin %.1f %.1f %.1f angles %.1f %.1f %.1f\n",
				nSlot, a.nHandle & 0xFFFF, a.nHandle >> 16, pB->nHandle & 0xFFFF, pB->nHandle >> 16,
				origin[0], origin[1], origin[2], angles[0], angles[1], angles[2]);
		}
	}
}

void PortalFrame(void)
{
	PortalTick();
	PortalViews();
}

} // namespace

int S30PortalClass_GetPairs(S30PortalPair_t* const pOut, const int nMax)
{
	if (!s_bLinked || !pOut || nMax <= 0 || s_offAbsOrigin < 0 || s_offAbsAngles < 0)
		return 0;
	PrunePortals();
	int n = 0;
	for (const PortalSlot_t& a : s_portals)
	{
		if (!a.pObject || n >= nMax || !a.pObject[kActiveOffset])
			continue;
		const PortalSlot_t* const pB = FindPortal(*reinterpret_cast<const uint32_t*>(a.pObject + kLinkedHandleOffset));
		if (!pB || !pB->pObject[kActiveOffset])
			continue;
		S30PortalPair_t& out = pOut[n++];
		memcpy(out.entryOrigin, a.pObject + s_offAbsOrigin, sizeof(out.entryOrigin));
		memcpy(out.entryAngles, a.pObject + s_offAbsAngles, sizeof(out.entryAngles));
		memcpy(out.exitOrigin, pB->pObject + s_offAbsOrigin, sizeof(out.exitOrigin));
		memcpy(out.exitAngles, pB->pObject + s_offAbsAngles, sizeof(out.exitAngles));
		memcpy(&out.halfW, a.pObject + kPortalFieldOffset + 8, sizeof(out.halfW));
		memcpy(&out.halfH, a.pObject + kPortalFieldOffset + 12, sizeof(out.halfH));
		out.pEntry = a.pObject;
		out.pExit = pB->pObject;
	}
	return n;
}

void S30PortalClass_RegisterNatives(void)
{
	S30Natives_Add(S30_VM_CLIENT, "IsPortal", "bool", "entity ent", ClientScript_PortalIsPortal);
	S30Natives_Add(S30_VM_CLIENT, "Portal_GetLinked", "entity", "entity portal", ClientScript_PortalGetLinked);
}

void S30PortalClass_RegisterConVars(void)
{
	if (!S30ConCommand_RegisterConVarEx("sdk_portal_views", "0",
		"Requests sceneview slots for linked portal pairs (portal gun development).",
		S30_FCVAR_DEVELOPMENTONLY, true, 0.0f, true, 1.0f))
	{
		S30Log("[PORTAL-CL] sdk_portal_views not registered\n");
		return;
	}
	s_pflViews = S30ConCommand_GetFloatSlot("sdk_portal_views");

	if (!S30ConCommand_RegisterConVarEx("sdk_portal_class", "0",
		"Links the CProp_Portal client class at engine start (portal gun development).",
		S30_FCVAR_DEVELOPMENTONLY, true, 0.0f, true, 1.0f))
	{
		S30Log("[PORTAL-CL] sdk_portal_class not registered\n");
		return;
	}
	s_pflEnable = S30ConCommand_GetFloatSlot("sdk_portal_class");
}

void S30PortalClass_Link(void)
{
	if (s_bLinked || !s_pflEnable || *s_pflEnable < 0.5f)
		return;
	if (!BuildTable())
		return;
	BuildClass();

	uintptr_t* const pHead = reinterpret_cast<uintptr_t*>(Global(kRvaClassListHead));
	*reinterpret_cast<uintptr_t*>(s_portalClass + 0x20) = *pHead;
	*pHead = reinterpret_cast<uintptr_t>(s_portalClass);
	if (!FindPropOffset(s_portalTable, "m_vecAbsOrigin", &s_offAbsOrigin, 0))
		s_offAbsOrigin = -1;
	if (!FindPropOffset(s_portalTable, "m_angAbsRotation", &s_offAbsAngles, 0))
		s_offAbsAngles = -1;
	S30Log("[PORTAL-VIEW] prop offsets: origin %d, angles %d%s\n", s_offAbsOrigin, s_offAbsAngles,
		s_offAbsOrigin < 0 || s_offAbsAngles < 0 ? " (views off)" : "");

	s_bLinked = true;
	S30SceneView_AddRequestProvider(PortalFrame);
	S30Log("[PORTAL-CL] linked %s (table %s, %d props, alloc 0x%X)\n", kNetworkName, kTableName, kAllProps,
		kPortalAllocSize);
}
