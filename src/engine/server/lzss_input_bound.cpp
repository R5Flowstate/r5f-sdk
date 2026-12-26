//=============================================================================//
//
// Purpose: Capture the length of a compressed block as it is copied out of a
// bit stream into a buffer. The LZSS decompressor runs on that buffer before
// anything else touches it, and its callers pass no source length, so this is
// the only point where the real size of the block is known.
//
//=============================================================================//
#include "core/stdafx.h"
#include "tier0/dbg.h"
#include "tier0/module.h"
#include "tier1/lzss.h"
#include "public/tier0/memaddr.h"
#include "thirdparty/detours/include/detours.h"
#include "lzss_input_bound.h"

#include <cstdint>

// bf_read helper: copies a bit count out of the stream into a caller buffer.
static int64_t(__fastcall* v_BitReadCopy)(void* pBitBuf, void* pDst, int nBits) = nullptr;

static int64_t __fastcall Hook_BitReadCopy(void* pBitBuf, void* pDst, int nBits)
{
	if (pDst && nBits >= 8)
		LZSS_NoteExtractedBlock(pDst, static_cast<unsigned int>(nBits) >> 3);

	return v_BitReadCopy(pBitBuf, pDst, nBits);
}

void VLZSSInputBound::GetAdr(void) const
{
	LogFunAdr("bf_read::ReadToBuffer", v_BitReadCopy);
}

void VLZSSInputBound::GetFun(void) const
{
	// r5apex_ds: prologue, then the load of the bit-mask table, mov edi,1 and
	// the move that lifts the bit count into r14d -- unique.
	Module_FindPattern(g_GameDll,
		"48 89 5C 24 18 48 89 7C 24 20 41 54 41 56 41 57 "
		"4C 8D 25 ?? ?? ?? ?? BF 01 00 00 00 45 8B F0")
		.GetPtr(v_BitReadCopy);

	if (!v_BitReadCopy)
		Warning(eDLL_T::ENGINE,
			"[LZSS] bit-read copy pattern unresolved; extracted blocks stay heuristic\n");
}

void VLZSSInputBound::Detour(const bool bAttach) const
{
	if (v_BitReadCopy)
		DetourSetup(&v_BitReadCopy, &Hook_BitReadCopy, bAttach);
}
