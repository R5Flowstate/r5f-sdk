//=============================================================================//
//
// Purpose: player simulation scheduler for parallel movement.
//
// Each player's command processing for the tick runs on its own fiber on the
// server frame thread, in player order. A fiber that reaches ProcessMovement
// saves the per-command engine globals and yields; once every fiber has
// yielded or finished, the pending movement steps run, then the fibers resume
// in player order, each with its own globals restored. Serial code (command
// setup, FinishMove, weapons, impacts) therefore runs exactly as before, one
// player at a time; only the movement steps of a round are batched.
//
//=============================================================================//
#ifndef PARALLEL_MOVEMENT_H
#define PARALLEL_MOVEMENT_H

#include "thirdparty/detours/include/idetour.h"

class CPlayer;

typedef void (*ParallelMoveTask_t)(CPlayer* pPlayer);

// True when this tick's player simulations go through the scheduler.
bool ParallelMove_Enabled(void);

// Mode sv_parallel_movement -1 resolves to; a cfg or console value still wins.
void ParallelMove_SetBootMode(int nMode);

// Runs pfnTask for every player through the scheduler; server frame thread only.
void ParallelMove_Run(CPlayer* const* ppPlayers, int nPlayers, ParallelMoveTask_t pfnTask);

typedef bool (*ParallelMovePlayerSim_t)(CPlayer* pPlayer, int nPerIteration, bool bFirstIteration);

// The engine simulates players in rounds, calling PhysicsSimulate for each player
// still holding commands. The first call of a round runs the whole round through
// the scheduler and returns the caller's result; the round's later calls return
// their player's cached result.
bool ParallelMove_PlayerRound(CPlayer* pCaller, int nPerIteration, bool bFirstIteration, ParallelMovePlayerSim_t pfnSim);

// The player in an edict slot only when its client is active and the entity is
// a real player; slots of disconnected or connecting clients hold stale pointers.
CPlayer* ParallelMove_LivePlayerByEdict(int nEdict);

// Engine state a player command runs on, as resolved at boot.
struct ParallelMoveEngine_s
{
	uint8_t* m_pMoveData;        // the CMoveData RunCommand fills
	uint8_t* m_pGameMovement;    // the CGameMovement singleton
	uint8_t* m_pProcessMovement; // the engine function, not the detour trampoline
	int32_t* m_pPredSlotA;       // StartCommand prediction globals
	int32_t* m_pPredSlotB;
	int32_t* m_pPredSeed;
	void**   m_pPredPlayer;
	void**   m_pSimEntity;       // entity the think loop is simulating
	float*   m_pflSimTime;       // PhysicsSimulate's player-sim globals
	uint8_t* m_pbInSim;
	void**   m_pSimPlayer;
};
void ParallelMove_GetEngine(ParallelMoveEngine_s& out);

// A weapon frame: like the world lock, and in a whole command on a worker it
// first waits out every movement step in flight (lag compensation moves other players).
void ParallelMove_FireEnter(void);
void ParallelMove_FireLeave(void);

// Recursive; both are no-ops off the movement workers and post tasks.
bool ParallelMove_InWorkerStep(void);
void ParallelMove_LockEnter(void);
void ParallelMove_LockLeave(void);

// Marks this thread as running one item of a parallel post pass: the world
// lock then serializes it like a movement step (without step globals).
void ParallelMove_SetPostTask(bool bActive);

// A movement step or a post task is running on this thread.
bool ParallelMove_InWorkerTask(void);

typedef void (*ParallelMoveItem_t)(int nItem);

// Runs pfnItem(0 .. nItems - 1) on the engine job workers and the calling
// thread; returns once every item has finished. The caller must be the frame
// thread or an engine job worker; a second fan-out while one runs goes serial.
bool ParallelMove_ForEachReady(void);
void ParallelMove_ForEach(int nItems, ParallelMoveItem_t pfnItem);

// Held around engine work a movement worker must not run alongside another:
// serializes workers and presents the holder as the server frame thread with
// its own step's prediction globals. A no-op off the movement workers and post tasks.
class CParallelMoveWorldLock
{
public:
	CParallelMoveWorldLock(void);
	~CParallelMoveWorldLock(void);

	CParallelMoveWorldLock(const CParallelMoveWorldLock&) = delete;
	CParallelMoveWorldLock& operator=(const CParallelMoveWorldLock&) = delete;

private:
	bool m_bHeld;
};

// Held around a server script callback that runs inside a player's command but
// whose effects and sounds the client does not predict: that player then
// receives them too. Holds the world lock for its lifetime.
class CPredictionSuppressOff
{
public:
	CPredictionSuppressOff(void);
	~CPredictionSuppressOff(void);

	CPredictionSuppressOff(const CPredictionSuppressOff&) = delete;
	CPredictionSuppressOff& operator=(const CPredictionSuppressOff&) = delete;

private:
	CParallelMoveWorldLock m_lock;
	void*   m_pSavedHost;
	uint8_t m_bSavedEvent;
};

///////////////////////////////////////////////////////////////////////////////
class VParallelMovement : public IDetour
{
	virtual void GetAdr(void) const;
	virtual void GetFun(void) const;
	virtual void GetVar(void) const;
	virtual void GetCon(void) const { }
	virtual void Detour(const bool bAttach) const;
};
///////////////////////////////////////////////////////////////////////////////

#endif // PARALLEL_MOVEMENT_H
