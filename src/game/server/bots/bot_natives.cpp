//=============================================================================//
//
// Purpose: AutoPlayer script natives and constants on the server VM.
//
// The game scripts gate their bot hooks on #if AUTO_PLAYER and call these by
// name. Game events the script brain acts on (a jumpmaster boarding, a banner
// box spawning) are queued here and collected by the brain.
//
//=============================================================================//
#include "core/stdafx.h"
#include "tier0/dbg.h"
#include "tier1/cvar.h"
#include "vscript/vscript.h"
#include "vscript/languages/squirrel_re/include/sqvm.h"
#include "game/shared/vscript_gamedll_defs.h"
#include "vscript/languages/squirrel_re/vsquirrel.h"
#include "public/vscript/ivscript.h"
#include "game/server/vscript_server_natives.h"
#include "game/server/player.h"
#include "game/server/util_server.h"
#include "common/protocol.h"
#include "game/server/bot_cmd.h"
#include "game/server/headglitch_detect.h"
#include "game/shared/weapon_script_vars.h"
#include "mathlib/mathlib.h"
#include "bot_manager.h"
#include "bot_brain.h"
#include "bot_combat.h"
#include "bot_aim.h"
#include "bot_abilities.h"
#include "bot_loot.h"
#include "bot_interact.h"
#include "bot_nav.h"
#include "bot_tasks.h"
#include "bot_difficulty.h"
#include "game/shared/sdk_entity_state.h"
#include "bot_natives.h"

static ConVar bot_autoplayer_scripts("bot_autoplayer_scripts", "1", FCVAR_RELEASE,
	"Compile the game scripts' autoplayer hooks (#if AUTO_PLAYER) on the next level load.");

// Read by the script brain: when a human joins a match still waiting for players,
// fill it to this many players (the playlist var ap_fill_players wins when set).
static ConVar bot_fill_players("bot_fill_players", "0", FCVAR_RELEASE,
	"Players the autoplayer brain fills a match to when a human joins during WaitingForPlayers; 0 = off.", true, 0.f, true, 128.f);

// Read by the autoplayer scripts at init; 1 limits bots to the starter legend pool.
static constexpr int BOTEVENT_MAX = 64;
// Most entities one query native hands back.
static constexpr int BOTNATIVE_LIST_MAX = 128;

static bool BotNatives_VectorArg(HSQUIRRELVM v, SQInteger idx, Vector3D& vecOut);

// Players handed over by a game script hook, collected by the script brain.
struct BotEventQueue_s
{
	SDKEntityHandle m_hEnt[BOTEVENT_MAX];
	int             m_nCount;
};

static BotEventQueue_s s_jumpmasters;
static BotEventQueue_s s_bannerOwners;

static void BotNatives_ClearQueue(BotEventQueue_s& q)
{
	for (int i = 0; i < BOTEVENT_MAX; ++i)
		q.m_hEnt[i] = SDKEntityHandle();
	q.m_nCount = 0;
}

static void BotNatives_Queue(BotEventQueue_s& q, void* pEnt)
{
	if (!pEnt || q.m_nCount >= BOTEVENT_MAX)
		return;
	const SDKEntityHandle h = SDKEntityState_GetHandle(pEnt);
	if (!h.IsValid())
		return;
	for (int i = 0; i < q.m_nCount; ++i)
	{
		if (q.m_hEnt[i] == h)
			return;
	}
	q.m_hEnt[q.m_nCount++] = h;
}

static void BotNatives_PushAndClear(HSQUIRRELVM v, BotEventQueue_s& q)
{
	sq_newarray(v, 0);
	for (int i = 0; i < q.m_nCount; ++i)
	{
		void* const pEnt = SDKEntityState_Resolve(q.m_hEnt[i], ESide::Server);
		if (!pEnt || !v_CSquirrelVM_PushEntity_Server)
			continue;
		v_CSquirrelVM_PushEntity_Server(v, pEnt);
		sq_arrayappend(v, -2);
	}
	BotNatives_ClearQueue(q);
}

static CPlayer* BotNatives_AutoPlayer(HSQUIRRELVM v, const SQInteger idx)
{
	void* const pEnt = ServerScript_EntityPtrFromStackIdx(v, idx);
	if (!BotManager_IsAutoPlayer(pEnt))
		return nullptr;
	return reinterpret_cast<CPlayer*>(pEnt);
}

static void BotNatives_PushEntity(HSQUIRRELVM v, void* pEnt)
{
	if (pEnt && v_CSquirrelVM_PushEntity_Server)
		v_CSquirrelVM_PushEntity_Server(v, pEnt);
	else
		sq_pushnull(v);
}

static int BotNatives_SlotOf(const CPlayer* const pPlayer)
{
	return pPlayer ? static_cast<int>(pPlayer->GetEdict()) - 1 : -1;
}

//-----------------------------------------------------------------------------
// Purpose: true when the player is a fake client driven by the bot system
//-----------------------------------------------------------------------------
static SQRESULT ServerScript_AutoPlayer_IsAutoPlayer(HSQUIRRELVM v)
{
	void* const pEnt = ServerScript_EntityPtrFromStackIdx(v, 2);
	sq_pushbool(v, BotManager_IsAutoPlayer(pEnt));
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT ServerScript_AutoPlayer_GetAutoPlayerCount(HSQUIRRELVM v)
{
	sq_pushinteger(v, BotManager_GetAutoPlayerCount());
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT ServerScript_AutoPlayer_GetCurrentTarget(HSQUIRRELVM v)
{
	CPlayer* const pBot = BotNatives_AutoPlayer(v, 2);
	BotNatives_PushEntity(v, pBot ? BotCombat_GetTarget(pBot) : nullptr);
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT ServerScript_AutoPlayer_HasTargetLineOfSight(HSQUIRRELVM v)
{
	CPlayer* const pBot = BotNatives_AutoPlayer(v, 2);
	sq_pushbool(v, pBot && BotCombat_HasTargetLos(pBot));
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT ServerScript_AutoPlayer_IsAimGoodEnough(HSQUIRRELVM v)
{
	CPlayer* const pBot = BotNatives_AutoPlayer(v, 2);
	sq_pushbool(v, pBot && BotCombat_HasTargetLos(pBot)
		&& BotAim_IsAimGoodEnough(static_cast<int>(pBot->GetEdict()) - 1));
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT ServerScript_AutoPlayer_GetLootHandlerStatus(HSQUIRRELVM v)
{
	CPlayer* const pBot = BotNatives_AutoPlayer(v, 2);
	sq_pushinteger(v, pBot ? BotLoot_GetStatus(pBot) : -1);
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static void BotNatives_PushUnvisited(HSQUIRRELVM v, CPlayer* const pBot, const bool bBins, const int nMax)
{
	sq_newarray(v, 0);
	if (!pBot)
		return;
	SDKEntityHandle handles[100];
	const int n = BotLoot_GetUnvisited(pBot, bBins, handles, Min(nMax, 100));
	for (int i = 0; i < n; ++i)
	{
		void* const pEnt = SDKEntityState_Resolve(handles[i], ESide::Server);
		if (!pEnt || !v_CSquirrelVM_PushEntity_Server)
			continue;
		v_CSquirrelVM_PushEntity_Server(v, pEnt);
		sq_arrayappend(v, -2);
	}
}

static SQRESULT ServerScript_AutoPlayer_GetUnvisitedLoot(HSQUIRRELVM v)
{
	BotNatives_PushUnvisited(v, BotNatives_AutoPlayer(v, 2), false, 100);
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT ServerScript_AutoPlayer_GetUnvisitedBins(HSQUIRRELVM v)
{
	BotNatives_PushUnvisited(v, BotNatives_AutoPlayer(v, 2), true, 20);
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

//-----------------------------------------------------------------------------
// Purpose: the whole cache list, nearest first (AutoPlayer_GetAllLoot / Bins).
// The reference build raises a script error on a non-player argument; a native
// error path here logs and returns an empty array, because a script error can
// reach the host.
//-----------------------------------------------------------------------------
static void BotNatives_PushAll(HSQUIRRELVM v, CPlayer* const pBot, const bool bBins, const int nMax)
{
	sq_newarray(v, 0);
	if (!pBot)
	{
		Warning(eDLL_T::SERVER, "[BOT-NATIVE] AutoPlayer_GetAll%s: the argument is not an autoplayer\n",
			bBins ? "Bins" : "Loot");
		return;
	}
	SDKEntityHandle handles[BOTNATIVE_LIST_MAX];
	const int n = BotLoot_GetAll(pBot, bBins, handles, Min(nMax, BOTNATIVE_LIST_MAX));
	for (int i = 0; i < n; ++i)
	{
		void* const pEnt = SDKEntityState_Resolve(handles[i], ESide::Server);
		if (!pEnt || !v_CSquirrelVM_PushEntity_Server)
			continue;
		v_CSquirrelVM_PushEntity_Server(v, pEnt);
		sq_arrayappend(v, -2);
	}
}

static SQRESULT ServerScript_AutoPlayer_GetAllLoot(HSQUIRRELVM v)
{
	BotNatives_PushAll(v, BotNatives_AutoPlayer(v, 2), false, BOTNATIVE_LIST_MAX);
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT ServerScript_AutoPlayer_GetAllBins(HSQUIRRELVM v)
{
	BotNatives_PushAll(v, BotNatives_AutoPlayer(v, 2), true, BOTNATIVE_LIST_MAX);
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT ServerScript_AutoPlayer_GetUnvisitedPOI(HSQUIRRELVM v)
{
	CPlayer* const pBot = BotNatives_AutoPlayer(v, 2);
	sq_newarray(v, 0);
	if (!pBot)
	{
		SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
	}
	SDKEntityHandle handles[BOTNATIVE_LIST_MAX];
	const int n = BotLoot_GetUnvisitedPoi(pBot, handles, BOTNATIVE_LIST_MAX);
	for (int i = 0; i < n; ++i)
	{
		void* const pEnt = SDKEntityState_Resolve(handles[i], ESide::Server);
		if (!pEnt || !v_CSquirrelVM_PushEntity_Server)
			continue;
		v_CSquirrelVM_PushEntity_Server(v, pEnt);
		sq_arrayappend(v, -2);
	}
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT ServerScript_AutoPlayer_GivePrimaryObjective(HSQUIRRELVM v)
{
	CPlayer* const pBot = BotNatives_AutoPlayer(v, 2);
	SQInteger nAction = 0;
	Vector3D vecPos;
	const bool bArgs = BotNatives_VectorArg(v, 4, vecPos);
	if (!SQ_FAILED(sq_getinteger(v, 3, &nAction)) && pBot && bArgs)
		BotBrain_GiveScriptObjective(pBot, static_cast<int>(nAction), vecPos);
	sq_pushbool(v, pBot != nullptr && bArgs);
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT ServerScript_AutoPlayer_EntitiesDidLoad(HSQUIRRELVM v)
{
	BotLoot_CacheEntities();
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT ServerScript_AutoPlayer_GameStatePostmatch(HSQUIRRELVM v)
{
	BotLoot_ClearPool();
	BotLoot_ClearPoiPool();
	Msg(eDLL_T::SERVER, "[BOT-GAME] postmatch: item and point-of-interest caches cleared\n");
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT ServerScript_AutoPlayer_GameStateWinnerDetermined(HSQUIRRELVM v)
{
	BotTasks_SetWinnerDetermined(true);
	Msg(eDLL_T::SERVER, "[BOT-GAME] winner determined: no further objectives\n");
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

// The reference build keeps this state on the autoplayer's own player object and
// clears the secondary objective when the flag rises. Ours records the flag and
// leaves the objectives to the task queue, which the script drives.
static bool s_bShadowZombie[MAX_PLAYERS];

static SQRESULT ServerScript_AutoPlayer_IsPlayerShadowZombieChanged(HSQUIRRELVM v)
{
	void* const pEnt = ServerScript_EntityPtrFromStackIdx(v, 2);
	SQBool bZombie = SQFalse;
	sq_getbool(v, 3, &bZombie);
	if (BotManager_IsAutoPlayer(pEnt))
	{
		const int nSlot = BotNatives_SlotOf(reinterpret_cast<CPlayer*>(pEnt));
		if (nSlot >= 0 && nSlot < MAX_PLAYERS)
		{
			const bool bWas = s_bShadowZombie[nSlot];
			s_bShadowZombie[nSlot] = bZombie != 0;
			if (bWas != s_bShadowZombie[nSlot])
			{
				Msg(eDLL_T::SERVER, "[BOT-GAME] slot=%d shadow zombie %s\n", nSlot,
					s_bShadowZombie[nSlot] ? "on" : "off");
			}
		}
	}
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT ServerScript_AutoPlayer_SetTargetLoot(HSQUIRRELVM v)
{
	CPlayer* const pBot = BotNatives_AutoPlayer(v, 2);
	void* const pLoot = ServerScript_EntityPtrFromStackIdx(v, 3);
	sq_pushbool(v, pBot && pLoot && BotLoot_SetTarget(pBot, reinterpret_cast<CBaseEntity*>(pLoot)));
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT ServerScript_AutoPlayer_GetLootNavigationPosition(HSQUIRRELVM v)
{
	CPlayer* const pBot = BotNatives_AutoPlayer(v, 2);
	Vector3D pos(0.0f, 0.0f, 0.0f);
	if (pBot)
		BotLoot_GetNavPos(pBot, pos);
	const SQVector3D out(pos.x, pos.y, pos.z);
	sq_pushvector(v, &out);
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT ServerScript_AutoPlayer_GetLootAimAtPosition(HSQUIRRELVM v)
{
	CPlayer* const pBot = BotNatives_AutoPlayer(v, 2);
	Vector3D pos(0.0f, 0.0f, 0.0f);
	if (pBot)
		BotLoot_GetAimPos(pBot, pos);
	const SQVector3D out(pos.x, pos.y, pos.z);
	sq_pushvector(v, &out);
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT ServerScript_Bot_ClearLootPool(HSQUIRRELVM v)
{
	BotLoot_ClearPool();
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT ServerScript_Bot_AddLootCandidate(HSQUIRRELVM v)
{
	void* const pEnt = ServerScript_EntityPtrFromStackIdx(v, 2);
	SQBool bBin = SQFalse;
	sq_getbool(v, 3, &bBin);
	if (pEnt)
		BotLoot_AddCandidate(reinterpret_cast<CBaseEntity*>(pEnt), bBin != 0);
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT ServerScript_Bot_ClearTargetLoot(HSQUIRRELVM v)
{
	CPlayer* const pBot = BotNatives_AutoPlayer(v, 2);
	if (pBot)
		BotLoot_ClearTarget(pBot);
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT ServerScript_Bot_ClearPoiPool(HSQUIRRELVM v)
{
	BotLoot_ClearPoiPool();
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT ServerScript_Bot_AddPoiCandidate(HSQUIRRELVM v)
{
	void* const pEnt = ServerScript_EntityPtrFromStackIdx(v, 2);
	if (pEnt)
		BotLoot_AddPoiCandidate(reinterpret_cast<CBaseEntity*>(pEnt));
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT ServerScript_AutoPlayer_JumpmasterPutInPlane(HSQUIRRELVM v)
{
	BotNatives_Queue(s_jumpmasters, ServerScript_EntityPtrFromStackIdx(v, 2));
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT ServerScript_AutoPlayer_RespawnDeathboxSpawned(HSQUIRRELVM v)
{
	BotNatives_Queue(s_bannerOwners, ServerScript_EntityPtrFromStackIdx(v, 2));
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT ServerScript_Bot_GetPendingJumpmasters(HSQUIRRELVM v)
{
	BotNatives_PushAndClear(v, s_jumpmasters);
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT ServerScript_Bot_GetPendingBannerPlayers(HSQUIRRELVM v)
{
	BotNatives_PushAndClear(v, s_bannerOwners);
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static bool BotNatives_ZoneArgs(HSQUIRRELVM v, Vector3D& center, float& radius)
{
	const SQVector3D* pVec = nullptr;
	SQFloat flRadius = 0.0f;
	sq_getvector(v, 2, &pVec);
	sq_getfloat(v, 3, &flRadius);
	if (!pVec || !IsFinite(pVec->x) || !IsFinite(pVec->y) || !IsFinite(pVec->z) || !IsFinite(static_cast<float>(flRadius)))
		return false;
	center.Init(pVec->x, pVec->y, pVec->z);
	radius = static_cast<float>(flRadius);
	return true;
}

static SQRESULT ServerScript_Autoplayer_AddPathExclusionZone(HSQUIRRELVM v)
{
	Vector3D center;
	float radius = 0.0f;
	if (BotNatives_ZoneArgs(v, center, radius))
		BotNav_AddExclusionZone(center, radius);
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT ServerScript_Autoplayer_RemovePathExclusionZone(HSQUIRRELVM v)
{
	Vector3D center;
	float radius = 0.0f;
	if (BotNatives_ZoneArgs(v, center, radius))
		BotNav_RemoveExclusionZone(center, radius);
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT ServerScript_Bot_TraceClear(HSQUIRRELVM v)
{
	const SQVector3D* pA = nullptr;
	const SQVector3D* pB = nullptr;
	sq_getvector(v, 2, &pA);
	sq_getvector(v, 3, &pB);
	bool bClear = false;
	if (pA && pB && IsFinite(pA->x) && IsFinite(pA->y) && IsFinite(pA->z)
		&& IsFinite(pB->x) && IsFinite(pB->y) && IsFinite(pB->z))
	{
		bClear = BotCombat_SightLineClear(Vector3D(pA->x, pA->y, pA->z), Vector3D(pB->x, pB->y, pB->z));
	}
	sq_pushbool(v, bClear);
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT ServerScript_Bot_SetPlayerHealth(HSQUIRRELVM v)
{
	void* const pEnt = ServerScript_EntityPtrFromStackIdx(v, 2);
	SQFloat flFrac = 1.0f;
	sq_getfloat(v, 3, &flFrac);
	CPlayer* const pPlayer = reinterpret_cast<CPlayer*>(pEnt);
	if (pPlayer && UTIL_PlayerByIndex(static_cast<int>(pPlayer->GetEdict())) == pEnt)
		BotCombat_SetPlayerHealth(pPlayer, static_cast<float>(flFrac));
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT ServerScript_Bot_SetArmed(HSQUIRRELVM v)
{
	CPlayer* const pBot = BotNatives_AutoPlayer(v, 2);
	SQBool bArmed = SQTrue;
	sq_getbool(v, 3, &bArmed);
	if (pBot)
		BotCombat_SetArmed(pBot, bArmed != 0);
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT ServerScript_Bot_SetWeaponCharge(HSQUIRRELVM v)
{
	CPlayer* const pBot = BotNatives_AutoPlayer(v, 2);
	SQFloat flCharge = 0.0f;
	sq_getfloat(v, 3, &flCharge);
	if (pBot)
		BotCombat_SetWeaponCharge(pBot, static_cast<float>(flCharge));
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT ServerScript_Bot_SetRing(HSQUIRRELVM v)
{
	Vector3D center;
	float flRadius = 0.0f;
	if (BotNatives_ZoneArgs(v, center, flRadius))
		BotBrain_SetRing(center, flRadius);
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT ServerScript_Bot_SetRoam(HSQUIRRELVM v)
{
	CPlayer* const pBot = BotNatives_AutoPlayer(v, 2);
	SQBool bRoam = SQTrue;
	sq_getbool(v, 3, &bRoam);
	if (pBot)
		BotBrain_SetRoam(pBot, bRoam != 0);
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT ServerScript_Bot_GetSkillProfile(HSQUIRRELVM v)
{
	CPlayer* const pBot = BotNatives_AutoPlayer(v, 2);
	sq_pushstring(v, pBot ? BotCombat_GetProfileName(pBot) : "", -1);
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT ServerScript_Bot_IsInCover(HSQUIRRELVM v)
{
	CPlayer* const pBot = BotNatives_AutoPlayer(v, 2);
	sq_pushbool(v, pBot && BotCombat_IsInCover(pBot));
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT ServerScript_Bot_HoldCover(HSQUIRRELVM v)
{
	CPlayer* const pBot = BotNatives_AutoPlayer(v, 2);
	SQFloat flSeconds = 0.0f;
	sq_getfloat(v, 3, &flSeconds);
	if (pBot)
		BotCombat_HoldCover(pBot, static_cast<float>(flSeconds));
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT ServerScript_Bot_SetAutoPlayer(HSQUIRRELVM v)
{
	void* const pEnt = ServerScript_EntityPtrFromStackIdx(v, 2);
	SQBool bOn = SQFalse;
	sq_getbool(v, 3, &bOn);
	sq_pushbool(v, BotManager_SetAutoPlayer(reinterpret_cast<CPlayer*>(pEnt), bOn != 0));
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT ServerScript_Bot_GoTo(HSQUIRRELVM v)
{
	void* const pEnt = ServerScript_EntityPtrFromStackIdx(v, 2);
	const SQVector3D* pVec = nullptr;
	sq_getvector(v, 3, &pVec);
	if (!BotManager_IsAutoPlayer(pEnt) || !pVec
		|| !IsFinite(pVec->x) || !IsFinite(pVec->y) || !IsFinite(pVec->z))
	{
		sq_pushbool(v, false);
		SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
	}

	sq_pushbool(v, BotBrain_GoTo(reinterpret_cast<CPlayer*>(pEnt),
		Vector3D(pVec->x, pVec->y, pVec->z)));
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT ServerScript_Bot_SetSkill(HSQUIRRELVM v)
{
	void* const pEnt = ServerScript_EntityPtrFromStackIdx(v, 2);
	SQFloat flSkill = 0.0f;
	sq_getfloat(v, 3, &flSkill);
	if (!BotManager_IsAutoPlayer(pEnt) || !IsFinite(static_cast<float>(flSkill)))
	{
		SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
	}

	// The per-autoplayer value is the granular difficulty; setting it switches
	// the controllers off that would otherwise overwrite it.
	BotDifficulty_SetAgent(BotNatives_SlotOf(reinterpret_cast<const CPlayer*>(pEnt)),
		static_cast<float>(flSkill));
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT ServerScript_Bot_NotifyDamaged(HSQUIRRELVM v)
{
	void* const pVictim = ServerScript_EntityPtrFromStackIdx(v, 2);
	void* const pAttacker = ServerScript_EntityPtrFromStackIdx(v, 3);
	if (!BotManager_IsAutoPlayer(pVictim) || !pAttacker)
	{
		SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
	}

	CPlayer* const pAtk = reinterpret_cast<CPlayer*>(pAttacker);
	if (UTIL_PlayerByIndex(static_cast<int>(pAtk->GetEdict())) != pAttacker)
	{
		SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
	}

	BotCombat_NotifyDamaged(reinterpret_cast<CPlayer*>(pVictim), pAtk);
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT ServerScript_Bot_SetGoal(HSQUIRRELVM v)
{
	CPlayer* const pBot = BotNatives_AutoPlayer(v, 2);
	const SQVector3D* pVec = nullptr;
	SQFloat flArrive = 0.0f;
	SQInteger nFlags = 0;
	sq_getvector(v, 3, &pVec);
	sq_getfloat(v, 4, &flArrive);
	sq_getinteger(v, 5, &nFlags);
	if (!pBot || !pVec
		|| !IsFinite(pVec->x) || !IsFinite(pVec->y) || !IsFinite(pVec->z)
		|| !IsFinite(static_cast<float>(flArrive)))
	{
		sq_pushbool(v, false);
		SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
	}

	sq_pushbool(v, BotBrain_SetGoal(pBot, Vector3D(pVec->x, pVec->y, pVec->z),
		static_cast<float>(flArrive), Clamp(static_cast<int>(nFlags), 0, 15)));
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT ServerScript_Bot_ClearGoal(HSQUIRRELVM v)
{
	CPlayer* const pBot = BotNatives_AutoPlayer(v, 2);
	if (pBot)
		BotBrain_ClearGoal(pBot);
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT ServerScript_Bot_GetGoalState(HSQUIRRELVM v)
{
	CPlayer* const pBot = BotNatives_AutoPlayer(v, 2);
	sq_pushinteger(v, pBot ? BotBrain_GetGoalState(pBot) : 0);
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT ServerScript_Bot_LookAt(HSQUIRRELVM v)
{
	CPlayer* const pBot = BotNatives_AutoPlayer(v, 2);
	const SQVector3D* pVec = nullptr;
	SQFloat flSeconds = 0.0f;
	sq_getvector(v, 3, &pVec);
	sq_getfloat(v, 4, &flSeconds);
	if (pBot && pVec
		&& IsFinite(pVec->x) && IsFinite(pVec->y) && IsFinite(pVec->z)
		&& IsFinite(static_cast<float>(flSeconds)))
	{
		BotBrain_LookAt(pBot, Vector3D(pVec->x, pVec->y, pVec->z), static_cast<float>(flSeconds));
	}
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT ServerScript_Bot_HoldButtons(HSQUIRRELVM v)
{
	CPlayer* const pBot = BotNatives_AutoPlayer(v, 2);
	SQInteger nButtons = 0;
	SQFloat flSeconds = 0.0f;
	sq_getinteger(v, 3, &nButtons);
	sq_getfloat(v, 4, &flSeconds);
	if (pBot && IsFinite(static_cast<float>(flSeconds)))
		BotCmd_DriveHoldButtons(pBot, static_cast<int>(nButtons), Clamp(static_cast<float>(flSeconds), 0.0f, 10.0f));
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT ServerScript_Bot_PressButtons(HSQUIRRELVM v)
{
	CPlayer* const pBot = BotNatives_AutoPlayer(v, 2);
	SQInteger nButtons = 0;
	sq_getinteger(v, 3, &nButtons);
	if (pBot)
		BotCmd_DrivePressButtons(pBot, static_cast<int>(nButtons));
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT ServerScript_Bot_SetCombatEnabled(HSQUIRRELVM v)
{
	CPlayer* const pBot = BotNatives_AutoPlayer(v, 2);
	SQBool bOn = SQTrue;
	sq_getbool(v, 3, &bOn);
	if (pBot)
		BotCombat_SetEnabled(pBot, bOn != 0);
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT ServerScript_Bot_IsInCombat(HSQUIRRELVM v)
{
	CPlayer* const pBot = BotNatives_AutoPlayer(v, 2);
	sq_pushbool(v, pBot && BotCombat_IsInCombat(pBot));
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT ServerScript_Bot_GetTargetPos(HSQUIRRELVM v)
{
	CPlayer* const pBot = BotNatives_AutoPlayer(v, 2);
	Vector3D pos;
	pos.Init();
	if (pBot)
		BotCombat_GetTargetPos(pBot, pos);
	const SQVector3D out(pos.x, pos.y, pos.z);
	sq_pushvector(v, &out);
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT ServerScript_Bot_SetWeaponInfo(HSQUIRRELVM v)
{
	CPlayer* const pBot = BotNatives_AutoPlayer(v, 2);
	const SQChar* pszSubClass = nullptr;
	SQFloat flVeryFar = 0.0f;
	SQFloat flNear = 0.0f;
	SQFloat flOptimal = -1.0f;
	SQFloat flMaxEngage = -1.0f;
	SQBool bZoom = SQTrue;
	if (SQ_FAILED(sq_getstring(v, 3, &pszSubClass)) || !pszSubClass)
		pszSubClass = "";
	sq_getfloat(v, 4, &flVeryFar);
	sq_getfloat(v, 5, &flNear);
	sq_getfloat(v, 6, &flOptimal);
	sq_getfloat(v, 7, &flMaxEngage);
	sq_getbool(v, 8, &bZoom);

	char szSubClass[32];
	V_strncpy(szSubClass, pszSubClass, sizeof(szSubClass));
	if (pBot)
	{
		BotCombat_SetWeaponInfo(pBot, szSubClass, static_cast<float>(flVeryFar), static_cast<float>(flNear),
			static_cast<float>(flOptimal), static_cast<float>(flMaxEngage), bZoom != 0);
	}
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT ServerScript_Bot_SetAbilityState(HSQUIRRELVM v)
{
	CPlayer* const pBot = BotNatives_AutoPlayer(v, 2);
	const SQChar* pszLegend = nullptr;
	SQBool bTac = SQFalse;
	SQBool bUlt = SQFalse;
	SQFloat flShield = 0.0f;
	SQFloat flHealth = 0.0f;
	SQBool bSafe = SQTrue;
	SQBool bMateHurt = SQFalse;
	if (SQ_FAILED(sq_getstring(v, 3, &pszLegend)) || !pszLegend)
		pszLegend = "";
	sq_getbool(v, 4, &bTac);
	sq_getbool(v, 5, &bUlt);
	sq_getfloat(v, 6, &flShield);
	sq_getfloat(v, 7, &flHealth);
	sq_getbool(v, 8, &bSafe);
	sq_getbool(v, 9, &bMateHurt);

	char szLegend[96];
	V_strncpy(szLegend, pszLegend, sizeof(szLegend));
	if (pBot)
	{
		BotAbilities_SetState(pBot, szLegend, bTac != 0, bUlt != 0, static_cast<float>(flShield),
			static_cast<float>(flHealth), bSafe != 0, bMateHurt != 0);
		BotCombat_SetVitals(pBot, static_cast<float>(flShield), static_cast<float>(flHealth));
	}
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT ServerScript_Bot_SetAbilitiesEnabled(HSQUIRRELVM v)
{
	CPlayer* const pBot = BotNatives_AutoPlayer(v, 2);
	SQBool bOn = SQTrue;
	sq_getbool(v, 3, &bOn);
	if (pBot)
		BotAbilities_SetEnabled(pBot, bOn != 0);
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

//-----------------------------------------------------------------------------
// Purpose: the task queue natives. Script input is untrusted: every argument is
// checked here and a bad one is dropped, never raised.
//-----------------------------------------------------------------------------
static bool BotNatives_KindArg(HSQUIRRELVM v, const SQInteger idx, const SQChar*& pszKind)
{
	pszKind = nullptr;
	if (SQ_FAILED(sq_getstring(v, idx, &pszKind)) || !pszKind || !pszKind[0])
		return false;
	return true;
}

static bool BotNatives_VectorArg(HSQUIRRELVM v, const SQInteger idx, Vector3D& vecOut)
{
	const SQVector3D* pVec = nullptr;
	if (SQ_FAILED(sq_getvector(v, idx, &pVec)) || !pVec)
		return false;
	if (!IsFinite(pVec->x) || !IsFinite(pVec->y) || !IsFinite(pVec->z))
		return false;
	vecOut.Init(pVec->x, pVec->y, pVec->z);
	return true;
}

static SQRESULT ServerScript_Bot_PushTask(HSQUIRRELVM v)
{
	CPlayer* const pBot = BotNatives_AutoPlayer(v, 2);
	const SQChar* pszKind = nullptr;
	const SQVector3D* pVec = nullptr;
	SQInteger nPriority = 0;
	SQInteger nType = 0;
	SQFloat flRadius = 0.0f;
	SQFloat flThreshold = -1.0f;
	sq_getinteger(v, 4, &nPriority);
	sq_getinteger(v, 5, &nType);
	sq_getvector(v, 6, &pVec);
	sq_getfloat(v, 7, &flRadius);
	sq_getfloat(v, 8, &flThreshold);

	bool bOk = pBot && !SQ_FAILED(sq_getstring(v, 3, &pszKind)) && pszKind && pszKind[0]
		&& pVec && IsFinite(pVec->x) && IsFinite(pVec->y) && IsFinite(pVec->z)
		&& IsFinite(static_cast<float>(flRadius)) && IsFinite(static_cast<float>(flThreshold))
		&& nType >= 0 && nType < BOTOBJ_TYPE_COUNT && nPriority >= 0 && nPriority <= 255;
	if (bOk)
	{
		bOk = BotTasks_Push(pBot, pszKind, static_cast<int>(nPriority), static_cast<int>(nType),
			Vector3D(pVec->x, pVec->y, pVec->z), static_cast<float>(flRadius), static_cast<float>(flThreshold));
	}
	sq_pushbool(v, bOk);
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT ServerScript_Bot_PopTask(HSQUIRRELVM v)
{
	CPlayer* const pBot = BotNatives_AutoPlayer(v, 2);
	if (pBot)
		BotTasks_Think(pBot);
	sq_pushinteger(v, pBot ? BotTasks_GetObjectiveType(pBot) : -1);
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT ServerScript_Bot_ClearTasks(HSQUIRRELVM v)
{
	CPlayer* const pBot = BotNatives_AutoPlayer(v, 2);
	SQBool bTriggerDone = SQFalse;
	sq_getbool(v, 3, &bTriggerDone);
	if (pBot)
		BotTasks_Clear(pBot, bTriggerDone != 0);
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT ServerScript_Bot_SetPrimaryTask(HSQUIRRELVM v)
{
	CPlayer* const pBot = BotNatives_AutoPlayer(v, 2);
	const SQChar* pszKind = nullptr;
	const SQVector3D* pVec = nullptr;
	SQFloat flThreshold = -1.0f;
	SQBool bAllow = SQTrue;
	sq_getvector(v, 4, &pVec);
	sq_getfloat(v, 5, &flThreshold);
	sq_getbool(v, 6, &bAllow);
	if (!pBot || SQ_FAILED(sq_getstring(v, 3, &pszKind)) || !pszKind)
	{
		SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
	}
	if (!pVec || !IsFinite(pVec->x) || !IsFinite(pVec->y) || !IsFinite(pVec->z)
		|| !IsFinite(static_cast<float>(flThreshold)))
	{
		SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
	}

	BotTasks_SetPrimary(pBot, pszKind, Vector3D(pVec->x, pVec->y, pVec->z),
		static_cast<float>(flThreshold), bAllow != 0);
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT ServerScript_Bot_SetTaskDone(HSQUIRRELVM v)
{
	CPlayer* const pBot = BotNatives_AutoPlayer(v, 2);
	SQBool bSuccess = SQTrue;
	sq_getbool(v, 3, &bSuccess);
	if (pBot)
		BotTasks_SetDone(pBot, bSuccess != 0);
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT ServerScript_Bot_SetMoveMode(HSQUIRRELVM v)
{
	CPlayer* const pBot = BotNatives_AutoPlayer(v, 2);
	SQInteger nMode = -1;
	sq_getinteger(v, 3, &nMode);
	if (pBot && nMode >= 0 && nMode <= 3)
		BotTasks_SetMoveMode(pBot, static_cast<int>(nMode));
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT ServerScript_Bot_GetMoveMode(HSQUIRRELVM v)
{
	CPlayer* const pBot = BotNatives_AutoPlayer(v, 2);
	sq_pushinteger(v, pBot ? BotTasks_GetMoveMode(pBot) : -1);
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT ServerScript_Bot_GetTaskTypeCount(HSQUIRRELVM v)
{
	CPlayer* const pBot = BotNatives_AutoPlayer(v, 2);
	SQInteger nType = 0;
	sq_getinteger(v, 3, &nType);
	sq_pushinteger(v, pBot ? BotTasks_GetTypeCount(pBot, static_cast<int>(nType)) : 0);
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT ServerScript_Bot_GetCurrentTaskType(HSQUIRRELVM v)
{
	CPlayer* const pBot = BotNatives_AutoPlayer(v, 2);
	sq_pushinteger(v, pBot ? BotTasks_GetCurrentType(pBot) : -1);
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT ServerScript_Bot_TaskInFlight(HSQUIRRELVM v)
{
	CPlayer* const pBot = BotNatives_AutoPlayer(v, 2);
	SQInteger nType = 0;
	sq_getinteger(v, 3, &nType);
	sq_pushbool(v, pBot && BotTasks_InFlight(pBot, static_cast<int>(nType)));
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT ServerScript_Bot_TaskKindInFlight(HSQUIRRELVM v)
{
	CPlayer* const pBot = BotNatives_AutoPlayer(v, 2);
	const SQChar* pszKind = nullptr;
	if (!pBot || SQ_FAILED(sq_getstring(v, 3, &pszKind)) || !pszKind)
	{
		sq_pushbool(v, false);
		SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
	}
	sq_pushbool(v, BotTasks_KindInFlight(pBot, pszKind));
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT ServerScript_Bot_DeleteTask(HSQUIRRELVM v)
{
	CPlayer* const pBot = BotNatives_AutoPlayer(v, 2);
	SQInteger nType = -1;
	sq_getinteger(v, 3, &nType);
	if (pBot && nType >= 0 && nType < BOTOBJ_TYPE_COUNT)
		BotTasks_Delete(pBot, static_cast<int>(nType));
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT ServerScript_Bot_FinishTaskKind(HSQUIRRELVM v)
{
	CPlayer* const pBot = BotNatives_AutoPlayer(v, 2);
	const SQChar* pszKind = nullptr;
	SQBool bSuccess = SQFalse;
	if (pBot && SQ_SUCCEEDED(sq_getstring(v, 3, &pszKind)) && pszKind && SQ_SUCCEEDED(sq_getbool(v, 4, &bSuccess)))
		BotTasks_FinishKind(pBot, pszKind, bSuccess != SQFalse);
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT ServerScript_Bot_GetTaskId(HSQUIRRELVM v)
{
	CPlayer* const pBot = BotNatives_AutoPlayer(v, 2);
	sq_pushinteger(v, pBot ? static_cast<SQInteger>(BotTasks_GetObjectiveId(pBot)) : 0);
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT ServerScript_Bot_GetTaskKind(HSQUIRRELVM v)
{
	CPlayer* const pBot = BotNatives_AutoPlayer(v, 2);
	sq_pushstring(v, pBot ? BotTasks_GetObjectiveKind(pBot) : "", -1);
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT ServerScript_Bot_TakeTaskEvent(HSQUIRRELVM v)
{
	CPlayer* const pBot = BotNatives_AutoPlayer(v, 2);
	sq_pushinteger(v, pBot ? BotTasks_TakeEvent(pBot) : -1);
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT ServerScript_Bot_GetTaskEventKind(HSQUIRRELVM v)
{
	CPlayer* const pBot = BotNatives_AutoPlayer(v, 2);
	sq_pushstring(v, pBot ? BotTasks_GetEventKind(pBot) : "", -1);
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT ServerScript_Bot_SetTaskLeader(HSQUIRRELVM v)
{
	CPlayer* const pBot = BotNatives_AutoPlayer(v, 2);
	void* const pEnt = ServerScript_EntityPtrFromStackIdx(v, 3);
	if (!pBot)
	{
		SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
	}

	CPlayer* pLeader = nullptr;
	if (pEnt && UTIL_PlayerByIndex(static_cast<int>(reinterpret_cast<CPlayer*>(pEnt)->GetEdict())) == pEnt)
		pLeader = reinterpret_cast<CPlayer*>(pEnt);
	BotTasks_SetLeader(pBot, pLeader);
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT ServerScript_Bot_BeaconTried(HSQUIRRELVM v)
{
	CPlayer* const pBot = BotNatives_AutoPlayer(v, 2);
	Vector3D vecPos;
	if (!pBot || !BotNatives_VectorArg(v, 3, vecPos))
	{
		sq_pushbool(v, false);
		SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
	}
	sq_pushbool(v, BotTasks_BeaconTried(pBot, vecPos));
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT ServerScript_Bot_MarkBeacon(HSQUIRRELVM v)
{
	CPlayer* const pBot = BotNatives_AutoPlayer(v, 2);
	Vector3D vecPos;
	if (pBot && BotNatives_VectorArg(v, 3, vecPos))
		BotTasks_MarkBeacon(pBot, vecPos);
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT ServerScript_Bot_GetTaskPos(HSQUIRRELVM v)
{
	CPlayer* const pBot = BotNatives_AutoPlayer(v, 2);
	Vector3D vecPos(0.0f, 0.0f, 0.0f);
	if (pBot)
		BotTasks_GetObjectivePos(pBot, vecPos);
	const SQVector3D out(vecPos.x, vecPos.y, vecPos.z);
	sq_pushvector(v, &out);
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT ServerScript_Bot_TaskGenerateReady(HSQUIRRELVM v)
{
	CPlayer* const pBot = BotNatives_AutoPlayer(v, 2);
	sq_pushbool(v, pBot && BotTasks_GenerateReady(pBot));
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT ServerScript_Bot_PushInteractTask(HSQUIRRELVM v)
{
	CPlayer* const pBot = BotNatives_AutoPlayer(v, 2);
	const SQChar* pszKind = nullptr;
	Vector3D vecPos;
	SQInteger nPriority = 0;
	SQInteger nType = 0;
	SQFloat flRadius = 0.0f;
	sq_getinteger(v, 4, &nPriority);
	sq_getinteger(v, 5, &nType);
	sq_getfloat(v, 7, &flRadius);

	bool bOk = pBot && BotNatives_KindArg(v, 3, pszKind) && BotNatives_VectorArg(v, 6, vecPos)
		&& IsFinite(static_cast<float>(flRadius))
		&& nPriority >= 0 && nPriority <= 255 && nType >= 0 && nType < BOTOBJ_TYPE_COUNT;
	if (bOk)
	{
		bOk = BotTasks_PushInteract(pBot, pszKind, static_cast<int>(nPriority), static_cast<int>(nType),
			vecPos, static_cast<float>(flRadius));
	}
	sq_pushbool(v, bOk);
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static bool BotNatives_InteractKindArg(HSQUIRRELVM v, const SQInteger idx, int& nKind)
{
	SQInteger nValue = -1;
	if (SQ_FAILED(sq_getinteger(v, idx, &nValue)))
		return false;
	if (nValue < 0 || nValue >= BOTINT_KIND_COUNT)
		return false;
	nKind = static_cast<int>(nValue);
	return true;
}

static SQRESULT ServerScript_Bot_ClearInteractPool(HSQUIRRELVM v)
{
	int nKind = -1;
	if (BotNatives_InteractKindArg(v, 2, nKind))
		BotInteract_ClearPool(nKind);
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT ServerScript_Bot_AddInteractCandidate(HSQUIRRELVM v)
{
	int nKind = -1;
	Vector3D vecNav;
	Vector3D vecAim;
	void* const pEnt = ServerScript_EntityPtrFromStackIdx(v, 3);
	if (BotNatives_InteractKindArg(v, 2, nKind) && pEnt
		&& BotNatives_VectorArg(v, 4, vecNav) && BotNatives_VectorArg(v, 5, vecAim))
	{
		BotInteract_AddCandidate(nKind, reinterpret_cast<CBaseEntity*>(pEnt), vecNav, vecAim);
	}
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT ServerScript_Bot_Interact_SetEligible(HSQUIRRELVM v)
{
	CPlayer* const pBot = BotNatives_AutoPlayer(v, 2);
	int nKind = -1;
	SQBool bEligible = SQFalse;
	sq_getbool(v, 4, &bEligible);
	if (pBot && BotNatives_InteractKindArg(v, 3, nKind))
		BotInteract_SetEligible(pBot, nKind, bEligible != 0);
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT ServerScript_Bot_Interact_SetNextRing(HSQUIRRELVM v)
{
	Vector3D vecCenter;
	SQFloat flRadius = 0.0f;
	sq_getfloat(v, 3, &flRadius);
	if (BotNatives_VectorArg(v, 2, vecCenter) && IsFinite(static_cast<float>(flRadius)))
		BotInteract_SetNextRing(vecCenter, static_cast<float>(flRadius));
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT ServerScript_AutoPlayer_GetInteractStatus(HSQUIRRELVM v)
{
	CPlayer* const pBot = BotNatives_AutoPlayer(v, 2);
	sq_pushinteger(v, pBot ? BotInteract_GetStatus(pBot) : -1);
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT ServerScript_AutoPlayer_GetInteractKind(HSQUIRRELVM v)
{
	CPlayer* const pBot = BotNatives_AutoPlayer(v, 2);
	sq_pushinteger(v, pBot ? BotInteract_GetKind(pBot) : -1);
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT ServerScript_AutoPlayer_SetInteractTarget(HSQUIRRELVM v)
{
	CPlayer* const pBot = BotNatives_AutoPlayer(v, 2);
	int nKind = -1;
	void* const pEnt = ServerScript_EntityPtrFromStackIdx(v, 4);
	bool bOk = false;
	if (pBot && pEnt && BotNatives_InteractKindArg(v, 3, nKind))
		bOk = BotInteract_SetTarget(pBot, nKind, reinterpret_cast<CBaseEntity*>(pEnt));
	sq_pushbool(v, bOk);
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT ServerScript_AutoPlayer_ClearInteractTarget(HSQUIRRELVM v)
{
	CPlayer* const pBot = BotNatives_AutoPlayer(v, 2);
	if (pBot)
		BotInteract_ClearTarget(pBot);
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT ServerScript_AutoPlayer_GetInteractTarget(HSQUIRRELVM v)
{
	CPlayer* const pBot = BotNatives_AutoPlayer(v, 2);
	BotNatives_PushEntity(v, pBot ? BotInteract_GetTarget(pBot) : nullptr);
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT ServerScript_Bot_Interact_Confirm(HSQUIRRELVM v)
{
	CPlayer* const pBot = BotNatives_AutoPlayer(v, 2);
	if (pBot)
		BotInteract_Confirm(pBot);
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT ServerScript_AutoPlayer_GetInteractStartRadius(HSQUIRRELVM v)
{
	CPlayer* const pBot = BotNatives_AutoPlayer(v, 2);
	sq_pushfloat(v, pBot ? BotInteract_GetStartRadius(pBot) : 0.0f);
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT ServerScript_AutoPlayer_GetInteractHoldTime(HSQUIRRELVM v)
{
	CPlayer* const pBot = BotNatives_AutoPlayer(v, 2);
	sq_pushfloat(v, pBot ? BotInteract_GetHoldTime(pBot) : 0.0f);
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT ServerScript_AutoPlayer_GetInteractableCounts(HSQUIRRELVM v)
{
	CPlayer* const pBot = BotNatives_AutoPlayer(v, 2);
	sq_newarray(v, 0);
	if (pBot)
	{
		for (int i = 0; i < BOTINT_KIND_COUNT; ++i)
		{
			sq_pushinteger(v, BotInteract_GetPoolCount(i));
			sq_arrayappend(v, -2);
		}
	}
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

//-----------------------------------------------------------------------------
// Purpose: preprocessor tokens the game scripts test; registered before compile
//-----------------------------------------------------------------------------
void BotNatives_RegisterScriptConstants(CSquirrelVM* s)
{
	if (!s)
		return;

	s->RegisterConstant("AUTO_PLAYER", bot_autoplayer_scripts.GetBool() ? 1 : 0);
	s->RegisterConstant("AUTO_PLAYER_DEV", 0);
}

//-----------------------------------------------------------------------------
// Difficulty and profiles
//-----------------------------------------------------------------------------
static SQRESULT ServerScript_Bot_GetDifficulty(HSQUIRRELVM v)
{
	sq_pushfloat(v, BotDifficulty_GetRaw());
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT ServerScript_Bot_SetDifficulty(HSQUIRRELVM v)
{
	SQFloat flValue = 0.0f;
	sq_getfloat(v, 2, &flValue);
	if (IsFinite(static_cast<float>(flValue)))
		BotDifficulty_SetRaw(static_cast<float>(flValue));
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT ServerScript_Bot_GetAgentDifficulty(HSQUIRRELVM v)
{
	CPlayer* const pBot = BotNatives_AutoPlayer(v, 2);
	sq_pushfloat(v, pBot ? BotDifficulty_GetAgent(BotNatives_SlotOf(pBot)) : -1.0f);
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT ServerScript_Bot_SetAgentDifficulty(HSQUIRRELVM v)
{
	CPlayer* const pBot = BotNatives_AutoPlayer(v, 2);
	SQFloat flValue = 0.0f;
	sq_getfloat(v, 3, &flValue);
	const bool bSet = pBot && IsFinite(static_cast<float>(flValue))
		&& BotDifficulty_SetAgent(BotNatives_SlotOf(pBot), static_cast<float>(flValue));
	sq_pushbool(v, bSet);
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT ServerScript_Bot_SetSquadDifficulty(HSQUIRRELVM v)
{
	SQInteger nTeam = 0;
	SQFloat flValue = 0.0f;
	sq_getinteger(v, 2, &nTeam);
	sq_getfloat(v, 3, &flValue);
	if (nTeam >= 0 && nTeam < MAX_PLAYERS && IsFinite(static_cast<float>(flValue)))
		BotDifficulty_SetSquad(static_cast<int>(nTeam), static_cast<float>(flValue));
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT ServerScript_Bot_SetAverageMMR(HSQUIRRELVM v)
{
	SQFloat flMmr = 0.0f;
	sq_getfloat(v, 2, &flMmr);
	if (IsFinite(static_cast<float>(flMmr)))
		BotDifficulty_SelectByMMR(static_cast<float>(flMmr));
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT ServerScript_Bot_SelectDifficultyProfile(HSQUIRRELVM v)
{
	SQInteger nIndex = 0;
	sq_getinteger(v, 2, &nIndex);
	sq_pushbool(v, BotDifficulty_SelectByIndex(static_cast<int>(nIndex)));
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT ServerScript_Bot_GetMMRProfileName(HSQUIRRELVM v)
{
	sq_pushstring(v, BotDifficulty_CurrentMMRProfileName(), -1);
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT ServerScript_Bot_SetBehaviourProfiles(HSQUIRRELVM v)
{
	const SQChar* pszText = nullptr;
	if (SQ_FAILED(sq_getstring(v, 2, &pszText)) || !pszText)
	{
		sq_pushbool(v, false);
		SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
	}

	sq_pushbool(v, BotDifficulty_SetProfileDocument(pszText, static_cast<int>(strlen(pszText)), true));
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT ServerScript_Bot_ReloadDifficultyProfiles(HSQUIRRELVM v)
{
	sq_pushbool(v, BotDifficulty_ReloadProfiles());
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT ServerScript_Bot_GetProfileSettings(HSQUIRRELVM v)
{
	const SQChar* pszName = nullptr;
	if (SQ_FAILED(sq_getstring(v, 2, &pszName)) || !pszName || !pszName[0])
	{
		sq_pushnull(v);
		SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
	}

	sq_newtable(v);
	for (int i = 0; i < BOTPROFILE_COUNT; ++i)
	{
		float flValue = 0.0f;
		if (!BotDifficulty_GetProfileKeyValue(pszName, static_cast<BotProfileKey_t>(i), flValue)
			|| !IsFinite(flValue))
			continue;
		sq_pushstring(v, BotDifficulty_KeyName(i), -1);
		if (BotDifficulty_KeyIsWhole(i))
			sq_pushinteger(v, static_cast<SQInteger>(flValue));
		else
			sq_pushfloat(v, flValue);
		sq_newslot(v, -3);
	}
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

void BotNatives_RegisterServerFunctions(CSquirrelVM* s)
{
	BotNatives_ClearQueue(s_jumpmasters);
	BotNatives_ClearQueue(s_bannerOwners);

	Script_RegisterFuncNamed(s, "AutoPlayer_IsAutoPlayer", "ServerScript_AutoPlayer_IsAutoPlayer",
		"True when the player is a bot driven by the server bot system.", "bool", "entity player", false,
		ServerScript_AutoPlayer_IsAutoPlayer);
	Script_RegisterFuncNamed(s, "AutoPlayer_GetAutoPlayerCount", "ServerScript_AutoPlayer_GetAutoPlayerCount",
		"Number of bots the server bot system drives.", "int", "", false,
		ServerScript_AutoPlayer_GetAutoPlayerCount);
	Script_RegisterFuncNamed(s, "AutoPlayer_GetCurrentTarget", "ServerScript_AutoPlayer_GetCurrentTarget",
		"The enemy this bot is engaging, or null.", "entity", "entity player", false,
		ServerScript_AutoPlayer_GetCurrentTarget);
	Script_RegisterFuncNamed(s, "AutoPlayer_HasTargetLineOfSight", "ServerScript_AutoPlayer_HasTargetLineOfSight",
		"True while this bot can see its current target.", "bool", "entity player", false,
		ServerScript_AutoPlayer_HasTargetLineOfSight);
	Script_RegisterFuncNamed(s, "AutoPlayer_IsAimGoodEnough", "ServerScript_AutoPlayer_IsAimGoodEnough",
		"True while this bot sees its target and its aim is close enough to shoot.", "bool", "entity player", false,
		ServerScript_AutoPlayer_IsAimGoodEnough);
	Script_RegisterFuncNamed(s, "AutoPlayer_GetLootHandlerStatus", "ServerScript_AutoPlayer_GetLootHandlerStatus",
		"Loot step of this bot: -1 not an autoplayer, 0 idle, 1 moving to loot, 2 looting.", "int", "entity player", false,
		ServerScript_AutoPlayer_GetLootHandlerStatus);
	Script_RegisterFuncNamed(s, "AutoPlayer_GetUnvisitedLoot", "ServerScript_AutoPlayer_GetUnvisitedLoot",
		"Loot near this bot it has not checked yet.", "array<entity>", "entity player", false,
		ServerScript_AutoPlayer_GetUnvisitedLoot);
	Script_RegisterFuncNamed(s, "AutoPlayer_GetUnvisitedBins", "ServerScript_AutoPlayer_GetUnvisitedBins",
		"Loot bins near this bot it has not opened yet.", "array<entity>", "entity player", false,
		ServerScript_AutoPlayer_GetUnvisitedBins);
	Script_RegisterFuncNamed(s, "AutoPlayer_SetTargetLoot", "ServerScript_AutoPlayer_SetTargetLoot",
		"Tell this bot which loot to go for; false when it cannot.", "bool", "entity player, entity loot", false,
		ServerScript_AutoPlayer_SetTargetLoot);
	Script_RegisterFuncNamed(s, "AutoPlayer_GetLootNavigationPosition", "ServerScript_AutoPlayer_GetLootNavigationPosition",
		"Where this bot walks to reach its target loot.", "vector", "entity player", false,
		ServerScript_AutoPlayer_GetLootNavigationPosition);
	Script_RegisterFuncNamed(s, "AutoPlayer_GetLootAimAtPosition", "ServerScript_AutoPlayer_GetLootAimAtPosition",
		"Where this bot looks to pick up its target loot.", "vector", "entity player", false,
		ServerScript_AutoPlayer_GetLootAimAtPosition);
	Script_RegisterFuncNamed(s, "AutoPlayer_JumpmasterPutInPlane", "ServerScript_AutoPlayer_JumpmasterPutInPlane",
		"A squad's jumpmaster boarded the drop ship.", "void", "entity jumpMaster", false,
		ServerScript_AutoPlayer_JumpmasterPutInPlane);
	Script_RegisterFuncNamed(s, "AutoPlayer_RespawnDeathboxSpawned", "ServerScript_AutoPlayer_RespawnDeathboxSpawned",
		"A player's death box with a respawn banner spawned.", "void", "entity player", false,
		ServerScript_AutoPlayer_RespawnDeathboxSpawned);
	Script_RegisterFuncNamed(s, "AutoPlayer_GetUnvisitedPOI", "ServerScript_AutoPlayer_GetUnvisitedPOI",
		"Points of interest near this bot, nearest first, capped at its queue size.", "array<entity>", "entity player", false,
		ServerScript_AutoPlayer_GetUnvisitedPOI);
	Script_RegisterFuncNamed(s, "AutoPlayer_GetAllLoot", "ServerScript_AutoPlayer_GetAllLoot",
		"Every ground item in the cache, nearest first.", "array<entity>", "entity player", false,
		ServerScript_AutoPlayer_GetAllLoot);
	Script_RegisterFuncNamed(s, "AutoPlayer_GetAllBins", "ServerScript_AutoPlayer_GetAllBins",
		"Every loot bin in the cache, nearest first.", "array<entity>", "entity player", false,
		ServerScript_AutoPlayer_GetAllBins);
	Script_RegisterFuncNamed(s, "AutoPlayer_GivePrimaryObjective", "ServerScript_AutoPlayer_GivePrimaryObjective",
		"Gives an autoplayer a scripted primary objective: action 0 walks to the point, any other value also presses that input action there.",
		"bool", "entity player, int action, vector pos", false,
		ServerScript_AutoPlayer_GivePrimaryObjective);
	Script_RegisterFuncNamed(s, "Bot_EntitiesDidLoad", "ServerScript_AutoPlayer_EntitiesDidLoad",
		"The level's entities exist: fill the item and point-of-interest caches.", "void", "", false,
		ServerScript_AutoPlayer_EntitiesDidLoad);
	Script_RegisterFuncNamed(s, "Bot_GameStatePostmatch", "ServerScript_AutoPlayer_GameStatePostmatch",
		"The match went to postmatch: drop the cached entities.", "void", "", false,
		ServerScript_AutoPlayer_GameStatePostmatch);
	Script_RegisterFuncNamed(s, "Bot_GameStateWinnerDetermined", "ServerScript_AutoPlayer_GameStateWinnerDetermined",
		"The match has a winner: stop generating objectives.", "void", "", false,
		ServerScript_AutoPlayer_GameStateWinnerDetermined);
	Script_RegisterFuncNamed(s, "AutoPlayer_IsPlayerShadowZombieChanged", "ServerScript_AutoPlayer_IsPlayerShadowZombieChanged",
		"An autoplayer turned into, or back from, a shadow zombie.", "void", "entity player, bool zombie", false,
		ServerScript_AutoPlayer_IsPlayerShadowZombieChanged);
	Script_RegisterFuncNamed(s, "Bot_SetAutoPlayer", "ServerScript_Bot_SetAutoPlayer",
		"Marks a fake client as an autoplayer the server brain drives.", "bool", "entity bot, bool on", false,
		ServerScript_Bot_SetAutoPlayer);
	Script_RegisterFuncNamed(s, "Bot_GoTo", "ServerScript_Bot_GoTo",
		"Sends an autoplayer to a world position; false if it cannot.", "bool", "entity bot, vector pos", false,
		ServerScript_Bot_GoTo);
	Script_RegisterFuncNamed(s, "Bot_SetSkill", "ServerScript_Bot_SetSkill",
		"Sets an autoplayer's difficulty from 0 to 1 (aim spread, strafe and crouch profile).", "void", "entity bot, float skill", false,
		ServerScript_Bot_SetSkill);
	Script_RegisterFuncNamed(s, "Bot_NotifyDamaged", "ServerScript_Bot_NotifyDamaged",
		"Tells the bot system this autoplayer was hurt by a player.", "void", "entity victim, entity attacker", false,
		ServerScript_Bot_NotifyDamaged);
	Script_RegisterFuncNamed(s, "Bot_SetGoal", "ServerScript_Bot_SetGoal",
		"Sends an autoplayer to a world position. flags: 1 sprint, 2 keep during combat, 4 direct, 8 crouch.",
		"bool", "entity bot, vector pos, float arriveRadius, int flags", false,
		ServerScript_Bot_SetGoal);
	Script_RegisterFuncNamed(s, "Bot_ClearGoal", "ServerScript_Bot_ClearGoal",
		"Clears this autoplayer's script goal.", "void", "entity bot", false,
		ServerScript_Bot_ClearGoal);
	Script_RegisterFuncNamed(s, "Bot_GetGoalState", "ServerScript_Bot_GetGoalState",
		"0 none, 1 moving, 2 arrived, 3 failed.", "int", "entity bot", false,
		ServerScript_Bot_GetGoalState);
	Script_RegisterFuncNamed(s, "Bot_LookAt", "ServerScript_Bot_LookAt",
		"Look at a world point for this many seconds when not fighting. 0 cancels.",
		"void", "entity bot, vector pos, float seconds", false,
		ServerScript_Bot_LookAt);
	Script_RegisterFuncNamed(s, "Bot_HoldButtons", "ServerScript_Bot_HoldButtons",
		"Hold IN_ buttons for this many seconds (0 to 10). 0 cancels.",
		"void", "entity bot, int buttons, float seconds", false,
		ServerScript_Bot_HoldButtons);
	Script_RegisterFuncNamed(s, "Bot_PressButtons", "ServerScript_Bot_PressButtons",
		"Press IN_ buttons on the next command.", "void", "entity bot, int buttons", false,
		ServerScript_Bot_PressButtons);
	Script_RegisterFuncNamed(s, "Bot_SetCombatEnabled", "ServerScript_Bot_SetCombatEnabled",
		"When false this autoplayer does not pick or fight targets.", "void", "entity bot, bool on", false,
		ServerScript_Bot_SetCombatEnabled);
	Script_RegisterFuncNamed(s, "Bot_IsInCombat", "ServerScript_Bot_IsInCombat",
		"True while this autoplayer is engaged, reacting, or pursuing.", "bool", "entity bot", false,
		ServerScript_Bot_IsInCombat);
	Script_RegisterFuncNamed(s, "Bot_SetWeaponInfo", "ServerScript_Bot_SetWeaponInfo",
		"Active weapon facts for an autoplayer: weaponSubClass, damage_very_far_distance, damage_near_distance, optimal and max engage range in meters (-1 = unset), may ADS.",
		"void", "entity bot, string subClass, float veryFarDist, float nearDist, float optimalRange, float maxEngageRange, bool canZoom", false,
		ServerScript_Bot_SetWeaponInfo);
	Script_RegisterFuncNamed(s, "Bot_SetAbilityState", "ServerScript_Bot_SetAbilityState",
		"Ability facts for an autoplayer: player setfile, tactical and ultimate charged, shield and health fractions, inside the safe zone, a human squadmate is hurt.",
		"void", "entity bot, string setFile, bool tacReady, bool ultReady, float shieldFrac, float healthFrac, bool safeZone, bool humanMateHurt", false,
		ServerScript_Bot_SetAbilityState);
	Script_RegisterFuncNamed(s, "Bot_SetAbilitiesEnabled", "ServerScript_Bot_SetAbilitiesEnabled",
		"When false this autoplayer does not use its tactical or ultimate.", "void", "entity bot, bool on", false,
		ServerScript_Bot_SetAbilitiesEnabled);
	Script_RegisterFuncNamed(s, "Bot_ClearLootPool", "ServerScript_Bot_ClearLootPool",
		"Forgets the loot candidates autoplayers choose from.", "void", "", false,
		ServerScript_Bot_ClearLootPool);
	Script_RegisterFuncNamed(s, "Bot_AddLootCandidate", "ServerScript_Bot_AddLootCandidate",
		"Adds a ground item or a loot bin to the autoplayer loot candidates.", "void", "entity loot, bool isBin", false,
		ServerScript_Bot_AddLootCandidate);
	Script_RegisterFuncNamed(s, "Bot_ClearTargetLoot", "ServerScript_Bot_ClearTargetLoot",
		"Stops this autoplayer's current loot pickup.", "void", "entity bot", false,
		ServerScript_Bot_ClearTargetLoot);
	Script_RegisterFuncNamed(s, "Bot_ClearPoiPool", "ServerScript_Bot_ClearPoiPool",
		"Forgets the points of interest autoplayers track.", "void", "", false,
		ServerScript_Bot_ClearPoiPool);
	Script_RegisterFuncNamed(s, "Bot_AddPoiCandidate", "ServerScript_Bot_AddPoiCandidate",
		"Adds an entity to the points of interest autoplayers track.", "void", "entity poi", false,
		ServerScript_Bot_AddPoiCandidate);
	Script_RegisterFuncNamed(s, "Bot_GetTargetPos", "ServerScript_Bot_GetTargetPos",
		"Current target origin, or the zero vector if there is none.", "vector", "entity bot", false,
		ServerScript_Bot_GetTargetPos);
	Script_RegisterFuncNamed(s, "Bot_GetPendingJumpmasters", "ServerScript_Bot_GetPendingJumpmasters",
		"Jumpmasters put in the drop ship since the last call (AutoPlayer_JumpmasterPutInPlane).", "array<entity>", "", false,
		ServerScript_Bot_GetPendingJumpmasters);
	Script_RegisterFuncNamed(s, "Bot_GetPendingBannerPlayers", "ServerScript_Bot_GetPendingBannerPlayers",
		"Players whose banner death box spawned since the last call (AutoPlayer_RespawnDeathboxSpawned).", "array<entity>", "", false,
		ServerScript_Bot_GetPendingBannerPlayers);
	Script_RegisterFuncNamed(s, "Autoplayer_AddPathExclusionZone", "ServerScript_Autoplayer_AddPathExclusionZone",
		"Autoplayer paths route around this circle until it is removed (bombardments).", "void", "vector center, float radius", false,
		ServerScript_Autoplayer_AddPathExclusionZone);
	Script_RegisterFuncNamed(s, "Autoplayer_RemovePathExclusionZone", "ServerScript_Autoplayer_RemovePathExclusionZone",
		"Removes a circle added with Autoplayer_AddPathExclusionZone.", "void", "vector center, float radius", false,
		ServerScript_Autoplayer_RemovePathExclusionZone);
	Script_RegisterFuncNamed(s, "Bot_TraceClear", "ServerScript_Bot_TraceClear",
		"True when nothing solid lies on the line between the two points.", "bool", "vector start, vector end", false,
		ServerScript_Bot_TraceClear);
	Script_RegisterFuncNamed(s, "Bot_SetPlayerHealth", "ServerScript_Bot_SetPlayerHealth",
		"A player's health fraction, for the autoplayer human pity timer.", "void", "entity player, float healthFrac", false,
		ServerScript_Bot_SetPlayerHealth);
	Script_RegisterFuncNamed(s, "Bot_SetArmed", "ServerScript_Bot_SetArmed",
		"Whether this autoplayer holds a main weapon; unarmed it picks no target and does not fight.", "void", "entity bot, bool armed", false,
		ServerScript_Bot_SetArmed);
	Script_RegisterFuncNamed(s, "Bot_GetSkillProfile", "ServerScript_Bot_GetSkillProfile",
		"Difficulty profile name of this autoplayer (bot, gamer, gfuel-enjoyer, ...); empty for other players.", "string", "entity bot", false,
		ServerScript_Bot_GetSkillProfile);
	Script_RegisterFuncNamed(s, "Bot_SetWeaponCharge", "ServerScript_Bot_SetWeaponCharge",
		"Charge time of the autoplayer's active weapon (0 = not a charge weapon): the trigger is held through it.", "void", "entity bot, float chargeTime", false,
		ServerScript_Bot_SetWeaponCharge);
	Script_RegisterFuncNamed(s, "Bot_SetRing", "ServerScript_Bot_SetRing",
		"The current ring (center, radius): autoplayer squads without a goal rotate toward it.", "void", "vector center, float radius", false,
		ServerScript_Bot_SetRing);
	Script_RegisterFuncNamed(s, "Bot_SetRoam", "ServerScript_Bot_SetRoam",
		"Whether this autoplayer roams when it has no goal (default true); false makes it stand still.", "void", "entity bot, bool roam", false,
		ServerScript_Bot_SetRoam);
	Script_RegisterFuncNamed(s, "Bot_IsInCover", "ServerScript_Bot_IsInCover",
		"True while this autoplayer holds a cover spot out of its target's sight.", "bool", "entity bot", false,
		ServerScript_Bot_IsInCover);
	Script_RegisterFuncNamed(s, "Bot_HoldCover", "ServerScript_Bot_HoldCover",
		"Keep this autoplayer in its current cover at least this many seconds (0 to 10).", "void", "entity bot, float seconds", false,
		ServerScript_Bot_HoldCover);
	Script_RegisterFuncNamed(s, "Bot_PushTask", "ServerScript_Bot_PushTask",
		"Pushes an objective at this priority and type; false when it was refused.",
		"bool", "entity bot, string kind, int priority, int type, vector pos, float radius, float timeThreshold", false,
		ServerScript_Bot_PushTask);
	Script_RegisterFuncNamed(s, "Bot_PopTask", "ServerScript_Bot_PopTask",
		"Resolves the task queue and returns the objective type that runs now, or -1.", "int", "entity bot", false,
		ServerScript_Bot_PopTask);
	Script_RegisterFuncNamed(s, "Bot_ClearTasks", "ServerScript_Bot_ClearTasks",
		"Drops the current objective and everything queued behind it.", "void", "entity bot, bool triggerDone", false,
		ServerScript_Bot_ClearTasks);
	Script_RegisterFuncNamed(s, "Bot_SetPrimaryTask", "ServerScript_Bot_SetPrimaryTask",
		"Installs the bot's own objective (empty kind removes it); a primary that refuses secondaries clears them.",
		"void", "entity bot, string kind, vector pos, float timeThreshold, bool allowSecondaries", false,
		ServerScript_Bot_SetPrimaryTask);
	Script_RegisterFuncNamed(s, "Bot_SetTaskDone", "ServerScript_Bot_SetTaskDone",
		"Completes the running objective, success or failure.", "void", "entity bot, bool success", false,
		ServerScript_Bot_SetTaskDone);
	Script_RegisterFuncNamed(s, "Bot_SetMoveMode", "ServerScript_Bot_SetMoveMode",
		"Move mode of the running objective: 0 aggressive, 1 defensive, 2 passive, 3 survival.", "void", "entity bot, int mode", false,
		ServerScript_Bot_SetMoveMode);
	Script_RegisterFuncNamed(s, "Bot_GetMoveMode", "ServerScript_Bot_GetMoveMode",
		"Move mode of the running objective, -1 when there is none.", "int", "entity bot", false,
		ServerScript_Bot_GetMoveMode);
	Script_RegisterFuncNamed(s, "Bot_GetTaskTypeCount", "ServerScript_Bot_GetTaskTypeCount",
		"Objectives of this type waiting in the queue.", "int", "entity bot, int type", false,
		ServerScript_Bot_GetTaskTypeCount);
	Script_RegisterFuncNamed(s, "Bot_GetCurrentTaskType", "ServerScript_Bot_GetCurrentTaskType",
		"Type of the running secondary objective, -1 when none.", "int", "entity bot", false,
		ServerScript_Bot_GetCurrentTaskType);
	Script_RegisterFuncNamed(s, "Bot_TaskInFlight", "ServerScript_Bot_TaskInFlight",
		"True when an objective of this type is running or queued.", "bool", "entity bot, int type", false,
		ServerScript_Bot_TaskInFlight);
	Script_RegisterFuncNamed(s, "Bot_TaskKindInFlight", "ServerScript_Bot_TaskKindInFlight",
		"True when an objective of this kind is running or queued.", "bool", "entity bot, string kind", false,
		ServerScript_Bot_TaskKindInFlight);
	Script_RegisterFuncNamed(s, "Bot_DeleteTask", "ServerScript_Bot_DeleteTask",
		"Drops the running objective when it has this type.", "void", "entity bot, int type", false,
		ServerScript_Bot_DeleteTask);
	Script_RegisterFuncNamed(s, "Bot_FinishTaskKind", "ServerScript_Bot_FinishTaskKind",
		"Ends the objective of this kind: the running one as done or failed, a queued one is cancelled.", "void", "entity bot, string kind, bool success", false,
		ServerScript_Bot_FinishTaskKind);
	Script_RegisterFuncNamed(s, "Bot_GetTaskId", "ServerScript_Bot_GetTaskId",
		"Id of the objective that runs now (primary or secondary), 0 when none.", "int", "entity bot", false,
		ServerScript_Bot_GetTaskId);
	Script_RegisterFuncNamed(s, "Bot_GetTaskKind", "ServerScript_Bot_GetTaskKind",
		"Kind of the objective that runs now (primary or secondary), empty when none.", "string", "entity bot", false,
		ServerScript_Bot_GetTaskKind);
	Script_RegisterFuncNamed(s, "Bot_TakeTaskEvent", "ServerScript_Bot_TakeTaskEvent",
		"Objective event since the last call: 0 time threshold, 1 success, 2 failure, -1 none.", "int", "entity bot", false,
		ServerScript_Bot_TakeTaskEvent);
	Script_RegisterFuncNamed(s, "Bot_GetTaskEventKind", "ServerScript_Bot_GetTaskEventKind",
		"Kind of the objective that fired the last event.", "string", "entity bot", false,
		ServerScript_Bot_GetTaskEventKind);
	Script_RegisterFuncNamed(s, "Bot_SetTaskLeader", "ServerScript_Bot_SetTaskLeader",
		"Squad leader of this autoplayer: the objective drop radius exempts a bot that leads.", "void", "entity bot, entity leader", false,
		ServerScript_Bot_SetTaskLeader);
	Script_RegisterFuncNamed(s, "Bot_BeaconTried", "ServerScript_Bot_BeaconTried",
		"True when this bot already tried that respawn beacon.", "bool", "entity bot, vector pos", false,
		ServerScript_Bot_BeaconTried);
	Script_RegisterFuncNamed(s, "Bot_MarkBeacon", "ServerScript_Bot_MarkBeacon",
		"Records a respawn beacon as tried by this bot, for the rest of the match.", "void", "entity bot, vector pos", false,
		ServerScript_Bot_MarkBeacon);
	Script_RegisterFuncNamed(s, "Bot_GetTaskPos", "ServerScript_Bot_GetTaskPos",
		"Position the running objective was pushed with.", "vector", "entity bot", false,
		ServerScript_Bot_GetTaskPos);
	Script_RegisterFuncNamed(s, "Bot_TaskGenerateReady", "ServerScript_Bot_TaskGenerateReady",
		"True once per rolled 2 to 5 seconds: the window for a generic objective.", "bool", "entity bot", false,
		ServerScript_Bot_TaskGenerateReady);
	Script_RegisterFuncNamed(s, "Bot_PushInteractTask", "ServerScript_Bot_PushInteractTask",
		"Pushes an interact objective (priority 1 to 2); false when the queue refused it.",
		"bool", "entity bot, string kind, int priority, int type, vector pos, float radius", false,
		ServerScript_Bot_PushInteractTask);
	Script_RegisterFuncNamed(s, "Bot_ClearInteractPool", "ServerScript_Bot_ClearInteractPool",
		"Forgets one kind of interactable before a refresh of that kind.", "void", "int kind", false,
		ServerScript_Bot_ClearInteractPool);
	Script_RegisterFuncNamed(s, "Bot_AddInteractCandidate", "ServerScript_Bot_AddInteractCandidate",
		"Adds one interactable with the spot a bot stands on and the spot it looks at.",
		"void", "int kind, entity ent, vector navPos, vector aimPos", false,
		ServerScript_Bot_AddInteractCandidate);
	Script_RegisterFuncNamed(s, "Bot_Interact_SetEligible", "ServerScript_Bot_Interact_SetEligible",
		"Whether the game lets this bot use an interactable of that kind: the script's veto.",
		"void", "entity bot, int kind, bool eligible", false,
		ServerScript_Bot_Interact_SetEligible);
	Script_RegisterFuncNamed(s, "Bot_Interact_SetNextRing", "ServerScript_Bot_Interact_SetNextRing",
		"The ring the map closes toward; interactables outside it are not picked.", "void",
		"vector center, float radius", false,
		ServerScript_Bot_Interact_SetNextRing);
	Script_RegisterFuncNamed(s, "AutoPlayer_GetInteractStatus", "ServerScript_AutoPlayer_GetInteractStatus",
		"Interact step of this bot: -1 not an autoplayer, 0 idle, 1 going, 2 using, 3 done, 4 gave up.",
		"int", "entity player", false,
		ServerScript_AutoPlayer_GetInteractStatus);
	Script_RegisterFuncNamed(s, "AutoPlayer_GetInteractKind", "ServerScript_AutoPlayer_GetInteractKind",
		"Which kind the interact status refers to, -1 when none.", "int", "entity player", false,
		ServerScript_AutoPlayer_GetInteractKind);
	Script_RegisterFuncNamed(s, "AutoPlayer_SetInteractTarget", "ServerScript_AutoPlayer_SetInteractTarget",
		"Makes this bot go and use one interactable; false when it is not a candidate of that kind.",
		"bool", "entity player, int kind, entity ent", false,
		ServerScript_AutoPlayer_SetInteractTarget);
	Script_RegisterFuncNamed(s, "AutoPlayer_ClearInteractTarget", "ServerScript_AutoPlayer_ClearInteractTarget",
		"Cancels this bot's interact objective.", "void", "entity player", false,
		ServerScript_AutoPlayer_ClearInteractTarget);
	Script_RegisterFuncNamed(s, "AutoPlayer_GetInteractTarget", "ServerScript_AutoPlayer_GetInteractTarget",
		"The entity this bot's interact objective is about, or null.", "entity", "entity player", false,
		ServerScript_AutoPlayer_GetInteractTarget);
	Script_RegisterFuncNamed(s, "Bot_Interact_Confirm", "ServerScript_Bot_Interact_Confirm",
		"The use landed: the game's own state for this entity says the bot got what it went for.",
		"void", "entity bot", false,
		ServerScript_Bot_Interact_Confirm);
	Script_RegisterFuncNamed(s, "AutoPlayer_GetInteractStartRadius", "ServerScript_AutoPlayer_GetInteractStartRadius",
		"How close this bot has to stand to press, 0 when it has no interact objective.",
		"float", "entity player", false,
		ServerScript_AutoPlayer_GetInteractStartRadius);
	Script_RegisterFuncNamed(s, "AutoPlayer_GetInteractHoldTime", "ServerScript_AutoPlayer_GetInteractHoldTime",
		"How long the running interact objective holds its input, 0 when it has none.",
		"float", "entity player", false,
		ServerScript_AutoPlayer_GetInteractHoldTime);
	Script_RegisterFuncNamed(s, "AutoPlayer_GetInteractableCounts", "ServerScript_AutoPlayer_GetInteractableCounts",
		"Candidates cached per interact kind, in kind order.", "array<int>", "entity player", false,
		ServerScript_AutoPlayer_GetInteractableCounts);

	Script_RegisterFuncNamed(s, "Bot_GetDifficulty", "ServerScript_Bot_GetDifficulty",
		"Difficulty every autoplayer scales from.", "float", "", false,
		ServerScript_Bot_GetDifficulty);
	Script_RegisterFuncNamed(s, "Bot_SetDifficulty", "ServerScript_Bot_SetDifficulty",
		"Sets the difficulty every autoplayer scales from, 0.001 to 1.", "void", "float difficulty", false,
		ServerScript_Bot_SetDifficulty);
	Script_RegisterFuncNamed(s, "Bot_GetAgentDifficulty", "ServerScript_Bot_GetAgentDifficulty",
		"This bot's own difficulty; -1 when the slot holds no autoplayer.", "float", "entity bot", false,
		ServerScript_Bot_GetAgentDifficulty);
	Script_RegisterFuncNamed(s, "Bot_SetAgentDifficulty", "ServerScript_Bot_SetAgentDifficulty",
		"Gives one autoplayer its own difficulty and turns the other controllers off; false when it cannot.",
		"bool", "entity bot, float difficulty", false,
		ServerScript_Bot_SetAgentDifficulty);
	Script_RegisterFuncNamed(s, "Bot_SetSquadDifficulty", "ServerScript_Bot_SetSquadDifficulty",
		"Gives every autoplayer on a team the same difficulty.", "void", "int teamId, float difficulty", false,
		ServerScript_Bot_SetSquadDifficulty);
	Script_RegisterFuncNamed(s, "Bot_SetAverageMMR", "ServerScript_Bot_SetAverageMMR",
		"Picks a behaviour profile for this average MMR from the document.", "void", "float averageMMR", false,
		ServerScript_Bot_SetAverageMMR);
	Script_RegisterFuncNamed(s, "Bot_SelectDifficultyProfile", "ServerScript_Bot_SelectDifficultyProfile",
		"Applies the profile at this index of the valid profiles sorted by difficulty; false when out of range.",
		"bool", "int index", false,
		ServerScript_Bot_SelectDifficultyProfile);
	Script_RegisterFuncNamed(s, "Bot_GetMMRProfileName", "ServerScript_Bot_GetMMRProfileName",
		"Name of the behaviour profile in use, \"None\" before one is picked.", "string", "", false,
		ServerScript_Bot_GetMMRProfileName);
	Script_RegisterFuncNamed(s, "Bot_SetBehaviourProfiles", "ServerScript_Bot_SetBehaviourProfiles",
		"Replaces the behaviour profile list with this document; false when it does not parse.",
		"bool", "string document", false,
		ServerScript_Bot_SetBehaviourProfiles);
	Script_RegisterFuncNamed(s, "Bot_ReloadDifficultyProfiles", "ServerScript_Bot_ReloadDifficultyProfiles",
		"Reads the profile document from disk again; false when it falls back to the built-in profiles.",
		"bool", "", false,
		ServerScript_Bot_ReloadDifficultyProfiles);
	Script_RegisterFuncNamed(s, "Bot_GetProfileSettings", "ServerScript_Bot_GetProfileSettings",
		"The setting keys a named profile writes, by the name the document uses; null when unknown.",
		"table", "string profileName", false,
		ServerScript_Bot_GetProfileSettings);
}
