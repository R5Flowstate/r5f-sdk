//=============================================================================//
//
// Purpose: snapshot transmit pass on the engine job workers.
//
//=============================================================================//
#include "core/stdafx.h"
#include "tier0/dbg.h"
#include "tier1/cvar.h"
#include "public/tier0/memaddr.h"
#include "engine/server/server_bench.h"
#include "game/server/parallel_movement.h"
#include "engine/server/netmode.h"
#include "transmit_parallel.h"

#include <algorithm>
#include <atomic>
#include <cstring>
#include <emmintrin.h>

static ConVar sv_parallel_transmit("sv_parallel_transmit", "-1", FCVAR_RELEASE,
	"Snapshot transmit pass: -1 = auto (on in the 120 Hz netmode, else off); 1 = the per-edict client mask test runs on the engine job workers; edicts whose "
	"test runs entity code stay on the frame thread. 0 = every edict on the frame thread.");

static ConVar sv_parallel_transmit_verify("sv_parallel_transmit_verify", "0", FCVAR_DEVELOPMENTONLY,
	"While sv_parallel_transmit is 1, rerun every pass serially and compare the masks and hierarchy list.");

// Engine pass context, laid out as the pass builds it on its stack.
struct TransmitCtx_s
{
	void*    m_pShared;  // proximity grid built by the setup
	uint8_t* m_pOut;     // +0 max edict, +4 flag, +8 16-byte mask per edict
	uint8_t* m_pEdicts;
	uint64_t m_mask[2]; // unaligned: the engine stores it with movdqu
	int      m_nCount;
};
static_assert(offsetof(TransmitCtx_s, m_mask) == 0x18 && offsetof(TransmitCtx_s, m_nCount) == 0x28);

static constexpr ptrdiff_t EDICTS_OFF_FLAGS    = 64;
static constexpr ptrdiff_t EDICTS_OFF_ENTITIES = 245824;
static constexpr ptrdiff_t ENT_OFF_EFLAGS      = 560;
static constexpr ptrdiff_t ENT_OFF_MOVEPARENT  = 0x310; // m_hMoveParent
static constexpr ptrdiff_t VTBL_OFF_TRANSMITMASK = 176;

static constexpr uint16_t EDICT_TRANSMITTABLE = 0x1;
static constexpr uint16_t EDICT_CUSTOM_MASK   = 0x2;
static constexpr uint16_t EDICT_PROXIMITY     = 0x800;
static constexpr uint32_t EFL_DIRTY_ABSTRANSFORM = 0x800;

static constexpr int    TRANSMIT_MAX_EDICTS = 0x4000;
static constexpr size_t TRANSMIT_OUT_BYTES  = 8 + 16ull * TRANSMIT_MAX_EDICTS;
static constexpr int    TRANSMIT_RANGE      = 64;

static int64_t (*v_Transmit_Pass)(void* pThis, uint8_t* pOut) = nullptr;
static void    (*v_Transmit_Setup)(void* pShared) = nullptr;
static char    (*v_Transmit_Edict)(TransmitCtx_s* pCtx, int16_t nEdict) = nullptr;
static int64_t (*v_Transmit_Hierarchy)(TransmitCtx_s* pCtx) = nullptr;
static const void* s_pfnDefaultTransmitMask = nullptr;

static void**     s_ppGlobals = nullptr;
static void**     s_ppEngine = nullptr;
static void*      s_pTransmitShared = nullptr;
static const __m128i* s_pTransmitMaskBits = nullptr;
static uint32_t*  s_pnHierarchy = nullptr;
static uint16_t*  s_pHierarchy = nullptr;

static TransmitCtx_s     s_ctx;
static int               s_nEdicts = 0;
static int               s_deferred[TRANSMIT_MAX_EDICTS];
static std::atomic<int>  s_nDeferred{ 0 };

static uint8_t  s_verifyOut[TRANSMIT_OUT_BYTES];
static uint16_t s_verifyList[TRANSMIT_MAX_EDICTS];
static int      s_nVerifyWarnings = 0;
static uint32_t s_nVerifyPasses = 0;
static uint32_t s_nVerifyDiffs = 0;

// An edict whose mask test runs entity code -- a class's own transmit mask, or
// a proximity test that first rebuilds a dirty abs transform -- stays serial.
static bool Transmit_NeedsFrameThread(const uint8_t* const pEdicts, const int nEdict)
{
	const uint16_t nFlags = *reinterpret_cast<const uint16_t*>(pEdicts + EDICTS_OFF_FLAGS + 2 * nEdict);
	if (!(nFlags & EDICT_TRANSMITTABLE))
		return false;

	const uint8_t* const pEnt = *reinterpret_cast<uint8_t* const*>(pEdicts + EDICTS_OFF_ENTITIES + 8 * nEdict);
	if (!pEnt)
		return false;

	if (*reinterpret_cast<const uint32_t*>(pEnt + ENT_OFF_MOVEPARENT) != 0xFFFFFFFFu)
		return true;

	if (nFlags & EDICT_CUSTOM_MASK)
	{
		const void* const* const pVtbl = *reinterpret_cast<const void* const* const*>(pEnt);
		return pVtbl[VTBL_OFF_TRANSMITMASK / 8] != s_pfnDefaultTransmitMask;
	}
	if (nFlags & EDICT_PROXIMITY)
		return (*reinterpret_cast<const uint32_t*>(pEnt + ENT_OFF_EFLAGS) & EFL_DIRTY_ABSTRANSFORM) != 0;
	return false;
}

static void Transmit_RunRange(const int nItem)
{
	TransmitCtx_s ctx = s_ctx;
	const int nBegin = nItem * TRANSMIT_RANGE;
	const int nEnd = (std::min)(nBegin + TRANSMIT_RANGE, s_nEdicts);
	for (int i = nBegin; i < nEnd; ++i)
	{
		if (Transmit_NeedsFrameThread(ctx.m_pEdicts, i))
		{
			s_deferred[s_nDeferred.fetch_add(1, std::memory_order_relaxed)] = i;
			continue;
		}
		v_Transmit_Edict(&ctx, static_cast<int16_t>(i));
	}
}

static bool Transmit_Ready(void)
{
	return v_Transmit_Setup && v_Transmit_Edict && v_Transmit_Hierarchy && s_pfnDefaultTransmitMask
		&& s_ppGlobals && s_ppEngine && s_pTransmitShared && s_pTransmitMaskBits && s_pnHierarchy && s_pHierarchy
		&& ParallelMove_ForEachReady();
}

// Same steps as the engine pass, with the edict loop split into ranges. The
// hierarchy list is sorted afterwards so it reads as the serial pass appends it.
static void Transmit_ParallelPass(uint8_t* const pOut)
{
	typedef const __m128i* (*PFN_GetMask)(void*);
	void* const pEngine = *s_ppEngine;
	const PFN_GetMask pfnGetMask = reinterpret_cast<PFN_GetMask>((*reinterpret_cast<void***>(pEngine))[0x3C0 / 8]);

	uint8_t* const pEdicts = *reinterpret_cast<uint8_t**>(reinterpret_cast<uint8_t*>(*s_ppGlobals) + 0x78);
	const int nEdicts = (std::min)(*reinterpret_cast<const int*>(pEdicts), TRANSMIT_MAX_EDICTS);

	s_ctx.m_pShared = s_pTransmitShared;
	s_ctx.m_pOut = pOut;
	s_ctx.m_pEdicts = pEdicts;
	_mm_storeu_si128(reinterpret_cast<__m128i*>(s_ctx.m_mask),
		_mm_andnot_si128(_mm_loadu_si128(pfnGetMask(pEngine)), _mm_loadu_si128(s_pTransmitMaskBits)));
	s_ctx.m_nCount = 0;

	pOut[4] = 0;
	*reinterpret_cast<int*>(pOut) = 0;
	memset(pOut + 8, 0, 16ull * TRANSMIT_MAX_EDICTS);
	v_Transmit_Setup(s_pTransmitShared);
	*reinterpret_cast<int*>(pOut) = nEdicts - 1;
	*s_pnHierarchy = 0;

	s_nEdicts = nEdicts;
	s_nDeferred.store(0, std::memory_order_relaxed);
	ParallelMove_ForEach((nEdicts + TRANSMIT_RANGE - 1) / TRANSMIT_RANGE, &Transmit_RunRange);

	const int nDeferred = s_nDeferred.load(std::memory_order_acquire);
	std::sort(s_deferred, s_deferred + nDeferred);
	for (int i = 0; i < nDeferred; ++i)
		v_Transmit_Edict(&s_ctx, static_cast<int16_t>(s_deferred[i]));

	std::sort(s_pHierarchy, s_pHierarchy + (std::min)(*s_pnHierarchy, static_cast<uint32_t>(TRANSMIT_MAX_EDICTS)));
	v_Transmit_Hierarchy(&s_ctx);
}

static void Transmit_Verify(void* const pThis, uint8_t* const pOut)
{
	const uint32_t nList = (std::min)(*s_pnHierarchy, static_cast<uint32_t>(TRANSMIT_MAX_EDICTS));
	memcpy(s_verifyOut, pOut, TRANSMIT_OUT_BYTES);
	memcpy(s_verifyList, s_pHierarchy, 2ull * nList);

	v_Transmit_Pass(pThis, pOut);

	const uint32_t nSerialList = (std::min)(*s_pnHierarchy, static_cast<uint32_t>(TRANSMIT_MAX_EDICTS));
	const bool bMasks = memcmp(s_verifyOut, pOut, TRANSMIT_OUT_BYTES) == 0;
	const bool bList = nList == nSerialList && memcmp(s_verifyList, s_pHierarchy, 2ull * nList) == 0;
	if ((!bMasks || !bList) && s_nVerifyWarnings < 16)
	{
		++s_nVerifyWarnings;
		Warning(eDLL_T::SERVER, "[TRANSMIT] parallel pass differs from serial: masks %s, hierarchy %u vs %u %s\n",
			bMasks ? "match" : "DIFFER", nList, nSerialList, bList ? "match" : "DIFFER");
	}

	s_nVerifyDiffs += (!bMasks || !bList) ? 1 : 0;
	if (++s_nVerifyPasses % 600 == 0)
		DevMsg(eDLL_T::SERVER, "[TRANSMIT] verify: %u passes compared with serial, %u differ\n",
			s_nVerifyPasses, s_nVerifyDiffs);
}

static int64_t Hook_Transmit_Pass(void* const pThis, uint8_t* const pOut)
{
	const CBenchScope bench(BENCH_TRANSMIT);
	if (!NetMode_LeverOn(sv_parallel_transmit.GetInt()) || !pOut || !Transmit_Ready())
		return v_Transmit_Pass(pThis, pOut);

	Transmit_ParallelPass(pOut);
	if (sv_parallel_transmit_verify.GetBool())
		Transmit_Verify(pThis, pOut);
	return 0;
}

///////////////////////////////////////////////////////////////////////////////
void VTransmitPass::GetAdr(void) const
{
	LogFunAdr("Transmit_Pass", v_Transmit_Pass);
	LogFunAdr("Transmit_Setup", v_Transmit_Setup);
	LogFunAdr("Transmit_Edict", v_Transmit_Edict);
	LogFunAdr("Transmit_Hierarchy", v_Transmit_Hierarchy);
	LogFunAdr("Transmit_DefaultMask", s_pfnDefaultTransmitMask);
	LogVarAdr("Transmit_Shared", s_pTransmitShared);
	LogVarAdr("Transmit_HierarchyCount", s_pnHierarchy);
	LogVarAdr("Transmit_Hierarchy", s_pHierarchy);
}

void VTransmitPass::GetFun(void) const
{
	// +0x14 mov rax,[globals]; +0x1B lea rbp,[shared]; +0x22 mov rcx,[engine]; +0x64 pandn xmm0,[mask bits];
	// +0x7A call setup; +0x84 mov [hierarchy count],ebx; +0x98 call edict test; +0xA8 call hierarchy fold.
	const CMemory pass = Module_FindPattern(g_GameDll,
		"48 89 5C 24 08 48 89 6C 24 10 48 89 74 24 18 57 48 83 EC 50 48 8B 05 ?? ?? ?? ?? 48 8D 2D");
	if (!pass)
	{
		Warning(eDLL_T::SERVER, "[TRANSMIT] transmit pass pattern unresolved\n");
		return;
	}
	pass.GetPtr(v_Transmit_Pass);

	if (!pass.Offset(0x14).CheckOpCodes({ 0x48, 0x8B, 0x05 }) || !pass.Offset(0x1B).CheckOpCodes({ 0x48, 0x8D, 0x2D })
		|| !pass.Offset(0x22).CheckOpCodes({ 0x48, 0x8B, 0x0D }) || !pass.Offset(0x64).CheckOpCodes({ 0x66, 0x0F, 0xDF, 0x05 })
		|| !pass.Offset(0x7A).CheckOpCodes({ 0xE8 }) || !pass.Offset(0x84).CheckOpCodes({ 0x89, 0x1D })
		|| !pass.Offset(0x98).CheckOpCodes({ 0xE8 }) || !pass.Offset(0xA8).CheckOpCodes({ 0xE8 }))
	{
		Warning(eDLL_T::SERVER, "[TRANSMIT] transmit pass layout changed -- sv_parallel_transmit has no effect\n");
		return;
	}

	s_ppGlobals = pass.Offset(0x14).ResolveRelativeAddress(0x3, 0x7).RCast<void**>();
	s_pTransmitShared = pass.Offset(0x1B).ResolveRelativeAddress(0x3, 0x7).RCast<void*>();
	s_ppEngine = pass.Offset(0x22).ResolveRelativeAddress(0x3, 0x7).RCast<void**>();
	s_pTransmitMaskBits = pass.Offset(0x64).ResolveRelativeAddress(0x4, 0x8).RCast<const __m128i*>();
	s_pnHierarchy = pass.Offset(0x84).ResolveRelativeAddress(0x2, 0x6).RCast<uint32_t*>();
	pass.Offset(0x7A).FollowNearCall().GetPtr(v_Transmit_Setup);
	pass.Offset(0x98).FollowNearCall().GetPtr(v_Transmit_Edict);
	pass.Offset(0xA8).FollowNearCall().GetPtr(v_Transmit_Hierarchy);

	// Edict test +0x1D1: lea rcx, [hierarchy list]; mov [rcx+rax*2], r14w.
	const CMemory edict(reinterpret_cast<uintptr_t>(v_Transmit_Edict));
	if (edict.Offset(0x1D1).CheckOpCodes({ 0x48, 0x8D, 0x0D }) && edict.Offset(0x1D8).CheckOpCodes({ 0x66, 0x44, 0x89, 0x34, 0x41 }))
		s_pHierarchy = edict.Offset(0x1D1).ResolveRelativeAddress(0x3, 0x7).RCast<uint16_t*>();

	// Base entity transmit mask: copy the engine's all-clients mask.
	Module_FindPattern(g_GameDll,
		"40 53 48 83 EC 20 48 8B 0D ?? ?? ?? ?? 48 8B DA 48 8B 01 FF 90 C0 03 00 00 0F 10 00 0F 11 03 48 83 C4 20 5B C3")
		.GetPtr(s_pfnDefaultTransmitMask);

	if (!s_pHierarchy || !s_pfnDefaultTransmitMask)
		Warning(eDLL_T::SERVER, "[TRANSMIT] hierarchy list %p / default mask %p unresolved -- sv_parallel_transmit has no effect\n",
			s_pHierarchy, s_pfnDefaultTransmitMask);
}

void VTransmitPass::Detour(const bool bAttach) const
{
	if (v_Transmit_Pass)
		DetourSetup(&v_Transmit_Pass, &Hook_Transmit_Pass, bAttach);
}
