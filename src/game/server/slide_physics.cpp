//=============================================================================//
//
// Purpose: slide physics settings on the dedicated server.
//
// StartGravity: while sliding on ground the client scales the slope push
// (gravity * 0.5 * dt * n.xy * n.z) by slideGravityScale and by
// slideGravityUphillMultiplier or slideGravityDownhillMultiplier, picked by
// dot(n.xy, vel.xy) < 0. The server pushed unscaled, so every mod that lowers
// the scale (gate slide_boost 0.3, Axle passive 0.5, knocked downhill 0)
// drifted the slide.
//
// Accelerate: while sliding the client splits the added velocity onto the
// flat forward/right basis, (w.f)*accel*fwdFrac*f + (w.r)*accel*sideFrac*r,
// which also drops the slope-plane z of the wish direction.
//
// Wall climb and wallrun start: after a slide super-jump (until the next jump)
// the client adds slideSuperJumpAdditionalMaxClimbHeight to climbHeight in the
// end-of-climb test and slideSuperJumpAdditionalVerticalGainCutoff to
// verticalGainCutoff_wallrun in the start-height check.
//
// All terms are code caves at the exact instruction so the arithmetic order
// matches the client float for float. Field offsets come from the live player
// layout; until they resolve the caves run the stock instructions.
//
//=============================================================================//
#include "core/stdafx.h"

#include "tier1/cvar.h"
#include "slide_physics.h"
#include "player.h"
#include "engine/server/snapshot_diag.h"
#include "game/shared/sdk_entity_state.h"
#include "public/tier0/memory_patch.h"
#include "slide_super_jump.h"
#include <cstring>
#include <initializer_list>

static ConVar bridge_slide_physics("bridge_slide_physics", "1", FCVAR_RELEASE | FCVAR_GAMEDLL,
	"Apply slideGravityScale/Uphill/DownhillMultiplier and slideAccelForward/SideFrac on the "
	"server slide like the client. Read at boot for the patch; 0 at runtime runs the stock terms.");

static ConVar bridge_slide_parity("bridge_slide_parity", "1", FCVAR_RELEASE | FCVAR_GAMEDLL,
	"[SLIDE-PARITY] log the slide settings the server integrates on the first slides of each map.");

// Server CPlayer / CMoveData layout.
static constexpr ptrdiff_t SP_OFF_SETTINGS     = 0x5F08;
static constexpr ptrdiff_t SP_OFF_SLIDING      = 0x67C5;
static constexpr ptrdiff_t SP_OFF_GROUNDNORMAL = 0x724C;

static constexpr uint32_t SP_FIELD_MISSING = 0xFFFFFFFFu;
static constexpr uint16_t SP_SDT_FLOAT     = 2;
static constexpr int      SP_PARITY_SLIDES_PER_MAP = 32;

enum SlideField_e
{
	SF_GRAVITY_SCALE,
	SF_GRAVITY_UPHILL,
	SF_GRAVITY_DOWNHILL,
	SF_ACCEL_FORWARD_FRAC,
	SF_ACCEL_SIDE_FRAC,
	SF_COUNT
};

static const char* const s_slideFieldNames[SF_COUNT] =
{
	"slideGravityScale",
	"slideGravityUphillMultiplier",
	"slideGravityDownhillMultiplier",
	"slideAccelForwardFrac",
	"slideAccelSideFrac",
};

// Each cave starts with 16 bytes of data the code reads RIP-relative:
// uint32 enabled, then the settings offsets it uses.
struct GravityCaveData_t
{
	uint32_t nEnabled;
	uint32_t nOffScale;
	uint32_t nOffUphill;
	uint32_t nOffDownhill;
};

struct AccelCaveData_t
{
	uint32_t nEnabled;
	uint32_t nOffForward;
	uint32_t nOffSide;
	uint32_t nPad;
};

// StartGravity slide block: 'movss xmm1,[rcx+7254h] ; movaps xmm0,xmm4 ; mulss xmm0,[rcx+724Ch]'.
// rcx = player, xmm4 = gravity * 0.5 * dt * scale, xmm5/xmm2 = vel.xy after the vertical step.
static const uint8_t s_gravitySiteStock[19] =
{
	0xF3, 0x0F, 0x10, 0x89, 0x54, 0x72, 0x00, 0x00,
	0x0F, 0x28, 0xC4,
	0xF3, 0x0F, 0x59, 0x81, 0x4C, 0x72, 0x00, 0x00
};

// Accelerate add step: 'mulss xmm6,xmm10 ; mulss xmm7,xmm10 ; addss xmm6,xmm0 ; mulss xmm8,xmm10'.
// r8 = player, rcx = move data, xmm6-8 = wish direction, xmm10 = accelspeed, xmm0 = vel.x.
static const uint8_t s_accelSiteStock[19] =
{
	0xF3, 0x41, 0x0F, 0x59, 0xF2,
	0xF3, 0x41, 0x0F, 0x59, 0xFA,
	0xF3, 0x0F, 0x58, 0xF0,
	0xF3, 0x45, 0x0F, 0x59, 0xC2
};

// Wall-climb move, end-of-climb test: 'mov eax,[climbHeight finder] ; movss xmm1,[r9+12Ch] ;
// addss xmm0,[rax+rdi]'. r14 = movement ctx, rdi = settings, r9 = move data, xmm0 = climb limit.
#define SLIDE_CLIMB_SITE_SIG "8B 05 ?? ?? ?? ?? F3 41 0F 10 89 2C 01 00 00 F3 0F 58 04 38"
// Wallrun/climb start check, height cutoff: 'mov eax,[verticalGainCutoff_wallrun finder] ;
// movss xmm0,[r13+8] ; movss xmm1,[rax+r9] ; addss xmm1,[r8+5DA0h]'. r8 = player, r9 = settings.
#define SLIDE_CUTOFF_SITE_SIG "8B 05 ?? ?? ?? ?? F3 41 0F 10 45 08 F3 42 0F 10 0C 08 F3 41 0F 58 88 A0 5D 00 00"

// A redirected site is exactly the bytes its pattern matched, so the cave returns on an instruction boundary.
static constexpr size_t PatternByteCount(const char* p)
{
	size_t n = 0;
	bool bInToken = false;
	for (; *p; ++p)
	{
		if (*p == ' ')
			bInToken = false;
		else if (!bInToken)
		{
			bInToken = true;
			++n;
		}
	}
	return n;
}
static constexpr size_t kClimbSiteBytes = PatternByteCount(SLIDE_CLIMB_SITE_SIG);
static constexpr size_t kCutoffSiteBytes = PatternByteCount(SLIDE_CUTOFF_SITE_SIG);
static_assert(kClimbSiteBytes == 20 && kCutoffSiteBytes == 27, "cave site sizes");

static constexpr size_t kCaveBytes = 2048;
static constexpr size_t kAccelCaveOffset = 512;
static constexpr size_t kClimbCaveOffset = 1024;
static constexpr size_t kCutoffCaveOffset = 1536;

static uint8_t* s_pGravitySite = nullptr;
static uint8_t* s_pAccelSite = nullptr;
static uint8_t* s_pClimbSite = nullptr;          // the 'mov eax, finder' after the climb-limit call
static uint8_t* s_pCutoffSite = nullptr;
static const uint32_t* s_pClimbHeightFinder = nullptr;
static const uint32_t* s_pVertCutoffFinder = nullptr;
static bool s_bClimbCave = false;
static bool s_bCutoffCave = false;
static uint8_t* s_pCave = nullptr;
static GravityCaveData_t* s_pGravityData = nullptr;
static AccelCaveData_t* s_pAccelData = nullptr;

static uint32_t s_nFieldOff[SF_COUNT];
static bool s_bResolved = false;
static int  s_nParitySlides = 0;

struct SlideParityState
{
	bool m_bWasSliding = false;
};
static SDKEntityMap<SlideParityState> s_parity(ESide::Server, "slidephys.srv");

//-----------------------------------------------------------------------------
// Code emission
//-----------------------------------------------------------------------------
class CaveWriter
{
public:
	explicit CaveWriter(uint8_t* p) : m_p(p) {}

	void Emit(std::initializer_list<uint8_t> bytes)
	{
		for (const uint8_t b : bytes)
			*m_p++ = b;
	}
	void EmitBytes(const uint8_t* p, const size_t n)
	{
		memcpy(m_p, p, n);
		m_p += n;
	}
	// Opcode bytes, then a disp32 to pTarget relative to the end of the instruction
	// (nTrail immediate bytes follow the displacement).
	void EmitRipRel(std::initializer_list<uint8_t> opcode, const void* pTarget, std::initializer_list<uint8_t> trail = {})
	{
		Emit(opcode);
		uint8_t* const pDisp = m_p;
		m_p += 4;
		Emit(trail);
		const int32_t rel = static_cast<int32_t>(reinterpret_cast<const uint8_t*>(pTarget) - m_p);
		memcpy(pDisp, &rel, sizeof(rel));
	}
	void EmitJmp(const void* pTarget)
	{
		EmitRipRel({ 0xE9 }, pTarget);
	}
	// Short forward branch; returns the rel8 slot to fill with Bind8().
	uint8_t* EmitJcc8(const uint8_t op)
	{
		*m_p++ = op;
		*m_p++ = 0;
		return m_p - 1;
	}
	void Bind8(uint8_t* pRel8)
	{
		*pRel8 = static_cast<uint8_t>(m_p - (pRel8 + 1));
	}
	// Near forward branch (0F 8x); returns the rel32 slot to fill with Bind32().
	uint8_t* EmitJcc32(const uint8_t op)
	{
		*m_p++ = 0x0F;
		*m_p++ = op;
		uint8_t* const pRel = m_p;
		m_p += 4;
		return pRel;
	}
	void Bind32(uint8_t* pRel32)
	{
		const int32_t rel = static_cast<int32_t>(m_p - (pRel32 + 4));
		memcpy(pRel32, &rel, sizeof(rel));
	}
	uint8_t* Cur(void) const { return m_p; }

private:
	uint8_t* m_p;
};

static size_t SlidePhysics_EmitGravityCave(uint8_t* const pBase)
{
	s_pGravityData = reinterpret_cast<GravityCaveData_t*>(pBase);
	memset(s_pGravityData, 0, sizeof(*s_pGravityData));

	CaveWriter w(pBase + 16);
	w.EmitRipRel({ 0x83, 0x3D }, &s_pGravityData->nEnabled, { 0x00 });      // cmp dword [enabled], 0
	uint8_t* const jStock = w.EmitJcc32(0x84);                                // je stock
	w.Emit({ 0x50, 0x52 });                                                   // push rax ; push rdx
	w.Emit({ 0x48, 0x8B, 0x81, 0x08, 0x5F, 0x00, 0x00 });                    // mov rax, [rcx+5F08h]
	w.Emit({ 0x48, 0x85, 0xC0 });                                             // test rax, rax
	uint8_t* const jPop = w.EmitJcc32(0x84);                                  // jz pop
	w.EmitRipRel({ 0x8B, 0x15 }, &s_pGravityData->nOffScale);                 // mov edx, [offScale]
	w.Emit({ 0xF3, 0x0F, 0x59, 0x24, 0x10 });                                 // mulss xmm4, [rax+rdx]
	w.Emit({ 0xF3, 0x0F, 0x10, 0x81, 0x4C, 0x72, 0x00, 0x00 });              // movss xmm0, [rcx+724Ch]
	w.Emit({ 0xF3, 0x0F, 0x59, 0xC5 });                                       // mulss xmm0, xmm5
	w.Emit({ 0xF3, 0x0F, 0x10, 0x89, 0x50, 0x72, 0x00, 0x00 });              // movss xmm1, [rcx+7250h]
	w.Emit({ 0xF3, 0x0F, 0x59, 0xCA });                                       // mulss xmm1, xmm2
	w.Emit({ 0xF3, 0x0F, 0x58, 0xC1 });                                       // addss xmm0, xmm1
	w.Emit({ 0x0F, 0x57, 0xC9 });                                             // xorps xmm1, xmm1
	w.EmitRipRel({ 0x8B, 0x15 }, &s_pGravityData->nOffDownhill);              // mov edx, [offDownhill]
	w.Emit({ 0x0F, 0x2F, 0xC1 });                                             // comiss xmm0, xmm1
	uint8_t* const jDown = w.EmitJcc8(0x73);                                  // jae downhill (NaN -> uphill, as the client)
	w.EmitRipRel({ 0x8B, 0x15 }, &s_pGravityData->nOffUphill);                // mov edx, [offUphill]
	w.Bind8(jDown);
	w.Emit({ 0xF3, 0x0F, 0x59, 0x24, 0x10 });                                 // mulss xmm4, [rax+rdx]
	w.Bind32(jPop);
	w.Emit({ 0x5A, 0x58 });                                                   // pop rdx ; pop rax
	w.Bind32(jStock);
	w.EmitBytes(s_gravitySiteStock, sizeof(s_gravitySiteStock));
	w.EmitJmp(s_pGravitySite + sizeof(s_gravitySiteStock));
	return static_cast<size_t>(w.Cur() - pBase);
}

static size_t SlidePhysics_EmitAccelCave(uint8_t* const pBase)
{
	s_pAccelData = reinterpret_cast<AccelCaveData_t*>(pBase);
	memset(s_pAccelData, 0, sizeof(*s_pAccelData));

	CaveWriter w(pBase + 16);
	w.Emit({ 0x41, 0x80, 0xB8, 0xC5, 0x67, 0x00, 0x00, 0x00 });              // cmp byte [r8+67C5h], 0
	uint8_t* const jStockA = w.EmitJcc32(0x84);                               // je stock
	w.EmitRipRel({ 0x83, 0x3D }, &s_pAccelData->nEnabled, { 0x00 });         // cmp dword [enabled], 0
	uint8_t* const jStockB = w.EmitJcc32(0x84);                               // je stock
	w.Emit({ 0x50, 0x52 });                                                   // push rax ; push rdx
	w.Emit({ 0x49, 0x8B, 0x80, 0x08, 0x5F, 0x00, 0x00 });                    // mov rax, [r8+5F08h]
	w.Emit({ 0x48, 0x85, 0xC0 });                                             // test rax, rax
	uint8_t* const jPop = w.EmitJcc32(0x84);                                  // jz pop

	w.Emit({ 0x41, 0x0F, 0x28, 0xE2 });                                       // movaps xmm4, xmm10
	w.EmitRipRel({ 0x8B, 0x15 }, &s_pAccelData->nOffSide);                    // mov edx, [offSide]
	w.Emit({ 0xF3, 0x0F, 0x59, 0x24, 0x10 });                                 // mulss xmm4, [rax+rdx]   accel*sideFrac
	w.Emit({ 0x41, 0x0F, 0x28, 0xEA });                                       // movaps xmm5, xmm10
	w.EmitRipRel({ 0x8B, 0x15 }, &s_pAccelData->nOffForward);                 // mov edx, [offForward]
	w.Emit({ 0xF3, 0x0F, 0x59, 0x2C, 0x10 });                                 // mulss xmm5, [rax+rdx]   accel*forwardFrac

	// xmm1 = ((r.x*w.x + r.y*w.y) + r.z*w.z) * xmm4, right2D at mv+6Ch
	w.Emit({ 0xF3, 0x0F, 0x10, 0x49, 0x6C });                                 // movss xmm1, [rcx+6Ch]
	w.Emit({ 0xF3, 0x0F, 0x59, 0xCE });                                       // mulss xmm1, xmm6
	w.Emit({ 0xF3, 0x0F, 0x10, 0x51, 0x70 });                                 // movss xmm2, [rcx+70h]
	w.Emit({ 0xF3, 0x0F, 0x59, 0xD7 });                                       // mulss xmm2, xmm7
	w.Emit({ 0xF3, 0x0F, 0x58, 0xCA });                                       // addss xmm1, xmm2
	w.Emit({ 0xF3, 0x0F, 0x10, 0x51, 0x74 });                                 // movss xmm2, [rcx+74h]
	w.Emit({ 0xF3, 0x41, 0x0F, 0x59, 0xD0 });                                 // mulss xmm2, xmm8
	w.Emit({ 0xF3, 0x0F, 0x58, 0xCA });                                       // addss xmm1, xmm2
	w.Emit({ 0xF3, 0x0F, 0x59, 0xCC });                                       // mulss xmm1, xmm4

	// xmm3 = ((f.x*w.x + f.y*w.y) + f.z*w.z) * xmm5, forward2D at mv+60h
	w.Emit({ 0xF3, 0x0F, 0x10, 0x59, 0x60 });                                 // movss xmm3, [rcx+60h]
	w.Emit({ 0xF3, 0x0F, 0x59, 0xDE });                                       // mulss xmm3, xmm6
	w.Emit({ 0xF3, 0x0F, 0x10, 0x51, 0x64 });                                 // movss xmm2, [rcx+64h]
	w.Emit({ 0xF3, 0x0F, 0x59, 0xD7 });                                       // mulss xmm2, xmm7
	w.Emit({ 0xF3, 0x0F, 0x58, 0xDA });                                       // addss xmm3, xmm2
	w.Emit({ 0xF3, 0x0F, 0x10, 0x51, 0x68 });                                 // movss xmm2, [rcx+68h]
	w.Emit({ 0xF3, 0x41, 0x0F, 0x59, 0xD0 });                                 // mulss xmm2, xmm8
	w.Emit({ 0xF3, 0x0F, 0x58, 0xDA });                                       // addss xmm3, xmm2
	w.Emit({ 0xF3, 0x0F, 0x59, 0xDD });                                       // mulss xmm3, xmm5

	// add_i = f_i * xmm3 + r_i * xmm1
	w.Emit({ 0xF3, 0x0F, 0x10, 0x71, 0x60 });                                 // movss xmm6, [rcx+60h]
	w.Emit({ 0xF3, 0x0F, 0x59, 0xF3 });                                       // mulss xmm6, xmm3
	w.Emit({ 0xF3, 0x0F, 0x10, 0x51, 0x6C });                                 // movss xmm2, [rcx+6Ch]
	w.Emit({ 0xF3, 0x0F, 0x59, 0xD1 });                                       // mulss xmm2, xmm1
	w.Emit({ 0xF3, 0x0F, 0x58, 0xF2 });                                       // addss xmm6, xmm2
	w.Emit({ 0xF3, 0x0F, 0x10, 0x79, 0x64 });                                 // movss xmm7, [rcx+64h]
	w.Emit({ 0xF3, 0x0F, 0x59, 0xFB });                                       // mulss xmm7, xmm3
	w.Emit({ 0xF3, 0x0F, 0x10, 0x51, 0x70 });                                 // movss xmm2, [rcx+70h]
	w.Emit({ 0xF3, 0x0F, 0x59, 0xD1 });                                       // mulss xmm2, xmm1
	w.Emit({ 0xF3, 0x0F, 0x58, 0xFA });                                       // addss xmm7, xmm2
	w.Emit({ 0xF3, 0x44, 0x0F, 0x10, 0x41, 0x68 });                           // movss xmm8, [rcx+68h]
	w.Emit({ 0xF3, 0x44, 0x0F, 0x59, 0xC3 });                                 // mulss xmm8, xmm3
	w.Emit({ 0xF3, 0x0F, 0x10, 0x51, 0x74 });                                 // movss xmm2, [rcx+74h]
	w.Emit({ 0xF3, 0x0F, 0x59, 0xD1 });                                       // mulss xmm2, xmm1
	w.Emit({ 0xF3, 0x44, 0x0F, 0x58, 0xC2 });                                 // addss xmm8, xmm2
	w.Emit({ 0x5A, 0x58 });                                                   // pop rdx ; pop rax
	w.Emit({ 0xF3, 0x0F, 0x58, 0xF0 });                                       // addss xmm6, xmm0
	w.EmitJmp(s_pAccelSite + sizeof(s_accelSiteStock));

	w.Bind32(jPop);
	w.Emit({ 0x5A, 0x58 });                                                   // pop rdx ; pop rax
	w.Bind32(jStockA);
	w.Bind32(jStockB);
	w.EmitBytes(s_accelSiteStock, sizeof(s_accelSiteStock));
	w.EmitJmp(s_pAccelSite + sizeof(s_accelSiteStock));
	return static_cast<size_t>(w.Cur() - pBase);
}

// Saves every volatile GPR and xmm0-5, calls SlideSuperJump_ClimbBonus(player, nKind)
// with the player loaded by the given bytes into rcx, then restores all but the xmm
// register named by nKeepXmm, which receives the bonus.
static void SlidePhysics_EmitBonusCall(CaveWriter& w, std::initializer_list<uint8_t> loadPlayerRcx,
	const int nKind, const int nKeepXmm)
{
	w.Emit({ 0x51, 0x52, 0x41, 0x50, 0x41, 0x51, 0x41, 0x52, 0x41, 0x53 });  // push rcx, rdx, r8, r9, r10, r11
	w.Emit({ 0x48, 0x81, 0xEC, 0x90, 0x00, 0x00, 0x00 });                    // sub rsp, 90h
	for (int i = 0; i < 6; ++i)                                               // movdqu [rsp+20h+i*10h], xmm<i>
		w.Emit({ 0xF3, 0x0F, 0x7F, static_cast<uint8_t>(0x44 | (i << 3)), 0x24, static_cast<uint8_t>(0x20 + i * 0x10) });
	w.Emit(loadPlayerRcx);
	w.Emit({ 0xBA });                                                         // mov edx, nKind
	w.Emit({ static_cast<uint8_t>(nKind), 0x00, 0x00, 0x00 });
	w.Emit({ 0x48, 0xB8 });                                                   // mov rax, imm64
	const uintptr_t fn = reinterpret_cast<uintptr_t>(&SlideSuperJump_ClimbBonus);
	for (int i = 0; i < 8; ++i)
		w.Emit({ static_cast<uint8_t>(fn >> (i * 8)) });
	w.Emit({ 0xFF, 0xD0 });                                                   // call rax
	if (nKeepXmm != 0)                                                        // movaps xmm<keep>, xmm0
		w.Emit({ 0x0F, 0x28, static_cast<uint8_t>(0xC0 | (nKeepXmm << 3)) });
	for (int i = 0; i < 6; ++i)                                               // movdqu xmm<i>, [rsp+20h+i*10h]
	{
		if (i == nKeepXmm)
			continue;
		w.Emit({ 0xF3, 0x0F, 0x6F, static_cast<uint8_t>(0x44 | (i << 3)), 0x24, static_cast<uint8_t>(0x20 + i * 0x10) });
	}
	w.Emit({ 0x48, 0x81, 0xC4, 0x90, 0x00, 0x00, 0x00 });                    // add rsp, 90h
	w.Emit({ 0x41, 0x5B, 0x41, 0x5A, 0x41, 0x59, 0x41, 0x58, 0x5A, 0x59 });  // pop r11, r10, r9, r8, rdx, rcx
}

// Client: limit + (climbHeight + bonus). Stock: limit + climbHeight.
static size_t SlidePhysics_EmitClimbCave(uint8_t* const pBase)
{
	CaveWriter w(pBase);
	SlidePhysics_EmitBonusCall(w, { 0x49, 0x8B, 0x4E, 0x08 }, SSJ_BONUS_MAX_CLIMB, 1);  // rcx = [r14+8]
	w.EmitRipRel({ 0x8B, 0x05 }, s_pClimbHeightFinder);                       // mov eax, [climbHeight finder]
	w.Emit({ 0xF3, 0x0F, 0x58, 0x0C, 0x38 });                                 // addss xmm1, [rax+rdi]
	w.Emit({ 0xF3, 0x0F, 0x58, 0xC1 });                                       // addss xmm0, xmm1
	w.Emit({ 0xF3, 0x41, 0x0F, 0x10, 0x89, 0x2C, 0x01, 0x00, 0x00 });        // movss xmm1, [r9+12Ch]
	w.EmitJmp(s_pClimbSite + kClimbSiteBytes);
	return static_cast<size_t>(w.Cur() - pBase);
}

// Client: ((cutoff + bonus) + startZ) - finalJumpUp. Stock: (cutoff + startZ) - finalJumpUp.
static size_t SlidePhysics_EmitCutoffCave(uint8_t* const pBase)
{
	CaveWriter w(pBase);
	SlidePhysics_EmitBonusCall(w, { 0x4C, 0x89, 0xC1 }, SSJ_BONUS_VERT_CUTOFF, 0);      // rcx = r8
	w.EmitRipRel({ 0x8B, 0x05 }, s_pVertCutoffFinder);                        // mov eax, [cutoff finder]
	w.Emit({ 0xF3, 0x42, 0x0F, 0x10, 0x0C, 0x08 });                           // movss xmm1, [rax+r9]
	w.Emit({ 0xF3, 0x0F, 0x58, 0xC8 });                                       // addss xmm1, xmm0
	w.Emit({ 0xF3, 0x41, 0x0F, 0x58, 0x88, 0xA0, 0x5D, 0x00, 0x00 });        // addss xmm1, [r8+5DA0h]
	w.Emit({ 0xF3, 0x41, 0x0F, 0x10, 0x45, 0x08 });                           // movss xmm0, [r13+8]
	w.EmitJmp(s_pCutoffSite + kCutoffSiteBytes);
	return static_cast<size_t>(w.Cur() - pBase);
}

static bool SlidePhysics_Redirect(uint8_t* const pSite, const size_t nSiteBytes, uint8_t* const pCode, const char* pszName)
{
	uint8_t jmp[32];
	memset(jmp, 0x90, nSiteBytes);
	jmp[0] = 0xE9;
	const int32_t rel = static_cast<int32_t>(pCode - (pSite + 5));
	memcpy(jmp + 1, &rel, sizeof(rel));
	if (!Mem_PatchCode(pSite, jmp, nSiteBytes))
	{
		Warning(eDLL_T::SERVER, "[SLIDE-PARITY] %s site patch failed -- stock term stays\n", pszName);
		return false;
	}
	return true;
}

//-----------------------------------------------------------------------------
// Settings
//-----------------------------------------------------------------------------
static void SlidePhysics_Resolve(void)
{
	if (s_bResolved || !s_pCave || !Bridge_HasPlayerSettingsLayout())
		return;
	s_bResolved = true;

	int nMissing = 0;
	for (int i = 0; i < SF_COUNT; ++i)
	{
		s_nFieldOff[i] = Bridge_LookupPlayerSettingsFieldOffsetTyped(s_slideFieldNames[i], SP_SDT_FLOAT);
		if (s_nFieldOff[i] == SP_FIELD_MISSING)
		{
			++nMissing;
			Warning(eDLL_T::SERVER, "[SLIDE-PARITY] settings field '%s' missing or not a float -- its term keeps the stock value\n",
				s_slideFieldNames[i]);
		}
	}

	if (s_pGravityData)
	{
		s_pGravityData->nOffScale    = s_nFieldOff[SF_GRAVITY_SCALE];
		s_pGravityData->nOffUphill   = s_nFieldOff[SF_GRAVITY_UPHILL];
		s_pGravityData->nOffDownhill = s_nFieldOff[SF_GRAVITY_DOWNHILL];
		const bool bGravity = s_nFieldOff[SF_GRAVITY_SCALE] != SP_FIELD_MISSING
			&& s_nFieldOff[SF_GRAVITY_UPHILL] != SP_FIELD_MISSING
			&& s_nFieldOff[SF_GRAVITY_DOWNHILL] != SP_FIELD_MISSING;
		s_pGravityData->nEnabled = bGravity ? 1u : 0u;
	}
	if (s_pAccelData)
	{
		s_pAccelData->nOffForward = s_nFieldOff[SF_ACCEL_FORWARD_FRAC];
		s_pAccelData->nOffSide    = s_nFieldOff[SF_ACCEL_SIDE_FRAC];
		const bool bAccel = s_nFieldOff[SF_ACCEL_FORWARD_FRAC] != SP_FIELD_MISSING
			&& s_nFieldOff[SF_ACCEL_SIDE_FRAC] != SP_FIELD_MISSING;
		s_pAccelData->nEnabled = bAccel ? 1u : 0u;
	}

	Msg(eDLL_T::SERVER, "[SLIDE-PARITY] %d/%d settings fields resolved; gravity term %s, accel term %s\n",
		SF_COUNT - nMissing, SF_COUNT,
		(s_pGravityData && s_pGravityData->nEnabled) ? "on" : "STOCK",
		(s_pAccelData && s_pAccelData->nEnabled) ? "on" : "STOCK");
}

static void SlidePhysics_ApplyRuntimeSwitch(void)
{
	const bool bOn = bridge_slide_physics.GetBool();
	if (s_pGravityData)
	{
		const bool bReady = s_nFieldOff[SF_GRAVITY_SCALE] != SP_FIELD_MISSING
			&& s_nFieldOff[SF_GRAVITY_UPHILL] != SP_FIELD_MISSING
			&& s_nFieldOff[SF_GRAVITY_DOWNHILL] != SP_FIELD_MISSING;
		s_pGravityData->nEnabled = (bOn && bReady) ? 1u : 0u;
	}
	if (s_pAccelData)
	{
		const bool bReady = s_nFieldOff[SF_ACCEL_FORWARD_FRAC] != SP_FIELD_MISSING
			&& s_nFieldOff[SF_ACCEL_SIDE_FRAC] != SP_FIELD_MISSING;
		s_pAccelData->nEnabled = (bOn && bReady) ? 1u : 0u;
	}
}

static float SlidePhysics_ReadF(const uint8_t* pSettings, const SlideField_e f)
{
	const uint32_t nOff = s_nFieldOff[f];
	if (!pSettings || nOff == SP_FIELD_MISSING)
		return -1.0f;
	return *reinterpret_cast<const float*>(pSettings + nOff);
}

void SlidePhysics_PreRunCommand(CPlayer* pPlayer)
{
	if (!s_pCave || !pPlayer)
		return;
	if (!s_bResolved)
	{
		SlidePhysics_Resolve();
		if (!s_bResolved)
			return;
	}
	SlidePhysics_ApplyRuntimeSwitch();

	if (!bridge_slide_parity.GetBool() || s_nParitySlides >= SP_PARITY_SLIDES_PER_MAP)
		return;

	const uint8_t* const p = reinterpret_cast<const uint8_t*>(pPlayer);
	const bool bSliding = p[SP_OFF_SLIDING] != 0;
	SlideParityState& st = s_parity[pPlayer];
	if (bSliding && !st.m_bWasSliding)
	{
		++s_nParitySlides;
		const uint8_t* const pSet = *reinterpret_cast<const uint8_t* const*>(p + SP_OFF_SETTINGS);
		const float* const n = reinterpret_cast<const float*>(p + SP_OFF_GROUNDNORMAL);
		Msg(eDLL_T::SERVER,
			"[SLIDE-PARITY] slide start player=%p gravScale=%.3f uphill=%.3f downhill=%.3f fwdFrac=%.3f sideFrac=%.3f "
			"n=(%.3f %.3f %.3f) terms=%s/%s (%d/%d this map)\n",
			pPlayer,
			SlidePhysics_ReadF(pSet, SF_GRAVITY_SCALE), SlidePhysics_ReadF(pSet, SF_GRAVITY_UPHILL),
			SlidePhysics_ReadF(pSet, SF_GRAVITY_DOWNHILL), SlidePhysics_ReadF(pSet, SF_ACCEL_FORWARD_FRAC),
			SlidePhysics_ReadF(pSet, SF_ACCEL_SIDE_FRAC), n[0], n[1], n[2],
			(s_pGravityData && s_pGravityData->nEnabled) ? "grav" : "grav-STOCK",
			(s_pAccelData && s_pAccelData->nEnabled) ? "accel" : "accel-STOCK",
			s_nParitySlides, SP_PARITY_SLIDES_PER_MAP);
	}
	st.m_bWasSliding = bSliding;
}

void SlidePhysics_LevelShutdown(void)
{
	s_nParitySlides = 0;
}

///////////////////////////////////////////////////////////////////////////////
void VSlidePhysics::GetAdr(void) const
{
	LogVarAdr("[SLIDE-PARITY] StartGravity slide site", s_pGravitySite);
	LogVarAdr("[SLIDE-PARITY] Accelerate add site", s_pAccelSite);
	LogVarAdr("[SLIDE-PARITY] wall-climb limit site", s_pClimbSite);
	LogVarAdr("[SLIDE-PARITY] wallrun start cutoff site", s_pCutoffSite);
}

void VSlidePhysics::GetVar(void) const
{
	// CGameMovement::StartGravity, server half: the slide slope-push block.
	s_pGravitySite = Module_FindPattern(g_GameDll,
		"F3 0F 10 89 54 72 00 00 0F 28 C4 F3 0F 59 81 4C 72 00 00 F3 0F 59 A1 50 72 00 00")
		.RCast<uint8_t*>();

	// CGameMovement::Accelerate, server half: accelspeed clamp (player+6CE0h) then the add step.
	s_pAccelSite = Module_FindPattern(g_GameDll,
		"F3 45 0F 59 98 E0 6C 00 00 F3 45 0F 5D D3 F3 41 0F 59 F2 F3 41 0F 59 FA F3 0F 58 F0 F3 45 0F 59 C2 F3 0F 58 7C 24 04")
		.Offset(14).RCast<uint8_t*>();

	// Wall-climb move, server half: climb-limit call, then 'limit + climbHeight' vs the climbed height (mv+12Ch).
	const CMemory climb = Module_FindPattern(g_GameDll,
		"E8 ?? ?? ?? ?? " SLIDE_CLIMB_SITE_SIG " 0F 2F C8");
	if (climb)
	{
		s_pClimbSite = climb.Offset(5).RCast<uint8_t*>();
		s_pClimbHeightFinder = climb.Offset(5).ResolveRelativeAddress(2, 6).RCast<const uint32_t*>();
	}

	// Wallrun/climb start check, server half: contact z vs (cutoff + start z) - climbFinalJumpUpHeight.
	const CMemory cutoff = Module_FindPattern(g_GameDll, SLIDE_CUTOFF_SITE_SIG);
	if (cutoff)
	{
		s_pCutoffSite = cutoff.RCast<uint8_t*>();
		s_pVertCutoffFinder = cutoff.ResolveRelativeAddress(2, 6).RCast<const uint32_t*>();
	}

	if (!s_pGravitySite)
		Warning(eDLL_T::SERVER, "[SLIDE-PARITY] StartGravity slide site unresolved -- slideGravity* not applied\n");
	if (!s_pAccelSite)
		Warning(eDLL_T::SERVER, "[SLIDE-PARITY] Accelerate site unresolved -- slideAccel*Frac not applied\n");
	if (!s_pClimbSite)
		Warning(eDLL_T::SERVER, "[SLIDE-PARITY] wall-climb limit site unresolved -- slideSuperJumpAdditionalMaxClimbHeight not applied\n");
	if (!s_pCutoffSite)
		Warning(eDLL_T::SERVER, "[SLIDE-PARITY] wallrun start cutoff site unresolved -- slideSuperJumpAdditionalVerticalGainCutoff not applied\n");
}

static void SlidePhysics_InstallClimbCaves(void)
{
	// Opcode bytes outside the finder disp32 must still be stock.
	static const uint8_t s_climbTail[] = { 0xF3, 0x41, 0x0F, 0x10, 0x89, 0x2C, 0x01, 0x00, 0x00, 0xF3, 0x0F, 0x58, 0x04, 0x38 };
	static const uint8_t s_cutoffTail[] = { 0xF3, 0x41, 0x0F, 0x10, 0x45, 0x08, 0xF3, 0x42, 0x0F, 0x10, 0x0C, 0x08,
		0xF3, 0x41, 0x0F, 0x58, 0x88, 0xA0, 0x5D, 0x00, 0x00 };

	if (s_pClimbSite && s_pClimbSite[0] == 0x8B && s_pClimbSite[1] == 0x05
		&& memcmp(s_pClimbSite + 6, s_climbTail, sizeof(s_climbTail)) == 0)
	{
		if (SlidePhysics_EmitClimbCave(s_pCave + kClimbCaveOffset) > kCutoffCaveOffset - kClimbCaveOffset)
			Error(eDLL_T::SERVER, NO_ERROR, "[SLIDE-PARITY] climb cave overflowed its slot\n");
		else
			s_bClimbCave = SlidePhysics_Redirect(s_pClimbSite, kClimbSiteBytes, s_pCave + kClimbCaveOffset, "wall-climb limit");
	}
	else if (s_pClimbSite)
		Warning(eDLL_T::SERVER, "[SLIDE-PARITY] wall-climb limit site bytes differ from stock -- climb bonus not applied\n");

	if (s_pCutoffSite && s_pCutoffSite[0] == 0x8B && s_pCutoffSite[1] == 0x05
		&& memcmp(s_pCutoffSite + 6, s_cutoffTail, sizeof(s_cutoffTail)) == 0)
	{
		if (SlidePhysics_EmitCutoffCave(s_pCave + kCutoffCaveOffset) > kCaveBytes - kCutoffCaveOffset)
			Error(eDLL_T::SERVER, NO_ERROR, "[SLIDE-PARITY] cutoff cave overflowed its slot\n");
		else
			s_bCutoffCave = SlidePhysics_Redirect(s_pCutoffSite, kCutoffSiteBytes, s_pCave + kCutoffCaveOffset, "wallrun start cutoff");
	}
	else if (s_pCutoffSite)
		Warning(eDLL_T::SERVER, "[SLIDE-PARITY] wallrun start cutoff site bytes differ from stock -- cutoff bonus not applied\n");
}

void VSlidePhysics::Detour(const bool bAttach) const
{
	if (!bAttach || s_pCave || !bridge_slide_physics.GetBool())
		return;

	const bool bGravityStock = s_pGravitySite && memcmp(s_pGravitySite, s_gravitySiteStock, sizeof(s_gravitySiteStock)) == 0;
	const bool bAccelStock = s_pAccelSite && memcmp(s_pAccelSite, s_accelSiteStock, sizeof(s_accelSiteStock)) == 0;
	if (s_pGravitySite && !bGravityStock)
		Warning(eDLL_T::SERVER, "[SLIDE-PARITY] StartGravity site bytes differ from stock -- slideGravity* not applied\n");
	if (s_pAccelSite && !bAccelStock)
		Warning(eDLL_T::SERVER, "[SLIDE-PARITY] Accelerate site bytes differ from stock -- slideAccel*Frac not applied\n");
	if (!bGravityStock && !bAccelStock && !s_pClimbSite && !s_pCutoffSite)
		return;

	s_pCave = Mem_AllocNearModule(g_GameDll, kCaveBytes);
	if (!s_pCave)
	{
		Warning(eDLL_T::SERVER, "[SLIDE-PARITY] cave alloc failed -- slide settings terms not applied\n");
		return;
	}
	DWORD old = 0;
	VirtualProtect(s_pCave, kCaveBytes, PAGE_EXECUTE_READWRITE, &old);
	memset(s_pCave, 0xCC, kCaveBytes);
	for (uint32_t& n : s_nFieldOff)
		n = SP_FIELD_MISSING;

	if (bGravityStock)
	{
		if (SlidePhysics_EmitGravityCave(s_pCave) > kAccelCaveOffset)
		{
			Error(eDLL_T::SERVER, NO_ERROR, "[SLIDE-PARITY] gravity cave overflowed its slot\n");
			return;
		}
		if (!SlidePhysics_Redirect(s_pGravitySite, sizeof(s_gravitySiteStock), s_pCave + 16, "StartGravity"))
			s_pGravityData = nullptr;
	}
	if (bAccelStock)
	{
		if (SlidePhysics_EmitAccelCave(s_pCave + kAccelCaveOffset) > kClimbCaveOffset - kAccelCaveOffset)
		{
			Error(eDLL_T::SERVER, NO_ERROR, "[SLIDE-PARITY] accel cave overflowed its slot\n");
			return;
		}
		if (!SlidePhysics_Redirect(s_pAccelSite, sizeof(s_accelSiteStock), s_pCave + kAccelCaveOffset + 16, "Accelerate"))
			s_pAccelData = nullptr;
	}

	SlidePhysics_InstallClimbCaves();

	Msg(eDLL_T::SERVER, "[SLIDE-PARITY] caves installed: gravity=%s accel=%s climb=%s cutoff=%s (settings resolve on the first command)\n",
		s_pGravityData ? "yes" : "no", s_pAccelData ? "yes" : "no",
		s_bClimbCave ? "yes" : "no", s_bCutoffCave ? "yes" : "no");
}
///////////////////////////////////////////////////////////////////////////////
