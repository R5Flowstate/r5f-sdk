//=============================================================================//
//
// Purpose: Remap wallrun/climb SettingsFieldFinder offsets from the live
// S21 player layout, gate the wall run and the double jump on their own S21
// status effects, and emit [WALLCLIMB] attach/detach/on-wall taps.
//
//=============================================================================//
#include "core/stdafx.h"
#include "wallclimb.h"

#include "tier0/dbg.h"
#include "tier1/cvar.h"
#include "tier1/strtools.h"
#include <atomic>
#include <mutex>
#include "engine/server/snapshot_diag.h"
#include "game/shared/dt_extend.h"
#include "public/tier0/memory_patch.h"
#include "game/server/player.h"
#include "game/server/game_globals.h"

//-----------------------------------------------------------------------------
// CGameMovement ctx / CMoveData / CPlayer -- server half.
//-----------------------------------------------------------------------------
static constexpr ptrdiff_t WC_CTX_OFF_PLAYER = 0x08;
static constexpr ptrdiff_t WC_CTX_OFF_MV = 0x10;
static constexpr ptrdiff_t WC_MV_OFF_ORIGIN = 0x124;
static constexpr ptrdiff_t WC_MV_OFF_VELOCITY = 0x130;

static constexpr ptrdiff_t WC_PLAYER_OFF_SETTINGS = 0x5F08;
static constexpr ptrdiff_t WC_PLAYER_OFF_UPDIR = 0x662C;
static constexpr ptrdiff_t WC_PLAYER_OFF_UPDIRPRED = 0x6638;
static constexpr ptrdiff_t WC_PLAYER_OFF_GROUNDENT = 0x3C4;
static constexpr ptrdiff_t WC_PLAYER_OFF_CURRENTCOMMAND = 0x6578;
static constexpr ptrdiff_t WC_PLAYER_OFF_EMBEDDEDCMD = 0x639C;
static constexpr ptrdiff_t WC_CMD_OFF_COMMANDNUMBER = 0;

static constexpr uint32_t WC_FINDER_LIST_HEAD_RVA = 0x2385C18;
static constexpr uint32_t WC_DISABLE_WALLRUN_IDX_RVA = 0x2951AF34;
static constexpr uint32_t WC_SETTINGS_OFF_CAP = 0x10000u;

struct WallClimbFinder_t
{
	const char* pszName;
	uint32_t nRva;
};

static const WallClimbFinder_t s_wallClimbFinders[] =
{
	{ "climbEnabled", 0x2387A80 },
	{ "wallrun", 0x2387020 },
	{ "wallrunDuckCausesFallOff", 0x2387170 },
	{ "verticalGainCutoff_wallrun", 0x2387AE0 },
	{ "climbHeight", 0x2386BA8 },
	{ "wallrunAdsType", 0x23872F0 },
	{ "wallrunAllowedWallDistanceWallHang", 0x2386D28 },
	{ "wallrun_hangTimeLimit", 0x2386BC0 },
	{ "wallrun_timeLimit", 0x2387230 },
	{ "wallrunAllowedWallDistance", 0x23867B8 },
	{ "climbFinalJumpUpHeight", 0x23877C8 },
	{ "climbSpeedStart", 0x23869C8 },
	{ "wallrunCeilingLimit", 0x2387630 },
	{ "wallrunSameWallHeight", 0x2386980 },
	{ "wallrunSameWallAllowed", 0x2386D88 },
	{ "wallstickEnabled", 0x2387200 },
	{ "wallrunAccelerateVertical", 0x2386998 },
	{ "wallrunMaxSpeedVertical", 0x2387008 },
	{ "wallrunUpWallBoost", 0x2386D40 },
};

static ConVar bridge_wallclimb_settings("bridge_wallclimb_settings", "1", FCVAR_RELEASE,
	"Write live player-layout offsets into the wallrun/climb SettingsFieldFinder "
	"leaves. 0 = leave the S3-registered dwords.");

static ConVar bridge_wallclimb_disable_effect("bridge_wallclimb_disable_effect", "1", FCVAR_RELEASE,
	"Bind the native disable-wall-run type slot to disable_wall_run (S21 script name). "
	"0 = leave the missing disable_wall_run_and_double_jump lookup.");

static ConVar bridge_wallclimb_tap("bridge_wallclimb_tap", "0", FCVAR_DEVELOPMENTONLY,
	"[WALLCLIMB] attach/detach + every 8th on-wall FullWalkMove dump. Join on cmd=.");

static int (*v_StatusEffect_LookupType)(const char* pszName) = nullptr;

static ConVar bridge_double_jump_disable_effect("bridge_double_jump_disable_effect", "1", FCVAR_RELEASE,
	"Gate the double jump on disable_double_jump, as the S21 client does, instead of the "
	"type slot it shares with the wall run. 0 = shared slot.");

// The double jump's "mov edx, [rip+disp32]" load of the shared disable-effect type slot.
static uint8_t* s_pDoubleJumpEffectLoad = nullptr;
static int32_t s_nDoubleJumpEffectDisp = 0;
static int* s_pDoubleJumpEffectIdx = nullptr;
static __int64 (*v_StatusEffectTypes_Load)(void) = nullptr;

static bool WallClimb_InSection(const CModule::ModuleSections_t* const pSection, const uintptr_t nAddr, const size_t nBytes)
{
	return pSection && nAddr >= pSection->m_pSectionBase
		&& nAddr + nBytes <= pSection->m_pSectionBase + pSection->m_nSectionSize;
}

static bool WallClimb_IsFamilyName(const char* pszName)
{
	if (!pszName || !pszName[0])
		return false;
	if (!_strnicmp(pszName, "climb", 5))
		return true;
	if (!_strnicmp(pszName, "wallrun", 7))
		return true;
	if (!_strnicmp(pszName, "wallstick", 9))
		return true;
	if (V_stristr(pszName, "wallHang") || V_stristr(pszName, "wall_Hang"))
		return true;
	if (!_stricmp(pszName, "verticalGainCutoff_wallrun"))
		return true;
	return false;
}

static uint32_t* WallClimb_FinderDword(const uintptr_t mod, const uint32_t nRva)
{
	if (!mod || !nRva)
		return nullptr;
	const uintptr_t nSize = static_cast<uintptr_t>(g_GameDll.GetModuleSize());
	if (!nSize || nRva + sizeof(uint32_t) > nSize)
		return nullptr;
	return reinterpret_cast<uint32_t*>(mod + nRva);
}

// Finder offsets resolved once from the live layout; every later call only
// re-checks the dwords, since this runs inside every FullWalkMove.
struct WallClimbResolved_t
{
	const char* pszName;
	uint32_t    nRva;
	uint32_t    nLive;
};

static constexpr int WC_MAX_RESOLVED = 64;
static WallClimbResolved_t s_wcResolved[WC_MAX_RESOLVED];
static int s_nWcResolved = 0;
// Set once the walk has finished; FullWalkMove runs on several movement workers at once.
static std::atomic<bool> s_bWcResolvedAll{ false };
static std::mutex s_wcResolveMutex;

static void WallClimb_StoreFinder(const uintptr_t mod, const WallClimbResolved_t& row, int* pnWrote)
{
	uint32_t* const pOff = WallClimb_FinderDword(mod, row.nRva);
	if (!pOff)
		return;

	const uint32_t nPrev = *pOff;
	if (nPrev == row.nLive)
		return;

	*pOff = row.nLive;
	if (pnWrote)
		++(*pnWrote);
	Warning(eDLL_T::SERVER, "[WALLCLIMB] finder '%s' %d -> %d\n",
		row.pszName, static_cast<int>(nPrev), static_cast<int>(row.nLive));
}

static bool WallClimb_WriteFinder(const uintptr_t mod, const char* pszName, const uint32_t nRva,
	int* pnWrote)
{
	const uint32_t nLive = Bridge_LookupPlayerSettingsFieldOffset(pszName);
	if (nLive == 0xFFFFFFFFu || nLive >= WC_SETTINGS_OFF_CAP)
		return false;
	if (!WallClimb_FinderDword(mod, nRva))
		return false;

	const WallClimbResolved_t row = { pszName, nRva, nLive };
	if (s_nWcResolved < WC_MAX_RESOLVED)
		s_wcResolved[s_nWcResolved++] = row;
	WallClimb_StoreFinder(mod, row, pnWrote);
	return true;
}

static void WallClimb_ApplySettingsFinders(void)
{
	if (!bridge_wallclimb_settings.GetBool())
		return;
	if (!Bridge_HasPlayerSettingsLayout())
		return;

	const uintptr_t mod = static_cast<uintptr_t>(g_GameDll.GetModuleBase());
	const uintptr_t nSize = static_cast<uintptr_t>(g_GameDll.GetModuleSize());
	if (!mod || !nSize)
		return;

	int nWrote = 0;
	if (s_bWcResolvedAll.load(std::memory_order_acquire))
	{
		for (int i = 0; i < s_nWcResolved; ++i)
			WallClimb_StoreFinder(mod, s_wcResolved[i], &nWrote);
		if (nWrote > 0)
			Msg(eDLL_T::SERVER, "[WALLCLIMB] remapped %d wallrun/climb finders from the live player layout\n", nWrote);
		return;
	}

	std::lock_guard<std::mutex> lock(s_wcResolveMutex);
	if (s_bWcResolvedAll.load(std::memory_order_relaxed))
		return;

	// Finder nodes are static objects in .data and their names are literals in .rdata.
	const CModule::ModuleSections_t* const pData = g_GameDll.FindSectionByName(".data");
	const CModule::ModuleSections_t* const pRData = g_GameDll.FindSectionByName(".rdata");

	s_nWcResolved = 0;
	for (const WallClimbFinder_t& row : s_wallClimbFinders)
		WallClimb_WriteFinder(mod, row.pszName, row.nRva, &nWrote);

	static bool s_extrasWalked = false;
	if (WC_FINDER_LIST_HEAD_RVA + sizeof(uint64_t) <= nSize)
	{
		uint64_t node = *reinterpret_cast<uint64_t*>(mod + WC_FINDER_LIST_HEAD_RVA);
		if (!s_extrasWalked && node)
		{
			int nWalk = 0;
			uint64_t prev = 0;
			while (node && nWalk++ < 2000)
			{
				const uintptr_t nName = WallClimb_InSection(pData, node, 0x18)
					? *reinterpret_cast<const uintptr_t*>(node + 8) : 0;
				if (!nName || !WallClimb_InSection(pRData, nName, 1))
				{
					Warning(eDLL_T::SERVER, "[WALLCLIMB] finder list left .data/.rdata at node rva 0x%llX (name 0x%llX) linked from node rva 0x%llX after %d nodes; walk stopped\n",
						static_cast<unsigned long long>(node - mod), static_cast<unsigned long long>(nName),
						static_cast<unsigned long long>(prev ? prev - mod : 0), nWalk - 1);
					break;
				}
				const char* const pszName = reinterpret_cast<const char*>(nName);
				if (WallClimb_IsFamilyName(pszName))
				{
					const uint32_t nRva = static_cast<uint32_t>(node - mod);
					bool bKnown = false;
					for (const WallClimbFinder_t& row : s_wallClimbFinders)
					{
						if (row.nRva == nRva)
						{
							bKnown = true;
							break;
						}
					}
					if (!bKnown)
						WallClimb_WriteFinder(mod, pszName, nRva, &nWrote);
				}
				prev = node;
				node = *reinterpret_cast<uint64_t*>(node + 0x10);
			}
			s_extrasWalked = true;
		}
	}
	s_bWcResolvedAll.store(s_extrasWalked, std::memory_order_release);

	if (nWrote > 0)
		Msg(eDLL_T::SERVER, "[WALLCLIMB] remapped %d wallrun/climb finders from the live player layout\n", nWrote);
}

// Live type index of a status effect, or -1; warns once per call site when it is missing.
static int WallClimb_LookupEffect(const char* const pszName, bool* const pbWarned)
{
	const int nLive = v_StatusEffect_LookupType(pszName);
	if (nLive < 0 && !*pbWarned)
	{
		*pbWarned = true;
		Warning(eDLL_T::SERVER, "[WALLCLIMB] %s missing from status_effect_types.txt\n", pszName);
	}
	return nLive;
}

static void WallClimb_BindDisableWallRun(void)
{
	if (!bridge_wallclimb_disable_effect.GetBool())
		return;
	if (!v_StatusEffect_LookupType)
		return;

	const uintptr_t mod = static_cast<uintptr_t>(g_GameDll.GetModuleBase());
	if (!mod)
		return;

	int* const pIdx = reinterpret_cast<int*>(WallClimb_FinderDword(mod, WC_DISABLE_WALLRUN_IDX_RVA));
	if (!pIdx)
		return;
	static bool s_warned = false;
	const int nLive = WallClimb_LookupEffect("disable_wall_run", &s_warned);
	if (nLive < 0)
		return;

	if (*pIdx == nLive)
		return;

	const int nPrev = *pIdx;
	*pIdx = nLive;
	Msg(eDLL_T::SERVER, "[WALLCLIMB] disable_wall_run idx %d -> %d\n", nPrev, nLive);
}

//-----------------------------------------------------------------------------
// Purpose: the server build gates the double jump and the wall run on one status effect,
// disable_wall_run_and_double_jump; S21 splits it, and the client refuses a
// double jump under disable_double_jump alone. Point the double jump's load at
// its own slot so both engines refuse on the same effect.
//-----------------------------------------------------------------------------
static void WallClimb_BindDisableDoubleJump(void)
{
	if (!s_pDoubleJumpEffectLoad || !v_StatusEffect_LookupType || !bridge_double_jump_disable_effect.GetBool())
		return;

	static bool s_warned = false;
	const int nLive = WallClimb_LookupEffect("disable_double_jump", &s_warned);
	if (nLive < 0)
		return;

	if (!s_pDoubleJumpEffectIdx)
		s_pDoubleJumpEffectIdx = reinterpret_cast<int*>(Mem_AllocNearModule(g_GameDll, sizeof(int)));
	if (!s_pDoubleJumpEffectIdx)
	{
		Warning(eDLL_T::SERVER, "[WALLCLIMB] no near-module slot for disable_double_jump\n");
		return;
	}
	*s_pDoubleJumpEffectIdx = nLive;

	const intptr_t nDisp = reinterpret_cast<intptr_t>(s_pDoubleJumpEffectIdx)
		- reinterpret_cast<intptr_t>(s_pDoubleJumpEffectLoad + 6);
	if (nDisp < INT32_MIN || nDisp > INT32_MAX)
	{
		Warning(eDLL_T::SERVER, "[WALLCLIMB] disable_double_jump slot out of rel32 range -- double jump stays on the combined effect\n");
		return;
	}

	const int32_t nDisp32 = static_cast<int32_t>(nDisp);
	if (*reinterpret_cast<const int32_t*>(s_pDoubleJumpEffectLoad + 2) == nDisp32)
		return;
	if (Mem_PatchCode(s_pDoubleJumpEffectLoad + 2, &nDisp32, sizeof(nDisp32)))
		Msg(eDLL_T::SERVER, "[WALLCLIMB] double jump gated on disable_double_jump idx %d\n", nLive);
}

//-----------------------------------------------------------------------------
// Purpose: the wall-climb setup traces toward the wall from the player eye, whose
// extra eye offset sits 1.5-3.5 units off the wall, so on angled walls the hit
// misses wallrunAllowedWallDistance. The client traces from the base entity eye
// (origin + view offset); point the setup's call there so both engines latch
// m_wallClimbSetUp, and start the climb anim, on the same tick.
//-----------------------------------------------------------------------------
static uint8_t* s_pSetupEyeCall = nullptr;
static int32_t s_nSetupEyeRelOrig = 0;
static uint8_t* v_BaseEntity_EyePosition = nullptr;

static void WallClimb_PatchSetupEye(const bool bAttach)
{
	if (!s_pSetupEyeCall || !v_BaseEntity_EyePosition || s_pSetupEyeCall[0] != 0xE8)
		return;

	int32_t* const pRel = reinterpret_cast<int32_t*>(s_pSetupEyeCall + 1);
	if (bAttach)
	{
		const intptr_t nRel = reinterpret_cast<intptr_t>(v_BaseEntity_EyePosition)
			- reinterpret_cast<intptr_t>(s_pSetupEyeCall + 5);
		if (nRel < INT32_MIN || nRel > INT32_MAX)
		{
			Warning(eDLL_T::SERVER, "[WALLCLIMB] setup eye call out of rel32 range -- climb setup keeps the player eye\n");
			return;
		}
		s_nSetupEyeRelOrig = *pRel;
		const int32_t nRel32 = static_cast<int32_t>(nRel);
		if (Mem_PatchCode(pRel, &nRel32, sizeof(nRel32)))
			Msg(eDLL_T::SERVER, "[WALLCLIMB] climb setup traces from the base eye\n");
	}
	else if (s_nSetupEyeRelOrig)
	{
		Mem_PatchCode(pRel, &s_nSetupEyeRelOrig, sizeof(s_nSetupEyeRelOrig));
		s_nSetupEyeRelOrig = 0;
	}
}

static int WallClimb_ReadCmdNumber(const uint8_t* const player);
static uint8_t* WallClimb_Player(void* const ctx);

//-----------------------------------------------------------------------------
// [WALLCLIMB-SV]: every setup decision (gates, melee flag, eye, wall normal,
// setUp before/after) keyed on curtime, to join the client's [WALLCLIMB-CL].
//-----------------------------------------------------------------------------
static constexpr ptrdiff_t WC_PLAYER_OFF_WEAPONDISABLED = 0x170C;
static constexpr ptrdiff_t WC_PLAYER_OFF_WALLCLIMBSETUP = 0x6698;
static constexpr ptrdiff_t WC_PLAYER_OFF_PLAYANIMTYPE = 0x6914;
static constexpr ptrdiff_t WC_PLAYER_OFF_MELEEACTIVE = 0x6ECC;
// Gate call sites inside the setup prologue.
static constexpr int WC_SETUP_GATE_CALLS[4] = { 0x19, 0x29, 0x39, 0x49 };

static ConVar bridge_wallclimb_setup_diag("bridge_wallclimb_setup_diag", "1", FCVAR_RELEASE,
	"[WALLCLIMB-SV] log wall-climb setup decisions (sets, clears, refusals every 0.1 s; 600 lines).");

typedef __int64 (*WallClimbSetup_t)(uint8_t* pPlayer, void* pHull);
typedef bool (*WallClimbGate_t)(uint8_t* pPlayer);
typedef float* (*WallClimbEye_t)(uint8_t* pPlayer, float* pOut);
static WallClimbSetup_t v_WallClimbSetup = nullptr;
static WallClimbGate_t s_wcGates[4] = {};
static std::atomic<int> s_nWcSetupLines{ 0 };
static constexpr int WC_SETUP_MAX_LINES = 600;

struct WallClimbSetupLast_t
{
	float flTime = -1.0f;
	int nOutcome = -1;
};
static WallClimbSetupLast_t s_wcSetupLast[MAX_PLAYERS];

static __int64 Hook_WallClimbSetup(uint8_t* pPlayer, void* pHull)
{
	if (!pPlayer || !bridge_wallclimb_setup_diag.GetBool() || s_nWcSetupLines.load(std::memory_order_relaxed) >= WC_SETUP_MAX_LINES
		|| !s_wcGates[3] || !v_BaseEntity_EyePosition)
		return v_WallClimbSetup(pPlayer, pHull);

	const uint8_t nPre = pPlayer[WC_PLAYER_OFF_WALLCLIMBSETUP];
	int nGate = 0;
	for (int i = 0; i < 4 && !nGate; ++i)
		if (s_wcGates[i](pPlayer))
			nGate = i + 1;
	const uint8_t nMelee = pPlayer[WC_PLAYER_OFF_MELEEACTIVE];
	float eye[3] = {};
	reinterpret_cast<WallClimbEye_t>(v_BaseEntity_EyePosition)(pPlayer, eye);

	const __int64 nResult = v_WallClimbSetup(pPlayer, pHull);
	const uint8_t nPost = pPlayer[WC_PLAYER_OFF_WALLCLIMBSETUP];

	const int nSlot = static_cast<int>(reinterpret_cast<CBaseEntity*>(pPlayer)->GetEdict()) - 1;
	if (nSlot < 0 || nSlot >= MAX_PLAYERS)
		return nResult;
	WallClimbSetupLast_t& last = s_wcSetupLast[nSlot];
	const float t = gpGlobals->curTime;
	const int nOutcome = nPost * 2 + nPre;
	if (nPre == nPost && nOutcome == last.nOutcome && t >= last.flTime && t - last.flTime < 0.1f)
		return nResult;
	last.flTime = t;
	last.nOutcome = nOutcome;
	if (s_nWcSetupLines.fetch_add(1, std::memory_order_relaxed) >= WC_SETUP_MAX_LINES)
		return nResult;

	const char* const pszWhy = nGate ? "gate" : (nMelee ? "melee" : "trace");
	const float* const n = reinterpret_cast<const float*>(pPlayer + WC_PLAYER_OFF_UPDIR);
	Warning(eDLL_T::SERVER, "[WALLCLIMB-SV] t=%.3f cmd=%d setUp %u->%u %s%s gate=%d melee=%u playAnim=%d wpnDis=%02X"
		" eye=%.2f %.2f %.2f n=%.3f %.3f %.3f\n",
		t, WallClimb_ReadCmdNumber(pPlayer), nPre, nPost, (nPost || nPre) ? "" : "refused:", (nPost || nPre) ? "" : pszWhy,
		nGate, nMelee, *reinterpret_cast<const int*>(pPlayer + WC_PLAYER_OFF_PLAYANIMTYPE),
		pPlayer[WC_PLAYER_OFF_WEAPONDISABLED], eye[0], eye[1], eye[2], n[0], n[1], n[2]);
	return nResult;
}

//-----------------------------------------------------------------------------
// Purpose: the client wall move clears m_wallClimbSetUp on every tick its climb
// check fails (no climb, or not moving up the wall); the server wall move only
// skips the setup and keeps the flag, so the client predicts 0 against a
// networked 1 after each climb. A cave on the server's no-climb branch call
// runs the same clear first.
//-----------------------------------------------------------------------------
typedef void (*WallClimbClear_t)(uint8_t* pPlayer);
static WallClimbClear_t v_WallClimbClear = nullptr;
// 'movaps xmm1, xmm3 ; call <no-climb speed>' in the server wall move; the setup call is 0x14 earlier.
static uint8_t* s_pNoClimbCall = nullptr;
static constexpr int WC_NOCLIMB_CALL_OFF = 3;
static constexpr int WC_NOCLIMB_SETUP_CALL_DELTA = -0x14;
static int32_t s_nNoClimbRelOrig = 0;
static uint8_t* s_pNoClimbCave = nullptr;
static constexpr size_t kNoClimbCaveBytes = 128;

static ConVar bridge_wallclimb_clear_off_climb("bridge_wallclimb_clear_off_climb", "1", FCVAR_RELEASE,
	"Clear m_wallClimbSetUp on wall-move ticks that fail the climb check, as the client predicts.");

static void __fastcall WallClimb_NoClimbTick(void* const ctx)
{
	if (!bridge_wallclimb_clear_off_climb.GetBool())
		return;
	uint8_t* const pPlayer = WallClimb_Player(ctx);
	if (pPlayer && pPlayer[WC_PLAYER_OFF_WALLCLIMBSETUP])
		v_WallClimbClear(pPlayer);
}

static bool WallClimb_BuildNoClimbCave(void)
{
	s_pNoClimbCave = Mem_AllocNearModule(g_GameDll, kNoClimbCaveBytes);
	if (!s_pNoClimbCave)
		return false;

	DWORD old = 0;
	VirtualProtect(s_pNoClimbCave, kNoClimbCaveBytes, PAGE_EXECUTE_READWRITE, &old);
	memset(s_pNoClimbCave, 0xCC, kNoClimbCaveBytes);

	uint8_t* p = s_pNoClimbCave;
	auto emit = [&p](std::initializer_list<uint8_t> bytes)
	{
		for (const uint8_t b : bytes)
			*p++ = b;
	};

	// rcx = movement ctx and xmm1 are the callee's arguments; keep every volatile register.
	emit({ 0x51, 0x52, 0x41, 0x50, 0x41, 0x51, 0x41, 0x52, 0x41, 0x53, 0x50 }); // push rcx, rdx, r8-r11, rax
	emit({ 0x48, 0x81, 0xEC, 0x80, 0x00, 0x00, 0x00 });                         // sub rsp, 0x80
	emit({ 0xF3, 0x0F, 0x7F, 0x44, 0x24, 0x20 });                               // movdqu [rsp+20h], xmm0
	emit({ 0xF3, 0x0F, 0x7F, 0x4C, 0x24, 0x30 });                               // movdqu [rsp+30h], xmm1
	emit({ 0xF3, 0x0F, 0x7F, 0x54, 0x24, 0x40 });                               // movdqu [rsp+40h], xmm2
	emit({ 0xF3, 0x0F, 0x7F, 0x5C, 0x24, 0x50 });                               // movdqu [rsp+50h], xmm3
	emit({ 0xF3, 0x0F, 0x7F, 0x64, 0x24, 0x60 });                               // movdqu [rsp+60h], xmm4
	emit({ 0xF3, 0x0F, 0x7F, 0x6C, 0x24, 0x70 });                               // movdqu [rsp+70h], xmm5
	emit({ 0x48, 0xB8 });                                                       // mov rax, imm64
	const uintptr_t fn = reinterpret_cast<uintptr_t>(&WallClimb_NoClimbTick);
	memcpy(p, &fn, sizeof(fn));
	p += sizeof(fn);
	emit({ 0xFF, 0xD0 });                                                       // call rax
	emit({ 0xF3, 0x0F, 0x6F, 0x44, 0x24, 0x20 });                               // movdqu xmm0, [rsp+20h]
	emit({ 0xF3, 0x0F, 0x6F, 0x4C, 0x24, 0x30 });                               // movdqu xmm1, [rsp+30h]
	emit({ 0xF3, 0x0F, 0x6F, 0x54, 0x24, 0x40 });                               // movdqu xmm2, [rsp+40h]
	emit({ 0xF3, 0x0F, 0x6F, 0x5C, 0x24, 0x50 });                               // movdqu xmm3, [rsp+50h]
	emit({ 0xF3, 0x0F, 0x6F, 0x64, 0x24, 0x60 });                               // movdqu xmm4, [rsp+60h]
	emit({ 0xF3, 0x0F, 0x6F, 0x6C, 0x24, 0x70 });                               // movdqu xmm5, [rsp+70h]
	emit({ 0x48, 0x81, 0xC4, 0x80, 0x00, 0x00, 0x00 });                         // add rsp, 0x80
	emit({ 0x58, 0x41, 0x5B, 0x41, 0x5A, 0x41, 0x59, 0x41, 0x58, 0x5A, 0x59 }); // pop rax, r11-r8, rdx, rcx
	emit({ 0xE9 });                                                             // jmp original callee
	uint8_t* const pCall = s_pNoClimbCall + WC_NOCLIMB_CALL_OFF;
	uint8_t* const pTarget = pCall + 5 + s_nNoClimbRelOrig;
	const int32_t rel = static_cast<int32_t>(pTarget - (p + 4));
	memcpy(p, &rel, sizeof(rel));
	p += sizeof(rel);

	return static_cast<size_t>(p - s_pNoClimbCave) <= kNoClimbCaveBytes;
}

static void WallClimb_PatchNoClimbClear(const bool bAttach)
{
	if (!s_pNoClimbCall || !v_WallClimbClear)
		return;
	uint8_t* const pCall = s_pNoClimbCall + WC_NOCLIMB_CALL_OFF;
	int32_t* const pRel = reinterpret_cast<int32_t*>(pCall + 1);

	if (!bAttach)
	{
		if (s_nNoClimbRelOrig && *pRel != s_nNoClimbRelOrig)
			Mem_PatchCode(pRel, &s_nNoClimbRelOrig, sizeof(s_nNoClimbRelOrig));
		s_nNoClimbRelOrig = 0;
		return;
	}

	if (s_nNoClimbRelOrig)
		return;
	s_nNoClimbRelOrig = *pRel;
	if (!s_pNoClimbCave && !WallClimb_BuildNoClimbCave())
	{
		Warning(eDLL_T::SERVER, "[WALLCLIMB] no-climb clear cave failed -- server keeps m_wallClimbSetUp off the climb\n");
		return;
	}
	const intptr_t nRel = reinterpret_cast<intptr_t>(s_pNoClimbCave) - reinterpret_cast<intptr_t>(pCall + 5);
	if (nRel < INT32_MIN || nRel > INT32_MAX)
	{
		Warning(eDLL_T::SERVER, "[WALLCLIMB] no-climb clear cave out of rel32 range\n");
		return;
	}
	const int32_t nRel32 = static_cast<int32_t>(nRel);
	if (Mem_PatchCode(pRel, &nRel32, sizeof(nRel32)))
		Msg(eDLL_T::SERVER, "[WALLCLIMB] wall move clears the climb setup off the climb\n");
}

static __int64 Hook_StatusEffectTypes_Load(void)
{
	const __int64 ret = v_StatusEffectTypes_Load ? v_StatusEffectTypes_Load() : 0;
	WallClimb_BindDisableWallRun();
	WallClimb_BindDisableDoubleJump();
	return ret;
}

//-----------------------------------------------------------------------------
// Tap
//-----------------------------------------------------------------------------
struct WallClimbTapSlot_t
{
	const void* pPlayer;
	int nPrevOn;
	int nOnCount;
	bool bHasPrev;
};

// Indexed by edict so movement steps on different workers never share a slot.
static WallClimbTapSlot_t s_tapSlots[MAX_PLAYERS] = { };

static WallClimbTapSlot_t& WallClimb_TapSlot(const void* const pPlayer)
{
	static thread_local WallClimbTapSlot_t t_noSlot;

	const int nSlot = pPlayer ? static_cast<int>(static_cast<const CBaseEntity*>(pPlayer)->GetEdict()) - 1 : -1;
	WallClimbTapSlot_t& slot = (nSlot >= 0 && nSlot < MAX_PLAYERS) ? s_tapSlots[nSlot] : t_noSlot;
	if (slot.pPlayer != pPlayer || &slot == &t_noSlot)
	{
		slot.pPlayer = pPlayer;
		slot.nPrevOn = 0;
		slot.nOnCount = 0;
		slot.bHasPrev = false;
	}
	return slot;
}

static uint8_t* WallClimb_Player(void* const ctx)
{
	return ctx ? *reinterpret_cast<uint8_t**>(reinterpret_cast<uint8_t*>(ctx) + WC_CTX_OFF_PLAYER) : nullptr;
}

static uint8_t* WallClimb_MoveData(void* const ctx)
{
	return ctx ? *reinterpret_cast<uint8_t**>(reinterpret_cast<uint8_t*>(ctx) + WC_CTX_OFF_MV) : nullptr;
}

static int WallClimb_ReadCmdNumber(const uint8_t* const player)
{
	if (!player)
		return -1;
	const __int64 pCmd = *reinterpret_cast<const __int64*>(player + WC_PLAYER_OFF_CURRENTCOMMAND);
	if (pCmd)
		return static_cast<int>(*reinterpret_cast<const uint32_t*>(pCmd + WC_CMD_OFF_COMMANDNUMBER));
	return static_cast<int>(*reinterpret_cast<const uint32_t*>(player + WC_PLAYER_OFF_EMBEDDEDCMD + WC_CMD_OFF_COMMANDNUMBER));
}

static const uint8_t* WallClimb_Settings(const uint8_t* const player)
{
	if (!player)
		return nullptr;
	return *reinterpret_cast<const uint8_t* const*>(player + WC_PLAYER_OFF_SETTINGS);
}

static int WallClimb_ReadByte(const uint8_t* const pSettings, const uint32_t nOff)
{
	if (!pSettings || nOff >= WC_SETTINGS_OFF_CAP)
		return -1;
	return pSettings[nOff];
}

static float WallClimb_ReadFloat(const uint8_t* const pSettings, const uint32_t nOff)
{
	if (!pSettings || nOff >= WC_SETTINGS_OFF_CAP || nOff + 4 > WC_SETTINGS_OFF_CAP)
		return -1.0f;
	return *reinterpret_cast<const float*>(pSettings + nOff);
}

static uint32_t WallClimb_FinderOff(const uintptr_t mod, const uint32_t nRva)
{
	const uint32_t* const pOff = WallClimb_FinderDword(mod, nRva);
	return pOff ? *pOff : 0xFFFFFFFFu;
}

void WallClimb_BeforeFullWalkMove(void* ctx)
{
	(void)ctx;
	WallClimb_ApplySettingsFinders();
	WallClimb_BindDisableWallRun();
}

void WallClimb_AfterFullWalkMove(void* ctx)
{
	if (bridge_wallclimb_tap.GetInt() <= 0 || !ctx)
		return;

	uint8_t* const player = WallClimb_Player(ctx);
	uint8_t* const mv = WallClimb_MoveData(ctx);
	if (!player || !mv)
		return;

	const float* const pUp = reinterpret_cast<const float*>(player + WC_PLAYER_OFF_UPDIR);
	const int nOn = (pUp[2] < 0.999f) ? 1 : 0;
	WallClimbTapSlot_t& slot = WallClimb_TapSlot(player);

	const char* pszEv = nullptr;
	if (!slot.bHasPrev)
	{
		if (nOn)
			pszEv = "attach";
	}
	else if (!slot.nPrevOn && nOn)
		pszEv = "attach";
	else if (slot.nPrevOn && !nOn)
		pszEv = "detach";
	else if (nOn)
	{
		++slot.nOnCount;
		if ((slot.nOnCount & 7) == 0)
			pszEv = "on";
	}

	slot.nPrevOn = nOn;
	slot.bHasPrev = true;
	if (!pszEv)
		return;

	const uintptr_t mod = static_cast<uintptr_t>(g_GameDll.GetModuleBase());
	const uint8_t* const pSettings = WallClimb_Settings(player);
	const uint32_t nClimbF = WallClimb_FinderOff(mod, 0x2387A80);
	const uint32_t nWrF = WallClimb_FinderOff(mod, 0x2387020);
	const uint32_t nAccF = WallClimb_FinderOff(mod, 0x2386998);
	const uint32_t nMaxF = WallClimb_FinderOff(mod, 0x2387008);
	const uint32_t nDistF = WallClimb_FinderOff(mod, 0x23867B8);
	const uint32_t nClimbL = Bridge_LookupPlayerSettingsFieldOffset("climbEnabled");
	const uint32_t nWrL = Bridge_LookupPlayerSettingsFieldOffset("wallrun");
	const uint32_t nAccL = Bridge_LookupPlayerSettingsFieldOffset("wallrunAccelerateVertical");
	const uint32_t nMaxL = Bridge_LookupPlayerSettingsFieldOffset("wallrunMaxSpeedVertical");
	const uint32_t nDistL = Bridge_LookupPlayerSettingsFieldOffset("wallrunAllowedWallDistance");

	const float* const pUpP = reinterpret_cast<const float*>(player + WC_PLAYER_OFF_UPDIRPRED);
	const float* const pOrg = reinterpret_cast<const float*>(mv + WC_MV_OFF_ORIGIN);
	const float* const pVel = reinterpret_cast<const float*>(mv + WC_MV_OFF_VELOCITY);
	const int nGround = *reinterpret_cast<const int*>(player + WC_PLAYER_OFF_GROUNDENT);
	int nGnormOff = DTExtend_FindNativePropOffset(player, "m_groundNormal");
	float flGNx = 0.0f, flGNy = 0.0f, flGNz = 0.0f;
	if (nGnormOff > 0)
	{
		const float* const pGn = reinterpret_cast<const float*>(player + nGnormOff);
		flGNx = pGn[0];
		flGNy = pGn[1];
		flGNz = pGn[2];
	}

	int nDwrIdx = -1;
	if (const int* const pDwr = reinterpret_cast<const int*>(
		WallClimb_FinderDword(mod, WC_DISABLE_WALLRUN_IDX_RVA)))
		nDwrIdx = *pDwr;

	Warning(eDLL_T::SERVER,
		"[WALLCLIMB] ev=%s cmd=%d climb=%d/%d wr=%d/%d accV=%.2f/%.2f maxV=%.2f/%.2f "
		"dist=%.2f/%.2f fOff=%u/%u/%u lOff=%u/%u/%u up=%.3f %.3f %.3f upP=%.3f %.3f %.3f "
		"isW=%d o=%.2f %.2f %.2f v=%.2f %.2f %.2f gN=%.2f %.2f %.2f gH=%d dwrIdx=%d\n",
		pszEv,
		WallClimb_ReadCmdNumber(player),
		WallClimb_ReadByte(pSettings, nClimbF), WallClimb_ReadByte(pSettings, nClimbL),
		WallClimb_ReadByte(pSettings, nWrF), WallClimb_ReadByte(pSettings, nWrL),
		WallClimb_ReadFloat(pSettings, nAccF), WallClimb_ReadFloat(pSettings, nAccL),
		WallClimb_ReadFloat(pSettings, nMaxF), WallClimb_ReadFloat(pSettings, nMaxL),
		WallClimb_ReadFloat(pSettings, nDistF), WallClimb_ReadFloat(pSettings, nDistL),
		nAccF, nMaxF, nDistF, nAccL, nMaxL, nDistL,
		pUp[0], pUp[1], pUp[2], pUpP[0], pUpP[1], pUpP[2],
		nOn, pOrg[0], pOrg[1], pOrg[2], pVel[0], pVel[1], pVel[2],
		flGNx, flGNy, flGNz, (nGround != -1) ? 1 : 0, nDwrIdx);
}

void VWallClimb::GetAdr(void) const
{
	LogFunAdr("StatusEffectTypes_Load", v_StatusEffectTypes_Load);
	LogFunAdr("StatusEffect_LookupType", v_StatusEffect_LookupType);
	LogFunAdr("BaseEntity_EyePosition", v_BaseEntity_EyePosition);
	LogVarAdr("WallClimbSetup_EyeCall", s_pSetupEyeCall);
	LogFunAdr("WallClimbSetup", v_WallClimbSetup);
	LogFunAdr("WallClimbClear", v_WallClimbClear);
	LogVarAdr("WallMove_NoClimbCall", s_pNoClimbCall);
}

void VWallClimb::GetFun(void) const
{
	Module_FindPattern(g_GameDll,
		"4C 8B DC 48 81 EC ?? ?? ?? ?? 83 A4 24 ?? ?? ?? ?? ?? "
		"48 8D 05 ?? ?? ?? ?? 48 8B 0D ?? ?? ?? ?? 4C 8D 4C 24 ?? 49 89 73")
		.GetPtr(v_StatusEffectTypes_Load);
	if (!v_StatusEffectTypes_Load)
		Warning(eDLL_T::SERVER, "[WALLCLIMB] StatusEffectTypes_Load pattern unresolved\n");

	Module_FindPattern(g_GameDll,
		"48 89 5C 24 ?? 44 8B 1D ?? ?? ?? ?? 45 33 C9 48 8B D9 45 85 DB 7E ?? "
		"4C 8D 15 ?? ?? ?? ?? 66 90 49 8B 12")
		.GetPtr(v_StatusEffect_LookupType);
	if (!v_StatusEffect_LookupType)
		Warning(eDLL_T::SERVER, "[WALLCLIMB] StatusEffect_LookupType pattern unresolved\n");

	// Server-half Jump, the disable-effect argument to its status-effect query.
	Module_FindPattern(g_GameDll,
		"8B 15 ?? ?? ?? ?? 4C 8D 4C 24 58 4C 8D 44 24 50 C7 44 24 50 00 00 00 00 49 8B CA "
		"C7 44 24 58 00 00 00 00 C6 44 24 20 00 E8")
		.GetPtr(s_pDoubleJumpEffectLoad);
	if (s_pDoubleJumpEffectLoad)
		s_nDoubleJumpEffectDisp = *reinterpret_cast<const int32_t*>(s_pDoubleJumpEffectLoad + 2);
	else
		Warning(eDLL_T::SERVER, "[WALLCLIMB] double jump effect load unresolved -- it keeps the wall run's effect\n");

	// Wall-climb setup: the eye call right before the hull-extent reads (mins +0x338/+0x33C, maxs +0x344/+0x348).
	Module_FindPattern(g_GameDll,
		"E8 ?? ?? ?? ?? F3 0F 10 8F 48 03 00 00 45 0F 57 C0 F3 0F 5C 8F 3C 03 00 00")
		.GetPtr(s_pSetupEyeCall);
	// Server-half base entity eye: move-parent handle +0x310.
	Module_FindPattern(g_GameDll,
		"48 89 5C 24 08 57 48 83 EC 50 0F 29 74 24 40 48 8B D9 8B 89 10 03 00 00")
		.GetPtr(v_BaseEntity_EyePosition);
	Module_FindPattern(g_GameDll,
		"40 55 53 57 48 8D AC 24 20 FE FF FF 48 81 EC E0 02 00 00 48 8B DA 48 8B F9 E8 ?? ?? ?? ?? 84 C0 0F 85 ?? ?? ?? ?? 48 8B CF E8")
		.GetPtr(v_WallClimbSetup);
	if (v_WallClimbSetup)
	{
		const uint8_t* const pSetup = reinterpret_cast<const uint8_t*>(v_WallClimbSetup);
		for (int i = 0; i < 4; ++i)
		{
			const uint8_t* const pCall = pSetup + WC_SETUP_GATE_CALLS[i];
			s_wcGates[i] = (pCall[0] == 0xE8)
				? reinterpret_cast<WallClimbGate_t>(const_cast<uint8_t*>(pCall + 5 + *reinterpret_cast<const int32_t*>(pCall + 1)))
				: nullptr;
		}
		if (!s_wcGates[0] || !s_wcGates[1] || !s_wcGates[2] || !s_wcGates[3])
		{
			s_wcGates[3] = nullptr;
			Warning(eDLL_T::SERVER, "[WALLCLIMB-SV] setup gate calls moved -- probe off\n");
		}
	}
	else
		Warning(eDLL_T::SERVER, "[WALLCLIMB-SV] setup unresolved -- probe off\n");
	Module_FindPattern(g_GameDll,
		"40 53 48 83 EC 20 80 B9 98 66 00 00 00 48 8B D9 0F 84")
		.GetPtr(v_WallClimbClear);
	// Server half: frame slot +0x240 (the client twin stores to +0x250).
	Module_FindPattern(g_GameDll,
		"0F 28 CB E8 ?? ?? ?? ?? 48 8B 4F 18 45 0F 28 F4 8B 05 ?? ?? ?? ?? F3 44 0F 5C F0 48 8B 5F 08 F3 0F 11 85 40 02 00 00")
		.GetPtr(s_pNoClimbCall);
	if (s_pNoClimbCall)
	{
		const uint8_t* const pSetupCall = s_pNoClimbCall + WC_NOCLIMB_SETUP_CALL_DELTA;
		const bool bSetupCall = pSetupCall[0] == 0xE8 && v_WallClimbSetup
			&& pSetupCall + 5 + *reinterpret_cast<const int32_t*>(pSetupCall + 1) == reinterpret_cast<const uint8_t*>(v_WallClimbSetup);
		if (!bSetupCall || s_pNoClimbCall[WC_NOCLIMB_CALL_OFF] != 0xE8)
			s_pNoClimbCall = nullptr;
	}
	if (!s_pNoClimbCall || !v_WallClimbClear)
		Warning(eDLL_T::SERVER, "[WALLCLIMB] wall-move no-climb call or climb clear unresolved -- server keeps m_wallClimbSetUp off the climb\n");
	if (!s_pSetupEyeCall || !v_BaseEntity_EyePosition)
		Warning(eDLL_T::SERVER, "[WALLCLIMB] setup eye call or base eye unresolved -- climb setup keeps the player eye\n");
}

void VWallClimb::Detour(const bool bAttach) const
{
	if (!bAttach && s_pDoubleJumpEffectLoad && s_nDoubleJumpEffectDisp)
		Mem_PatchCode(s_pDoubleJumpEffectLoad + 2, &s_nDoubleJumpEffectDisp, sizeof(s_nDoubleJumpEffectDisp));

	WallClimb_PatchSetupEye(bAttach);
	WallClimb_PatchNoClimbClear(bAttach);

	if (v_StatusEffectTypes_Load)
		DetourSetup(&v_StatusEffectTypes_Load, &Hook_StatusEffectTypes_Load, bAttach);
	if (v_WallClimbSetup)
		DetourSetup(&v_WallClimbSetup, &Hook_WallClimbSetup, bAttach);
}
