//=============================================================================//
//
// Purpose: bodygroup anim-event probe. See bodygroup_probe_s30.h.
//
// The weapon's own anim-event handler applies enable/disable/set bodygroup
// events ('J', 'K', 'L'): the bodygroup is looked up by name on the weapon
// entity, then written to the weapon and to its viewmodel. The handler skips
// the event unless the weapon is predictable (+1884) or client-only (+1152).
//
//=============================================================================//
#include <windows.h>
#include <cstdint>
#include "thirdparty/detours/include/detours.h"
#include "bodygroup_probe.h"
#include "s30_log.h"
#include "s30_pattern.h"

static const char* const s_pszPatternWeaponEvent =
	"48 89 5C 24 08 48 89 6C 24 10 48 89 74 24 18 57 48 81 EC 20 02 00 00 48 8B F9 49 8B D9 8B CA 41 8B F0 8B EA E8";
static const char* const s_pszPatternFindBodygroup =
	"48 89 5C 24 20 41 56 48 83 EC 20 48 83 B9 00 10 00 00 00 4C 8B F2 48 8B D9 75 18";
static const char* const s_pszPatternViewmodel =
	"48 89 5C 24 08 57 48 83 EC 20 8B 81 00 16 00 00 48 8B D9 83 F8 FF 0F 84 81 00 00 00";

static const uintptr_t kEntPredictable = 1884;
static const uintptr_t kEntClientOnly = 1152;
static const uintptr_t kEntDebugName = 1153;
static const int kMaxLogged = 64;

typedef char (*WeaponEvent_t)(int64_t pWeapon, unsigned int nEvent, char nFlags, char* pszOptions);
typedef int (*FindBodygroup_t)(int64_t pEnt, const char* pszName);
typedef int64_t (*Viewmodel_t)(int64_t pWeapon);

static WeaponEvent_t v_WeaponEvent = nullptr;
static FindBodygroup_t v_FindBodygroup = nullptr;
static Viewmodel_t v_Viewmodel = nullptr;
static volatile LONG s_nLogged = 0;

static char h_WeaponEvent(int64_t pWeapon, unsigned int nEvent, char nFlags, char* pszOptions)
{
	if (pWeapon && (nEvent == 'J' || nEvent == 'K' || nEvent == 'L') && InterlockedIncrement(&s_nLogged) <= kMaxLogged)
	{
		const char* const pszName = pszOptions ? pszOptions : "";
		const int64_t pVm = v_Viewmodel(pWeapon);
		const int nWeaponGroup = v_FindBodygroup(pWeapon, pszName);
		const int nVmGroup = pVm ? v_FindBodygroup(pVm, pszName) : -2;
		const char* const pB = reinterpret_cast<const char*>(pWeapon);
		S30Log("[BODYGROUP-EV] ev '%c' flags %d name '%.32s' weapon %p '%.48s' pred %d clientonly %d group %d | viewmodel %p '%.48s' group %d\n",
			static_cast<char>(nEvent), static_cast<int>(nFlags), pszName, reinterpret_cast<void*>(pWeapon), pB + kEntDebugName,
			pB[kEntPredictable], pB[kEntClientOnly], nWeaponGroup, reinterpret_cast<void*>(pVm),
			pVm ? reinterpret_cast<const char*>(pVm) + kEntDebugName : "", nVmGroup);
	}
	return v_WeaponEvent(pWeapon, nEvent, nFlags, pszOptions);
}

bool S30BodygroupProbe_Install(void)
{
	int nEv = 0, nFind = 0, nVm = 0;
	v_WeaponEvent = reinterpret_cast<WeaponEvent_t>(S30Pattern_FindUnique(s_pszPatternWeaponEvent, &nEv));
	v_FindBodygroup = reinterpret_cast<FindBodygroup_t>(S30Pattern_FindUnique(s_pszPatternFindBodygroup, &nFind));
	v_Viewmodel = reinterpret_cast<Viewmodel_t>(S30Pattern_FindUnique(s_pszPatternViewmodel, &nVm));
	if (!v_WeaponEvent || !v_FindBodygroup || !v_Viewmodel)
	{
		S30Log("[BODYGROUP-EV] unresolved (event %d, find %d, viewmodel %d matches) -- probe off\n", nEv, nFind, nVm);
		v_WeaponEvent = nullptr;
		return false;
	}
	DetourTransactionBegin();
	DetourUpdateThread(GetCurrentThread());
	DetourAttach(&reinterpret_cast<PVOID&>(v_WeaponEvent), h_WeaponEvent);
	const LONG nError = DetourTransactionCommit();
	S30Log("[BODYGROUP-EV] weapon bodygroup events %s\n", nError == NO_ERROR ? "hooked" : "FAILED");
	return nError == NO_ERROR;
}
