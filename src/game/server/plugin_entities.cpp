#include "core/stdafx.h"
#include "pluginsystem/pluginhost.h"
#include "pluginsystem/modsystem.h"
#include "game/server/plugin_entities.h"
#include "game/server/baseentity.h"
#include "game/server/player.h"
#include "game/server/util_server.h"
#include "game/server/game_globals.h"
#include "game/server/vscript_server.h"
#include "game/server/vscript_server_natives.h"
#include "game/shared/usercmd.h"
#include "game/shared/sdk_entity_state.h"
#include "engine/server/server.h"
#include "engine/client/client.h"
#include "mathlib/mathlib.h"
#include "public/const.h"
#include "common/callback.h"

#include <cmath>
#include <cstdio>
#include <cstring>

static CUserCmd* s_pCmd = NULL;
static int s_nCmdSlot = -1;
static SDKEntityHandle s_hCmdPlayer;
static CPlayer* PlayerSlot(int32_t slot);
static bool UsercmdOk(void);

static int SlotOf(CBaseEntity* pEnt)
{
	if (!pEnt || !pEnt->NetworkProp())
		return -1;
	const int edict = (int)pEnt->GetEdict();
	if (edict < 1)
		return -1;
	const int slot = edict - 1;
	if (slot < 0 || slot >= MAX_PLAYERS)
		return -1;
	return slot;
}

void PluginHost_OnScriptEvent(int eventId, void* pA, void* pB, int32_t value)
{
	CBaseEntity* const pEntityA = reinterpret_cast<CBaseEntity*>(pA);
	CBaseEntity* const pEntityB = reinterpret_cast<CBaseEntity*>(pB);
	switch (eventId)
	{
	case CAFE_EVENT_PLAYER_SPAWNED:
	{
		if (!PluginHost_HasEventCallback(CAFE_CB_PLAYER_SPAWNED))
			return;
		if (!pEntityA || !ServerScript_EntityIsPlayer(pEntityA))
			return;
		const int32_t slot = SlotOf(pEntityA);
		if (slot < 0)
			return;
		PluginHost_Dispatch3(CAFE_CB_PLAYER_SPAWNED, slot, 0, 0);
		break;
	}
	case CAFE_EVENT_PLAYER_KILLED:
	{
		if (!PluginHost_HasEventCallback(CAFE_CB_PLAYER_KILLED))
			return;
		if (!pEntityA || !ServerScript_EntityIsPlayer(pEntityA))
			return;
		const int32_t victimSlot = SlotOf(pEntityA);
		if (victimSlot < 0)
			return;
		int32_t attackerSlot = -1;
		if (pEntityB && ServerScript_EntityIsPlayer(pEntityB))
			attackerSlot = SlotOf(pEntityB);
		PluginHost_Dispatch3(CAFE_CB_PLAYER_KILLED, victimSlot, attackerSlot, 0);
		break;
	}
	case CAFE_EVENT_DAMAGE:
	{
		if (!PluginHost_HasEventCallback(CAFE_CB_DAMAGE))
			return;
		if (!pEntityA)
			return;
		const uint32_t victimRaw = SDKEntityState_GetHandle(pEntityA).Raw();
		if (victimRaw == 0 || victimRaw == INVALID_EHANDLE_INDEX)
			return;
		uint32_t attackerRaw = 0;
		if (pEntityB)
		{
			attackerRaw = SDKEntityState_GetHandle(pEntityB).Raw();
			if (attackerRaw == INVALID_EHANDLE_INDEX)
				attackerRaw = 0;
		}
		PluginHost_Dispatch3(CAFE_CB_DAMAGE, static_cast<int32_t>(victimRaw), static_cast<int32_t>(attackerRaw), value);
		break;
	}
	default:
		break;
	}
}

void PluginHost_OnUserCmd(void* pPlayer, void* pCmd)
{
	if (!pPlayer || !pCmd)
		return;
	if (!ServerScript_EntityIsPlayer(pPlayer))
		return;
	const int slot = SlotOf(reinterpret_cast<CBaseEntity*>(pPlayer));
	if (slot < 0)
		return;
	s_pCmd = reinterpret_cast<CUserCmd*>(pCmd);
	s_nCmdSlot = slot;
	s_hCmdPlayer = SDKEntityState_GetHandle(pPlayer);
	PluginHost_Dispatch(CAFE_CB_USERCMD, slot, 0);
	s_pCmd = NULL;
	s_nCmdSlot = -1;
	s_hCmdPlayer = SDKEntityHandle();
}

static float UsercmdGet(int32_t field)
{
	if (!UsercmdOk())
		return 0.f;
	switch (field)
	{
	case CAFE_CMD_FORWARD:
		return s_pCmd->forwardmove;
	case CAFE_CMD_SIDE:
		return s_pCmd->sidemove;
	case CAFE_CMD_UP:
		return s_pCmd->upmove;
	case CAFE_CMD_PITCH:
		return s_pCmd->viewangles.x;
	case CAFE_CMD_YAW:
		return s_pCmd->viewangles.y;
	case CAFE_CMD_ROLL:
		return s_pCmd->viewangles.z;
	default:
		return 0.f;
	}
}

static int32_t UsercmdSet(int32_t field, float v)
{
	if (!UsercmdOk())
		return CAFE_ERR;
	if (!std::isfinite(v))
		return CAFE_BADARG;
	switch (field)
	{
	case CAFE_CMD_FORWARD:
		s_pCmd->forwardmove = Clamp(v, -1.0e9f, 1.0e9f);
		return CAFE_OK;
	case CAFE_CMD_SIDE:
		s_pCmd->sidemove = Clamp(v, -1.0e9f, 1.0e9f);
		return CAFE_OK;
	case CAFE_CMD_UP:
		s_pCmd->upmove = Clamp(v, -1.0e9f, 1.0e9f);
		return CAFE_OK;
	case CAFE_CMD_PITCH:
		s_pCmd->viewangles.x = AngleNormalize(v);
		return CAFE_OK;
	case CAFE_CMD_YAW:
		s_pCmd->viewangles.y = AngleNormalize(v);
		return CAFE_OK;
	case CAFE_CMD_ROLL:
		s_pCmd->viewangles.z = AngleNormalize(v);
		return CAFE_OK;
	default:
		return CAFE_BADARG;
	}
}

static int32_t UsercmdButtons(void)
{
	if (!UsercmdOk())
		return CAFE_ERR;
	return s_pCmd->buttons;
}

static int32_t UsercmdClear(int32_t mask)
{
	if (!UsercmdOk())
		return CAFE_ERR;
	s_pCmd->buttons &= ~mask;
	return CAFE_OK;
}

static CClient* ClientSlot(int32_t slot, bool* bad)
{
	*bad = false;
	if (!g_pServer)
	{
		*bad = true;
		return NULL;
	}
	int nMax = g_pServer->GetMaxClients();
	if (nMax > MAX_PLAYERS)
		nMax = MAX_PLAYERS;
	if (nMax < 0)
		nMax = 0;
	if (slot < 0 || slot >= nMax)
	{
		*bad = true;
		return NULL;
	}
	return g_pServer->GetClient((int)slot);
}

static int32_t PlayerMax(void)
{
	if (!g_pServer)
		return 0;
	int nMax = g_pServer->GetMaxClients();
	if (nMax < 0)
		return 0;
	if (nMax > MAX_PLAYERS)
		return MAX_PLAYERS;
	return nMax;
}

static int32_t PlayerIsConnected(int32_t slot)
{
	bool bad = false;
	CClient* c = ClientSlot(slot, &bad);
	if (bad)
		return CAFE_BADARG;
	if (!c || !c->IsConnected())
		return 0;
	return 1;
}

static int32_t CopyOut(const char* src, uint32_t srcMax, char* buf, uint32_t cap)
{
	uint32_t n = 0;
	if (src)
	{
		while (n < srcMax && src[n])
			++n;
	}
	if (cap == 0)
		return (int32_t)n;
	if (!buf || cap < n + 1)
		return CAFE_ERR;
	if (n)
		memcpy(buf, src, n);
	buf[n] = 0;
	return (int32_t)n;
}

static int32_t PlayerName(int32_t slot, char* buf, uint32_t cap)
{
	bool bad = false;
	CClient* c = ClientSlot(slot, &bad);
	if (bad)
		return CAFE_BADARG;
	if (!c || !c->IsConnected())
		return CAFE_NOTFOUND;
	return CopyOut(c->GetClientName(), 255, buf, cap);
}

static int32_t PlayerUid(int32_t slot, char* buf, uint32_t cap)
{
	bool bad = false;
	CClient* c = ClientSlot(slot, &bad);
	if (bad)
		return CAFE_BADARG;
	if (!c || !c->IsConnected())
		return CAFE_NOTFOUND;
	char tmp[32];
	sprintf_s(tmp, "%llu", (unsigned long long)c->GetPlatformUserId());
	return CopyOut(tmp, 31, buf, cap);
}

static CPlayer* PlayerSlot(int32_t slot)
{
	bool bad = false;
	CClient* c = ClientSlot(slot, &bad);
	if (bad || !c || !c->IsConnected() || !c->IsActive())
		return NULL;
	const int edict = (int)c->GetHandle();
	if (!gpGlobals || edict < 1 || edict > gpGlobals->maxClients)
		return NULL;
	CPlayer* const p = UTIL_PlayerByIndex(edict);
	if (!p || !ServerScript_EntityIsPlayer(p))
		return NULL;
	return p;
}

static bool UsercmdOk(void)
{
	if (!s_pCmd || s_nCmdSlot < 0)
		return false;
	CPlayer* const pLive = PlayerSlot(s_nCmdSlot);
	if (!pLive)
		return false;
	if (!g_pServer)
		return false;
	const CClient* const pClient = g_pServer->GetClient(s_nCmdSlot);
	if (!pClient || !pClient->IsActive())
		return false;
	if (SDKEntityState_GetHandle(pLive) == s_hCmdPlayer)
		return true;
	if (pClient->IsFakeClient())
		return true;
	Warning(eDLL_T::SERVER, "[PLUGIN] usercmd refused: slot is not the caller\n");
	return false;
}

static uint32_t PlayerEnt(int32_t slot)
{
	CPlayer* p = PlayerSlot(slot);
	if (!p)
		return 0;
	const uint32_t raw = SDKEntityState_GetHandle(p).Raw();
	if (raw == 0 || raw == INVALID_EHANDLE_INDEX)
		return 0;
	return raw;
}

static CBaseEntity* ResolveEnt(uint32_t ent)
{
	if (ent == 0 || ent == INVALID_EHANDLE_INDEX)
		return NULL;
	void* p = SDKEntityState_Resolve(SDKEntityHandle(ent), ESide::Server);
	if (!p)
		return NULL;
	if (SDKEntityState_GetHandle(p).Raw() != ent)
		return NULL;
	return reinterpret_cast<CBaseEntity*>(p);
}

static int32_t EntValid(uint32_t ent)
{
	return ResolveEnt(ent) ? 1 : 0;
}

static int32_t EntHealth(uint32_t ent)
{
	CBaseEntity* pEnt = ResolveEnt(ent);
	if (!pEnt)
		return CAFE_NOTFOUND;
	return pEnt->Diag_Health();
}

static int32_t EntTeam(uint32_t ent)
{
	CBaseEntity* pEnt = ResolveEnt(ent);
	if (!pEnt)
		return CAFE_NOTFOUND;
	return pEnt->Diag_TeamNum();
}

static int32_t EntOrigin(uint32_t ent, float* out, uint32_t outBytes)
{
	if (outBytes != 12)
		return CAFE_BADARG;
	if (!out)
		return CAFE_BADARG;
	CBaseEntity* pEnt = ResolveEnt(ent);
	if (!pEnt)
		return CAFE_NOTFOUND;
	float tmp[3];
	const float* src = NULL;
	if (v_CBaseEntity_GetAbsOrigin)
		src = reinterpret_cast<const float*>(v_CBaseEntity_GetAbsOrigin(pEnt));
	if (src)
	{
		tmp[0] = src[0];
		tmp[1] = src[1];
		tmp[2] = src[2];
	}
	else
	{
		const Vector3D& o = pEnt->Diag_AbsOrigin();
		tmp[0] = o.x;
		tmp[1] = o.y;
		tmp[2] = o.z;
	}
	if (!std::isfinite(tmp[0]) || !std::isfinite(tmp[1]) || !std::isfinite(tmp[2]))
		return CAFE_ERR;
	memcpy(out, tmp, 12);
	return CAFE_OK;
}

static int32_t EntSetHealth(uint32_t ent, int32_t hp)
{
	if (!PluginHost_IsMainThread())
		return CAFE_ERR;
	if (!v_ServerEntity_SetHealth)
		return CAFE_NOTFOUND;
	CBaseEntity* pEnt = ResolveEnt(ent);
	if (!pEnt)
		return CAFE_NOTFOUND;
	if (hp < 1)
		return CAFE_BADARG;
	const int nMax = pEnt->Diag_MaxHealth();
	if (nMax < 1 || hp > nMax)
		return CAFE_BADARG;
	if (pEnt->Diag_LifeState() != 0 || pEnt->Diag_Health() <= 0)
		return CAFE_ERR;
	v_ServerEntity_SetHealth(pEnt, hp);
	return CAFE_OK;
}

static bool CommandFromClient(void)
{
	return !g_nCommandClientIndex || *g_nCommandClientIndex >= 0;
}

static const CafeServerOps s_ops =
{
	UsercmdGet,
	UsercmdSet,
	UsercmdButtons,
	UsercmdClear,
	PlayerMax,
	PlayerIsConnected,
	PlayerName,
	PlayerUid,
	PlayerEnt,
	EntValid,
	EntHealth,
	EntTeam,
	EntOrigin,
	EntSetHealth,
	CommandFromClient
};

static struct CafeServerOpsReg
{
	CafeServerOpsReg(void)
	{
		PluginHost_SetServerOps(&s_ops);
		PluginHost_SetFrameTick(ModSystem_ModDevReloadFrame);
	}
} s_cafeServerOpsReg;
