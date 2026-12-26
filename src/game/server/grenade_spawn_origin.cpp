//=============================================================================//
//
// Purpose: thrown-grenade spawn origin. See grenade_spawn_origin.h.
//
//=============================================================================//
#include "core/stdafx.h"
#include "tier1/cvar.h"
#include "engine/world_extent.h"
#include "grenade_spawn_origin.h"
#include <cmath>
#include <cstdint>
#include <cstring>

static ConVar bridge_grenade_spawn_at_pos("bridge_grenade_spawn_at_pos", "1", FCVAR_RELEASE,
	"[GRENADE-SPAWN] Create FireWeaponGrenade projectiles at the requested position, not at the owner's eye. "
	"Read when the server attaches; set it on the launch line.");

// FireWeaponGrenade's owner-position call: call [rax+4A8h] returns the vector the projectile
// is created at. The requested position pointer lives in r12 (mov r12, r8 in the prologue).
static constexpr ptrdiff_t GSO_CALL_OFFSET = 0x11;
static constexpr uint8_t GSO_CALL_BYTES[6] = { 0xFF, 0x90, 0xA8, 0x04, 0x00, 0x00 };
// An exe that carries the old on-disk patch here: mov rax, r12 / nop3.
static constexpr uint8_t GSO_PATCH_BYTES[6] = { 0x49, 0x8B, 0xC4, 0x0F, 0x1F, 0x00 };
static constexpr size_t GSO_VTABLE_EYE = 0x4A8 / 8;

static CMemory s_ownerPosCall;
static void* s_pOriginThunk = nullptr;

static bool GrenadeSpawn_OriginOk(const float* p)
{
	if (!p)
		return false;
	const float flCeil = WorldExtent_MaxCoord();
	for (int i = 0; i < 3; ++i)
	{
		if (!std::isfinite(p[i]) || fabsf(p[i]) > flCeil)
			return false;
	}
	return true;
}

static float* __fastcall GrenadeSpawn_SelectOrigin(void* pOwner, float* pOut, float* pRequested)
{
	if (GrenadeSpawn_OriginOk(pRequested))
		return pRequested;

	static int s_nWarns = 0;
	if (s_nWarns++ < 8)
		Warning(eDLL_T::SERVER, "[GRENADE-SPAWN] refused non-finite or huge spawn origin -- using owner position\n");

	if (!pOwner)
		return pOut;

	void** const pVtable = *reinterpret_cast<void***>(pOwner);
	if (!pVtable)
		return pOut;
	using EyeFn = float* (__fastcall*)(void*, float*);
	return reinterpret_cast<EyeFn>(pVtable[GSO_VTABLE_EYE])(pOwner, pOut);
}

static void* GrenadeSpawn_AllocThunk(const void* pNear)
{
	SYSTEM_INFO si;
	GetSystemInfo(&si);
	const uintptr_t gran = si.dwAllocationGranularity ? si.dwAllocationGranularity : 0x10000;
	const uintptr_t addr = reinterpret_cast<uintptr_t>(pNear) & ~(gran - 1);
	for (int i = 1; i < 0x8000; ++i)
	{
		void* p = VirtualAlloc(reinterpret_cast<void*>(addr + static_cast<uintptr_t>(i) * gran),
			32, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
		if (p)
			return p;
		if (addr > static_cast<uintptr_t>(i) * gran + 0x10000)
		{
			p = VirtualAlloc(reinterpret_cast<void*>(addr - static_cast<uintptr_t>(i) * gran),
				32, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
			if (p)
				return p;
		}
	}
	return nullptr;
}

static void GrenadeSpawn_FreeThunk(void)
{
	if (s_pOriginThunk)
	{
		VirtualFree(s_pOriginThunk, 0, MEM_RELEASE);
		s_pOriginThunk = nullptr;
	}
}

void VGrenadeSpawnOrigin::GetAdr(void) const
{
	LogVarAdr("FireWeaponGrenade::OwnerPosCall", s_ownerPosCall.RCast<void*>());
}

void VGrenadeSpawnOrigin::GetFun(void) const
{
	const CMemory site = Module_FindPattern(g_GameDll,
		"48 8B 07 48 8D 55 ?? 48 8B 9E E0 27 00 00 48 8B CF ?? ?? ?? ?? ?? ?? F3 0F 10 86 08 1C 00 00"); // +0x11 is the patch site
	if (!site)
	{
		Warning(eDLL_T::SERVER, "[GRENADE-SPAWN] FireWeaponGrenade owner-position call unresolved -- remote grenade spawns stay swept to the owner\n");
		return;
	}

	s_ownerPosCall = site.Offset(GSO_CALL_OFFSET);
	if (memcmp(s_ownerPosCall.RCast<const void*>(), GSO_CALL_BYTES, sizeof(GSO_CALL_BYTES)) != 0
		&& memcmp(s_ownerPosCall.RCast<const void*>(), GSO_PATCH_BYTES, sizeof(GSO_PATCH_BYTES)) != 0)
	{
		Warning(eDLL_T::SERVER, "[GRENADE-SPAWN] unexpected bytes at the owner-position call -- patch skipped\n");
		s_ownerPosCall = CMemory();
	}
}

void VGrenadeSpawnOrigin::Detour(const bool bAttach) const
{
	if (!s_ownerPosCall)
		return;

	if (bAttach)
	{
		if (!bridge_grenade_spawn_at_pos.GetBool())
			return;

		s_pOriginThunk = GrenadeSpawn_AllocThunk(s_ownerPosCall.RCast<void*>());
		if (!s_pOriginThunk)
		{
			Warning(eDLL_T::SERVER, "[GRENADE-SPAWN] origin sanitizer thunk not allocated -- remote grenade spawns stay swept to the owner\n");
			return;
		}

		uint8_t* const pThunk = static_cast<uint8_t*>(s_pOriginThunk);
		pThunk[0] = 0x4D;
		pThunk[1] = 0x89;
		pThunk[2] = 0xE0; // r12 is the requested spawn origin pointer
		pThunk[3] = 0x48;
		pThunk[4] = 0xB8;
		const uintptr_t fn = reinterpret_cast<uintptr_t>(&GrenadeSpawn_SelectOrigin);
		memcpy(pThunk + 5, &fn, sizeof(fn));
		pThunk[13] = 0xFF;
		pThunk[14] = 0xE0;

		DWORD nOldProt = 0;
		if (!VirtualProtect(s_pOriginThunk, 32, PAGE_EXECUTE_READ, &nOldProt))
			Warning(eDLL_T::SERVER, "[GRENADE-SPAWN] origin sanitizer thunk left writable\n");

		const intptr_t rel = reinterpret_cast<intptr_t>(s_pOriginThunk)
			- static_cast<intptr_t>(s_ownerPosCall.GetPtr() + 5);
		if (rel < INT32_MIN || rel > INT32_MAX)
		{
			Warning(eDLL_T::SERVER, "[GRENADE-SPAWN] origin sanitizer out of relative-call range -- remote grenade spawns stay swept to the owner\n");
			GrenadeSpawn_FreeThunk();
			return;
		}

		vector<uint8_t> callBytes(6);
		callBytes[0] = 0xE8;
		const int32_t rel32 = static_cast<int32_t>(rel);
		memcpy(&callBytes[1], &rel32, sizeof(rel32));
		callBytes[5] = 0x90;
		s_ownerPosCall.Patch(callBytes);
		Msg(eDLL_T::SERVER, "[GRENADE-SPAWN] FireWeaponGrenade creates projectiles at the requested position\n");
	}
	else
	{
		s_ownerPosCall.Patch(vector<uint8_t>(GSO_CALL_BYTES, GSO_CALL_BYTES + sizeof(GSO_CALL_BYTES)));
		GrenadeSpawn_FreeThunk();
	}
}
