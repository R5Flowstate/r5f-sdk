//=============================================================================//
//
// Purpose: second floor trace of the mantle ledge check.
//
// The check drops a crouched hull onto the ledge. When that lands on a steep
// surface (a rounded or bevelled lip) S3 refuses the mantle, but the S30 client
// drops the hull once more from automantle_mindist past the wall and mantles if
// that spot is walkable. Without the retry the client starts a mantle the dedi
// never runs, and every correction restarts it.
//
//=============================================================================//
#include "core/stdafx.h"
#include "public/tier0/memory_patch.h"
#include "game/shared/activity_s3_to_s21.h"
#include "mantle_ledge_retry.h"

typedef __int64 (*MantleLedge_TraceDucked_t)(void* pMove, const float* pStart, const float* pEnd, void* pTrace);

static MantleLedge_TraceDucked_t v_MantleLedge_TraceDucked = nullptr;
static uint8_t* s_pFloorTraceCall = nullptr;
static uint8_t* s_ppMinDistConVar = nullptr;
static uint8_t s_origRel[4];
static bool s_bPatched = false;

static constexpr float kWalkableNormal = 0.7f;

static constexpr ptrdiff_t MOVE_OFF_MOVEDATA = 0x10;
static constexpr ptrdiff_t MOVEDATA_OFF_UP = 0xA8;
static constexpr ptrdiff_t TRACE_OFF_NORMAL = 0x20;
static constexpr ptrdiff_t CONVAR_OFF_FLOAT = 0x68;

// Locals of the ledge check, relative to the floor trace start it passes in rdx.
static constexpr ptrdiff_t LEDGE_OFF_SEARCH_START = 0x20;  // float[3], player position raised to the search height
static constexpr ptrdiff_t LEDGE_OFF_DROP = 0x30;          // double, search height + 1/32

static bool MantleLedge_IsSteep(const void* const pMove, const void* const pTrace)
{
	const uint8_t* const pMoveData = *reinterpret_cast<uint8_t* const*>(reinterpret_cast<uintptr_t>(pMove) + MOVE_OFF_MOVEDATA);
	const float* const pUp = reinterpret_cast<const float*>(pMoveData + MOVEDATA_OFF_UP);
	const float* const pNormal = reinterpret_cast<const float*>(reinterpret_cast<uintptr_t>(pTrace) + TRACE_OFF_NORMAL);
	return ((pNormal[1] * pUp[1]) + (pNormal[0] * pUp[0])) + (pNormal[2] * pUp[2]) < kWalkableNormal;
}

static __int64 MantleLedge_FloorTrace(void* pMove, const float* pStart, const float* pEnd, void* pTrace, const float* pLedgeNormal)
{
	const __int64 nResult = v_MantleLedge_TraceDucked(pMove, pStart, pEnd, pTrace);
	if (!Bridge_ClientIsS30() || !MantleLedge_IsSteep(pMove, pTrace))
		return nResult;

	const uintptr_t locals = reinterpret_cast<uintptr_t>(pStart);
	const float* const pSearch = reinterpret_cast<const float*>(locals + LEDGE_OFF_SEARCH_START);
	const double flDrop = *reinterpret_cast<const double*>(locals + LEDGE_OFF_DROP);
	const float flMinDist = *reinterpret_cast<const float*>(*reinterpret_cast<uint8_t**>(s_ppMinDistConVar) + CONVAR_OFF_FLOAT);

	// Same operation order as the client: these floats end up in the predicted origin.
	const float start[3] = {
		pSearch[0] - (flMinDist * pLedgeNormal[0]),
		pSearch[1] - (flMinDist * pLedgeNormal[1]),
		pSearch[2] - (flMinDist * pLedgeNormal[2]) };
	const float end[3] = { start[0], start[1], static_cast<float>(start[2] - flDrop) };
	const __int64 nRetry = v_MantleLedge_TraceDucked(pMove, start, end, pTrace);

	if (!MantleLedge_IsSteep(pMove, pTrace))
	{
		static int s_nHits = 0;
		if (++s_nHits <= 8 || s_nHits % 256 == 0)
			Msg(eDLL_T::SERVER, "[MANTLE-LEDGE] #%d steep lip, retry found a floor at %.2f %.2f %.2f (wall %.3f %.3f)\n",
				s_nHits, start[0], start[1], start[2], pLedgeNormal[0], pLedgeNormal[1]);
	}
	return nRetry;
}

void VMantleLedgeRetry::GetAdr(void) const
{
	LogFunAdr("MantleLedge_TraceDucked", v_MantleLedge_TraceDucked);
	LogVarAdr("MantleLedge_FloorTraceCall", s_pFloorTraceCall);
	LogVarAdr("MantleLedge_MinDistConVar", s_ppMinDistConVar);
}

void VMantleLedgeRetry::GetFun(void) const
{
	// Server half: move data up vector at +0xA8; starts at the automantle_mindist
	// load and ends past the floor trace call and its slope test.
	const CMemory site = Module_FindPattern(g_GameDll,
		"48 8B 05 ?? ?? ?? ?? 44 0F 28 C2 F3 45 0F 59 C6 F3 0F 10 40 68 41 0F 28 C8 F3 41 0F 5C CB 0F 2F C1 0F 87 ?? ?? ?? ?? "
		"F3 0F 5C 75 B8 F3 44 0F 5C 4D B0 F3 44 0F 5C 55 B4");
	if (!site)
	{
		Warning(eDLL_T::SERVER, "[MANTLE-LEDGE] ledge check unresolved -- steep lips keep the S3 refusal\n");
		return;
	}

	uint8_t* const pSite = site.RCast<uint8_t*>();
	uint8_t* const pCall = pSite + 0xA0;
	// lea r8,[rbp-80h]; lea rdx,[rbp-70h]; mov rcx,rbx: the frame the LEDGE_OFF_* locals come from.
	static const uint8_t s_args[] = { 0x4C, 0x8D, 0x45, 0x80, 0x48, 0x8D, 0x55, 0x90, 0x48, 0x8B, 0xCB };
	// subsd xmm0,[rbp-40h]
	static const uint8_t s_drop[] = { 0xF2, 0x0F, 0x5C, 0x45, 0xC0 };
	// mov rax,[rbx+10h]; movss xmm0,[r14+20h]
	static const uint8_t s_after[] = { 0x48, 0x8B, 0x43, 0x10, 0xF3, 0x41, 0x0F, 0x10, 0x46, 0x20 };
	if (memcmp(pSite + 0x47, s_args, sizeof(s_args)) != 0 || memcmp(pSite + 0x7B, s_drop, sizeof(s_drop)) != 0
		|| pCall[0] != 0xE8 || memcmp(pCall + 5, s_after, sizeof(s_after)) != 0)
	{
		Warning(eDLL_T::SERVER, "[MANTLE-LEDGE] ledge check layout differs -- steep lips keep the S3 refusal\n");
		return;
	}

	s_ppMinDistConVar = site.ResolveRelativeAddress(3, 7).RCast<uint8_t*>();
	CMemory(pCall).FollowNearCall().GetPtr(v_MantleLedge_TraceDucked);
	s_pFloorTraceCall = pCall;
}

void VMantleLedgeRetry::Detour(const bool bAttach) const
{
	if (!s_pFloorTraceCall || bAttach == s_bPatched)
		return;

	if (!bAttach)
	{
		if (Mem_PatchCode(s_pFloorTraceCall + 1, s_origRel, sizeof(s_origRel)))
			s_bPatched = false;
		return;
	}

	static uint8_t* s_pStub = nullptr;
	if (!s_pStub)
	{
		// The ledge normal lives in rdi; pass it as the fifth argument.
		uint8_t stub[] = {
			0x48, 0x89, 0x7C, 0x24, 0x28,                                // mov [rsp+28h], rdi
			0x48, 0xB8, 0, 0, 0, 0, 0, 0, 0, 0,                          // mov rax, imm64
			0xFF, 0xE0 };                                                // jmp rax
		const uint64_t fn = reinterpret_cast<uint64_t>(&MantleLedge_FloorTrace);
		memcpy(stub + 7, &fn, sizeof(fn));

		uint8_t* const pStub = Mem_AllocNearModule(g_GameDll, sizeof(stub));
		DWORD oldProt = 0;
		if (pStub)
			memcpy(pStub, stub, sizeof(stub));
		if (!pStub || !VirtualProtect(pStub, sizeof(stub), PAGE_EXECUTE_READ, &oldProt))
		{
			Warning(eDLL_T::SERVER, "[MANTLE-LEDGE] no memory for the stub -- steep lips keep the S3 refusal\n");
			return;
		}
		FlushInstructionCache(GetCurrentProcess(), pStub, sizeof(stub));
		s_pStub = pStub;
	}

	const int64_t nRel = s_pStub - (s_pFloorTraceCall + 5);
	if (nRel != static_cast<int32_t>(nRel))
	{
		Warning(eDLL_T::SERVER, "[MANTLE-LEDGE] stub out of call range -- steep lips keep the S3 refusal\n");
		return;
	}
	const int32_t nRel32 = static_cast<int32_t>(nRel);
	memcpy(s_origRel, s_pFloorTraceCall + 1, sizeof(s_origRel));
	s_bPatched = Mem_PatchCode(s_pFloorTraceCall + 1, &nRel32, sizeof(nRel32));
	if (s_bPatched)
		Msg(eDLL_T::SERVER, "[MANTLE-LEDGE] ledge check at %p retries steep lips like the client\n", s_pFloorTraceCall);
	else
		Warning(eDLL_T::SERVER, "[MANTLE-LEDGE] VirtualProtect failed -- steep lips keep the S3 refusal\n");
}
