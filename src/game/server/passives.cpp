//=============================================================================//
//
// Purpose: 320 player passives (see passives.h).
//
//=============================================================================//
#include "core/stdafx.h"
#include "game/shared/edict_dirty.h"
#include "game/shared/player_extend_sidecar.h"
#include "passives.h"

#include <cstddef>

static void (*v_Passives_Give)(void* pPlayer, unsigned int nPassive) = nullptr;
static void (*v_Passives_Take)(void* pPlayer, unsigned int nPassive) = nullptr;
static bool (*v_Passives_Has)(void* pPlayer, unsigned int nPassive) = nullptr;
static int64_t (*v_Script_HasPassive)(void* pVM) = nullptr;

static bool (*v_Script_GetThisEntity)(void* pVM, void** ppEntity) = nullptr;
static void (*v_Script_SetReturnBool)(void* pVM, bool bValue) = nullptr;
static void (*v_Script_RaiseError)(void* pErr, void* pVM) = nullptr;

static constexpr size_t PASSIVES_HI_OFF = offsetof(PlayerExtendWire, m_passivesHi);

uint64_t Passives_GetHighWord(const void* pPlayer, int nWord)
{
	if (!pPlayer || nWord < 2 || nWord >= PASSIVE_WIRE_WORDS)
		return 0;
	return static_cast<uint64_t>(PlayerExtend_GetI64(pPlayer, PASSIVES_HI_OFF + (nWord - 2) * sizeof(int64_t)));
}

static bool Passives_HiOutOfRange(unsigned int nPassive)
{
	if (nPassive < PASSIVE_MAX_COUNT)
		return false;
	Warning(eDLL_T::SERVER, "[PASSIVES] passive %u out of range [0-%d)\n", nPassive, PASSIVE_MAX_COUNT);
	return true;
}

static void Passives_SetHi(void* pPlayer, unsigned int nPassive, bool bOn)
{
	const int nWord = static_cast<int>(nPassive >> 6);
	const uint64_t nBit = 1ull << (nPassive & 63);
	const uint64_t nOld = Passives_GetHighWord(pPlayer, nWord);
	const uint64_t nNew = bOn ? (nOld | nBit) : (nOld & ~nBit);
	if (nNew == nOld)
		return;
	PlayerExtend_SetI64(pPlayer, PASSIVES_HI_OFF + (nWord - 2) * sizeof(int64_t), static_cast<int64_t>(nNew));
	MarkEntityEdictDirty(pPlayer);
}

static void Hook_Passives_Give(void* pPlayer, unsigned int nPassive)
{
	if (nPassive < PASSIVE_ENGINE_COUNT)
		return v_Passives_Give(pPlayer, nPassive);
	if (!Passives_HiOutOfRange(nPassive))
		Passives_SetHi(pPlayer, nPassive, true);
}

static void Hook_Passives_Take(void* pPlayer, unsigned int nPassive)
{
	if (nPassive < PASSIVE_ENGINE_COUNT)
		return v_Passives_Take(pPlayer, nPassive);
	if (!Passives_HiOutOfRange(nPassive))
		Passives_SetHi(pPlayer, nPassive, false);
}

static bool Passives_HasHi(const void* pPlayer, unsigned int nPassive)
{
	if (Passives_HiOutOfRange(nPassive))
		return false;
	return (Passives_GetHighWord(pPlayer, static_cast<int>(nPassive >> 6)) >> (nPassive & 63)) & 1;
}

static bool Hook_Passives_Has(void* pPlayer, unsigned int nPassive)
{
	if (nPassive < PASSIVE_ENGINE_COUNT)
		return v_Passives_Has(pPlayer, nPassive);
	return Passives_HasHi(pPlayer, nPassive);
}

// entity.HasPassive( int ): the native tests the engine bits inline.
static int64_t Hook_Script_HasPassive(void* pVM)
{
	void* pPlayer = nullptr;
	if (!v_Script_GetThisEntity(pVM, &pPlayer) || !pPlayer)
		return v_Script_HasPassive(pVM);

	// Argument 0: +0x58 -> SQObject { +0x10 type, +0x18 value }; 0x5000002 = OT_INTEGER.
	const uint8_t* pArg = *reinterpret_cast<uint8_t* const*>(reinterpret_cast<uint8_t*>(pVM) + 0x58);
	const unsigned int nPassive = *reinterpret_cast<const uint32_t*>(pArg + 0x10) == 0x5000002u
		? *reinterpret_cast<const uint32_t*>(pArg + 0x18)
		: static_cast<unsigned int>(static_cast<int>(*reinterpret_cast<const float*>(pArg + 0x18)));
	if (nPassive < PASSIVE_ENGINE_COUNT)
		return v_Script_HasPassive(pVM);

	v_Script_SetReturnBool(pVM, Passives_HasHi(pPlayer, nPassive));

	// The native's tail: a pending script error is raised, else one return value.
	uint8_t* const pShared = *reinterpret_cast<uint8_t**>(reinterpret_cast<uint8_t*>(pVM) + 0x60);
	if (!*reinterpret_cast<int*>(pShared + 0x4438))
		return 1;
	v_Script_RaiseError(*reinterpret_cast<void**>(pShared + 0x4428), pVM);
	return -1;
}

void VPassives::GetAdr(void) const
{
	LogFunAdr("Passives_Give", v_Passives_Give);
	LogFunAdr("Passives_Take", v_Passives_Take);
	LogFunAdr("Passives_Has", v_Passives_Has);
	LogFunAdr("Script_HasPassive", v_Script_HasPassive);
}

void VPassives::GetFun(void) const
{
	// Shared prologue: bounds check against 0x7F, then the bit op on +0x5FF0.
	Module_FindPattern(g_GameDll,
		"48 89 5C 24 08 57 48 83 EC 20 8B DA 48 8B F9 83 FA 7F 76 14 41 B8 80 00 00 00 48 8D 0D ?? ?? ?? ?? 8B D3 E8 ?? ?? ?? ?? "
		"8B CB 48 8B C3 48 C1 E8 06 83 E1 3F BA 01 00 00 00 48 D3 E2 48 8D 0C C7 48 8B 81 F0 5F 00 00 48 85 C2 75 30 48 0B C2")
		.GetPtr(v_Passives_Give);
	Module_FindPattern(g_GameDll,
		"48 89 5C 24 08 57 48 83 EC 20 8B DA 48 8B F9 83 FA 7F 76 14 41 B8 80 00 00 00 48 8D 0D ?? ?? ?? ?? 8B D3 E8 ?? ?? ?? ?? "
		"8B CB 48 8B C3 48 C1 E8 06 83 E1 3F BA 01 00 00 00 48 D3 E2 48 8D 0C C7 48 8B 81 F0 5F 00 00 48 85 C2 74 30 48 2B C2")
		.GetPtr(v_Passives_Take);
	Module_FindPattern(g_GameDll,
		"48 89 5C 24 08 57 48 83 EC 20 8B DA 48 8B F9 83 FA 7F 76 14 41 B8 80 00 00 00 48 8D 0D ?? ?? ?? ?? 8B D3 E8 ?? ?? ?? ?? "
		"8B C3 83 E0 3F 44 0F B6 C0 48 8B C3 48 8B 5C 24 30 48 C1 E8 06 48 8B 84 C7 F0 5F 00 00 4C 0F A3 C0")
		.GetPtr(v_Passives_Has);

	const CMemory native = Module_FindPattern(g_GameDll,
		"40 57 48 83 EC 20 48 8D 54 24 38 48 8B F9 E8 ?? ?? ?? ?? 84 C0 0F 84 ?? ?? ?? ?? 48 8B 47 58 48 89 5C 24 30 "
		"81 78 10 02 00 00 05 75 05 8B 58 18 EB 05 F3 0F 2C 58 18 83 FB 7F 76 14 41 B8 80 00 00 00 48 8D 0D ?? ?? ?? ?? "
		"8B D3 E8 ?? ?? ?? ?? 33 D2 8B CB 48 C1 E9 06 8B C3 83 E0 3F 44 0F B6 C0 48 8B 44 24 38 48 8B 8C C8 F0 5F 00 00 "
		"4C 0F A3 C1 48 8B CF 0F 92 C2 E8 ?? ?? ?? ?? 48 8B 4F 60 48 8B 5C 24 30 83 B9 38 44 00 00 00 75 0B B8 01 00 00 00 "
		"48 83 C4 20 5F C3 48 8B 89 28 44 00 00 48 8B D7 E8");
	if (native)
	{
		native.GetPtr(v_Script_HasPassive);
		native.Offset(0x0E).FollowNearCallSelf().GetPtr(v_Script_GetThisEntity);
		native.Offset(0x78).FollowNearCallSelf().GetPtr(v_Script_SetReturnBool);
		native.Offset(0xA4).FollowNearCallSelf().GetPtr(v_Script_RaiseError);
	}

	if (!v_Passives_Give || !v_Passives_Take || !v_Passives_Has || !v_Script_HasPassive)
		Warning(eDLL_T::SERVER, "[PASSIVES] pattern unresolved (give %p take %p has %p script %p) -- passives stay at 128\n",
			v_Passives_Give, v_Passives_Take, v_Passives_Has, v_Script_HasPassive);
}

void VPassives::Detour(const bool bAttach) const
{
	if (!v_Passives_Give || !v_Passives_Take || !v_Passives_Has || !v_Script_HasPassive
		|| !v_Script_GetThisEntity || !v_Script_SetReturnBool || !v_Script_RaiseError)
		return;

	DetourSetup(&v_Passives_Give, &Hook_Passives_Give, bAttach);
	DetourSetup(&v_Passives_Take, &Hook_Passives_Take, bAttach);
	DetourSetup(&v_Passives_Has, &Hook_Passives_Has, bAttach);
	DetourSetup(&v_Script_HasPassive, &Hook_Script_HasPassive, bAttach);

	if (bAttach)
		Msg(eDLL_T::SERVER, "[PASSIVES] %d passives (engine %d + sidecar %d)\n",
			PASSIVE_MAX_COUNT, PASSIVE_ENGINE_COUNT, PASSIVE_MAX_COUNT - PASSIVE_ENGINE_COUNT);
}
