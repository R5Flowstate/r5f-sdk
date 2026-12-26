//=============================================================================//
//
// Purpose: move arithmetic in the S30 client's order.
//
// The S3 flat-ground walk reads the acceleration from the pre-friction speed,
// then applies friction, then accelerates. The S30 client applies friction
// first and reads the acceleration from the post-friction speed. Friction can
// drop the speed across the low-speed boundary, so the two sides pick
// different accelerations for the same command. When the dedi serves S30 the
// walk runs the S30 order.
//
// The keyboard lurch rescales the turned direction to the old speed. S3
// multiplies by speed/length, the S30 client by speed and then by 1/length,
// which rounds differently in the last bit.
//
//=============================================================================//
#include "core/stdafx.h"
#include "game/shared/activity_s3_to_s21.h"
#include "move_accel_order.h"

// mv = movement context: +8 player, +0x10 move data. wishDir is a Vector3D, wishSpeed a float.
typedef float (*MoveAccel_Get_t)(void* pMove);
typedef void (*MoveAccel_Friction_t)(void* pMove, const float* pWishDir, float flWishSpeed);
typedef void (*MoveAccel_Accelerate_t)(void* pMove, const float* pWishDir, float flWishSpeed, float flAccel);

static MoveAccel_Get_t v_MoveAccel_Get = nullptr;
static MoveAccel_Friction_t v_MoveAccel_Friction = nullptr;
static MoveAccel_Accelerate_t v_MoveAccel_Accelerate = nullptr;
static uint8_t* s_pWalkBlock = nullptr;
static uint8_t s_origBlock[43];
static bool s_bPatched = false;

// WalkMove flat ground: call get; movaps xmm2,xmm7; lea rdx,[rsp+X]; mov rcx,rdi;
// movaps xmm6,xmm0; call friction; movaps xmm3,xmm6; lea rdx,[rsp+X]; movaps xmm2,xmm7;
// mov rcx,rdi; call accelerate.
static constexpr size_t kBlockLen = 43;
static const uint8_t s_blockTail[] = {
	0x0F, 0x28, 0xD7, 0x48, 0x8D, 0x54, 0x24, 0x00, 0x48, 0x8B, 0xCF, 0x0F, 0x28, 0xF0, 0xE8, 0x00, 0x00, 0x00, 0x00,
	0x0F, 0x28, 0xDE, 0x48, 0x8D, 0x54, 0x24, 0x00, 0x0F, 0x28, 0xD7, 0x48, 0x8B, 0xCF, 0xE8 };
static const char s_blockTailMask[] = "xxxxxxx?xxxxxxx????xxxxxxx?xxxxxxx";

// AirMove lurch: divss xmm14(speed), xmm2(length); mulss xmm11, xmm14; mulss xmm10, xmm14.
static constexpr size_t kLurchLen = 15;
static uint8_t* s_pLurchScale = nullptr;
static uint8_t s_origLurch[kLurchLen];
static bool s_bLurchPatched = false;
// xmm9 holds 1.0 in the whole function; rax, xmm0 and xmm14 are reloaded before their next read.
static const uint8_t s_lurchStub[] = {
	0xF3, 0x45, 0x0F, 0x59, 0xDE,  // mulss xmm11, xmm14
	0xF3, 0x45, 0x0F, 0x59, 0xD6,  // mulss xmm10, xmm14
	0x41, 0x0F, 0x28, 0xC1,        // movaps xmm0, xmm9
	0xF3, 0x0F, 0x5E, 0xC2,        // divss xmm0, xmm2
	0xF3, 0x44, 0x0F, 0x59, 0xD8,  // mulss xmm11, xmm0
	0xF3, 0x44, 0x0F, 0x59, 0xD0,  // mulss xmm10, xmm0
	0xC3 };                        // ret

static bool MoveAccel_WriteCode(uint8_t* const pDest, const uint8_t* const pSrc, const size_t nLen)
{
	DWORD oldProt = 0;
	if (!VirtualProtect(pDest, nLen, PAGE_EXECUTE_READWRITE, &oldProt))
		return false;
	memcpy(pDest, pSrc, nLen);
	VirtualProtect(pDest, nLen, oldProt, &oldProt);
	FlushInstructionCache(GetCurrentProcess(), pDest, nLen);
	return true;
}

static void MoveAccel_PatchLurch(const bool bAttach)
{
	if (!s_pLurchScale || bAttach == s_bLurchPatched)
		return;
	if (!bAttach)
	{
		if (MoveAccel_WriteCode(s_pLurchScale, s_origLurch, kLurchLen))
			s_bLurchPatched = false;
		return;
	}
	if (!Bridge_ClientIsS30())
		return;

	static uint8_t* s_pStub = nullptr;
	if (!s_pStub)
	{
		s_pStub = static_cast<uint8_t*>(VirtualAlloc(nullptr, sizeof(s_lurchStub), MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
		DWORD oldProt = 0;
		if (s_pStub)
			memcpy(s_pStub, s_lurchStub, sizeof(s_lurchStub));
		if (!s_pStub || !VirtualProtect(s_pStub, sizeof(s_lurchStub), PAGE_EXECUTE_READ, &oldProt))
		{
			Warning(eDLL_T::SERVER, "[MOVE-ACCEL] no memory for the lurch stub -- lurch keeps the S3 rounding\n");
			return;
		}
	}

	uint8_t patch[kLurchLen];
	memset(patch, 0x90, sizeof(patch));
	const uint64_t fn = reinterpret_cast<uint64_t>(s_pStub);
	patch[0] = 0x48;                      // mov rax, imm64
	patch[1] = 0xB8;
	memcpy(patch + 2, &fn, sizeof(fn));
	patch[10] = 0xFF;                     // call rax
	patch[11] = 0xD0;
	memcpy(s_origLurch, s_pLurchScale, kLurchLen);
	s_bLurchPatched = MoveAccel_WriteCode(s_pLurchScale, patch, kLurchLen);
	if (s_bLurchPatched)
		Msg(eDLL_T::SERVER, "[MOVE-ACCEL] keyboard lurch at %p rescales in the S30 order\n", s_pLurchScale);
	else
		Warning(eDLL_T::SERVER, "[MOVE-ACCEL] VirtualProtect failed -- lurch keeps the S3 rounding\n");
}

// Returns the acceleration (the walk keeps it in xmm6, as before).
static float MoveAccel_FlatGround(void* pMove, const float* pWishDir, float flWishSpeed)
{
	float flAccel;
	if (Bridge_ClientIsS30())
	{
		v_MoveAccel_Friction(pMove, pWishDir, flWishSpeed);
		flAccel = v_MoveAccel_Get(pMove);
	}
	else
	{
		flAccel = v_MoveAccel_Get(pMove);
		v_MoveAccel_Friction(pMove, pWishDir, flWishSpeed);
	}
	v_MoveAccel_Accelerate(pMove, pWishDir, flWishSpeed, flAccel);
	return flAccel;
}

static bool MoveAccel_MatchesTail(const uint8_t* p)
{
	for (size_t i = 0; i < sizeof(s_blockTail); ++i)
	{
		if (s_blockTailMask[i] == 'x' && p[i] != s_blockTail[i])
			return false;
	}
	return true;
}

void VMoveAccelOrder::GetAdr(void) const
{
	LogFunAdr("MoveAccel_Get", v_MoveAccel_Get);
	LogFunAdr("MoveAccel_Friction", v_MoveAccel_Friction);
	LogFunAdr("MoveAccel_Accelerate", v_MoveAccel_Accelerate);
	LogFunAdr("MoveAccel_WalkBlock", s_pWalkBlock);
	LogFunAdr("MoveAccel_LurchScale", s_pLurchScale);
}

void VMoveAccelOrder::GetFun(void) const
{
	// Server half: the wish limit that follows reads player +0x6134 (rcx).
	const CMemory lurch = Module_FindPattern(g_GameDll,
		"F3 44 0F 5E F2 F3 45 0F 59 DE F3 45 0F 59 D6 8B 05 ?? ?? ?? ?? F3 0F 10 91 34 61 00 00");
	if (lurch)
		s_pLurchScale = lurch.RCast<uint8_t*>();
	else
		Warning(eDLL_T::SERVER, "[MOVE-ACCEL] lurch rescale unresolved -- lurch keeps the S3 rounding\n");

	// Server half: reads move data +0x130/+0x134 and player +0x67C5; the client twin reads +0x124/+0x128/+0x2815.
	CMemory get = Module_FindPattern(g_GameDll,
		"48 8B 41 10 48 8B D1 4C 8B 41 08 F3 0F 10 80 34 01 00 00 41 80 B8 C5 67 00 00 00");
	if (!get)
	{
		Warning(eDLL_T::SERVER, "[MOVE-ACCEL] acceleration lookup unresolved -- ground move keeps the S3 order\n");
		return;
	}
	get.GetPtr(v_MoveAccel_Get);

	// The lookup has two callers; the flat-ground walk is the one followed by friction and accelerate.
	const CModule::ModuleSections_t& text = g_GameDll.GetSectionByName(".text");
	const vector<CMemory> calls = get.FindAllCallReferences(text.m_pSectionBase, text.m_nSectionSize);
	int nFound = 0;
	for (const CMemory& call : calls)
	{
		uint8_t* const p = call.RCast<uint8_t*>();
		if (!MoveAccel_MatchesTail(p + 5))
			continue;
		++nFound;
		s_pWalkBlock = p;
	}
	if (nFound != 1)
	{
		Warning(eDLL_T::SERVER, "[MOVE-ACCEL] flat-ground walk block: %d matches (want 1) -- ground move keeps the S3 order\n", nFound);
		s_pWalkBlock = nullptr;
		return;
	}
	CMemory(s_pWalkBlock + 19).FollowNearCall().GetPtr(v_MoveAccel_Friction);
	CMemory(s_pWalkBlock + 38).FollowNearCall().GetPtr(v_MoveAccel_Accelerate);
}

void VMoveAccelOrder::Detour(const bool bAttach) const
{
	MoveAccel_PatchLurch(bAttach);
	if (!s_pWalkBlock || !v_MoveAccel_Friction || !v_MoveAccel_Accelerate)
		return;
	if (bAttach == s_bPatched)
		return;

	uint8_t patch[kBlockLen];
	if (bAttach)
	{
		memcpy(s_origBlock, s_pWalkBlock, kBlockLen);
		const uint8_t lea = s_pWalkBlock[12]; // [rsp+X] of the wishDir argument
		const uint64_t fn = reinterpret_cast<uint64_t>(&MoveAccel_FlatGround);
		size_t n = 0;
		const uint8_t head[] = {
			0x48, 0x8D, 0x54, 0x24, lea, // lea rdx, [rsp+X]
			0x0F, 0x28, 0xD7,            // movaps xmm2, xmm7
			0x48, 0x8B, 0xCF,            // mov rcx, rdi
			0x48, 0xB8 };                // mov rax, imm64
		memcpy(patch + n, head, sizeof(head));
		n += sizeof(head);
		memcpy(patch + n, &fn, sizeof(fn));
		n += sizeof(fn);
		const uint8_t tail[] = {
			0xFF, 0xD0,                  // call rax
			0x0F, 0x28, 0xF0 };          // movaps xmm6, xmm0
		memcpy(patch + n, tail, sizeof(tail));
		n += sizeof(tail);
		memset(patch + n, 0x90, kBlockLen - n);
	}
	else
	{
		memcpy(patch, s_origBlock, kBlockLen);
	}

	DWORD oldProt = 0;
	if (!VirtualProtect(s_pWalkBlock, kBlockLen, PAGE_EXECUTE_READWRITE, &oldProt))
	{
		Warning(eDLL_T::SERVER, "[MOVE-ACCEL] VirtualProtect failed -- ground move keeps the S3 order\n");
		return;
	}
	memcpy(s_pWalkBlock, patch, kBlockLen);
	VirtualProtect(s_pWalkBlock, kBlockLen, oldProt, &oldProt);
	FlushInstructionCache(GetCurrentProcess(), s_pWalkBlock, kBlockLen);
	s_bPatched = bAttach;
	if (bAttach)
		Msg(eDLL_T::SERVER, "[MOVE-ACCEL] flat-ground walk at %p routed: friction before the acceleration lookup when serving S30\n", s_pWalkBlock);
}
