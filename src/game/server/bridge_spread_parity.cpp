//=============================================================================//
//
// Purpose: see bridge_spread_parity.h.
//
//=============================================================================//
#include "core/stdafx.h"
#include "bridge_spread_parity.h"
#include "command_redirect.h"
#include "entitylist.h"
#include "game_globals.h"
#include "public/edict.h"
#include "weapon_kv_s21_ext.h"
#include "game/shared/activity_s3_to_s21.h"
#include "game/shared/bridge_cmd_seed.h"

static ConVar bridge_spread_seed_salt("bridge_spread_seed_salt", "1", FCVAR_RELEASE,
	"Seed each bullet's spread the way the S30 client does. 0 = plain command seed.");
static ConVar bridge_spread_min_kick("bridge_spread_min_kick", "1", FCVAR_RELEASE,
	"Stop a shrinking spread kick at the weapon's spread_min_kick and never let the cone go below zero. 0 = off.");

// Server CWeaponX.
static constexpr ptrdiff_t WEAPON_OFF_PLAYERDATA       = 4696; // m_playerData; vtable slot 0 marks a field changed
static constexpr ptrdiff_t WEAPON_OFF_KICKSPREADHIP    = 4720;
static constexpr ptrdiff_t WEAPON_OFF_KICKSPREADADS    = 4724;
static constexpr ptrdiff_t WEAPON_OFF_LASTKICKTIME     = 4728;
static constexpr ptrdiff_t WEAPON_OFF_ATTACKTIME       = 4608; // m_attackTimeThisFrame
static constexpr ptrdiff_t WEAPON_OFF_BURSTFIRECOUNT   = 6164;
static constexpr ptrdiff_t WEAPON_OFF_ISSEMIAUTO       = 6497;
static constexpr ptrdiff_t WEAPON_OFF_FIREMODE         = 10064;
static constexpr ptrdiff_t WEAPON_OFF_ACTIVELYFIRING   = 10684;
static constexpr ptrdiff_t WEAPON_OFF_KICK_STAND_HIP   = 8040; // hip then ads, for stand, crouch, air
static constexpr ptrdiff_t WEAPON_OFF_MAXKICK_STAND_HIP = 8064;
static constexpr ptrdiff_t WEAPON_OFF_KICKDECAYRATE    = 8088;
static constexpr ptrdiff_t WEAPON_OFF_KICKDECAYDELAY   = 8092;
// Server CPlayer.
static constexpr ptrdiff_t PLAYER_OFF_GROUNDENT        = 964;
static constexpr ptrdiff_t PLAYER_OFF_DUCKSTATE        = 26096;
static constexpr int       DUCKSTATE_DUCKED            = 2;
// CGlobalVars.
static constexpr ptrdiff_t GLOBALS_OFF_PREDICTEDTIME   = 0x28;
static constexpr ptrdiff_t GLOBALS_OFF_FRAMETIME       = 0x30;

// The client's key is the sum of its string hashes of multiplay_serverid and server_build_datenum.
// This server sends neither, so both hold their defaults, "" and "0".
static constexpr uint64_t SPREAD_SEED_KEY = 0x514E28B7u + 0xE9763B69u; // 32-bit sum
static_assert(SPREAD_SEED_KEY == 0x3AC46420u, "spread seed key");

static void (__fastcall* v_CWeaponX_AddSpreadKick)(uint8_t* pWeapon, uint8_t* pPlayer) = nullptr;
static bool (__fastcall* v_CWeaponX_UsesScaledSpread)(uint8_t* pWeapon) = nullptr;
static float (__fastcall* v_CPlayer_GetZoomFracForSpread)(uint8_t* pPlayer) = nullptr;
static float (__fastcall* v_CWeaponX_GetSpread)(uint8_t* pWeapon) = nullptr;
static char (__fastcall* v_CWeaponX_ItemPostFrame)(uint8_t* pWeapon) = nullptr;

static uint8_t* s_pSeedSite = nullptr;     // mov rax, [stream]; add edx, r12d; call [rax]
static const int32_t* s_pEngineSeed = nullptr;
static constexpr size_t SEED_SITE_SIZE = 12;
static uint8_t s_seedSiteOriginal[SEED_SITE_SIZE];
static bool s_bSeedSitePatched = false;

template <typename T>
static T& Spread_At(void* p, const ptrdiff_t nOffset)
{
	return *reinterpret_cast<T*>(static_cast<uint8_t*>(p) + nOffset);
}

static void Spread_SetKick(uint8_t* const pWeapon, const ptrdiff_t nOffset, const float flValue)
{
	float& flField = Spread_At<float>(pWeapon, nOffset);
	if (flField == flValue)
		return;
	uint8_t* const pData = pWeapon + WEAPON_OFF_PLAYERDATA;
	typedef void(__fastcall* PFN_Changed)(void* pData, void* pField);
	(**reinterpret_cast<PFN_Changed**>(pData))(pData, &flField);
	flField = flValue;
}

//-----------------------------------------------------------------------------
// Purpose: replaces the SetSeed call in FireWeaponBolt. nSeedByte is the low
// byte of this thread's command seed, which the stock engine adds directly.
//-----------------------------------------------------------------------------
static void __fastcall Spread_SetShotSeed(void* pStream, const uint32_t nSeedByte, const int nAdditional)
{
	uint32_t nByte = nSeedByte;
	if (bridge_spread_seed_salt.GetBool() && Bridge_ClientIsS30())
	{
		const int32_t* const pSeed = static_cast<const int32_t*>(
			CommandRedirect_ThreadStorage(CommandState_t::PRED_SEED, const_cast<int32_t*>(s_pEngineSeed)));
		nByte = BridgeSeed_S30SpreadByte(SPREAD_SEED_KEY, static_cast<uint32_t>(*pSeed));
	}
	typedef void(__fastcall* PFN_SetSeed)(void* pStream, int nSeed);
	(**static_cast<PFN_SetSeed**>(pStream))(pStream, nAdditional + static_cast<int>(nByte));
}

static float __fastcall Hook_CWeaponX_GetSpread(uint8_t* pWeapon)
{
	const float flSpread = v_CWeaponX_GetSpread(pWeapon);
	return bridge_spread_min_kick.GetBool() ? fmaxf(0.0f, flSpread) : flSpread;
}

//-----------------------------------------------------------------------------
// Purpose: per-shot kick. A kick of zero or less is bounded by spread_min_kick,
// a positive one by the stock maximum.
//-----------------------------------------------------------------------------
static void __fastcall Hook_CWeaponX_AddSpreadKick(uint8_t* pWeapon, uint8_t* pPlayer)
{
	if (!bridge_spread_min_kick.GetBool() || v_CWeaponX_UsesScaledSpread(pWeapon))
	{
		v_CWeaponX_AddSpreadKick(pWeapon, pPlayer);
		return;
	}

	const float flHip = Spread_At<float>(pWeapon, WEAPON_OFF_KICKSPREADHIP);
	const float flAds = Spread_At<float>(pWeapon, WEAPON_OFF_KICKSPREADADS);
	v_CWeaponX_AddSpreadKick(pWeapon, pPlayer);

	int nStance = 2;
	const uint32_t nGround = Spread_At<uint32_t>(pPlayer, PLAYER_OFF_GROUNDENT);
	if (nGround != INVALID_EHANDLE_INDEX && g_serverEntityList
		&& g_serverEntityList->LookupEntity(CBaseHandle::UnsafeFromIndex(static_cast<int>(nGround))))
		nStance = Spread_At<int>(pPlayer, PLAYER_OFF_DUCKSTATE) == DUCKSTATE_DUCKED ? 1 : 0;

	const float* const pflKick = &Spread_At<float>(pWeapon, WEAPON_OFF_KICK_STAND_HIP) + 2 * nStance;
	const float* const pflMax = &Spread_At<float>(pWeapon, WEAPON_OFF_MAXKICK_STAND_HIP) + 2 * nStance;

	float flMinKick;
	bool bHipInAds;
	WeaponKVS21Ext_GetSpreadKick(pWeapon, &flMinKick, &bHipInAds);

	const auto Apply = [&](const float flBefore, const int i)
	{
		return pflKick[i] <= 0.0f ? fmaxf(flMinKick, flBefore + pflKick[i]) : fminf(pflMax[i], flBefore + pflKick[i]);
	};
	if (bHipInAds || v_CPlayer_GetZoomFracForSpread(pPlayer) < 0.5f)
		Spread_SetKick(pWeapon, WEAPON_OFF_KICKSPREADHIP, Apply(flHip, 0));
	Spread_SetKick(pWeapon, WEAPON_OFF_KICKSPREADADS, Apply(flAds, 1));
}

//-----------------------------------------------------------------------------
// Purpose: the stock decay only shrinks positive kick; return a negative one to
// zero at the same rate. Runs first: a shot in this frame adds to the decayed value.
//-----------------------------------------------------------------------------
static void Spread_DecayNegativeKick(uint8_t* const pWeapon)
{
	const float flHip = Spread_At<float>(pWeapon, WEAPON_OFF_KICKSPREADHIP);
	const float flAds = Spread_At<float>(pWeapon, WEAPON_OFF_KICKSPREADADS);
	if (!(flHip < 0.0f) && !(flAds < 0.0f))
		return;

	uint8_t* const pGlobals = reinterpret_cast<uint8_t*>(gpGlobals);
	if (!pGlobals)
		return;

	const bool bAutomatic = Spread_At<int>(pWeapon, WEAPON_OFF_BURSTFIRECOUNT) > 0
		|| (!Spread_At<int>(pWeapon, WEAPON_OFF_FIREMODE) && !Spread_At<uint8_t>(pWeapon, WEAPON_OFF_ISSEMIAUTO));
	const float flNow = bAutomatic && Spread_At<int>(pWeapon, WEAPON_OFF_ACTIVELYFIRING) > 0
		? Spread_At<float>(pWeapon, WEAPON_OFF_ATTACKTIME) : Spread_At<float>(pGlobals, GLOBALS_OFF_PREDICTEDTIME);
	if (!(flNow >= Spread_At<float>(pWeapon, WEAPON_OFF_KICKDECAYDELAY) + Spread_At<float>(pWeapon, WEAPON_OFF_LASTKICKTIME)))
		return;

	const float flStep = Spread_At<float>(pWeapon, WEAPON_OFF_KICKDECAYRATE) * Spread_At<float>(pGlobals, GLOBALS_OFF_FRAMETIME);
	if (flHip < 0.0f)
		Spread_SetKick(pWeapon, WEAPON_OFF_KICKSPREADHIP, fminf(flStep + flHip, 0.0f));
	if (flAds < 0.0f)
		Spread_SetKick(pWeapon, WEAPON_OFF_KICKSPREADADS, fminf(flStep + flAds, 0.0f));
}

static char __fastcall Hook_CWeaponX_ItemPostFrame(uint8_t* pWeapon)
{
	if (bridge_spread_min_kick.GetBool())
		Spread_DecayNegativeKick(pWeapon);
	return v_CWeaponX_ItemPostFrame(pWeapon);
}

static void Spread_PatchSeedSite(const bool bAttach)
{
	if (!s_pSeedSite || bAttach == s_bSeedSitePatched)
		return;

	if (!bAttach)
	{
		GameGlobals_WriteCode(s_pSeedSite, s_seedSiteOriginal, SEED_SITE_SIZE);
		s_bSeedSitePatched = false;
		return;
	}

	static uint8_t** s_ppTarget = nullptr;
	if (!s_ppTarget)
		s_ppTarget = GameGlobals_AllocLow(sizeof(void*));
	if (BridgeSeed_S30SpreadByte(SPREAD_SEED_KEY, 0x12345678u) != 0x7F)
	{
		Warning(eDLL_T::SERVER, "[SPREAD-SEED] digest self-test failed -- shot seed left stock\n");
		return;
	}
	if (!s_ppTarget)
	{
		Warning(eDLL_T::SERVER, "[SPREAD-SEED] no free page below 2 GB -- hipfire will not match S30 clients\n");
		return;
	}
	*s_ppTarget = reinterpret_cast<uint8_t*>(&Spread_SetShotSeed);

	// mov r8d, r12d; call [abs32]; nop. rcx is the stream, edx the seed byte.
	uint8_t patch[SEED_SITE_SIZE] = { 0x45, 0x8B, 0xC4, 0xFF, 0x14, 0x25, 0, 0, 0, 0, 0x66, 0x90 };
	const uint32_t nTarget = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(s_ppTarget));
	memcpy(patch + 6, &nTarget, sizeof(nTarget));
	memcpy(s_seedSiteOriginal, s_pSeedSite, SEED_SITE_SIZE);
	GameGlobals_WriteCode(s_pSeedSite, patch, sizeof(patch));
	s_bSeedSitePatched = true;
	Msg(eDLL_T::SERVER, "[SPREAD-SEED] shot seed salted, key 0x%08X\n", static_cast<uint32_t>(SPREAD_SEED_KEY));
}

///////////////////////////////////////////////////////////////////////////////
void VBridgeSpreadParity::GetAdr(void) const
{
	LogFunAdr("CWeaponX::AddSpreadKick", v_CWeaponX_AddSpreadKick);
	LogFunAdr("CWeaponX::UsesScaledSpread", v_CWeaponX_UsesScaledSpread);
	LogFunAdr("CWeaponX::GetSpread", v_CWeaponX_GetSpread);
	LogFunAdr("CWeaponX::ItemPostFrame", v_CWeaponX_ItemPostFrame);
	LogVarAdr("ShotSeedSite", s_pSeedSite);
}

void VBridgeSpreadParity::GetFun(void) const
{
	Module_FindPattern(g_GameDll,
		"48 89 5C 24 18 57 48 83 EC 30 48 8B FA 48 8B D9 E8 ?? ?? ?? ?? 84 C0 0F 85 ?? ?? ?? ?? 83 BB 14 18 00 00 00")
		.GetPtr(v_CWeaponX_AddSpreadKick);
	if (v_CWeaponX_AddSpreadKick)
		v_CWeaponX_UsesScaledSpread = CMemory(v_CWeaponX_AddSpreadKick).Offset(0x10).FollowNearCallSelf().RCast<bool(__fastcall*)(uint8_t*)>();

	Module_FindPattern(g_GameDll,
		"40 57 48 83 EC 50 44 0F 29 44 24 ?? 48 8B F9 48 89 5C 24 ?? E8 ?? ?? ?? ?? "
		"48 8B 05 ?? ?? ?? ?? 48 8B CF 0F B6 9F 61 5A 00 00")
		.GetPtr(v_CPlayer_GetZoomFracForSpread);

	Module_FindPattern(g_GameDll,
		"48 89 5C 24 08 57 48 83 EC 20 48 8B D9 8B 89 F0 11 00 00 83 F9 FF 74 59 0F B7 C1 C1 E9 10")
		.GetPtr(v_CWeaponX_GetSpread);

	Module_FindPattern(g_GameDll,
		"48 89 5C 24 10 57 48 83 EC 40 48 8B D9 8B 89 F0 11 00 00 83 F9 FF 74 33")
		.GetPtr(v_CWeaponX_ItemPostFrame);

	const CMemory seed = Module_FindPattern(g_GameDll,
		"0F B6 15 ?? ?? ?? ?? 48 8D 0D ?? ?? ?? ?? 48 8B 05 ?? ?? ?? ?? 41 03 D4 FF 10 48 8B CF E8");
	if (seed)
	{
		s_pEngineSeed = seed.ResolveRelativeAddress(0x3, 0x7).RCast<const int32_t*>();
		s_pSeedSite = seed.Offset(14).RCast<uint8_t*>();
	}

	if (!s_pSeedSite)
		Warning(eDLL_T::SERVER, "[SPREAD-SEED] shot seed site unresolved -- hipfire will not match S30 clients\n");
	if (!v_CWeaponX_AddSpreadKick || !v_CWeaponX_UsesScaledSpread || !v_CPlayer_GetZoomFracForSpread
		|| !v_CWeaponX_GetSpread || !v_CWeaponX_ItemPostFrame)
		Warning(eDLL_T::SERVER, "[SPREAD-KICK] a spread function is unresolved -- spread_min_kick is off\n");
}

void VBridgeSpreadParity::Detour(const bool bAttach) const
{
	Spread_PatchSeedSite(bAttach);

	if (!v_CWeaponX_AddSpreadKick || !v_CWeaponX_UsesScaledSpread || !v_CPlayer_GetZoomFracForSpread
		|| !v_CWeaponX_GetSpread || !v_CWeaponX_ItemPostFrame)
		return;
	DetourSetup(&v_CWeaponX_AddSpreadKick, &Hook_CWeaponX_AddSpreadKick, bAttach);
	DetourSetup(&v_CWeaponX_GetSpread, &Hook_CWeaponX_GetSpread, bAttach);
	DetourSetup(&v_CWeaponX_ItemPostFrame, &Hook_CWeaponX_ItemPostFrame, bAttach);
}
///////////////////////////////////////////////////////////////////////////////
