//=============================================================================//
//
// Purpose: ACT_MP_MANTLE_BOOST_AIR, armored leap and hover vehicle seat activity
// selection in CMultiPlayerAnimState.
//
// The activity chain in CalcMainActivity predates mantle boost, so the checks
// are grafted where later builds evaluate them. Armored leap sits after the
// skydive states, before the moving/float fallback. The boost check sits
// directly ahead of the slide handler: the boost sets m_sliding, and placed
// after it the slide pose would win for the whole flight. State 4 while the
// animstate reports airborne selects the activity, so the sequence the server
// authors on the wire is the one the client's own animstate picks.
//
//=============================================================================//
#include "core/stdafx.h"
#include "tier1/cvar.h"
#include "game/server/player.h"
#include "game/server/mantle_boost.h"
#include "game/server/mantle_boost_anim.h"
#include "game/server/armored_leap.h"
#include "game/server/hover_vehicle.h"
#include "game/shared/activity.h"
#include "game/shared/midfunc_jump_patch.h"

#include <atomic>

static ConVar bridge_mantle_boost_air_anim("bridge_mantle_boost_air_anim", "1", FCVAR_RELEASE,
	"Select ACT_MP_MANTLE_BOOST_AIR while a mantle boost is airborne.");
static ConVar bridge_mantle_boost_air_anim_log("bridge_mantle_boost_air_anim_log", "0", FCVAR_DEVELOPMENTONLY,
	"Log [MB-ANIM] activity selections.");

static constexpr ptrdiff_t ANIMSTATE_OFF_PLAYER = 0x1C0;   // CMultiPlayerAnimState::m_player

static uint8_t* s_pLeapSite    = nullptr;   // after the skydive states
static uint8_t* s_pSlideSite   = nullptr;   // ahead of the m_sliding handler
static uint8_t* s_pEpilogue    = nullptr;
static CMidFuncJumpPatch s_leapPatch;
static CMidFuncJumpPatch s_boostPatch;

// Animation updates run on job workers: generation and id are published together.
static int MantleBoostAnim_ActivityId(void)
{
	static std::atomic<uint64_t> s_nCached{ 0 }; // (generation + 1) << 32 | id; 0 = none
	const int gen = ActivityList_Generation();
	const uint64_t nCached = s_nCached.load(std::memory_order_acquire);
	if (nCached && static_cast<int>(static_cast<uint32_t>(nCached >> 32)) - 1 == gen)
		return static_cast<int>(static_cast<uint32_t>(nCached));

	const int nId = FindActivityByName("ACT_MP_MANTLE_BOOST_AIR");
	const uint64_t nNew = (static_cast<uint64_t>(static_cast<uint32_t>(gen + 1)) << 32) | static_cast<uint32_t>(nId);
	if (s_nCached.exchange(nNew, std::memory_order_acq_rel) != nNew && nId < 0)
		Warning(eDLL_T::SERVER, "[MB-ANIM] ACT_MP_MANTLE_BOOST_AIR is not registered -- boost-air activity disabled\n");
	return nId;
}

static const CPlayer* MantleBoostAnim_Player(void* const pAnimState)
{
	if (!pAnimState)
		return nullptr;
	return *reinterpret_cast<const CPlayer* const*>(reinterpret_cast<uintptr_t>(pAnimState) + ANIMSTATE_OFF_PLAYER);
}

static int __fastcall MantleBoostAnim_SelectLeap(void* const pAnimState)
{
	const CPlayer* const pPlayer = MantleBoostAnim_Player(pAnimState);
	return pPlayer ? ArmoredLeap_AnimActivity(pPlayer) : -1;
}

static int __fastcall MantleBoostAnim_Select(void* const pAnimState)
{
	const CPlayer* const pPlayer = MantleBoostAnim_Player(pAnimState);
	if (!pPlayer)
		return -1;

	const int nSeatActivity = HoverVehicle_AnimActivity(pPlayer);
	if (nSeatActivity >= 0)
		return nSeatActivity;

	if (!bridge_mantle_boost_air_anim.GetBool() || !CMultiPlayerAnimState__IsOnGround)
		return -1;

	if (MantleBoost_GetState(pPlayer) != 4 || CMultiPlayerAnimState__IsOnGround(pAnimState))
		return -1;

	const int nActivity = MantleBoostAnim_ActivityId();
	if (nActivity < 0)
		return -1;

	static bool s_bAnnounced = false;
	if (!s_bAnnounced)
	{
		s_bAnnounced = true;
		Warning(eDLL_T::SERVER, "[MB-ANIM] first ACT_MP_MANTLE_BOOST_AIR selection (id %d, edict %d)\n",
			nActivity, static_cast<int>(pPlayer->GetEdict()));
	}
	if (bridge_mantle_boost_air_anim_log.GetBool())
		Msg(eDLL_T::SERVER, "[MB-ANIM] edict %d -> ACT_MP_MANTLE_BOOST_AIR (%d)\n",
			static_cast<int>(pPlayer->GetEdict()), nActivity);

	return nActivity;
}

void VMantleBoostAnimServer::GetAdr(void) const
{
	LogFunAdr("CMultiPlayerAnimState::IsOnGround", CMultiPlayerAnimState__IsOnGround);
	LogVarAdr("CMultiPlayerAnimState::CalcMainActivity armored-leap site", s_pLeapSite);
	LogVarAdr("CMultiPlayerAnimState::CalcMainActivity boost-air site", s_pSlideSite);
}

void VMantleBoostAnimServer::GetFun(void) const
{
	// Server CalcMainActivity, end of the skydive block: `cmp ecx, ACT ; cmovz eax, edx ;
	// jmp epilogue` then `test r15b, r15b ; jnz` -- the jump-anim/crouch flag tests that
	// start the moving/float fallback. Unique to the server half; the client twin in
	// the same binary has a different tail.
	const CMemory base = Module_FindPattern(g_GameDll,
		"81 F9 ?? ?? 00 00 0F 44 C2 E9 ?? ?? ?? ?? 45 84 FF 75 1C 40 84 ED 75 17 45 84 F6 75 12 40 84 F6 75 0D 48 8D 54 24 60 48 8B CF E8 ?? ?? ?? ?? 48 8B CF E8");
	if (!base)
	{
		Warning(eDLL_T::SERVER, "[MB-ANIM] CalcMainActivity site pattern unresolved -- boost-air activity disabled\n");
		return;
	}

	s_pEpilogue = base.Offset(0x9).FollowNearCall().RCast<uint8_t*>();
	s_pLeapSite = base.Offset(0xE).RCast<uint8_t*>();
	base.Offset(0x32).FollowNearCall().GetPtr(CMultiPlayerAnimState__IsOnGround);

	// Same function, after the land handler: `movzx r14d, al ; test al, al ; jnz`
	// then `mov rcx, [rdi+1C0h] ; cmp [rcx+m_sliding], bl ; jnz` opens the slide
	// handler. r14d (not r15d) separates it from the client half. The site is the
	// position-independent 7-byte load, replayed verbatim by the trampoline.
	const CMemory slide = Module_FindPattern(g_GameDll,
		"44 0F B6 F0 84 C0 75 0D 48 8B 8F C0 01 00 00 89 99 ?? ?? 00 00 48 8B 8F C0 01 00 00 38 99 ?? ?? 00 00 0F 85");
	if (slide)
		s_pSlideSite = slide.Offset(0x15).RCast<uint8_t*>();
	else
		Warning(eDLL_T::SERVER, "[MB-ANIM] slide-handler site pattern unresolved -- boost-air activity disabled\n");
}

void VMantleBoostAnimServer::Detour(const bool bAttach) const
{
	if (!s_pLeapSite || !s_pEpilogue || !CMultiPlayerAnimState__IsOnGround)
		return;

	if (bAttach)
	{
		if (!s_leapPatch.Install(s_pLeapSite, s_pEpilogue, &MantleBoostAnim_SelectLeap))
			Warning(eDLL_T::SERVER, "[MB-ANIM] CalcMainActivity armored-leap site patch failed at %p\n", s_pLeapSite);

		if (!s_pSlideSite)
			return;
		if (!s_boostPatch.InstallReplay(s_pSlideSite, 7, nullptr, 0, s_pEpilogue, &MantleBoostAnim_Select))
			Warning(eDLL_T::SERVER, "[MB-ANIM] CalcMainActivity slide-handler site patch failed at %p\n", s_pSlideSite);
		else
			Msg(eDLL_T::SERVER, "[MB-ANIM] boost-air activity selector installed ahead of the slide handler (site %p, trampoline %p)\n",
				s_pSlideSite, s_boostPatch.GetTrampoline());
	}
	else
	{
		s_boostPatch.Remove();
		s_leapPatch.Remove();
	}
}
