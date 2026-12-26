//=============================================================================//
//
// Purpose: One-shot per-slot mod policy check, made as soon as the client's sdk_mods
// arrives so a refused client is dropped before it loads the level.
//
//=============================================================================//
#include "core/stdafx.h"
#include "tier0/dbg.h"
#include "tier0/module.h"
#include "tier1/convar.h"
#include "public/tier0/memaddr.h"
#include "thirdparty/detours/include/detours.h"
#include "mod_policy_gate.h"

#include "engine/host_state.h"
#include "engine/client/client.h"
#include "engine/server/server.h"
#include "engine/server/vengineserver_impl.h"
#include "pluginsystem/modsystem.h"
#include "pluginsystem/engine_mod_manifest.h"
#include "pluginsystem/engine_mod_host.h"

#include <cstring>

static uint8_t s_nPhase[MAX_PLAYERS] = {};
static uint32_t s_nPhaseUserId[MAX_PLAYERS] = {};
static uint16_t s_nEmptyWait[MAX_PLAYERS] = {};

enum
{
	MODPOLICY_PHASE_IDLE = 0,
	MODPOLICY_PHASE_DONE = 1
};

// Host frames to wait for a late sdk_mods userinfo key after SIGNONSTATE_FULL; before that
// a missing key only means it has not arrived yet.
static constexpr uint16_t kModPolicyEmptyRetryMax = 90;

// The server's enabled mods with content on both sides, as comma separated ids across
// the four values in order. "-" is an empty set, "!" a set too large to send. A joining
// client compares its own set before it loads the level.
static ConVar sv_bridge_mods("sv_bridge_mods", "", FCVAR_RELEASE | FCVAR_REPLICATED,
	"Enabled mods with content on both sides (part 1). Written by the server.");
static ConVar sv_bridge_mods2("sv_bridge_mods2", "", FCVAR_RELEASE | FCVAR_REPLICATED,
	"Enabled mods with content on both sides (part 2). Written by the server.");
static ConVar sv_bridge_mods3("sv_bridge_mods3", "", FCVAR_RELEASE | FCVAR_REPLICATED,
	"Enabled mods with content on both sides (part 3). Written by the server.");
static ConVar sv_bridge_mods4("sv_bridge_mods4", "", FCVAR_RELEASE | FCVAR_REPLICATED,
	"Enabled mods with content on both sides (part 4). Written by the server.");

static constexpr int kModSetParts = 4;
// A replicated value travels as a string of at most 256 bytes.
static constexpr size_t kModSetPartMax = 240;
static constexpr int kModSetRefreshFrames = 512;

void ModPolicyGate_ResetAll(void)
{
	memset(s_nPhase, 0, sizeof(s_nPhase));
	memset(s_nPhaseUserId, 0, sizeof(s_nPhaseUserId));
	memset(s_nEmptyWait, 0, sizeof(s_nEmptyWait));
}

static void ModPolicy_PublishModSet(void)
{
	static int s_nFramesLeft = 0;
	if (s_nFramesLeft-- > 0)
		return;
	s_nFramesLeft = kModSetRefreshFrames;

	char szParts[kModSetParts][kModSetPartMax + 1] = {};
	int nPart = 0;
	bool bFits = true;

	if (ModSystem()->IsEnabled())
	{
		ModSystem()->LockModList();
		int nSafety = 0;
		FOR_EACH_VEC(ModSystem()->GetModList(), i)
		{
			if (++nSafety > MAX_MODS_TO_LOAD)
				break;

			const CModSystem::ModInstance_t* const pMod = ModSystem()->GetModList()[i];
			if (!pMod || !pMod->IsEnabled() || pMod->realm != CModSystem::ModInstance_t::MOD_REALM_BOTH)
				continue;

			const char* const pszId = pMod->id.String();
			const size_t nId = pszId ? strlen(pszId) : 0;
			if (!nId || nId > kModSetPartMax)
				continue;

			size_t nUsed = strlen(szParts[nPart]);
			if (nUsed + nId + 1 > kModSetPartMax)
			{
				if (++nPart >= kModSetParts)
				{
					bFits = false;
					break;
				}
				nUsed = 0;
			}

			if (nUsed)
				szParts[nPart][nUsed++] = ',';
			memcpy(szParts[nPart] + nUsed, pszId, nId + 1);
		}
		ModSystem()->UnlockModList();
	}

	if (!bFits)
	{
		static bool s_bWarned = false;
		if (!s_bWarned)
		{
			s_bWarned = true;
			Warning(eDLL_T::SERVER, "[MOD-POLICY] too many mods to announce; clients join without the mod check\n");
		}
		memset(szParts, 0, sizeof(szParts));
		szParts[0][0] = '!';
	}
	else if (!szParts[0][0])
		szParts[0][0] = '-';

	ConVar* const pVars[kModSetParts] = { &sv_bridge_mods, &sv_bridge_mods2, &sv_bridge_mods3, &sv_bridge_mods4 };
	for (int i = 0; i < kModSetParts; ++i)
	{
		if (strcmp(pVars[i]->GetString(), szParts[i]) != 0)
			pVars[i]->SetValue(szParts[i]);
	}
}

static bool ModPolicy_NormalizeId(char* const pszOut, const size_t nOut, const char* const pszIn)
{
	if (!pszOut || nOut < 2)
		return false;

	pszOut[0] = '\0';
	if (!pszIn || !pszIn[0])
		return false;

	size_t n = 0;
	for (; pszIn[n]; ++n)
	{
		if (n + 1 >= nOut)
			return false;

		const char ch = pszIn[n];
		pszOut[n] = (ch == '.') ? '_' : ch;
	}

	pszOut[n] = '\0';
	return true;
}

static bool ModPolicy_IdsEqual(const char* const pszLeft, const char* const pszRight)
{
	char szLeft[33]; // 32-char id cap + NUL
	char szRight[33];
	if (!ModPolicy_NormalizeId(szLeft, sizeof(szLeft), pszLeft))
		return false;
	if (!ModPolicy_NormalizeId(szRight, sizeof(szRight), pszRight))
		return false;

	return V_stricmp(szLeft, szRight) == 0;
}

static bool ModPolicy_IdInList(const CUtlVector<CUtlString>& list, const char* const pszId)
{
	if (!pszId || !pszId[0])
		return false;

	FOR_EACH_VEC(list, i)
	{
		if (ModPolicy_IdsEqual(list[i].String(), pszId))
			return true;
	}

	return false;
}

static bool ModPolicy_IsAttestChar(const char ch)
{
	if ((ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z'))
		return true;
	if (ch >= '0' && ch <= '9')
		return true;

	return ch == '.' || ch == '_' || ch == ',' || ch == '+' || ch == '#' || ch == '-' || ch == ':' || ch == '@';
}

static void ModPolicy_Reject(CClient* const pClient, const int nSlot, const char* const pszReason)
{
	Warning(eDLL_T::SERVER, "[MOD-POLICY] reject slot=%d reason=%s\n", nSlot, pszReason);
	pClient->Disconnect(REP_MARK_BAD, "#SDK_MODS_POLICY");
}

static void ModPolicy_RejectText(CClient* const pClient, const int nSlot, const char* const pszReason, const char* const pszText)
{
	Warning(eDLL_T::SERVER, "[MOD-POLICY] reject slot=%d reason=%s text=%s\n", nSlot, pszReason, pszText);
	pClient->Disconnect(REP_MARK_BAD, "%s", pszText);
}

static void ModPolicy_EngineTokenNames(const CUtlVector<CUtlString>& tokens, char* const out, const size_t cap)
{
	if (!out || !cap)
		return;
	out[0] = 0;
	size_t used = 0;
	FOR_EACH_VEC(tokens, i)
	{
		const char* const tok = tokens[i].String();
		const char* const name = (tok && tok[0] == 'e' && tok[1] == ':') ? tok + 2 : (tok ? tok : "");
		const size_t n = strlen(name);
		if (used && used + 2 < cap)
		{
			out[used++] = ',';
			out[used++] = ' ';
			out[used] = 0;
		}
		if (used + n + 1 >= cap)
			break;
		memcpy(out + used, name, n);
		used += n;
		out[used] = 0;
	}
}

static bool ModPolicy_ServerHasEngineToken(const char* const tok)
{
	if (!tok)
		return false;
	char id[40];
	char sha8[12];
	if (!EngineMod_AttestTokenParts(tok, strlen(tok), id, sizeof(id), sha8, sizeof(sha8)))
		return false;
	if (EngineMods_HasToken(id, sha8))
		return true;
	char serverTokens[64][48];
	const int n = EngineMods_CopyAttestTokens(serverTokens, 64);
	for (int i = 0; i < n; ++i)
	{
		char sid[40];
		char ssha[12];
		if (EngineMod_AttestTokenParts(serverTokens[i], strlen(serverTokens[i]), sid, sizeof(sid), ssha, sizeof(ssha))
			&& strcmp(sid, id) == 0 && _stricmp(ssha, sha8) == 0)
			return true;
	}
	return false;
}

static bool s_bEngineModSeen = false;

bool ModPolicyGate_EngineModSeen(void)
{
	return s_bEngineModSeen;
}

// True when the client was refused.
static bool ModPolicy_CheckEngineMods(CClient* const pClient, const int nSlot, const CUtlVector<CUtlString>& engineTokens)
{
	if (engineTokens.Count() > 0)
	{
		const int nMode = sv_engine_mods.GetInt();
		if (nMode == 0)
		{
			char names[160];
			char text[256];
			ModPolicy_EngineTokenNames(engineTokens, names, sizeof(names));
			_snprintf_s(text, sizeof(text), _TRUNCATE,
				"Engine mods are not allowed here: %s. Turn off Allow engine mods in the launcher and remove them, then join again.",
				names);
			ModPolicy_RejectText(pClient, nSlot, "engine_mods_refused", text);
			return true;
		}
		if (nMode == 1)
		{
			CUtlVector<CUtlString> extra;
			FOR_EACH_VEC(engineTokens, i)
			{
				if (!ModPolicy_ServerHasEngineToken(engineTokens[i].String()))
					extra.AddToTail(engineTokens[i]);
			}
			if (extra.Count() > 0)
			{
				char names[160];
				char text[256];
				ModPolicy_EngineTokenNames(extra, names, sizeof(names));
				_snprintf_s(text, sizeof(text), _TRUNCATE,
					"This server does not run these engine mods: %s. Turn off Allow engine mods in the launcher and remove them, then join again.",
					names);
				ModPolicy_RejectText(pClient, nSlot, "engine_mods_not_allowed", text);
				return true;
			}
		}
	}
	if (engineTokens.Count() > 0)
		s_bEngineModSeen = true;
	return false;
}

// sv_modPolicy 0: only sv_engine_mods applies, and a client that reports nothing stays.
static bool ModPolicy_EvaluateEngineOnly(CClient* const pClient, const int nSlot)
{
	const int nClientIndex = static_cast<int>(pClient->GetHandle());
	const char* const pszRaw = g_pEngineServer && nClientIndex >= 1
		? g_pEngineServer->GetClientConVarValue(nClientIndex, "sdk_mods") : nullptr;
	if (!pszRaw || !pszRaw[0])
		return false;
	CUtlVector<CUtlString> ids;
	CUtlVector<CUtlString> engineTokens;
	bool bTruncated = false;
	if (strnlen(pszRaw, static_cast<size_t>(MOD_ATTESTATION_MAX_LEN) + 1) < MOD_ATTESTATION_MAX_LEN
		&& ModSystem_ParseAttestation(pszRaw, ids, bTruncated, &engineTokens))
		ModPolicy_CheckEngineMods(pClient, nSlot, engineTokens);
	return true;
}

static bool ModPolicy_EvaluateSlot(CClient* const pClient, const int nSlot, const uint16_t nRetry, const bool bActive)
{
	if (!g_pEngineServer)
	{
		if (!bActive || nRetry < kModPolicyEmptyRetryMax)
			return false;

		ModPolicy_Reject(pClient, nSlot, "absent");
		return true;
	}

	const int nClientIndex = static_cast<int>(pClient->GetHandle());
	if (nClientIndex < 1)
	{
		if (!bActive || nRetry < kModPolicyEmptyRetryMax)
			return false;

		ModPolicy_Reject(pClient, nSlot, "absent");
		return true;
	}

	const char* const pszRaw = g_pEngineServer->GetClientConVarValue(nClientIndex, "sdk_mods");
	if (!pszRaw)
	{
		if (!bActive || nRetry < kModPolicyEmptyRetryMax)
			return false;

		ModPolicy_Reject(pClient, nSlot, "absent");
		return true;
	}
	if (!pszRaw[0])
	{
		if (!bActive || nRetry < kModPolicyEmptyRetryMax)
			return false;

		ModPolicy_Reject(pClient, nSlot, "empty");
		return true;
	}

	const size_t nLen = strnlen(pszRaw, static_cast<size_t>(MOD_ATTESTATION_MAX_LEN) + 1);
	if (nLen >= MOD_ATTESTATION_MAX_LEN)
	{
		ModPolicy_Reject(pClient, nSlot, "too_long");
		return true;
	}

	for (size_t i = 0; i < nLen; ++i)
	{
		if (!ModPolicy_IsAttestChar(pszRaw[i]))
		{
			ModPolicy_Reject(pClient, nSlot, "bad_charset");
			return true;
		}
	}

	CUtlVector<CUtlString> ids;
	CUtlVector<CUtlString> engineTokens;
	bool bTruncated = false;
	if (!ModSystem_ParseAttestation(pszRaw, ids, bTruncated, &engineTokens))
	{
		ModPolicy_Reject(pClient, nSlot, "parse");
		return true;
	}

	if (ModPolicy_CheckEngineMods(pClient, nSlot, engineTokens))
		return true;

	CUtlVector<CUtlString> required;
	CUtlVector<CUtlString> allowed;
	ModPolicy_GetEffectiveRequired(required);
	ModPolicy_GetEffectiveAllowed(allowed);

	FOR_EACH_VEC(required, i)
	{
		if (!ModPolicy_IdInList(ids, required[i].String()))
		{
			ModPolicy_Reject(pClient, nSlot, "missing_required");
			return true;
		}
	}

	if (sv_modPolicy.GetInt() == 2 && bTruncated)
	{
		Warning(eDLL_T::SERVER, "[MOD-POLICY] reject slot=%d reason=truncated_allowlist count=%d\n",
			nSlot, ids.Count());
		pClient->Disconnect(REP_MARK_BAD, "#SDK_MODS_POLICY");
		return true;
	}

	if (sv_modPolicy.GetInt() == 2)
	{
		FOR_EACH_VEC(ids, i)
		{
			const char* const pszId = ids[i].String();
			if (ModPolicy_IdInList(required, pszId) || ModPolicy_IdInList(allowed, pszId))
				continue;

			ModPolicy_Reject(pClient, nSlot, "not_allowed");
			return true;
		}
	}

	DevMsg(eDLL_T::SERVER, "[MOD-POLICY] accept slot=%d\n", nSlot);
	return true;
}

void ModPolicyGate_OnFrame(void)
{
	if (!g_pServer)
		return;

	ModPolicy_PublishModSet();

	const int nPolicy = sv_modPolicy.GetInt();
	const int nMax = g_pServer->GetMaxClients();
	const int nSlots = (nMax < MAX_PLAYERS) ? nMax : MAX_PLAYERS;

	for (int i = 0; i < nSlots; ++i)
	{
		CClient* const pClient = g_pServer->GetClient(i);
		if (!pClient || !pClient->IsConnected() || pClient->IsFakeClient())
		{
			s_nPhase[i] = MODPOLICY_PHASE_IDLE;
			s_nPhaseUserId[i] = 0;
			s_nEmptyWait[i] = 0;
			continue;
		}

		if (s_nPhaseUserId[i] != static_cast<uint32_t>(pClient->GetUserID()))
		{
			s_nPhase[i] = MODPOLICY_PHASE_IDLE;
			s_nEmptyWait[i] = 0;
		}

		if (s_nPhase[i] != MODPOLICY_PHASE_IDLE)
			continue;

		if (nPolicy == 0)
		{
			s_nPhaseUserId[i] = static_cast<uint32_t>(pClient->GetUserID());
			if (ModPolicy_EvaluateEngineOnly(pClient, i) || pClient->IsActive())
				s_nPhase[i] = MODPOLICY_PHASE_DONE;
			continue;
		}

		const bool bActive = pClient->IsActive();
		s_nPhaseUserId[i] = static_cast<uint32_t>(pClient->GetUserID());
		if (!ModPolicy_EvaluateSlot(pClient, i, s_nEmptyWait[i], bActive))
		{
			if (bActive)
				++s_nEmptyWait[i];
			continue;
		}

		s_nPhase[i] = MODPOLICY_PHASE_DONE;
		s_nEmptyWait[i] = 0;
	}
}

static void Hook_CHostState_State_GameShutDown(CHostState* thisptr)
{
	ModPolicyGate_ResetAll();
	v_CHostState_State_GameShutDown(thisptr);
}

//-----------------------------------------------------------------------------
void VModPolicyGate::GetFun(void) const
{
	Module_FindPattern(g_GameDll,
		"48 89 5C 24 ?? 57 48 83 EC 20 48 8B D9 E8 ?? ?? ?? ?? 48 8B 0D ?? ?? ?? ??")
		.GetPtr(v_CHostState_State_GameShutDown);

	if (!v_CHostState_State_GameShutDown)
		Warning(eDLL_T::SERVER, "[MOD-POLICY] CHostState::State_GameShutDown pattern unresolved\n");
}

void VModPolicyGate::Detour(const bool bAttach) const
{
	if (v_CHostState_State_GameShutDown)
		DetourSetup(&v_CHostState_State_GameShutDown, &Hook_CHostState_State_GameShutDown, bAttach);
}
