//=============================================================================//
//
// Purpose: weapon animation events the dedi's event list lacks. See
// weapon_anim_event_ext.h.
//
//=============================================================================//
#include "core/stdafx.h"
#include "vscript/languages/squirrel_re/include/sqvm.h"
#include "vscript/languages/squirrel_re/vsquirrel.h"
#include "vscript/languages/squirrel_re/include/squirrel.h"
#include "game/shared/vscript_gamedll_defs.h"
#include "game/shared/sdk_entity_state.h"
#include "game/server/baseentity.h"
#include "game/server/weapon_kv_s21_ext.h"
#include "game/server/weapon_anim_event_ext.h"
#include "game/shared/activity_s3_to_s21.h"
#include "pred_watch.h"

static constexpr int WEAPON_NAME_OFFSET = 0x15B0;  // m_weaponName[65]
static constexpr int WEAPON_OWNER_OFFSET = 0x11F0; // owner ehandle
static constexpr int ANIM_EVENT_TYPE_WEAPON = 0x11; // server + client, as the stock weapon events

static constexpr const char* ACTIVATE_GLIDE_EVENT = "AE_WPN_ACTIVATE_GLIDE";
static constexpr int ACTIVATE_GLIDE_FIRST_ID = 0x8F; // first id past the stock list

static ConVar bridge_anim_event_ext_trace("bridge_anim_event_ext_trace", "0", FCVAR_DEVELOPMENTONLY,
	"[ANIMEVENT-EXT] Log every extended weapon animation event.");

static ConVar bridge_pred_ae_s30_parity("bridge_pred_ae_s30_parity", "1", FCVAR_RELEASE,
	"Record the S30 client's extra predicted animation events (cooldown/charge/hide/VM layer) so m_predictedAnimEvent* match. 0 = stock dedi set.");

static void (__fastcall* v_EventList_RegisterStock)(void) = nullptr;
static char (__fastcall* v_EventList_Register)(const char* pszName, int nId, int nType) = nullptr;
static char (__fastcall* v_WeaponEventIsPredicted)(int nEventId) = nullptr;
static int (__fastcall* v_EventList_FindName)(void* pDict, const char* pszName) = nullptr;
static void (__fastcall* v_SetupPredictedAnimEvents)(__int64 holder, __int64 target, int nSeq, float flRate) = nullptr;
static void* s_pEventNameDict = nullptr;
static uint8_t** s_ppEventEntries = nullptr; // 12-byte { int id; int type; ... } rows, parallel to the name dict

static int s_nActivateGlideId = -1;

// Events the S30 client records as predicted that the stock dedi set does not. The
// client counts them into m_predictedAnimEvent*, so the dedi must record the same
// ones or every sequence carrying one ships a shorter list. Recording only: the
// dedi's own dispatch of these ids is unchanged.
static const char* const s_pszS30PredictedOnly[] = {
	"AE_WPN_COOLDOWN_COMPLETE",
	"AE_WPN_FULLY_CHARGED",
	"AE_WPN_ENERGIZED",
	"AE_WPN_SCALE_EMISSIVE",
	"AE_WPN_HIDE",
	"AE_WPN_UNHIDE",
	"AE_VM_EVENT_LAYER_DISABLE",
	"AE_VM_EVENT_LAYER_ENABLE",
	"AE_VM_AUTOSEQ_DISABLE",
	"AE_VM_AUTOSEQ_ENABLE",
	"AE_MP_DISABLE_GESTURE_MELEE",
};
static constexpr int kNumS30PredictedOnly = sizeof(s_pszS30PredictedOnly) / sizeof(s_pszS30PredictedOnly[0]);
static int s_nS30PredictedOnlyIds[kNumS30PredictedOnly];
static bool s_bS30PredictedOnlyResolved = false;
static thread_local int s_nSetupDepth = 0;
static volatile LONG s_nParityAccepts = 0;

static int EventList_IdForName(const char* pszName)
{
	if (!v_EventList_FindName || !s_pEventNameDict || !s_ppEventEntries || !*s_ppEventEntries)
		return -1;
	const int idx = v_EventList_FindName(s_pEventNameDict, pszName);
	if (idx < 0)
		return -1;
	return *reinterpret_cast<const int*>(*s_ppEventEntries + 12LL * idx);
}

static int EventList_RegisterAtFreeId(const char* pszName)
{
	const int nExisting = EventList_IdForName(pszName);
	if (nExisting >= 0)
		return nExisting;
	for (int id = ACTIVATE_GLIDE_FIRST_ID; id < ACTIVATE_GLIDE_FIRST_ID + 64; ++id)
	{
		if (v_EventList_Register(pszName, id, ANIM_EVENT_TYPE_WEAPON))
			return id;
	}
	return -1;
}

static void EventList_ResolveS30PredictedOnly(void)
{
	int nResolved = 0;
	for (int i = 0; i < kNumS30PredictedOnly; ++i)
	{
		s_nS30PredictedOnlyIds[i] = (v_EventList_Register && v_EventList_FindName)
			? EventList_RegisterAtFreeId(s_pszS30PredictedOnly[i]) : -1;
		if (s_nS30PredictedOnlyIds[i] >= 0)
			++nResolved;
		else
			Warning(eDLL_T::SERVER, "[PRED-AE] %s unresolved -- not recorded as predicted\n", s_pszS30PredictedOnly[i]);
	}
	s_bS30PredictedOnlyResolved = true;
	Msg(eDLL_T::SERVER, "[PRED-AE] %d/%d S30 predicted-only events resolved\n", nResolved, kNumS30PredictedOnly);
}

static int S30PredictedOnlyIndex(int nEventId)
{
	if (nEventId < 0 || !s_bS30PredictedOnlyResolved)
		return -1;
	for (int i = 0; i < kNumS30PredictedOnly; ++i)
	{
		if (s_nS30PredictedOnlyIds[i] == nEventId)
			return i;
	}
	return -1;
}

static void EventList_RegisterExtended(void)
{
	if (!v_EventList_Register || s_nActivateGlideId >= 0)
		return;

	for (int id = ACTIVATE_GLIDE_FIRST_ID; id < ACTIVATE_GLIDE_FIRST_ID + 64; ++id)
	{
		if (v_EventList_Register(ACTIVATE_GLIDE_EVENT, id, ANIM_EVENT_TYPE_WEAPON))
		{
			s_nActivateGlideId = id;
			break;
		}
	}
	if (s_nActivateGlideId >= 0)
		Msg(eDLL_T::SERVER, "[ANIMEVENT-EXT] %s registered as %d\n", ACTIVATE_GLIDE_EVENT, s_nActivateGlideId);
	else
		Warning(eDLL_T::SERVER, "[ANIMEVENT-EXT] %s not registered -- glide waits for no event\n", ACTIVATE_GLIDE_EVENT);
}

// Capture and dispatch only keep weapon events this set accepts; the stock set is a
// fixed id switch, so an id we registered past it would be dropped before the handler.
static char WeaponEventIsPredicted_Resolve(int nEventId)
{
	if (nEventId >= 0 && nEventId == s_nActivateGlideId)
		return 1;
	if (s_nSetupDepth > 0)
	{
		const int iParity = S30PredictedOnlyIndex(nEventId);
		if (iParity >= 0 && bridge_pred_ae_s30_parity.GetBool() && Bridge_ClientIsS30())
		{
			const LONG n = InterlockedIncrement(&s_nParityAccepts);
			if (n <= 16 || (n & 1023) == 0)
				Msg(eDLL_T::SERVER, "[PRED-AE] record %s (id %d) as predicted (#%ld)\n",
					s_pszS30PredictedOnly[iParity], nEventId, n);
			return 1;
		}
	}
	return v_WeaponEventIsPredicted(nEventId);
}

static int s_nSetupSeq = -1;
static int s_nSetupEventIndex = 0;

static char __fastcall Hook_WeaponEventIsPredicted(int nEventId)
{
	const char bPredicted = WeaponEventIsPredicted_Resolve(nEventId);
	if (s_nSetupDepth > 0)
	{
		const int nIndex = s_nSetupEventIndex++;
		if (PredWatch_ShouldLog())
			Msg(eDLL_T::SERVER, "[PRED-AE-EVT] seq=%d idx=%d id=%d predicted=%d\n", s_nSetupSeq, nIndex, nEventId, bPredicted ? 1 : 0);
	}
	return bPredicted;
}

static void __fastcall Hook_SetupPredictedAnimEvents(__int64 holder, __int64 target, int nSeq, float flRate)
{
	s_nSetupSeq = nSeq;
	s_nSetupEventIndex = 0;
	if (holder == target && PredWatch_ShouldLog())
	{
		const uint8_t* const pLayerGate = reinterpret_cast<const uint8_t*>(holder + 0x13B5);
		Msg(eDLL_T::SERVER, "[PRED-AE-PLR] seq=%d layers %d %d %d\n", nSeq, pLayerGate[0], pLayerGate[1], pLayerGate[2]);
	}
	++s_nSetupDepth;
	v_SetupPredictedAnimEvents(holder, target, nSeq, flRate);
	--s_nSetupDepth;
}

static void __fastcall Hook_EventList_RegisterStock(void)
{
	v_EventList_RegisterStock();
	s_nActivateGlideId = -1;
	EventList_RegisterExtended();
	EventList_ResolveS30PredictedOnly();
}

// Calls the weapon's script callback named by the weapon file key, as (weapon, player).
static void WeaponAnimEventExt_CallScript(void* pWeapon, const char* pszKeyName, const std::string& strFunc)
{
	const char* const pszWeapon = reinterpret_cast<const char*>(static_cast<uint8_t*>(pWeapon) + WEAPON_NAME_OFFSET);
	if (strFunc.empty() || !g_pServerScript)
	{
		static bool s_bWarned = false;
		if (!s_bWarned)
		{
			s_bWarned = true;
			Warning(eDLL_T::SERVER, "[ANIMEVENT-EXT] '%.64s' has no %s callback\n", pszWeapon, pszKeyName);
		}
		return;
	}

	const uint32_t ownerEh = *reinterpret_cast<const uint32_t*>(static_cast<uint8_t*>(pWeapon) + WEAPON_OWNER_OFFSET);
	void* const pOwner = SDKEntityState_Resolve(SDKEntityHandle(ownerEh), ESide::Server);
	if (!pOwner)
		return;

	const HSCRIPT hFunc = g_pServerScript->FindFunction(strFunc.c_str(), nullptr, nullptr);
	if (!hFunc)
	{
		Warning(eDLL_T::SERVER, "[ANIMEVENT-EXT] %s '%s' not found in the server VM\n", pszKeyName, strFunc.c_str());
		return;
	}

	const HSCRIPT hWeapon = reinterpret_cast<CBaseEntity*>(pWeapon)->GetScriptInstance();
	const HSCRIPT hOwner = reinterpret_cast<CBaseEntity*>(pOwner)->GetScriptInstance();
	if (!hWeapon || !hOwner)
		return;

	ScriptVariant_t args[2];
	args[0] = hWeapon;
	args[1] = hOwner;
	if (g_pServerScript->ExecuteFunction(hFunc, args, 2, nullptr, nullptr) == SCRIPT_ERROR)
		Warning(eDLL_T::SERVER, "[ANIMEVENT-EXT] %s SCRIPT_ERROR weapon '%.64s'\n", strFunc.c_str(), pszWeapon);
}

bool WeaponAnimEventExt_Handle(void* pWeapon, int nEventId)
{
	if (!pWeapon || nEventId < 0 || nEventId != s_nActivateGlideId)
		return false;

	const char* const pszWeapon = reinterpret_cast<const char*>(static_cast<uint8_t*>(pWeapon) + WEAPON_NAME_OFFSET);
	const WeaponKVS21Ext_t& ext = WeaponKVS21Ext_Get(pszWeapon);

	static bool s_bFirst = true;
	if (s_bFirst || bridge_anim_event_ext_trace.GetBool())
	{
		s_bFirst = false;
		Msg(eDLL_T::SERVER, "[ANIMEVENT-EXT] %s on '%.64s' -> '%s'\n",
			ACTIVATE_GLIDE_EVENT, pszWeapon, ext.strOnActivateGlideAnimEvent.c_str());
	}

	WeaponAnimEventExt_CallScript(pWeapon, "OnActivateGlideAnimEvent", ext.strOnActivateGlideAnimEvent);
	return true;
}

void VWeaponAnimEventExt::GetAdr(void) const
{
	LogFunAdr("EventList_RegisterStock", v_EventList_RegisterStock);
	LogFunAdr("EventList_Register", v_EventList_Register);
	LogFunAdr("WeaponEventIsPredicted", v_WeaponEventIsPredicted);
	LogFunAdr("EventList_FindName", v_EventList_FindName);
	LogFunAdr("SetupPredictedAnimEvents", v_SetupPredictedAnimEvents);
}

void VWeaponAnimEventExt::GetFun(void) const
{
	// Game DLL init: reset the max event id, then register the stock list. The
	// registrar has a byte-identical client half; this call site is the server's.
	const CMemory call = Module_FindPattern(g_GameDll,
		"89 3D ?? ?? ?? ?? E8 ?? ?? ?? ?? 48 8D 35 ?? ?? ?? ?? 41 BF 00 00 01 00");
	if (!call)
	{
		Warning(eDLL_T::SERVER, "[ANIMEVENT-EXT] event list init not found -- extended weapon events stay unknown\n");
		return;
	}
	CMemory stock = call.Offset(0x6).FollowNearCall();
	stock.GetPtr(v_EventList_RegisterStock);

	// The stock list's first registration: xor edx, edx; lea rcx, "AE_EMPTY"; lea r8d, [rdx+1]; call.
	stock.Offset(0x11).FollowNearCall().GetPtr(v_EventList_Register);

	// Register opens with `lea rcx, <name dict>; call <find name>; mov r10, <entry rows>`.
	if (v_EventList_Register)
	{
		const CMemory reg(reinterpret_cast<uintptr_t>(v_EventList_Register));
		if (reg.Offset(0x18).CheckOpCodes({ 0x48, 0x8D, 0x0D })
			&& reg.Offset(0x1F).CheckOpCodes({ 0xE8 })
			&& reg.Offset(0x24).CheckOpCodes({ 0x4C, 0x8B, 0x15 }))
		{
			s_pEventNameDict = reg.Offset(0x18).ResolveRelativeAddress(0x3, 0x7).RCast<void*>();
			reg.Offset(0x1F).FollowNearCall().GetPtr(v_EventList_FindName);
			s_ppEventEntries = reg.Offset(0x24).ResolveRelativeAddress(0x3, 0x7).RCast<uint8_t**>();
		}
		else
			Warning(eDLL_T::SERVER, "[PRED-AE] event list layout check failed -- S30 predicted-only events stay unrecorded\n");
	}

	// SetupPredictedAnimEvents(holder, target, seq, rate): clears the holder's list, then
	// records each filtered event of the target's sequence. Unique to the server half.
	Module_FindPattern(g_GameDll,
		"44 89 44 24 18 53 57 41 57 48 81 EC 80 00 00 00 48 8B 01 48 8B DA "
		"0F 29 74 24 ?? 48 8B F9 0F 28 F3 4D 63 F8 FF 90 60 09 00 00")
		.GetPtr(v_SetupPredictedAnimEvents);
	if (!v_SetupPredictedAnimEvents)
		Warning(eDLL_T::SERVER, "[PRED-AE] SetupPredictedAnimEvents not found -- S30 predicted-only events stay unrecorded\n");

	// add ecx, -48h; cmp ecx, 2Bh; ja default; movsxd rax, ecx (switch over ids 72..115)
	Module_FindPattern(g_GameDll, "83 C1 B8 83 F9 2B 77 ?? 48 63 C1").GetPtr(v_WeaponEventIsPredicted);
	if (!v_WeaponEventIsPredicted)
		Warning(eDLL_T::SERVER, "[ANIMEVENT-EXT] predicted weapon event set not found -- %s is dropped before dispatch\n", ACTIVATE_GLIDE_EVENT);
}

void VWeaponAnimEventExt::Detour(const bool bAttach) const
{
	if (v_EventList_RegisterStock && v_EventList_Register)
		DetourSetup(&v_EventList_RegisterStock, &Hook_EventList_RegisterStock, bAttach);
	if (v_WeaponEventIsPredicted)
		DetourSetup(&v_WeaponEventIsPredicted, &Hook_WeaponEventIsPredicted, bAttach);
	if (v_SetupPredictedAnimEvents)
		DetourSetup(&v_SetupPredictedAnimEvents, &Hook_SetupPredictedAnimEvents, bAttach);
}
