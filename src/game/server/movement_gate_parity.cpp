//=============================================================================//
//
// Purpose: the S30 client gates parts of its shared movement code on dev-only
// replicated convars (flags 0x2002) that S3 does not have. The dedi runs the
// S3 behaviour unconditionally, so each site below is patched to what the
// client does at the convar's shipped default. One row per gate.
//
//=============================================================================//
#include "core/stdafx.h"

#include "movement_gate_parity.h"
#include "public/tier0/memory_patch.h"
#include <cstring>

struct MovementGateSite_t
{
	const char* pszConVar;     // S30 convar and default the patch reproduces
	CMemory   (*pfnFind)(void);  // pattern must be a literal for the compile-time sig maker
	ptrdiff_t   nOffset;       // patch start inside the match
	uint8_t     nSize;
	uint8_t     orig[24];
	uint8_t     patch[24];
	uint8_t*    pSite;         // resolved
};

static MovementGateSite_t s_movementGateSites[] =
{
	// TraversalMove: m_duckState (+0x65F0) == 2 and state not 11/12 -> state += 4.
	// S30 only adds the 4 with traversal_move_crouch_mantles_enabled.
	{
		"traversal_move_crouch_mantles_enabled 0",
		[]() { return Module_FindPattern(g_GameDll, "83 B9 F0 65 00 00 02 75 0B 8D 43 F5 83 F8 01 76 03 83 C3 04"); },
		17, 3,
		{ 0x83, 0xC3, 0x04 },                 // add ebx, 4
		{ 0x0F, 0x1F, 0x00 },                 // nop
		nullptr
	},
	// CanStandOn: solid type (+0x354) in {1,2,6,11}. S30 adds SOLID_OBB (3) under
	// can_stand_on_obb, else CategorizePosition pushes the player off OBB entities.
	{
		"can_stand_on_obb 1",
		[]() { return Module_FindPattern(g_GameDll, "0F B6 8B 54 03 00 00 8D 41 FF A8 FA 75 05 80 F9 05 75 0D 80 F9 0B 74 08"); },
		7, 17,
		{ 0x8D, 0x41, 0xFF, 0xA8, 0xFA, 0x75, 0x05, 0x80, 0xF9, 0x05, 0x75, 0x0D,
		  0x80, 0xF9, 0x0B, 0x74, 0x08 },
		{ 0x80, 0xF9, 0x0B,                   // cmp cl, 11
		  0x77, 0x0C,                         // ja  -> false
		  0xB8, 0x4E, 0x08, 0x00, 0x00,       // mov eax, (1<<1)|(1<<2)|(1<<3)|(1<<6)|(1<<11)
		  0x0F, 0xA3, 0xC8,                   // bt  eax, ecx
		  0x72, 0x0A,                         // jc  -> true
		  0x66, 0x90 },
		nullptr
	},
};

void VMovementGateParity::GetAdr(void) const
{
	for (const MovementGateSite_t& site : s_movementGateSites)
		LogVarAdr(site.pszConVar, site.pSite);
}

void VMovementGateParity::GetFun(void) const
{
	for (MovementGateSite_t& site : s_movementGateSites)
	{
		site.pfnFind().Offset(site.nOffset).GetPtr(site.pSite);
		if (!site.pSite)
			Warning(eDLL_T::SERVER, "[MOVE-GATE] '%s' site unresolved -- the dedi keeps the S3 behaviour\n", site.pszConVar);
	}
}

void VMovementGateParity::Detour(const bool bAttach) const
{
	int nApplied = 0;
	for (const MovementGateSite_t& site : s_movementGateSites)
	{
		if (!site.pSite)
			continue;

		const uint8_t* const pExpect = bAttach ? site.orig : site.patch;
		const uint8_t* const pWrite = bAttach ? site.patch : site.orig;
		if (memcmp(site.pSite, pExpect, site.nSize) != 0)
		{
			Warning(eDLL_T::SERVER, "[MOVE-GATE] '%s' site holds unexpected bytes -- left as is\n", site.pszConVar);
			continue;
		}

		if (Mem_PatchCode(site.pSite, pWrite, site.nSize))
			nApplied++;
	}

	if (bAttach)
		Msg(eDLL_T::SERVER, "[MOVE-GATE] %d of %d S30 movement gate defaults applied\n",
			nApplied, static_cast<int>(sizeof(s_movementGateSites) / sizeof(s_movementGateSites[0])));
}
