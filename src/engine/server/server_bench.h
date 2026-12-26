//=============================================================================//
//
// Purpose: per-tick server cost census ([BENCH]) and the bench_players load
// harness. Phases are timed with the TSC around the hooks that already wrap
// them, so an idle census costs one relaxed load per scope.
//
//=============================================================================//
#ifndef SERVER_BENCH_H
#define SERVER_BENCH_H

#include "thirdparty/detours/include/idetour.h"

#include <atomic>
#include <cstdint>
#include <intrin.h>

enum BenchPhase_t : int
{
	BENCH_THINK = 0, // Physics_RunThinkFunctions: bot and human commands plus entity thinks
	BENCH_USERCMD,   // one player command (count = commands)
	BENCH_MOVE,      // gamemovement inside a command
	BENCH_WEAPON,    // ItemPostFrame inside a command
	BENCH_SCRIPT,    // server VM function calls, wherever they happen
	BENCH_GAMEFRAME, // CServerGameDLL::GameFrame
	BENCH_SCM,       // SendClientMessages on the frame thread (pack, merge, waits)
	BENCH_MERGE,     // snapshot bucket merges
	BENCH_SEND,      // CClient::SendSnapshot, on job workers (count = snapshots)
	BENCH_PACK,      // entity pack: job fan-out and wait, frame thread
	BENCH_PACKITEM,  // one pack job item, any thread (count = items)
	BENCH_TRANSMIT,  // per-client transmit sets
	BENCH_SENDJOBS,  // per-client send fan-out
	BENCH_SHED,      // catch-up ticks that skipped the snapshot (count only)
	BENCH_SQTHREADS, // script VM frame: resumes waiting script threads
	BENCH_LAGCOMP,   // lag-compensation history record for every player (contains BENCH_ENTSCRIPT)
	BENCH_ENTSCRIPT, // threat detection: wait for the gather job, then apply its results
	BENCH_JOBWAIT,   // frame thread blocked on job completion
	BENCH_WORLDWAIT, // movement steps waiting for the parallel-movement world lock (any thread)
	BENCH_WORLDHOLD, // movement steps holding it, outermost scopes (count = acquisitions)
	BENCH_BOTSIM,    // bot simulation pass, frame thread
	BENCH_ENGTHINK,  // engine think: human player loop, entity simulation, touch flush
	BENCH_PLAYERLOOP,// engine human player loop
	BENCH_ENTSIM,    // one entity simulate or think outside player simulations (count = entities)
	BENCH_TOSS,      // one projectile toss step, frame thread (count = steps)
	BENCH_LAGSTART,  // lag compensation rewind (count = rewinds)
	BENCH_LAGFINISH, // lag compensation restore
	BENCH_RESUME,    // player simulation fibers running, frame thread (count = resumes)
	BENCH_ROUNDWAIT, // frame thread in the movement round barrier (count = rounds)
	BENCH_ROUNDSTEP, // movement steps the frame thread ran inside the barrier
	BENCH_REPEL,     // player repel pass inside movement, any thread (count = passes)
	BENCH_MOVETRACE, // entity-list traces inside movement steps, any thread (count = traces)
	BENCH_POSTPASS,  // player post wrappers in the human loop, frame thread (count = players)
	BENCH_POSTHOIST, // hoisted animation pass, frame thread wall (count = passes)
	BENCH_POSTANIM,  // one hoisted animation block, any thread (count = blocks)
	BENCH_MOVELIST,  // entity list past its inline slots copied for a worker step (count = steps)
	BENCH_THREATJOB, // threat detection gather job, wall on its thread (count = jobs)
	BENCH_THREATLISTENER, // one threat listener pass, any thread (count = listeners)
	BENCH_SENDLAG,   // human snapshot send finished after SendClientMessages returned, from that return
	BENCH_SENDINSCM, // human snapshot send finished while SendClientMessages ran (count only)
	BENCH_SENDPENDING, // last tick's send job still running when the next SendClientMessages starts (wait)
	BENCH_BONEPREFILL, // player bone caches built after the human loop, frame thread wall (count = passes)
	BENCH_BONEITEM,  // one player's bone cache build in that pass, any thread (count = players)
	BENCH_PARENTPREFILL, // attachment parents' bone caches built before the loop's partition flush, frame thread wall
	BENCH_PARENTITEM, // one parent's bone cache build in that pass, any thread (count = parents)
	BENCH_TOSSSWEEP, // the move sweep inside a projectile toss step, frame thread (count = sweeps)
	BENCH_COUNT
};

inline std::atomic<bool> g_bBenchProfile{ false };
inline std::atomic<bool> g_bBenchTraces{ false };

// Player command nesting on this thread; a new serial starts every command.
inline thread_local int      g_nBenchCmdDepth = 0;
inline thread_local uint32_t g_nBenchCmdSerial = 0;

// While a movement-scheduler fiber runs: TSC it has spent parked so far. Scopes
// on that fiber leave the parked time out, so they count only their own work.
inline thread_local const uint64_t* g_pBenchParkedTsc = nullptr;

void BenchProfile_Add(const BenchPhase_t ePhase, const uint64_t nTsc);

// One engine trace from IEngineTrace::TraceRayFiltered; pCaller is the code that issued it.
void BenchTraces_Record(const void* pRay, const unsigned int nMask, const void* pFilter,
	const void* pCaller, const uint64_t nTsc);

class CBenchCommandScope
{
public:
	CBenchCommandScope(void)
	{
		++g_nBenchCmdDepth;
		++g_nBenchCmdSerial;
	}
	~CBenchCommandScope()
	{
		--g_nBenchCmdDepth;
	}

	CBenchCommandScope(const CBenchCommandScope&) = delete;
	CBenchCommandScope& operator=(const CBenchCommandScope&) = delete;
};

// Snapshot composition for the next [BENCH] report; call before the engine packs.
void BenchProfile_SnapshotCensus(void);

// Edicts in the last snapshot pack list (union over recipients); 0 before the first pack.
int BenchProfile_LastPackList(const uint16_t** ppList);
// Engine view of one edict: its ServerClass name (null when not networked) and edict state flags.
bool BenchProfile_EdictNet(const int nEdict, const char** ppszServerClass, uint16_t* pnFlags);

// Called before and after every engine frame; FrameEnd only for frames that ran.
void BenchProfile_FrameBegin(void);
void BenchProfile_FrameEnd(const long long nWorkUs);

class CBenchScope
{
public:
	explicit CBenchScope(const BenchPhase_t ePhase)
		: m_ePhase(ePhase), m_nStart(g_bBenchProfile.load(std::memory_order_relaxed) ? __rdtsc() : 0)
		, m_nParkedStart(g_pBenchParkedTsc ? *g_pBenchParkedTsc : 0)
	{
	}
	~CBenchScope()
	{
		if (!m_nStart)
			return;
		const uint64_t nParked = g_pBenchParkedTsc ? *g_pBenchParkedTsc - m_nParkedStart : 0;
		BenchProfile_Add(m_ePhase, __rdtsc() - m_nStart - nParked);
	}

	CBenchScope(const CBenchScope&) = delete;
	CBenchScope& operator=(const CBenchScope&) = delete;

private:
	BenchPhase_t m_ePhase;
	uint64_t     m_nStart;
	uint64_t     m_nParkedStart;
};

// Snapshot sub-phase probes; observe only, timed while the census is on.
///////////////////////////////////////////////////////////////////////////////
class VBenchProbes : public IDetour
{
	virtual void GetAdr(void) const;
	virtual void GetFun(void) const;
	virtual void GetVar(void) const { }
	virtual void GetCon(void) const { }
	virtual void Detour(const bool bAttach) const;
};
///////////////////////////////////////////////////////////////////////////////

// Per-frame bot arming for bench_players; called from the bot simulation pass.
void BenchPlayers_Frame(void);
void BenchPlayers_LevelShutdown(void);

#endif // SERVER_BENCH_H
