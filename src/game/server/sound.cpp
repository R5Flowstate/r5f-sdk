//=============================================================================//
//
// Purpose: server-authoritative sound broadcast bridge. See sound.h.
//
//=============================================================================//
#include "core/stdafx.h"
#include "common/netmessages.h"
#include "engine/server/server.h"
#include "game/server/baseentity.h"
#include "game/server/sound.h"
#include "engine/server/edict_reserve.h"
#include "game/shared/activity_s3_to_s21.h"

#include <atomic>

#include <atomic>

static ConVar bridge_sound_csomet_bypass("bridge_sound_csomet_bypass", "1", FCVAR_RELEASE,
	"Hand S21 a synthetic Miles event record when the dedicated server's permanently empty CSOMET cache misses, "
	"so every EmitSound* native reaches its CTESoundDispatch send (0 = S21 behaviour, total silence).");

static ConVar bridge_sound_class("bridge_sound_class", "1", FCVAR_RELEASE,
	"Sound class stored in the synthetic record. 0<v<5 = one dispatch to the whole recipient filter, "
	"5..12 = per-recipient dispatch, >=12 = entity important-sound slot.", true, 0.f, true, 32.f);

static ConVar bridge_sound_max_dist("bridge_sound_max_dist", "0", FCVAR_RELEASE,
	"Max audible distance in the synthetic record (0 = no distance culling, everyone in the filter hears it).",
	true, 0.f, true, 100000.f);

static ConVar bridge_sound_trace("bridge_sound_trace", "0", FCVAR_DEVELOPMENTONLY,
	"[SOUND-BRIDGE] log every synthesized Miles event lookup (name + hash).");

static ConVar bridge_sound_svc_broadcast("bridge_sound_svc_broadcast", "0", FCVAR_RELEASE,
	"Legacy EmitSoundOnEntity -> bridge-native SVC_Sounds broadcast. Superseded by the CSOMET bypass; "
	"running both plays entity sounds twice.");

static ConVar bridge_sound_multi_exclude_diag("bridge_sound_multi_exclude_diag", "0",
	FCVAR_DEVELOPMENTONLY,
	"[SND-EXCLUDE] Log multi-player sound excludes (recipients removed from filter).");

static std::atomic<uint64_t> s_nEmitClassFixes{ 0 };

// Classes outside (0, 5) create an important_on_ent_sound entity per emit and
// dereference it unchecked, so a full edict table would crash the emit.
static constexpr float SOUND_CLASS_NO_ENTITY = 1.0f;

float SoundBridge_EmitClass(const float flClass)
{
	if ((flClass <= 0.f || flClass >= 5.f) && EdictReserve_Low())
		return SOUND_CLASS_NO_ENTITY;
	if (flClass >= 0.f || !bridge_sound_csomet_bypass.GetBool())
		return flClass;
	if (s_nEmitClassFixes.fetch_add(1, std::memory_order_relaxed) == 0)
		Msg(eDLL_T::SERVER, "[SOUND-BRIDGE] emit with sound class %.1f -> %.1f (no record; the per-recipient path "
			"leaks an important_on_ent_sound per emit)\n", flClass, bridge_sound_class.GetFloat());
	return bridge_sound_class.GetFloat();
}

// Handed back on a cache miss. Nothing reads the hash or chain fields once the
// lookup has returned, so one shared instance is safe.
static SoundBridgeMilesRecord_t s_syntheticRecord = {};

// Pending recipient excludes for the next filter populate only. thread_local
// because sound + SetAbsOrigin take locks and filter populate is not main-thread-only.
static constexpr int kMaxRecipientExcludes = 8;
static thread_local int s_nPendingExcludeSlots[kMaxRecipientExcludes] = {};
static thread_local int s_nPendingExcludeCount = 0;

//-----------------------------------------------------------------------------
// Purpose: Miles hash + CSOMET probe. A synthetic record clears the empty-cache gate.
//-----------------------------------------------------------------------------
void* Hook_SoundBridge_MilesEventLookup(const char* pszName, uint64_t* pOutHash, int* pOutSoundClass)
{
	void* const pRecord = v_SoundBridge_MilesEventLookup(pszName, pOutHash, pOutSoundClass);

	if (pRecord || !bridge_sound_csomet_bypass.GetBool())
		return pRecord;

	s_syntheticRecord.m_flMaxAudibleDist = bridge_sound_max_dist.GetFloat();
	s_syntheticRecord.m_flSoundClass = bridge_sound_class.GetFloat();

	// On a miss the engine probe wrote -1.0f on the class float, which would take the per-recipient path.
	if (pOutSoundClass)
		*pOutSoundClass = *reinterpret_cast<const int*>(&s_syntheticRecord.m_flSoundClass);

	// Pin miles_server_useSoundIDTable on first emit: gamedll registers it
	// after detour bring-up. 0 wires the 64-bit hash (m_networkTableID -1).
	static bool s_bAnnounced = false;
	if (!s_bAnnounced)
	{
		s_bAnnounced = true;

		const ConVar* const pDisable = g_pCVar->FindVar("miles_server_disable_sounds");
		ConVar* const pIdTable = g_pCVar->FindVar("miles_server_useSoundIDTable");

		int nIdTable = -1;
		if (pIdTable)
		{
			nIdTable = pIdTable->GetInt();
			if (nIdTable != 0)
			{
				pIdTable->SetValue(0);
				Msg(eDLL_T::SERVER, "[SOUND-BRIDGE] miles_server_useSoundIDTable %d -> 0 "
					"(wire the full 64-bit hash)\n", nIdTable);
				nIdTable = 0;
			}
		}

		Msg(eDLL_T::SERVER, "[SOUND-BRIDGE] CSOMET bypass live (class %.2f, maxDist %.1f) -- "
			"miles_server_disable_sounds=%d miles_server_useSoundIDTable=%d\n",
			s_syntheticRecord.m_flSoundClass, s_syntheticRecord.m_flMaxAudibleDist,
			pDisable ? pDisable->GetInt() : -1, nIdTable);
	}

	if (bridge_sound_trace.GetBool())
		DevMsg(eDLL_T::SERVER, "[SOUND-BRIDGE] synth '%s' hash %016llX\n",
			pszName, pOutHash ? *pOutHash : 0ULL);

	return &s_syntheticRecord;
}

//-----------------------------------------------------------------------------
// Purpose: 64-bit FNV-1a Miles hash. Multiply-then-XOR. 'A'-'Z' lowercase, '.' -> '_'.
//-----------------------------------------------------------------------------
uint64_t SoundBridge_ComputeMilesHash(const char* pszName)
{
	uint64_t hash = 0xCBF29CE484222325ULL;
	static constexpr uint64_t FNV_PRIME = 0x100000001B3ULL;

	for (const unsigned char* p = reinterpret_cast<const unsigned char*>(pszName); *p; ++p)
	{
		const unsigned char c = *p;
		unsigned char normalized;

		if (c >= 'A' && c <= 'Z')
			normalized = c + 32;
		else if (c == '.')
			normalized = '_';
		else
			normalized = c;

		hash = normalized ^ (FNV_PRIME * hash);
	}

	return hash;
}

//-----------------------------------------------------------------------------
// Purpose: EmitSoundOnEntity. Call through first, then optional SVC_Sounds broadcast.
//-----------------------------------------------------------------------------
__m128 Hook_EmitSoundOnEntity(CBaseEntity* pEntity, const char* pszSoundName)
{
	const __m128 result = v_EmitSoundOnEntity(pEntity, pszSoundName);

	if (!bridge_sound_svc_broadcast.GetBool())
		return result;

	if (!pEntity || !VALID_CHARSTAR(pszSoundName))
		return result;

	if (!g_pServer)
		return result;

	const int entIndex = static_cast<int>(pEntity->GetEdict());

	// Wire field is 14 bits; guard so a larger entity budget cannot silently truncate the index.
	if (entIndex < 0 || entIndex > 0x3FFF)
	{
		Warning(eDLL_T::SERVER, "[SOUND-BRIDGE] entity index %d out of 14-bit range for '%s', dropping\n",
			entIndex, pszSoundName);
		return result;
	}

	const uint64_t hash = SoundBridge_ComputeMilesHash(pszSoundName);
	SVC_Sounds message(g_pServer->GetTick(), hash, entIndex);

	g_pServer->BroadcastMessage(&message, true, false);

	return result;
}

//-----------------------------------------------------------------------------
// Purpose: drop armed edict slots from the Miles recipient filter after it is built.
//-----------------------------------------------------------------------------
char Hook_SoundBridge_FilterPopulate(void* pFilter, const float* pOrigin, void* pRecord)
{
	const char result = v_SoundBridge_FilterPopulate
		? v_SoundBridge_FilterPopulate(pFilter, pOrigin, pRecord)
		: 0;

	const int nCount = s_nPendingExcludeCount;
	if (nCount <= 0)
		return result;

	int nRemoved = 0;
	if (v_SoundBridge_RemoveRecipient && pFilter)
	{
		for (int i = 0; i < nCount; ++i)
		{
			v_SoundBridge_RemoveRecipient(pFilter, s_nPendingExcludeSlots[i]);
			++nRemoved;
		}
	}

	// Consume regardless of RemoveRecipient -- an armed list must never leak.
	s_nPendingExcludeCount = 0;

	if (bridge_sound_multi_exclude_diag.GetBool())
	{
		Msg(eDLL_T::SERVER,
			"[SND-EXCLUDE] removed %d recipients from filter\n", nRemoved);
	}

	return result;
}

void SoundBridge_ArmRecipientExcludes(const int* pEdictSlots, int nCount)
{
	s_nPendingExcludeCount = 0;

	if (!pEdictSlots || nCount <= 0)
		return;

	int nCopy = nCount;
	if (nCopy > kMaxRecipientExcludes)
	{
		static bool s_bCapWarned = false;
		if (!s_bCapWarned)
		{
			s_bCapWarned = true;
			Warning(eDLL_T::SERVER,
				"[SND-EXCLUDE] exclude list capped at %d (got %d)\n",
				kMaxRecipientExcludes, nCount);
		}
		nCopy = kMaxRecipientExcludes;
	}

	for (int i = 0; i < nCopy; ++i)
		s_nPendingExcludeSlots[i] = pEdictSlots[i];
	s_nPendingExcludeCount = nCopy;
}

void SoundBridge_DisarmRecipientExcludes(void)
{
	s_nPendingExcludeCount = 0;
}

//-----------------------------------------------------------------------------
// svc_Sounds positional entries
//
// The engine writes a sound at a position as [team bit][vec3] and ends the
// entry. The client then reads a has-end-point bit (a line emitter), so without
// it the entry decodes as a half-filled line and the client's emitter path reads
// address 4. The position write is redirected to add that bit as 0.
//-----------------------------------------------------------------------------
#include "tier0/memory_patch.h"

typedef void (*BfWriteVec_t)(void* pBuf, const float* pVec);
static BfWriteVec_t v_BfWriteVec = nullptr;
static uint8_t* s_pPositionCall = nullptr;
static uint8_t s_positionCallStock[5] = {};

// bf_write here: data +0x00, bit capacity +0x0C, current bit +0x10, overflow +0x14.
static void SoundBridge_WritePositionEnd(void* pBuf, const float* pVec)
{
	v_BfWriteVec(pBuf, pVec);

	uint8_t* const p = static_cast<uint8_t*>(pBuf);
	uint8_t* const pData = *reinterpret_cast<uint8_t**>(p);
	const int nBits = *reinterpret_cast<const int*>(p + 0x0C);
	int& nCur = *reinterpret_cast<int*>(p + 0x10);
	if (nCur + 1 > nBits)
	{
		p[0x14] = 1;
		return;
	}
	pData[nCur >> 3] &= static_cast<uint8_t>(~(1u << (nCur & 7)));
	++nCur;
}

void SoundBridge_InstallPositionEndBit(const bool bAttach)
{
	if (!bAttach)
	{
		if (s_pPositionCall)
			Mem_PatchCode(s_pPositionCall, s_positionCallStock, sizeof(s_positionCallStock));
		return;
	}

	CMemory site = Module_FindPattern(g_GameDll,
		"48 8B 95 80 01 00 00 48 8D 4D B0 E8 ?? ?? ?? ?? 0F B6 BD 90 01 00 00 48 8B 75 D0 41 83 BF B0 03 00 00 08");
	if (!site)
	{
		Warning(eDLL_T::SERVER, "[SOUND-BRIDGE] positional sound write not found -- positional sounds keep the short entry\n");
		return;
	}

	uint8_t* const pCall = site.Offset(11).RCast<uint8_t*>();
	if (pCall[0] != 0xE8)
	{
		Warning(eDLL_T::SERVER, "[SOUND-BRIDGE] positional sound write at %p is not a call -- left as is\n", pCall);
		return;
	}

	uint8_t* const pThunk = Mem_AllocNearModule(g_GameDll, 16);
	if (!pThunk)
	{
		Warning(eDLL_T::SERVER, "[SOUND-BRIDGE] no memory near the module -- positional sounds keep the short entry\n");
		return;
	}

	v_BfWriteVec = reinterpret_cast<BfWriteVec_t>(pCall + 5 + *reinterpret_cast<const int32_t*>(pCall + 1));
	memcpy(s_positionCallStock, pCall, sizeof(s_positionCallStock));

	// jmp qword [rip+0] -> SoundBridge_WritePositionEnd
	const uint8_t thunk[6] = { 0xFF, 0x25, 0x00, 0x00, 0x00, 0x00 };
	const uintptr_t target = reinterpret_cast<uintptr_t>(&SoundBridge_WritePositionEnd);
	Mem_PatchCode(pThunk, thunk, sizeof(thunk));
	Mem_PatchCode(pThunk + 6, &target, sizeof(target));
	DWORD nOldProt = 0;
	if (!VirtualProtect(pThunk, 16, PAGE_EXECUTE_READ, &nOldProt))
	{
		Warning(eDLL_T::SERVER, "[SOUND-BRIDGE] thunk %p not executable (gle=%lu) -- left as is\n", pThunk, GetLastError());
		return;
	}
	FlushInstructionCache(GetCurrentProcess(), pThunk, 16);

	uint8_t call[5] = { 0xE8 };
	const int32_t rel = static_cast<int32_t>(pThunk - (pCall + 5));
	memcpy(call + 1, &rel, sizeof(rel));
	Mem_PatchCode(pCall, call, sizeof(call));
	s_pPositionCall = pCall;

	Msg(eDLL_T::SERVER, "[SOUND-BRIDGE] positional svc_Sounds entries end with the client's end-point bit (%p)\n", pCall);
}

//-----------------------------------------------------------------------------
// Crouch and rise sounds
//
// S3 sends sound_standToCrouch and sound_crouchToStand from the duck code: the
// 1p name to a crouching player who does not predict, the 3p name to everyone
// else in range. The S30 client starts both itself, for its own player from the
// duck state and for every other player from the animation, so each server copy
// is a second one. Only these two calls of the movement sound function are
// redirected; its other callers keep sending.
//-----------------------------------------------------------------------------
typedef void (*EmitMovementSound_t)(void* pPlayer, const char* psz1p, const char* psz3p);
static EmitMovementSound_t v_EmitMovementSound = nullptr;
static uint8_t* s_pCrouchSoundCalls[2] = {};
static uint8_t s_crouchSoundStock[2][5] = {};

static void SoundBridge_EmitCrouchSound(void* pPlayer, const char* psz1p, const char* psz3p)
{
	if (!Bridge_ClientIsS30())
		v_EmitMovementSound(pPlayer, psz1p, psz3p);
}

void SoundBridge_InstallCrouchSounds(const bool bAttach)
{
	if (!bAttach)
	{
		for (int i = 0; i < 2; ++i)
		{
			if (s_pCrouchSoundCalls[i])
				Mem_PatchCode(s_pCrouchSoundCalls[i], s_crouchSoundStock[i], sizeof(s_crouchSoundStock[i]));
		}
		return;
	}

	// CGameMovement::Duck, server half: duck state test, the two name loads, the call and what follows it.
	const CMemory crouch = Module_FindPattern(g_GameDll,
		"45 84 E4 75 49 48 8B 47 18 44 8B 05 ?? ?? ?? ?? 8B 15 ?? ?? ?? ?? 48 8B 4F 08 4D 8B 04 00 48 8B 14 02 "
		"E8 ?? ?? ?? ?? 48 8B 57 08 45 33 C0 48 81 C2 4C 72 00 00");
	const CMemory rise = Module_FindPattern(g_GameDll,
		"45 84 E4 74 26 48 8B 47 18 44 8B 05 ?? ?? ?? ?? 8B 15 ?? ?? ?? ?? 4D 8B 04 00 48 8B 14 02 "
		"E8 ?? ?? ?? ?? 48 8B CF E8 ?? ?? ?? ?? 4C 8B 64 24 78");
	if (!crouch || !rise)
	{
		Warning(eDLL_T::SERVER, "[SOUND-BRIDGE] crouch sound calls not found (crouch %p, rise %p) -- S30 clients hear them twice\n",
			crouch.RCast<void*>(), rise.RCast<void*>());
		return;
	}

	const CMemory calls[2] = { crouch.Offset(0x22), rise.Offset(0x1E) };
	const CMemory target = calls[0].FollowNearCall();
	if (target != calls[1].FollowNearCall())
	{
		Warning(eDLL_T::SERVER, "[SOUND-BRIDGE] crouch and rise call different functions -- S30 clients hear them twice\n");
		return;
	}

	uint8_t* const pThunk = Mem_AllocNearModule(g_GameDll, 16);
	if (!pThunk)
	{
		Warning(eDLL_T::SERVER, "[SOUND-BRIDGE] no memory near the module -- S30 clients hear crouch sounds twice\n");
		return;
	}

	// jmp qword [rip+0] -> SoundBridge_EmitCrouchSound
	const uint8_t thunk[6] = { 0xFF, 0x25, 0x00, 0x00, 0x00, 0x00 };
	const uintptr_t hook = reinterpret_cast<uintptr_t>(&SoundBridge_EmitCrouchSound);
	Mem_PatchCode(pThunk, thunk, sizeof(thunk));
	Mem_PatchCode(pThunk + 6, &hook, sizeof(hook));
	DWORD nOldProt = 0;
	if (!VirtualProtect(pThunk, 16, PAGE_EXECUTE_READ, &nOldProt))
	{
		Warning(eDLL_T::SERVER, "[SOUND-BRIDGE] thunk %p not executable (gle=%lu) -- S30 clients hear crouch sounds twice\n", pThunk, GetLastError());
		return;
	}
	FlushInstructionCache(GetCurrentProcess(), pThunk, 16);

	target.GetPtr(v_EmitMovementSound);
	for (int i = 0; i < 2; ++i)
	{
		uint8_t* const pCall = calls[i].RCast<uint8_t*>();
		uint8_t call[5] = { 0xE8 };
		const int32_t rel = static_cast<int32_t>(pThunk - (pCall + 5));
		memcpy(call + 1, &rel, sizeof(rel));
		memcpy(s_crouchSoundStock[i], pCall, sizeof(s_crouchSoundStock[i]));
		if (!Mem_PatchCode(pCall, call, sizeof(call)))
		{
			Warning(eDLL_T::SERVER, "[SOUND-BRIDGE] crouch sound call %p not writable -- S30 clients hear crouch sounds twice\n", pCall);
			return;
		}
		s_pCrouchSoundCalls[i] = pCall;
	}

	Msg(eDLL_T::SERVER, "[SOUND-BRIDGE] crouch and rise sounds are left to S30 clients (%p, %p)\n",
		s_pCrouchSoundCalls[0], s_pCrouchSoundCalls[1]);
}
