//=============================================================================//
//
// Purpose: Keep the script GetEntByIndex lookup on a live entity.
//
// The lookup bounds the positive side at 0x10000 and null-checks the record it
// finds. Its negative side does neither: -1 dispatches through a NULL entity, an
// index below the pseudo-entity mapping reads past the array, and an empty record
// inside the mapping dispatches through NULL as well.
//
//=============================================================================//
#include "core/stdafx.h"
#include "tier0/dbg.h"
#include "tier0/module.h"
#include "tier1/convar.h"
#include "public/tier0/memaddr.h"
#include "thirdparty/detours/include/detours.h"
#include "ent_index_clamp.h"

#include <cstdint>

// Entity array holds 0x10000 32-byte records with the entity pointer first; a
// negative index maps to record `0x3FFE - index`.
static constexpr int    kEntArrayRecords   = 0x10000;
static constexpr int    kPseudoEntityBase  = 0x3FFE;
static constexpr int    kMinMappedEntIndex = kPseudoEntityBase - (kEntArrayRecords - 1);
static constexpr size_t kEntRecordBytes    = 0x20;

// lea rdx, <entity array> in the negative branch.
static constexpr int kArrayLeaOffset = 0x32;

static ConVar sdk_ent_index_clamp("sdk_ent_index_clamp", "1",
	FCVAR_DEVELOPMENTONLY,
	"GetEntByIndex returns null for a negative index with no live entity. 0 = native lookup.");

typedef __int64(__fastcall* PFN_GetEntByIndex)(int nIndex);
static PFN_GetEntByIndex v_GetEntByIndex = nullptr;
static const uint8_t* s_pEntRecords = nullptr;

static bool EntIndex_NegativeIsLive(const int nIndex)
{
	if (nIndex == -1 || nIndex < kMinMappedEntIndex || !s_pEntRecords)
		return false;

	const size_t nRecord = static_cast<size_t>(kPseudoEntityBase - nIndex);
	return *reinterpret_cast<const void* const*>(s_pEntRecords + nRecord * kEntRecordBytes) != nullptr;
}

static __int64 __fastcall Hook_GetEntByIndex(int nIndex)
{
	if (nIndex < 0 && sdk_ent_index_clamp.GetBool() && !EntIndex_NegativeIsLive(nIndex))
	{
		static volatile LONG s_nWarn = 0;
		const LONG n = InterlockedIncrement(&s_nWarn);
		if (n <= 8)
		{
			Warning(eDLL_T::SERVER,
				"[ENT-INDEX] GetEntByIndex(%d) has no live entity (#%ld)\n", nIndex, n);
		}
		return 0;
	}

	return v_GetEntByIndex(nIndex);
}

void VEntIndexClamp::GetAdr(void) const
{
	LogFunAdr("GetEntByIndex", v_GetEntByIndex);
	LogVarAdr("GetEntByIndex::records", s_pEntRecords);
}

void VEntIndexClamp::GetFun(void) const
{
	// r5apex_ds: the 0x10000 positive bound, the script error call, then the
	// sign test that opens the negative branch.
	const CMemory fn = Module_FindPattern(g_GameDll,
		"48 83 EC 28 81 F9 00 00 01 00 7C ?? BA 00 00 01 00 48 8D 0D");
	fn.GetPtr(v_GetEntByIndex);

	if (!v_GetEntByIndex)
	{
		Warning(eDLL_T::SERVER,
			"[ENT-INDEX] GetEntByIndex pattern unresolved -- negative indices "
			"reach the array unchecked.\n");
		return;
	}

	const uint8_t* const pLea = reinterpret_cast<const uint8_t*>(v_GetEntByIndex) + kArrayLeaOffset;
	if (pLea[0] == 0x48 && pLea[1] == 0x8D && pLea[2] == 0x15)
		s_pEntRecords = pLea + 7 + *reinterpret_cast<const int32_t*>(pLea + 3);
	else
		Warning(eDLL_T::SERVER,
			"[ENT-INDEX] entity array load moved -- every negative index is refused.\n");
}

void VEntIndexClamp::Detour(const bool bAttach) const
{
	if (v_GetEntByIndex)
		DetourSetup(&v_GetEntByIndex, &Hook_GetEntByIndex, bAttach);
}
