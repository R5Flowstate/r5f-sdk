//=============================================================================//
//
// Purpose: an undriven zipline rope steps at the 20 Hz think cadence.
//
// The step substeps at a fixed 150 Hz, but the rider pull on the nearest
// nodes, the rider snap and the sleep counter run once per call, so a faster
// tick multiplies them. A driven rope steps from its rider's commands instead.
//
//=============================================================================//
#include "core/stdafx.h"
#include "tier1/cvar.h"
#include "public/edict.h"
#include "game/server/game_globals.h"
#include "zipline_rope_cadence.h"

#include <cmath>

static ConVar bridge_zip_rope_interval("bridge_zip_rope_interval", "0.05", FCVAR_RELEASE,
	"Seconds between steps of a zipline rope that has no exclusive driver, when the server tick is "
	"shorter. 0.05 = the 20 Hz rope; 0 = step every server tick.",
	true, 0.f, true, 0.1f);

static constexpr ptrdiff_t ZIP_OFF_REFEHANDLE   = 0x08;  // uint32 entity handle
static constexpr ptrdiff_t ZIP_OFF_THINKSTAMP   = 0x80;  // float, written with the next think
static constexpr ptrdiff_t ZIP_OFF_REMAIN_UNSIM = 0xD44; // m_ziplinePhysics (0xB10) + m_remainingUnsimulatedTime (+0x234)
static constexpr float     ZIP_PENDING_CAP      = 0.25f;

static char  (*v_Zipline_RopeThink)(void* pZip) = nullptr;
static void* (*v_Zipline_ExclusiveDriver)(void* pZip) = nullptr;
static void  (*v_CBaseEntity_SetNextThink)(void* pEnt, float flTime, const char* pszContext) = nullptr;

struct ZipRopeSlot_t
{
	uint32_t m_hRef;
	float    m_flPending;
};

// Indexed by the handle's entity index; a different serial means a new rope.
static ZipRopeSlot_t s_ropeSlots[0x10000];
static bool s_bAnnounced = false;

static char Hook_Zipline_RopeThink(void* pZip)
{
	const float flStep = bridge_zip_rope_interval.GetFloat();
	if (!pZip || !gpGlobals || !(flStep > 0.f) || gpGlobals->tickInterval + 0.0001f >= flStep
		|| v_Zipline_ExclusiveDriver(pZip))
		return v_Zipline_RopeThink(pZip);

	uint8_t* const p = static_cast<uint8_t*>(pZip);
	const uint32_t hRef = *reinterpret_cast<const uint32_t*>(p + ZIP_OFF_REFEHANDLE);
	if (hRef == 0xFFFFFFFFu)
		return v_Zipline_RopeThink(pZip);

	ZipRopeSlot_t& slot = s_ropeSlots[hRef & 0xFFFF];
	if (slot.m_hRef != hRef)
	{
		slot.m_hRef = hRef;
		slot.m_flPending = 0.f;
	}

	float flDt = gpGlobals->frameTime;
	if (!std::isfinite(flDt) || flDt < 0.f)
		flDt = 0.f;
	slot.m_flPending = fminf(slot.m_flPending + flDt, ZIP_PENDING_CAP);

	if (!s_bAnnounced)
	{
		s_bAnnounced = true;
		Msg(eDLL_T::SERVER, "[ZIP-ROPE] undriven ropes step every %.3f s (tick %.4f s)\n",
			flStep, gpGlobals->tickInterval);
	}

	if (slot.m_flPending + 0.0001f < flStep)
	{
		const float flNow = gpGlobals->curTime;
		v_CBaseEntity_SetNextThink(pZip, flNow, nullptr);
		*reinterpret_cast<float*>(p + ZIP_OFF_THINKSTAMP) = flNow;
		return 1;
	}

	// The step adds this tick's frametime to the rope's leftover itself; prime the rest.
	float* const pRemain = reinterpret_cast<float*>(p + ZIP_OFF_REMAIN_UNSIM);
	const float flBefore = *pRemain;
	const float flPrimed = flBefore + (slot.m_flPending - flDt);
	slot.m_flPending = 0.f;
	*pRemain = flPrimed;

	const char bThink = v_Zipline_RopeThink(pZip);

	// The resting branch publishes without stepping and leaves the leftover alone.
	if (*pRemain == flPrimed)
		*pRemain = flBefore;
	return bThink;
}

void VZiplineRopeCadence::GetAdr(void) const
{
	LogFunAdr("Zipline_RopeThink", v_Zipline_RopeThink);
	LogFunAdr("Zipline_ExclusiveDriver", v_Zipline_ExclusiveDriver);
	LogFunAdr("CBaseEntity::SetNextThink", v_CBaseEntity_SetNextThink);
}

void VZiplineRopeCadence::GetFun(void) const
{
	// Think: driver = call; if none, step = call; if stepped, SetNextThink(curtime) and stamp +0x80.
	const CMemory think = Module_FindPattern(g_GameDll,
		"40 53 48 83 EC 20 48 8B D9 E8 ?? ?? ?? ?? 48 85 C0 75 33 48 8B CB E8 ?? ?? ?? ?? 84 C0 74 27 "
		"48 8B 05 ?? ?? ?? ?? 45 33 C0 48 8B CB F3 0F 10 48 10 E8 ?? ?? ?? ?? 48 8B 05 ?? ?? ?? ?? "
		"8B 48 10 89 8B 80 00 00 00");
	if (!think)
		return;

	think.GetPtr(v_Zipline_RopeThink);
	think.Offset(0x9).FollowNearCall().GetPtr(v_Zipline_ExclusiveDriver);
	think.Offset(0x31).FollowNearCall().GetPtr(v_CBaseEntity_SetNextThink);
}

void VZiplineRopeCadence::Detour(const bool bAttach) const
{
	if (!v_Zipline_RopeThink || !v_Zipline_ExclusiveDriver || !v_CBaseEntity_SetNextThink)
	{
		if (bAttach)
			Warning(eDLL_T::SERVER, "[ZIP-ROPE] rope think not found -- ropes step every server tick\n");
		return;
	}
	DetourSetup(&v_Zipline_RopeThink, &Hook_Zipline_RopeThink, bAttach);
}
