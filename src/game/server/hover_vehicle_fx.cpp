//=============================================================================//
//
// Purpose: hover vehicle effects and sounds for everyone but the driver. The
// driver's client plays them itself from its predicted move.
//
//=============================================================================//
#include "core/stdafx.h"

#include "hover_vehicle_fx.h"
#include "hover_vehicle.h"
#include "baseentity.h"
#include "player.h"
#include "recipientfilter.h"
#include "util_server.h"
#include "vscript/languages/squirrel_re/vsquirrel.h"
#include "game/shared/vscript_gamedll_defs.h"
#include "vscript_server.h"
#include "script_error_guard.h"
#include <cstring>
#include <string>
#include <unordered_map>

// Server particle-on-entity temp entity (the dispatch behind StartParticleEffectOnEntity,
// which sends to every player in the entity's realms, the driver included).
static bool (*v_Particle_CheckDispatch)(void* pEntity, int nEffect, int nAttachType, int nAttachment) = nullptr;
static void (*v_TempEntity_Send)(void* pTempEntity, IRecipientFilter* pFilter) = nullptr;
static uint8_t* s_pParticleTE = nullptr;
static void* s_pTESuppress = nullptr;       // vtable +8 returns true when the send is suppressed
static void*** s_ppParticleNames = nullptr; // ParticleEffectNames string table

static constexpr ptrdiff_t kTEEffect = 0x18;
static constexpr ptrdiff_t kTEEntity = 0x1C;     // entity handle
static constexpr ptrdiff_t kTEAttachType = 0x20;
static constexpr ptrdiff_t kTEAttachment = 0x24;
static constexpr ptrdiff_t kTEFlags = 0x28;
static constexpr ptrdiff_t kTEExtra = 0x2C;
static constexpr int kTEFlagsAttached = 11;
static constexpr int kAttachPointFollow = 7;

static constexpr ptrdiff_t kEntHandle = 0x8;
static constexpr ptrdiff_t kEntRealms = 2792; // uint64

static constexpr int kStringTableSlotFind = 9; // index, 0xFFFF when absent

static std::unordered_map<std::string, int> s_particleIndexCache;

int HoverFx_ParticleIndex(const char* pszEffect)
{
	if (!pszEffect || !pszEffect[0] || !s_ppParticleNames || !*s_ppParticleNames)
		return -1;
	const auto it = s_particleIndexCache.find(pszEffect);
	if (it != s_particleIndexCache.end())
		return it->second;
	void* const pTable = *s_ppParticleNames;
	using Find_t = int(__fastcall*)(void* pThis, const char* pszName);
	const int nIndex = (*reinterpret_cast<Find_t**>(pTable))[kStringTableSlotFind](pTable, pszEffect);
	const int nResult = (nIndex == 0xFFFF || nIndex < 0) ? -1 : nIndex;
	if (nResult >= 0)
		s_particleIndexCache.emplace(pszEffect, nResult);
	return nResult;
}

// Players that share a realm with the vehicle, minus the driver.
static void HoverFx_BuildOthersFilter(void* pVehicle, const void* pDriver, CRecipientFilter& filter)
{
	if (!gpGlobals)
		return;
	const uint64_t nRealms = *reinterpret_cast<const uint64_t*>(reinterpret_cast<const uint8_t*>(pVehicle) + kEntRealms);
	const int nMax = gpGlobals->maxClients;
	for (int i = 1; i <= nMax; ++i)
	{
		CPlayer* const pPlayer = UTIL_PlayerByIndex(i);
		if (!pPlayer || pPlayer == pDriver || !pPlayer->IsConnected())
			continue;
		if ((*reinterpret_cast<const uint64_t*>(reinterpret_cast<const uint8_t*>(pPlayer) + kEntRealms) & nRealms) == 0)
			continue;
		filter.AddRecipient(pPlayer);
	}
}

static void HoverFx_Particle(void* pVehicle, void* pDriver, int nEffect, int nAttachment)
{
	if (!v_Particle_CheckDispatch || !v_TempEntity_Send || !s_pParticleTE || !s_pTESuppress || nEffect < 0)
		return;
	if (!v_Particle_CheckDispatch(pVehicle, nEffect, kAttachPointFollow, nAttachment))
		return;
	CRecipientFilter filter;
	HoverFx_BuildOthersFilter(pVehicle, pDriver, filter);
	if (filter.GetRecipientCount() <= 0)
		return;
	using Suppressed_t = bool(__fastcall*)(void* pThis, IRecipientFilter* pFilter);
	if ((*reinterpret_cast<Suppressed_t**>(s_pTESuppress))[1](s_pTESuppress, &filter))
		return;
	*reinterpret_cast<int*>(s_pParticleTE + kTEEffect) = nEffect;
	*reinterpret_cast<int*>(s_pParticleTE + kTEEntity) = *reinterpret_cast<const int*>(reinterpret_cast<const uint8_t*>(pVehicle) + kEntHandle);
	*reinterpret_cast<int*>(s_pParticleTE + kTEAttachType) = kAttachPointFollow;
	*reinterpret_cast<int*>(s_pParticleTE + kTEAttachment) = nAttachment;
	*reinterpret_cast<int*>(s_pParticleTE + kTEFlags) = kTEFlagsAttached;
	*reinterpret_cast<int*>(s_pParticleTE + kTEExtra) = 0;
	v_TempEntity_Send(s_pParticleTE, &filter);
}

void HoverFx_BoostBurst(void* pVehicle, void* pDriver, const HoverVehicleState* pState)
{
	if (!pVehicle || !pState)
		return;
	for (int i = 0; i < pState->m_nBoostFx && i < HOVER_VEHICLE_FX_SLOTS; ++i)
		HoverFx_Particle(pVehicle, pDriver, pState->m_boostFx[i].m_nEffect, pState->m_boostFx[i].m_nAttachment);
}

void HoverFx_Sound(void* pVehicle, void* pDriver, const HoverVehicleState* pState, int nSound)
{
	if (!pVehicle || !pState || nSound < 0 || nSound >= HOVER_SOUND_COUNT || !pState->m_szSound[nSound][0] || !g_pServerScript)
		return;
	const HSCRIPT hVehicle = reinterpret_cast<CBaseEntity*>(pVehicle)->GetScriptInstance();
	const HSCRIPT hDriver = pDriver ? reinterpret_cast<CBaseEntity*>(pDriver)->GetScriptInstance() : nullptr;
	if (!hVehicle)
		return;
	const char* const pszNative = hDriver ? "EmitSoundOnEntityExceptToPlayer" : "EmitSoundOnEntity";
	const HSCRIPT hFunc = g_pServerScript->FindFunction(pszNative, nullptr, nullptr);
	if (!hFunc)
	{
		static bool s_bWarned = false;
		if (!s_bWarned)
		{
			s_bWarned = true;
			Warning(eDLL_T::SERVER, "[HOVER-FX] %s not found -- vehicle sounds only reach the driver\n", pszNative);
		}
		return;
	}
	ScriptVariant_t args[3];
	int nArgs = 0;
	args[nArgs++] = hVehicle;
	if (hDriver)
		args[nArgs++] = hDriver;
	args[nArgs++] = pState->m_szSound[nSound];
	ScriptErrorGuard_Execute(hFunc, args, nArgs, nullptr, pszNative);
}

void HoverFx_LevelShutdown(void)
{
	s_particleIndexCache.clear();
}

void HoverFx_GetFun(void)
{
	// Server GetParticleSystemIndex native: mov rcx, [ParticleEffectNames] at +0x1C.
	const CMemory index = Module_FindPattern(g_GameDll,
		"40 53 48 83 EC 30 48 8B 41 58 48 8B D9 48 8B 50 18 48 83 C2 40 74 ?? 80 3A 00 74 ?? "
		"48 8B 0D ?? ?? ?? ?? 48 8B 01 FF 50 48 3D FF FF 00 00");
	if (index)
		s_ppParticleNames = index.Offset(0x1C).ResolveRelativeAddress(3, 7).RCast<void***>();

	// Server particle-on-entity dispatch; the same prologue opens its with-position sibling,
	// which lacks this layout: precheck call +0x1D, suppress lea +0x243, temp entity lea
	// +0x2FE, send call +0x30B.
	const CModule::ModuleSections_t& text = g_GameDll.GetSectionByName(".text");
	const uint8_t* const pText = reinterpret_cast<const uint8_t*>(text.m_pSectionBase);
	static const uint8_t kHead[] = { 0x40, 0x55, 0x41, 0x54, 0x41, 0x55, 0x41, 0x56, 0x41, 0x57, 0x48, 0x8B, 0xEC,
		0x48, 0x83, 0xEC, 0x60, 0x45, 0x8B, 0xE1, 0x45, 0x8B, 0xE8, 0x44, 0x8B, 0xFA, 0x4C, 0x8B, 0xF1, 0xE8 };
	const uint8_t* pFound = nullptr;
	int nHits = 0;
	for (size_t i = 0; i + 0x310 < text.m_nSectionSize; ++i)
	{
		if (pText[i] != kHead[0] || memcmp(pText + i, kHead, sizeof(kHead)) != 0)
			continue;
		const uint8_t* const p = pText + i;
		if (p[0x243] != 0x48 || p[0x244] != 0x8D || p[0x245] != 0x0D)
			continue;
		if (p[0x2FE] != 0x48 || p[0x2FF] != 0x8D || p[0x300] != 0x0D || p[0x30B] != 0xE8)
			continue;
		pFound = p;
		++nHits;
	}
	if (nHits == 1)
	{
		const CMemory dispatch(pFound);
		dispatch.Offset(0x1D).FollowNearCall().GetPtr(v_Particle_CheckDispatch);
		s_pTESuppress = dispatch.Offset(0x243).ResolveRelativeAddress(3, 7).RCast<void*>();
		s_pParticleTE = dispatch.Offset(0x2FE).ResolveRelativeAddress(3, 7).RCast<uint8_t*>();
		dispatch.Offset(0x30B).FollowNearCall().GetPtr(v_TempEntity_Send);
	}
	else
		Warning(eDLL_T::SERVER, "[HOVER-FX] particle dispatch: %d matches (want 1)\n", nHits);

	if (!s_ppParticleNames || !v_Particle_CheckDispatch || !s_pTESuppress || !s_pParticleTE || !v_TempEntity_Send)
		Warning(eDLL_T::SERVER, "[HOVER-FX] unresolved (names %p check %p suppress %p te %p send %p) -- "
			"Trident effects only reach the driver\n",
			s_ppParticleNames, v_Particle_CheckDispatch, s_pTESuppress, s_pParticleTE, v_TempEntity_Send);
}

void HoverFx_GetAdr(void)
{
	LogFunAdr("Particle_CheckDispatch", v_Particle_CheckDispatch);
	LogFunAdr("TempEntity_Send", v_TempEntity_Send);
	LogVarAdr("ParticleOnEntityTE", s_pParticleTE);
	LogVarAdr("TempEntitySuppress", s_pTESuppress);
	LogVarAdr("ParticleEffectNames", s_ppParticleNames);
}
