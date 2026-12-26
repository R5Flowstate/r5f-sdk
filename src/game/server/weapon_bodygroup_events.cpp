//=============================================================================//
//
// Purpose: weapon bodygroup anim events also reach the weapon's viewmodel.
//
// The client applies an enable/disable/set bodygroup event to the weapon and
// then to its viewmodel, and predicts the viewmodel's m_nBody from that. The
// dedi's animating event handler applies it to the weapon only, so the
// networked viewmodel body never changes and overrides the client's (the
// Octane stim syringe is its "Base" bodygroup). The same event is replayed
// on the viewmodel when it shows the weapon's model.
//
// Event record: id at +0 (resolved id at +2 when the named flag 0x400 is
// set), options at +8, type flags at +0x18. Ids 69-71 are the bodygroup set.
//
//=============================================================================//
#include "core/stdafx.h"
#include "game/shared/dt_extend.h"
#include "weapon_custom_activity.h"
#include "weapon_bodygroup_events.h"

static constexpr ptrdiff_t ANIM_OFF_MODELINDEX = 222; // int16 m_nModelIndex
static constexpr ptrdiff_t ANIM_OFF_BODY = 2868;      // m_nBody
static constexpr ptrdiff_t ANIM_OFF_EDICT = 88;       // int16 edict index
static constexpr int EVENT_BODYGROUP_FIRST = 69;
static constexpr int EVENT_BODYGROUP_LAST = 71;
static constexpr long MAX_LOGGED = 16;

static void (__fastcall* v_AnimatingHandleEvent)(void* pEnt, const void* pEvent, unsigned int a3) = nullptr;
static volatile long s_nLogged = 0;

template <typename T>
static T WeaponBodygroup_Read(const void* pEnt, const ptrdiff_t nOffset)
{
	return *reinterpret_cast<const T*>(static_cast<const uint8_t*>(pEnt) + nOffset);
}

static void __fastcall Hook_AnimatingHandleEvent(void* pEnt, const void* pEvent, unsigned int a3)
{
	v_AnimatingHandleEvent(pEnt, pEvent, a3);
	if (!pEnt || !pEvent)
		return;

	const uint8_t* const pEv = static_cast<const uint8_t*>(pEvent);
	const int nType = *reinterpret_cast<const int*>(pEv + 0x18);
	const int nId = (nType & 0x400) ? *reinterpret_cast<const uint16_t*>(pEv + 2) : *reinterpret_cast<const int*>(pEv);
	if (nId < EVENT_BODYGROUP_FIRST || nId > EVENT_BODYGROUP_LAST)
		return;
	if (!DTExtend_EntityHasSendTable(pEnt, "DT_WeaponX"))
		return;

	void* const pViewmodel = WeaponCustomAct_GetViewmodel(pEnt);
	if (!pViewmodel || pViewmodel == pEnt)
		return;

	const bool bSameModel = WeaponBodygroup_Read<int16_t>(pViewmodel, ANIM_OFF_MODELINDEX)
		== WeaponBodygroup_Read<int16_t>(pEnt, ANIM_OFF_MODELINDEX);
	const int nBefore = WeaponBodygroup_Read<int>(pViewmodel, ANIM_OFF_BODY);
	if (bSameModel)
		v_AnimatingHandleEvent(pViewmodel, pEvent, a3);

	if (_InterlockedIncrement(&s_nLogged) <= MAX_LOGGED)
	{
		const char* const pszOptions = *reinterpret_cast<const char* const*>(pEv + 8);
		Msg(eDLL_T::SERVER, "[BODYGROUP-SV] event %d '%.32s' weapon #%d body %d -> viewmodel #%d body %d -> %d%s\n",
			nId, pszOptions ? pszOptions : "",
			WeaponBodygroup_Read<int16_t>(pEnt, ANIM_OFF_EDICT), WeaponBodygroup_Read<int>(pEnt, ANIM_OFF_BODY),
			WeaponBodygroup_Read<int16_t>(pViewmodel, ANIM_OFF_EDICT), nBefore,
			WeaponBodygroup_Read<int>(pViewmodel, ANIM_OFF_BODY),
			bSameModel ? "" : " (viewmodel on another model, skipped)");
	}
}

void VWeaponBodygroupEvents::GetAdr(void) const
{
	LogFunAdr("CBaseAnimating::HandleAnimEvent", v_AnimatingHandleEvent);
}

void VWeaponBodygroupEvents::GetFun(void) const
{
	// Prologue through the event type read (+0x18). Unique.
	Module_FindPattern(g_GameDll,
		"40 55 53 57 41 56 48 8D AC 24 88 FE FF FF 48 81 EC 78 02 00 00 "
		"44 8B 4A 18 41 8B F8 4C 8B F2 48 8B D9")
		.GetPtr(v_AnimatingHandleEvent);
}

void VWeaponBodygroupEvents::Detour(const bool bAttach) const
{
	if (!v_AnimatingHandleEvent)
	{
		if (bAttach)
			Warning(eDLL_T::SERVER, "[BODYGROUP-SV] anim event pattern unresolved -- weapon bodygroups stay off the viewmodel\n");
		return;
	}
	DetourSetup(&v_AnimatingHandleEvent, &Hook_AnimatingHandleEvent, bAttach);
}
