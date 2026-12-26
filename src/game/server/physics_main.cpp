//====== Copyright � 1996-2005, Valve Corporation, All rights reserved. =======//
//
// Purpose: Physics simulation for non-havok/ipion objects
//
// $NoKeywords: $
//=============================================================================//
#include "core/stdafx.h"
#include "engine/server/server_bench.h"
#include "tier1/cvar.h"
#include "edict.h"
#include "player.h"
#include "physics_main.h"
#include "engine/server/server.h"
#include "engine/client/client.h"
#include "game/server/util_server.h"
#include "game/server/hitbox_debug.h"
#include "game/server/headglitch_detect.h"
#include "game/server/bot_cmd.h"
#include "game/server/bots/bot_manager.h"
#include "game/server/parallel_movement.h"
#include "game/server/parallel_postthink.h"
#include "engine/server/netmode.h"

static ConVar sv_simulateBots("sv_simulateBots", "1", FCVAR_RELEASE, "Simulate user commands for bots on the server.");
static ConVar sv_toss_skip_resting("sv_toss_skip_resting", "-1", FCVAR_RELEASE,
	"Skip the movement sweep of a MOVETYPE_FLY entity that has no velocity, base velocity, "
	"angular velocity or ground entity; its think still runs. -1 = auto (on in the 120 Hz netmode, else off); 0 = stock; 1 = on.");

static constexpr ptrdiff_t ENT_OFF_EFLAGS        = 0x230;
static constexpr ptrdiff_t ENT_OFF_MOVETYPE      = 0x308;
static constexpr ptrdiff_t ENT_OFF_GROUNDENT     = 0x3C4;
static constexpr ptrdiff_t ENT_OFF_BASEVELOCITY  = 0x3CC;
static constexpr ptrdiff_t ENT_OFF_ABSVELOCITY   = 0x3DC;
static constexpr ptrdiff_t ENT_OFF_ANGVELOCITY   = 0x3E8;
static constexpr uint32_t  EFL_DIRTY_ABSVELOCITY = 0x1000;

static bool Physics_VecIsZero(const uint8_t* pEnt, const ptrdiff_t nOff)
{
	const float* const v = reinterpret_cast<const float*>(pEnt + nOff);
	return v[0] == 0.0f && v[1] == 0.0f && v[2] == 0.0f;
}

//-----------------------------------------------------------------------------
// Purpose: a motionless fly entity's toss is a zero-length sweep each tick.
//          The stock resting early-out only covers grounded entities, and a
//          deployed pylon is a fly entity that never lands.
//-----------------------------------------------------------------------------
bool Physics_TossAtRest(const void* pEnt)
{
	if (!pEnt || !NetMode_LeverOn(sv_toss_skip_resting.GetInt()))
		return false;

	const uint8_t* const p = static_cast<const uint8_t*>(pEnt);
	if (p[ENT_OFF_MOVETYPE] != MOVETYPE_FLY)
		return false;
	if (*reinterpret_cast<const uint32_t*>(p + ENT_OFF_EFLAGS) & EFL_DIRTY_ABSVELOCITY)
		return false;
	if (*reinterpret_cast<const int32_t*>(p + ENT_OFF_GROUNDENT) != -1)
		return false;

	return Physics_VecIsZero(p, ENT_OFF_ABSVELOCITY)
		&& Physics_VecIsZero(p, ENT_OFF_BASEVELOCITY)
		&& Physics_VecIsZero(p, ENT_OFF_ANGVELOCITY);
}

//-----------------------------------------------------------------------------
// Purpose: Runs the command simulation for fake players
//-----------------------------------------------------------------------------
static void Physics_SimulateBot(CPlayer* pPlayer)
{
	if (!BotCmd_RunFrame(pPlayer))
		pPlayer->RunNullCommand();
}

// Bot commands run outside PhysicsSimulate, so its player-sim flag must be set here:
// RunNullCommand (script SetAbsAngles on a player) only refuses to nest while it is,
// and a nested null command clears the running command's pointer mid-move.
class CBotSimFlagScope
{
public:
	CBotSimFlagScope(void)
	{
		ParallelMoveEngine_s engine;
		ParallelMove_GetEngine(engine);
		m_pbInSim = engine.m_pbInSim;
		if (!m_pbInSim)
		{
			static bool s_bWarned = false;
			if (!s_bWarned)
			{
				s_bWarned = true;
				Warning(eDLL_T::SERVER, "[BOTSIM] player-sim flag unresolved -- bot commands run without it\n");
			}
			return;
		}
		m_bPrev = *m_pbInSim;
		*m_pbInSim = 1;
	}
	~CBotSimFlagScope(void)
	{
		if (m_pbInSim)
			*m_pbInSim = m_bPrev;
	}

private:
	uint8_t* m_pbInSim = nullptr;
	uint8_t  m_bPrev = 0;
};

void Physics_RunBotSimulation(bool bSimulating)
{
	if (!sv_simulateBots.GetBool())
		return;

	BotManager_Think();

	const CBotSimFlagScope simFlag;

	if (ParallelMove_Enabled())
	{
		CPlayer* bots[MAX_PLAYERS];
		int nBots = 0;
		for (int i = 0; i < g_ServerGlobalVariables->maxClients && nBots < MAX_PLAYERS; i++)
		{
			const CClient* const pClient = g_pServer->GetClient(i);
			if (!pClient->IsActive() || !pClient->IsFakeClient())
				continue;
			CPlayer* const pPlayer = UTIL_PlayerByIndex(pClient->GetHandle());
			const edict_t nEdict = pPlayer ? pPlayer->GetEdict() : FL_EDICT_INVALID;
			if (nEdict < 1 || nEdict == FL_EDICT_INVALID)
				continue;
			bots[nBots++] = pPlayer;
		}
		ParallelMove_Run(bots, nBots, &Physics_SimulateBot);
		return;
	}

	for (int i = 0; i < g_ServerGlobalVariables->maxClients; i++)
	{
		const CClient* const pClient = g_pServer->GetClient(i);

		if (pClient->IsActive() && pClient->IsFakeClient())
		{
			CPlayer* const pPlayer = UTIL_PlayerByIndex(pClient->GetHandle());
			if (!pPlayer)
				continue;

			const edict_t nEdict = pPlayer->GetEdict();
			if (nEdict < 1 || nEdict == FL_EDICT_INVALID)
				continue;

			if (BotCmd_RunFrame(pPlayer))
				continue;

			pPlayer->RunNullCommand();
		}
	}
}

//-----------------------------------------------------------------------------
// Purpose: Runs the main physics simulation loop against all entities ( except players )
//-----------------------------------------------------------------------------
void Physics_RunThinkFunctions(bool bSimulating)
{
	const CBenchScope bench(BENCH_THINK);
	BenchPlayers_Frame();
	{
		const CBenchScope benchBots(BENCH_BOTSIM);
		Physics_RunBotSimulation(bSimulating);
	}
	HitboxDebug_DrawFrame();
	HeadGlitch_Frame();
	{
		const CBenchScope benchEngine(BENCH_ENGTHINK);
		v_Physics_RunThinkFunctions(bSimulating);
	}
	ParallelPostThink_Digest();
}

///////////////////////////////////////////////////////////////////////////////
void VPhysics_Main::Detour(const bool bAttach) const
{
	DetourSetup(&v_Physics_RunThinkFunctions, &Physics_RunThinkFunctions, bAttach);
}
