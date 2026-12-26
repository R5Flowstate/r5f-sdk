//=============================================================================//
//
// Purpose: Registry of server-driven bot players (autoplayers).
//
// Slots are keyed by entity handle so a client that reuses a slot after a
// disconnect is never reported as the previous bot.
//
//=============================================================================//
#include "core/stdafx.h"
#include "tier0/dbg.h"
#include "common/protocol.h"
#include "game/server/player.h"
#include "game/server/util_server.h"
#include "engine/server/server.h"
#include "engine/client/client.h"
#include "game/shared/sdk_entity_state.h"
#include "bot_brain.h"
#include "bot_difficulty.h"
#include "bot_manager.h"

static SDKEntityHandle s_autoPlayerHandle[MAX_PLAYERS];

static int BotManager_SlotOf(const void* pEntity)
{
	if (!pEntity)
		return -1;

	const CPlayer* const pPlayer = reinterpret_cast<const CPlayer*>(pEntity);
	const int nEdict = static_cast<int>(pPlayer->GetEdict());
	if (UTIL_PlayerByIndex(nEdict) != pEntity)
		return -1;

	const int nSlot = nEdict - 1;
	if (nSlot < 0 || nSlot >= MAX_PLAYERS)
		return -1;
	return nSlot;
}

static bool BotManager_IsFakeClientSlot(const int nSlot)
{
	const CClient* const pClient = g_pServer->GetClient(nSlot);
	return pClient && pClient->IsConnected() && pClient->IsFakeClient();
}

bool BotManager_IsAutoPlayer(const void* pEntity)
{
	const int nSlot = BotManager_SlotOf(pEntity);
	if (nSlot < 0 || !s_autoPlayerHandle[nSlot].IsValid())
		return false;
	if (s_autoPlayerHandle[nSlot] != SDKEntityState_GetHandle(pEntity))
		return false;
	return BotManager_IsFakeClientSlot(nSlot);
}

int BotManager_GetAutoPlayerCount(void)
{
	int nCount = 0;
	for (int i = 0; i < MAX_PLAYERS; ++i)
	{
		if (!s_autoPlayerHandle[i].IsValid())
			continue;
		void* const pEnt = UTIL_PlayerByIndex(i + 1);
		if (pEnt && BotManager_IsAutoPlayer(pEnt))
			nCount++;
	}
	return nCount;
}

bool BotManager_IsAutoPlayerSlot(const int nSlot)
{
	return nSlot >= 0 && nSlot < MAX_PLAYERS && s_autoPlayerHandle[nSlot].IsValid();
}

bool BotManager_SetAutoPlayer(CPlayer* pPlayer, const bool bAutoPlayer)
{
	const int nSlot = BotManager_SlotOf(pPlayer);
	if (nSlot < 0)
		return false;

	if (!bAutoPlayer)
	{
		const bool bWasBot = s_autoPlayerHandle[nSlot].IsValid();
		s_autoPlayerHandle[nSlot] = SDKEntityHandle();
		BotBrain_Reset(nSlot);
		if (bWasBot)
			BotDifficulty_NotifyDespawned();
		Msg(eDLL_T::SERVER, "[BOT-SPAWN] off slot=%d name=%s team=%d\n",
			nSlot, pPlayer->GetNetName(), pPlayer->GetTeamNum());
		return true;
	}

	if (!BotManager_IsFakeClientSlot(nSlot))
		return false;

	const bool bWasBot = s_autoPlayerHandle[nSlot].IsValid();
	s_autoPlayerHandle[nSlot] = SDKEntityState_GetHandle(pPlayer);
	if (!s_autoPlayerHandle[nSlot].IsValid())
		return false;

	BotBrain_Reset(nSlot);
	if (!bWasBot)
		BotDifficulty_NotifySpawned();
	Msg(eDLL_T::SERVER, "[BOT-SPAWN] on slot=%d name=%s team=%d\n",
		nSlot, pPlayer->GetNetName(), pPlayer->GetTeamNum());
	return true;
}

void BotManager_Think(void)
{
	BotDifficulty_Think();

	// Start after the last bot that got a strategic think: walking from slot 0
	// every frame gave the per-frame script budget to the low slots only, and
	// with 60 bots the high ones never thought (squads stayed in the ship).
	const int nStart = BotBrain_NextStartSlot();
	for (int k = 0; k < MAX_PLAYERS; ++k)
	{
		const int i = (nStart + k) % MAX_PLAYERS;
		if (!s_autoPlayerHandle[i].IsValid())
			continue;

		void* const pEnt = UTIL_PlayerByIndex(i + 1);
		if (!pEnt || !BotManager_IsAutoPlayer(pEnt))
			continue;

		BotBrain_Think(reinterpret_cast<CPlayer*>(pEnt));
	}
}

void BotManager_LevelShutdown(void)
{
	for (int i = 0; i < MAX_PLAYERS; ++i)
		s_autoPlayerHandle[i] = SDKEntityHandle();
	BotBrain_ResetAll();
	BotDifficulty_Shutdown();
}
