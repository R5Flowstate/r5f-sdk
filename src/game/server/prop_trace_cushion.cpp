//=============================================================================//
//
// Purpose: one contact cushion, not two, on traces against prop collision.
//
// A sweep that enters a prop's own collision tree is set up again in prop
// space from the outer query. The outer radius already holds the 1/32 cushion
// and the setup adds it again, so players rest 2/32 off every prop while the
// client rests 1/32 off. Pass the radius without the cushion.
//
// Also here: the capsule against capsule sweep (players, NPCs) leaves a dot
// product unsquared in its contact equation, so a glancing move stops short of
// the target by up to its whole length. The client squares it.
//
// And the prop-space ray: S3 scales the rotated direction by the prop scale,
// the S30 client divides it by its own length and derives the distance and
// normal factors from that length. The last bits differ on any rotated prop,
// and with them the contact normal, so slides and climbs drift apart.
//
//=============================================================================//
#include "core/stdafx.h"
#include "game/shared/activity_s3_to_s21.h"
#include "prop_trace_cushion.h"

static CMemory s_propSweepSetup;

// Query (rcx): +0x20 mask, +0x28 cushion, +0x90 start, +0xA0 delta, +0xC0 radius plus cushion.
static const vector<uint8_t> s_propSweepOrig =
{
	0x0F, 0x10, 0x81, 0x90, 0x00, 0x00, 0x00, // movups xmm0, [rcx+90h]
	0x89, 0x44, 0x24, 0x30,                   // mov    [rsp+30h], eax
	0x66, 0x0F, 0x7F, 0x44, 0x24, 0x70,       // movdqa [rsp+70h], xmm0
	0xF3, 0x0F, 0x10, 0x41, 0x28,             // movss  xmm0, [rcx+28h]
	0x66, 0x0F, 0x7F, 0x4C, 0x24, 0x60,       // movdqa [rsp+60h], xmm1
	0x0F, 0x10, 0x89, 0xC0, 0x00, 0x00, 0x00, // movups xmm1, [rcx+0C0h]
};

// Same length; rcx is reloaded by the next instruction.
static const vector<uint8_t> s_propSweepPatched =
{
	0x48, 0x83, 0xE9, 0x80,                   // sub    rcx, -80h
	0x0F, 0x10, 0x41, 0x10,                   // movups xmm0, [rcx+10h]
	0x89, 0x44, 0x24, 0x30,                   // mov    [rsp+30h], eax
	0x0F, 0x29, 0x44, 0x24, 0x70,             // movaps [rsp+70h], xmm0
	0xF3, 0x0F, 0x10, 0x41, 0xA8,             // movss  xmm0, [rcx-58h]
	0x0F, 0x29, 0x4C, 0x24, 0x60,             // movaps [rsp+60h], xmm1
	0x0F, 0x10, 0x49, 0x40,                   // movups xmm1, [rcx+40h]
	0xF3, 0x0F, 0x5C, 0xC8,                   // subss  xmm1, xmm0
};

static CMemory s_capsuleSweepSetup;

static const vector<uint8_t> s_capsuleSweepOrig =
{
	0x0F, 0x5C, 0xD1,                                           // subps  xmm2, xmm1
	0x0F, 0x11, 0x91, 0xB0, 0x0F, 0x00, 0x00,                   // movups [rcx+0FB0h], xmm2
	0x48, 0x89, 0xB1, 0x70, 0x10, 0x00, 0x00,                   // mov    [rcx+1070h], rsi
	0x48, 0x89, 0xB1, 0x40, 0x18, 0x00, 0x00,                   // mov    [rcx+1840h], rsi
	0xC7, 0x81, 0xF4, 0x02, 0x00, 0x00, 0x04, 0x00, 0x00, 0x00, // mov    dword ptr [rcx+2F4h], 4
	0xC7, 0x81, 0x04, 0x03, 0x00, 0x00, 0x04, 0x00, 0x00, 0x00, // mov    dword ptr [rcx+304h], 4
};

// Same length: rsi is zero here and eax is free, so the two stores shrink.
static const vector<uint8_t> s_capsuleSweepPatched =
{
	0x0F, 0x59, 0xC9,                         // mulps  xmm1, xmm1
	0x0F, 0x5C, 0xD1,                         // subps  xmm2, xmm1
	0x0F, 0x11, 0x91, 0xB0, 0x0F, 0x00, 0x00, // movups [rcx+0FB0h], xmm2
	0x48, 0x89, 0xB1, 0x70, 0x10, 0x00, 0x00, // mov    [rcx+1070h], rsi
	0x48, 0x89, 0xB1, 0x40, 0x18, 0x00, 0x00, // mov    [rcx+1840h], rsi
	0x8D, 0x46, 0x04,                         // lea    eax, [rsi+4]
	0x89, 0x81, 0xF4, 0x02, 0x00, 0x00,       // mov    [rcx+2F4h], eax
	0x89, 0x81, 0x04, 0x03, 0x00, 0x00,       // mov    [rcx+304h], eax
	0x66, 0x90,
};

// Prop-space setup: rcx query, r8 direction, r9 extents, xmm8/xmm9/xmm11 inverse matrix columns.
static constexpr size_t kRayScaleLen = 4;
static constexpr size_t kRayStoreLen = 41;
static constexpr ptrdiff_t kRayStoreOffset = 0x64; // from the scale multiply to the radius scaling
static uint8_t* s_pRayScale = nullptr;
static uint8_t s_origRayScale[kRayScaleLen];
static uint8_t s_origRayStore[kRayStoreLen];
static bool s_bRayPatched = false;

// Touches only registers the setup itself reloads before their next read. A zero
// direction keeps the stock factors.
static const uint8_t s_rayStub[] =
{
	0x0F, 0x58, 0xC8,                                     // addps  xmm1, xmm0
	0x41, 0x0F, 0x11, 0x09,                               // movups [r9], xmm1
	0x41, 0x0F, 0x28, 0xC1,                               // movaps xmm0, xmm9
	0x41, 0x0F, 0x59, 0xC1,                               // mulps  xmm0, xmm9
	0x41, 0x0F, 0x28, 0xD8,                               // movaps xmm3, xmm8
	0x41, 0x0F, 0x59, 0xD8,                               // mulps  xmm3, xmm8
	0x0F, 0x58, 0xC3,                                     // addps  xmm0, xmm3
	0x41, 0x0F, 0x28, 0xDB,                               // movaps xmm3, xmm11
	0x41, 0x0F, 0x59, 0xDB,                               // mulps  xmm3, xmm11
	0x0F, 0x58, 0xC3,                                     // addps  xmm0, xmm3
	0x0F, 0x51, 0xC0,                                     // sqrtps xmm0, xmm0
	0xF3, 0x0F, 0x59, 0xD0,                               // mulss  xmm2, xmm0   (radius)
	0xF3, 0x0F, 0x59, 0xE8,                               // mulss  xmm5, xmm0   (cushion)
	0x41, 0x0F, 0x10, 0x08,                               // movups xmm1, [r8]
	0x0F, 0x28, 0xD9,                                     // movaps xmm3, xmm1
	0x0F, 0x59, 0xD9,                                     // mulps  xmm3, xmm1
	0x66, 0x0F, 0x70, 0xE3, 0xB1,                         // pshufd xmm4, xmm3, 0B1h
	0x0F, 0x58, 0xE3,                                     // addps  xmm4, xmm3
	0x66, 0x0F, 0x70, 0xDC, 0x1B,                         // pshufd xmm3, xmm4, 1Bh
	0x0F, 0x58, 0xDC,                                     // addps  xmm3, xmm4   (length squared)
	0x0F, 0x57, 0xE4,                                     // xorps  xmm4, xmm4
	0x0F, 0x2E, 0xDC,                                     // ucomiss xmm3, xmm4
	0x74, 0x34,                                           // je     zero
	0x0F, 0x11, 0x99, 0x30, 0x02, 0x00, 0x00,             // movups [rcx+230h], xmm3
	0x0F, 0x51, 0xE3,                                     // sqrtps xmm4, xmm3
	0xF3, 0x0F, 0x11, 0xA1, 0x40, 0x02, 0x00, 0x00,       // movss  [rcx+240h], xmm4
	0x0F, 0x5E, 0xCC,                                     // divps  xmm1, xmm4
	0x41, 0x0F, 0x11, 0x08,                               // movups [r8], xmm1
	0x66, 0x0F, 0x76, 0xDB,                               // pcmpeqd xmm3, xmm3
	0x66, 0x0F, 0x72, 0xF3, 0x19,                         // pslld  xmm3, 25
	0x66, 0x0F, 0x72, 0xD3, 0x02,                         // psrld  xmm3, 2      (1.0)
	0xF3, 0x0F, 0x5E, 0xDC,                               // divss  xmm3, xmm4
	0xF3, 0x0F, 0x11, 0x99, 0x44, 0x02, 0x00, 0x00,       // movss  [rcx+244h], xmm3
	0xC3,                                                 // ret
	0x44, 0x0F, 0x11, 0xA1, 0x30, 0x02, 0x00, 0x00,       // zero: movups [rcx+230h], xmm12
	0xF3, 0x0F, 0x11, 0xB1, 0x40, 0x02, 0x00, 0x00,       // movss  [rcx+240h], xmm6
	0xF3, 0x44, 0x0F, 0x11, 0x91, 0x44, 0x02, 0x00, 0x00, // movss  [rcx+244h], xmm10
	0xC3,                                                 // ret
};

static bool PropTrace_WriteCode(uint8_t* const pDest, const uint8_t* const pSrc, const size_t nLen)
{
	DWORD oldProt = 0;
	if (!VirtualProtect(pDest, nLen, PAGE_EXECUTE_READWRITE, &oldProt))
		return false;
	memcpy(pDest, pSrc, nLen);
	VirtualProtect(pDest, nLen, oldProt, &oldProt);
	FlushInstructionCache(GetCurrentProcess(), pDest, nLen);
	return true;
}

static void PropTrace_PatchRay(const bool bAttach)
{
	if (!s_pRayScale || bAttach == s_bRayPatched)
		return;

	uint8_t* const pStore = s_pRayScale + kRayStoreOffset;
	if (!bAttach)
	{
		if (PropTrace_WriteCode(pStore, s_origRayStore, kRayStoreLen) && PropTrace_WriteCode(s_pRayScale, s_origRayScale, kRayScaleLen))
			s_bRayPatched = false;
		return;
	}
	if (!Bridge_ClientIsS30())
		return;

	static uint8_t* s_pStub = nullptr;
	if (!s_pStub)
	{
		uint8_t* const pMem = static_cast<uint8_t*>(VirtualAlloc(nullptr, sizeof(s_rayStub), MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
		DWORD oldProt = 0;
		if (pMem)
			memcpy(pMem, s_rayStub, sizeof(s_rayStub));
		if (!pMem || !VirtualProtect(pMem, sizeof(s_rayStub), PAGE_EXECUTE_READ, &oldProt))
		{
			Warning(eDLL_T::SERVER, "[PROP-RAY] no memory for the stub -- rotated props keep the S3 rounding\n");
			return;
		}
		s_pStub = pMem;
	}

	memcpy(s_origRayScale, s_pRayScale, kRayScaleLen);
	memcpy(s_origRayStore, pStore, kRayStoreLen);

	static const uint8_t s_nop4[kRayScaleLen] = { 0x0F, 0x1F, 0x40, 0x00 };
	uint8_t patch[kRayStoreLen];
	memset(patch, 0x90, sizeof(patch));
	const uint64_t fn = reinterpret_cast<uint64_t>(s_pStub);
	patch[0] = 0x48;                      // mov rax, imm64
	patch[1] = 0xB8;
	memcpy(patch + 2, &fn, sizeof(fn));
	patch[10] = 0xFF;                     // call rax
	patch[11] = 0xD0;

	if (!PropTrace_WriteCode(pStore, patch, kRayStoreLen))
	{
		Warning(eDLL_T::SERVER, "[PROP-RAY] VirtualProtect failed -- rotated props keep the S3 rounding\n");
		return;
	}
	if (!PropTrace_WriteCode(s_pRayScale, s_nop4, kRayScaleLen))
	{
		PropTrace_WriteCode(pStore, s_origRayStore, kRayStoreLen);
		Warning(eDLL_T::SERVER, "[PROP-RAY] VirtualProtect failed -- rotated props keep the S3 rounding\n");
		return;
	}
	s_bRayPatched = true;
	Warning(eDLL_T::SERVER, "[PROP-RAY] prop-space ray setup runs the client arithmetic\n");
}

void VPropTraceCushion::GetFun(void) const
{
	const CMemory rayScale = Module_FindPattern(g_GameDll, "0F 58 D0 41 0F 59 D2 41 0F 11 10 41 0F 10 09");
	const CMemory rayStore = Module_FindPattern(g_GameDll,
		"F3 0F 59 D6 F3 0F 59 EE 0F 58 C8 41 0F 11 09 F3 0F 11 B1 40 02 00 00 "
		"F3 44 0F 11 91 44 02 00 00 F3 44 0F 7F A1 30 02 00 00");
	if (rayScale && rayStore && rayStore.RCast<uint8_t*>() == rayScale.RCast<uint8_t*>() + 3 + kRayStoreOffset)
		s_pRayScale = rayScale.RCast<uint8_t*>() + 3;
	else
		Warning(eDLL_T::SERVER, "[PROP-RAY] prop-space ray setup unresolved -- rotated props keep the S3 rounding\n");

	s_capsuleSweepSetup = Module_FindPattern(g_GameDll,
		"0F 5C D1 0F 11 91 B0 0F 00 00 48 89 B1 70 10 00 00 48 89 B1 40 18 00 00 "
		"C7 81 F4 02 00 00 04 00 00 00 C7 81 04 03 00 00 04 00 00 00");
	if (!s_capsuleSweepSetup)
		Warning(eDLL_T::SERVER, "[CAPSULE-SWEEP] capsule sweep setup unresolved -- glancing moves stop short of players and NPCs\n");

	s_propSweepSetup = Module_FindPattern(g_GameDll,
		"0F 10 81 90 00 00 00 89 44 24 30 66 0F 7F 44 24 70 F3 0F 10 41 28 66 0F 7F 4C 24 60 "
		"0F 10 89 C0 00 00 00 48 8D 8D 90 00 00 00 F3 0F 11 44 24 28 F3 0F 11 4C 24 20");
	if (!s_propSweepSetup)
		Warning(eDLL_T::SERVER, "[PROP-CUSHION] prop sweep setup unresolved -- players rest 1/32 further off props than the client predicts\n");
}

void VPropTraceCushion::Detour(const bool bAttach) const
{
	PropTrace_PatchRay(bAttach);

	if (s_capsuleSweepSetup && s_capsuleSweepOrig.size() == s_capsuleSweepPatched.size())
	{
		s_capsuleSweepSetup.Patch(bAttach ? s_capsuleSweepPatched : s_capsuleSweepOrig);
		if (bAttach)
			Warning(eDLL_T::SERVER, "[CAPSULE-SWEEP] capsule contact equation corrected\n");
	}

	if (!s_propSweepSetup || s_propSweepOrig.size() != s_propSweepPatched.size())
		return;

	s_propSweepSetup.Patch(bAttach ? s_propSweepPatched : s_propSweepOrig);
	if (bAttach)
		Warning(eDLL_T::SERVER, "[PROP-CUSHION] prop sweeps use one contact cushion\n");
}
