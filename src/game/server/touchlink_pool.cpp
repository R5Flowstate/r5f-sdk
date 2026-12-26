//=============================================================================//
//
// Purpose: the engine's touch-link pool grows instead of failing when full.
//
// Touch links come from one CUtlMemoryPool of 16384 links created with
// GROW_NONE. Every entity-trigger pair holds two, so a crowd inside many
// triggers (smoke canisters, fire rings) empties it; the allocator then
// returns null and the caller writes through it. GROW_SLOW adds one more
// block of 16384 links each time the free list runs dry.
//
//=============================================================================//
#include "core/stdafx.h"
#include "touchlink_pool.h"

static constexpr ptrdiff_t POOL_OFF_GROWMODE = 0x08;
static constexpr int       POOL_GROW_NONE    = 0;
static constexpr int       POOL_GROW_SLOW    = 2;

static uint8_t* s_pTouchLinkPool = nullptr;

void VTouchLinkPool::GetAdr(void) const
{
	LogVarAdr("g_TouchLinkPool", s_pTouchLinkPool);
}

void VTouchLinkPool::GetVar(void) const
{
	// AllocTouchLink: movsxd rax, [pool.blockSize]; cmp rax, 20h; jb; mov rdx, [pool.head];
	// test rdx, rdx; jnz; cmp [pool.growMode], edx; jnz; cmp word [pool.blobs], dx.
	const CMemory alloc = Module_FindPattern(g_GameDll,
		"48 63 05 ?? ?? ?? ?? 48 83 F8 20 0F 82 ?? ?? ?? ?? 48 8B 15 ?? ?? ?? ?? 48 85 D2 75 ?? 39 15 ?? ?? ?? ?? 75 ?? 66 39 15");
	if (!alloc)
		return;

	uint8_t* const pPool = alloc.ResolveRelativeAddress(0x3, 0x7).RCast<uint8_t*>();
	uint8_t* const pGrowMode = alloc.Offset(0x1D).ResolveRelativeAddress(0x2, 0x6).RCast<uint8_t*>();
	if (pGrowMode == pPool + POOL_OFF_GROWMODE)
		s_pTouchLinkPool = pPool;
}

void VTouchLinkPool::Detour(const bool bAttach) const
{
	if (!s_pTouchLinkPool)
	{
		if (bAttach)
			Warning(eDLL_T::SERVER, "[TOUCHLINK] pool not found -- touch links stay capped\n");
		return;
	}

	int* const pGrowMode = reinterpret_cast<int*>(s_pTouchLinkPool + POOL_OFF_GROWMODE);
	if (bAttach && *pGrowMode == POOL_GROW_NONE)
	{
		*pGrowMode = POOL_GROW_SLOW;
		Msg(eDLL_T::SERVER, "[TOUCHLINK] touch-link pool grows when full\n");
	}
}
