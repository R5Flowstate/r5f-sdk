//=============================================================================//
//
// Purpose: player simulation scheduler for parallel movement.
//
// sv_parallel_movement 1 runs every movement step on the frame thread when its
// player resumes: engine behaviour is unchanged, which validates the
// interleaving and the globals hand-off.
//
// sv_parallel_movement 2 runs the round's movement steps on worker threads,
// each on its own copies of CGameMovement, CMoveData, CGlobalVars and the move
// helper (engine reads of gpGlobals and the helper are redirected per thread,
// see game_globals.cpp). Side effects movement reaches -- script calls, sound,
// touch links and the helpers that address the global CMoveData directly --
// run under one world lock that also presents the worker as the frame thread.
//
//=============================================================================//
#include "core/stdafx.h"
#include "tier0/dbg.h"
#include "tier0/threadtools.h"
#include "tier0/jobthread.h"
#include "tier1/cvar.h"
#include "public/tier0/memaddr.h"
#include "engine/enginetrace.h"
#include "engine/server/server_bench.h"
#include "game/server/movehelper_server.h"
#include "game/server/player.h"
#include "game/server/util_server.h"
#include "game/server/game_globals.h"
#include "game/server/command_redirect.h"
#include "game/server/sound.h"
#include "game/server/vscript_server_natives.h"
#include "engine/server/server.h"
#include "engine/client/client.h"
#include "parallel_movement.h"

#include <atomic>
#include <cstring>

static ConVar sv_parallel_movement("sv_parallel_movement", "-1", FCVAR_RELEASE,
	"Player simulations go through the movement scheduler (needs the 120 Hz netmode or -parallel_movement; "
	"-noparallel_movement never). -1 = auto (2 in the 120 Hz netmode, else 0); 0 = off; "
	"1 = each movement step runs on the frame thread when its player resumes; "
	"2 = a round's movement steps run on the engine job workers. 3/4 = diagnostics: steps on copies "
	"run on the frame thread at resume, copied at the pause (3) or at resume (4).",
	true, -1.f, true, 4.f);

static ConVar sv_parallel_pipeline("sv_parallel_pipeline", "1", FCVAR_RELEASE,
	"With sv_parallel_movement 2 and -parallel_commands: a parked player's movement step goes to the job workers "
	"at once and the player resumes as soon as its step is done, with no round barrier. Serial code stays on the "
	"frame thread, under the world lock.");
static ConVar sv_parallel_pipe_wake("sv_parallel_pipe_wake", "0", FCVAR_RELEASE,
	"Pipelined movement: 1 = a batch armed while the frame thread is about to run a step itself wakes one "
	"worker fewer, and none for a single step; 0 = one worker per step.");
static ConVar sv_parallel_pipe_wake_cap("sv_parallel_pipe_wake_cap", "0", FCVAR_RELEASE,
	"With sv_parallel_pipe_wake 1: most workers one armed batch wakes; awake workers still take the rest. 0 = no cap.",
	true, 0.f, true, 64.f);
static ConVar sv_parallel_pipe_wake_stats("sv_parallel_pipe_wake_stats", "0", FCVAR_DEVELOPMENTONLY,
	"Logs [PMOVE-WAKE] every 5 s: pipelined batches armed, workers woken, single steps left to the frame thread.");
static ConVar sv_parallel_pipe_drain("sv_parallel_pipe_drain", "1", FCVAR_RELEASE,
	"Pipelined movement: this many job workers stay on the step queue through the pass, spinning instead of waiting "
	"for a wake; batches they can cover wake nobody. 0 = off.", true, 0.f, true, 4.f);
static ConVar sv_parallel_pipe_drain_spin_us("sv_parallel_pipe_drain_spin_us", "300", FCVAR_RELEASE,
	"With sv_parallel_pipe_drain: a drain worker that finds no step for this long leaves the queue to the normal wakes.",
	true, 10.f, true, 5000.f);
static ConVar sv_parallel_commands("sv_parallel_commands", "0", FCVAR_RELEASE,
	"With sv_parallel_movement 2 and -parallel_commands: each player's commands of a round run whole on the engine "
	"job workers, serial parts under the world lock, movement steps outside it.");

static int s_nBootMode = 0;

static int PMove_ConfiguredMode(void)
{
	const int nMode = sv_parallel_movement.GetInt();
	return nMode < 0 ? s_nBootMode : nMode;
}

//-----------------------------------------------------------------------------
// Engine anchors
//-----------------------------------------------------------------------------
static constexpr ptrdiff_t GLOBALS_OFF_CLOCK     = 0x10; // curTime .. frameTime
static constexpr size_t    GLOBALS_CLOCK_SIZE    = 0x24;
static constexpr size_t    GLOBALS_COPY_SIZE     = 0x400; // covers CGlobalVars
static constexpr size_t    MOVEDATA_SIZE         = 0x180;
static constexpr size_t    GAMEMOVEMENT_SIZE     = 0x630; // from the scalar deleting destructor
static constexpr ptrdiff_t GAMEMOVEMENT_OFF_MV   = 0x10;  // CMoveData* of the running step
static constexpr ptrdiff_t GAMEMOVEMENT_OFF_LIST = 0x478; // CTraceListData*, allocated on first use
static constexpr size_t    MOVEHELPER_SIZE       = 0x30;
static constexpr ptrdiff_t MOVEHELPER_OFF_TOUCH  = 0x10;  // CUtlVector<touchlist_t>, after vtable and host
static constexpr size_t    MOVEHELPER_TOUCH_SIZE = MOVEHELPER_SIZE - MOVEHELPER_OFF_TOUCH;

static uint8_t* s_pMoveData = nullptr;      // the CMoveData RunCommand fills
static uint8_t* s_pGameMovement = nullptr;  // the CGameMovement singleton
static uint8_t* s_pProcessMovementEntry = nullptr; // the engine function, not the detour trampoline
static int32_t* s_pPredSlotA = nullptr;     // StartCommand prediction globals
static int32_t* s_pPredSlotB = nullptr;
static int32_t* s_pPredSeed = nullptr;
static void**   s_pPredPlayer = nullptr;

// IPredictionSystem list. PhysicsSimulate sets every system's suppress host to the
// predicting player around its commands; recipient filters drop that player from
// predicted sounds and effects. It must follow the player across a park.
static uint8_t** s_ppPredictionSystems = nullptr;
static constexpr ptrdiff_t PREDSYS_OFF_NEXT           = 0x08;
static constexpr ptrdiff_t PREDSYS_OFF_SUPPRESS_HOST  = 0x18;
static constexpr ptrdiff_t PREDSYS_OFF_SUPPRESS_EVENT = 0x20;

static int64_t (*v_ProcessMovement)(void* pGameMovement, void* pPlayer, void* pMoveData) = nullptr;
static void    (*v_MoveDataStepA)(void* a1) = nullptr;
static int64_t (*v_MoveDataStepB)(void* a1, void* a2, void* a3, int64_t a4, int a5) = nullptr;
static void**  (*v_EmitSound)(int64_t a1, int64_t a2, float a3, float a4, int64_t a5) = nullptr;
static int*    (*v_TouchLinkAdd)(int64_t a1, int64_t a2) = nullptr;
static void    (*v_TouchLinkRemove)(int64_t a1, int64_t a2) = nullptr;

//-----------------------------------------------------------------------------
// The engine state one command sets before ProcessMovement and reads after it.
// The helper's touch list is not part of it: its storage changes owners when a
// worker's touches are handed to the engine helper.
//-----------------------------------------------------------------------------
struct PMoveGlobals_s
{
	uint8_t m_clock[GLOBALS_CLOCK_SIZE];
	uint8_t m_moveData[MOVEDATA_SIZE];
	uint8_t m_gameMovement[GAMEMOVEMENT_SIZE - 8];
	void*   m_pHelperHost;
	int32_t m_nPredSlotA;
	int32_t m_nPredSlotB;
	int32_t m_nPredSeed;
	void*   m_pPredPlayer;
	void*   m_pSimEntity;     // entity the think loop is simulating
	void*   m_pSimPlayer;     // player PhysicsSimulate is running
	float   m_flPlayerSimTime;
	uint8_t m_bInPlayerSim;
	void*   m_pSuppressHost;
	uint8_t m_bSuppressEvent;
};

// Set by the player loop and PhysicsSimulate for the player being simulated.
static void**   s_ppSimEntity = nullptr;
static void**   s_ppSimPlayer = nullptr;
static float*   s_pflPlayerSimTime = nullptr;
static uint8_t* s_pbInPlayerSim = nullptr;

static void PMove_SaveSuppress(PMoveGlobals_s& g)
{
	const uint8_t* const pSystem = *s_ppPredictionSystems;
	g.m_pSuppressHost = pSystem ? *reinterpret_cast<void* const*>(pSystem + PREDSYS_OFF_SUPPRESS_HOST) : nullptr;
	g.m_bSuppressEvent = pSystem ? pSystem[PREDSYS_OFF_SUPPRESS_EVENT] : 0;
}

static void PMove_SetSuppress(void* const pHost, const uint8_t bEvent)
{
	for (uint8_t* pSystem = *s_ppPredictionSystems; pSystem;
		pSystem = *reinterpret_cast<uint8_t**>(pSystem + PREDSYS_OFF_NEXT))
	{
		*reinterpret_cast<void**>(pSystem + PREDSYS_OFF_SUPPRESS_HOST) = pHost;
		pSystem[PREDSYS_OFF_SUPPRESS_EVENT] = bEvent;
	}
}

static void PMove_LoadSuppress(const PMoveGlobals_s& g)
{
	PMove_SetSuppress(g.m_pSuppressHost, g.m_bSuppressEvent);
}

static void PMove_SaveSimGlobals(PMoveGlobals_s& g)
{
	g.m_pSimEntity = *s_ppSimEntity;
	g.m_pSimPlayer = *s_ppSimPlayer;
	g.m_flPlayerSimTime = *s_pflPlayerSimTime;
	g.m_bInPlayerSim = *s_pbInPlayerSim;
	PMove_SaveSuppress(g);
}

static void PMove_LoadSimGlobals(const PMoveGlobals_s& g)
{
	*s_ppSimEntity = g.m_pSimEntity;
	*s_ppSimPlayer = g.m_pSimPlayer;
	*s_pflPlayerSimTime = g.m_flPlayerSimTime;
	*s_pbInPlayerSim = g.m_bInPlayerSim;
	PMove_LoadSuppress(g);
}

static void PMove_SaveGlobals(PMoveGlobals_s& g)
{
	PMove_SaveSimGlobals(g);
	memcpy(g.m_clock, reinterpret_cast<uint8_t*>(g_pEngineGlobals) + GLOBALS_OFF_CLOCK, GLOBALS_CLOCK_SIZE);
	memcpy(g.m_moveData, s_pMoveData, MOVEDATA_SIZE);
	memcpy(g.m_gameMovement, s_pGameMovement + 8, sizeof(g.m_gameMovement));
	memcpy(&g.m_pHelperHost, reinterpret_cast<uint8_t*>(s_MoveHelperServer) + 8, sizeof(void*));
	g.m_nPredSlotA = *s_pPredSlotA;
	g.m_nPredSlotB = *s_pPredSlotB;
	g.m_nPredSeed = *s_pPredSeed;
	g.m_pPredPlayer = *s_pPredPlayer;
}

static void PMove_LoadGlobals(const PMoveGlobals_s& g)
{
	PMove_LoadSimGlobals(g);
	memcpy(reinterpret_cast<uint8_t*>(g_pEngineGlobals) + GLOBALS_OFF_CLOCK, g.m_clock, GLOBALS_CLOCK_SIZE);
	memcpy(s_pMoveData, g.m_moveData, MOVEDATA_SIZE);
	memcpy(s_pGameMovement + 8, g.m_gameMovement, sizeof(g.m_gameMovement));
	memcpy(reinterpret_cast<uint8_t*>(s_MoveHelperServer) + 8, &g.m_pHelperHost, sizeof(void*));
	*s_pPredSlotA = g.m_nPredSlotA;
	*s_pPredSlotB = g.m_nPredSlotB;
	*s_pPredSeed = g.m_nPredSeed;
	*s_pPredPlayer = g.m_pPredPlayer;
}

//-----------------------------------------------------------------------------
// A movement step's private engine objects, kept per task slot across ticks so
// the trace list and touch list storage the engine allocates are reused.
//-----------------------------------------------------------------------------
struct alignas(16) PMoveWork_s
{
	alignas(16) uint8_t m_gameMovement[GAMEMOVEMENT_SIZE];
	alignas(16) uint8_t m_moveData[MOVEDATA_SIZE];
	alignas(16) uint8_t m_globals[GLOBALS_COPY_SIZE];
	alignas(16) uint8_t m_helper[MOVEHELPER_SIZE];
	uint8_t*            m_pTraceList;   // CTraceListData from the engine trace allocator
	uint8_t*            m_pListHeap;    // entries of a list past the inline slots, engine allocator
	int64_t             m_nListHeapCap;
	bool                m_bListOnHeap;  // m_pTraceList's entries live in m_pListHeap
	CGlobalVars*        m_pGlobals;
	void*               m_pPlayer;
	int64_t             m_nResult;
};

// CTraceListData: entries CUtlMemory at +8 {elements, capacity, grow size; -1 = the 64
// inline 16-byte slots at +40}, entry count at +1064. Growth reallocates through the
// engine allocator, and a grow size >= 0 marks the elements as heap the list owns.
static constexpr size_t    TRACELIST_SIZE         = 1120;
static constexpr ptrdiff_t TRACELIST_OFF_ELEMENTS = 0x08;
static constexpr ptrdiff_t TRACELIST_OFF_CAPACITY = 0x10;
static constexpr ptrdiff_t TRACELIST_OFF_GROWSIZE = 0x18;
static constexpr ptrdiff_t TRACELIST_OFF_INLINE   = 0x28;
static constexpr ptrdiff_t TRACELIST_OFF_COUNT    = 0x428;
static constexpr size_t    TRACELIST_ENTRY_SIZE   = 16;
static constexpr int64_t   TRACELIST_MAX_COPY     = 8192;
static constexpr int       ENGINETRACE_SLOT_ALLOC_LIST = 14;

//-----------------------------------------------------------------------------
// Tasks and fibers
//-----------------------------------------------------------------------------
enum PMoveTaskState_t
{
	PMTASK_READY,     // runs at the next pass
	PMTASK_YIELDED,   // parked at ProcessMovement
	PMTASK_DONE
};

// A whole-command task's own copy of the engine's per-command globals; the
// thread running it reads and writes these through the command redirect.
struct PMoveCommandState_s
{
	int32_t m_nPredSlotA;
	int32_t m_nPredSlotB;
	int32_t m_nPredSeed;
	void*   m_pPredPlayer;
	void*   m_pSimEntity;
	float   m_flSimTime;
	uint8_t m_bInSim;
	void*   m_pSimPlayer;
};

struct alignas(16) PMoveTask_s
{
	LPVOID             m_pFiber;
	ParallelMoveTask_t m_pfnTask;
	CPlayer*           m_pPlayer;
	PMoveTaskState_t   m_eState;
	bool               m_bWholeCommand; // runs start to finish on one thread, no fiber
	bool               m_bOwnState;     // its thread reads its own prediction and sim globals
	bool               m_bWorkerStep;   // the parked step runs on a worker
	bool               m_bDispatched;   // that step has been handed out
	std::atomic<bool>  m_bStepDone;
	uint64_t           m_nParkedTsc;   // census: TSC spent switched out, ever
	uint64_t           m_nYieldTsc;    // census: when it last switched out, 0 = not this tick
	PMoveGlobals_s     m_saved;
	PMoveWork_s        m_work;
	PMoveCommandState_s m_cmd;
};

static constexpr int    PMOVE_MAX_TASKS     = 128;
static constexpr SIZE_T PMOVE_FIBER_COMMIT  = 64 * 1024;
static constexpr SIZE_T PMOVE_FIBER_RESERVE = 1024 * 1024;

static PMoveTask_s  s_tasks[PMOVE_MAX_TASKS];
static LPVOID       s_pSchedulerFiber = nullptr;
static PMoveTask_s* s_pRunning = nullptr;      // frame thread only
static bool         s_bPipeline = false;       // frame thread only
static DWORD        s_nPipelineThread = 0;     // the frame thread while a pipelined run is active
static int          s_nMode = 0;               // sv_parallel_movement latched for the run

static thread_local PMoveTask_s* t_pWorkerTask = nullptr;
static thread_local bool         t_bPostTask = false;

static void WINAPI PMove_FiberProc(LPVOID pParam)
{
	PMoveTask_s* const pTask = static_cast<PMoveTask_s*>(pParam);
	for (;;)
	{
		pTask->m_pfnTask(pTask->m_pPlayer);
		pTask->m_eState = PMTASK_DONE;
		SwitchToFiber(s_pSchedulerFiber);
	}
}

static bool PMove_EnsureFibers(const int nTasks)
{
	if (!s_pSchedulerFiber)
	{
		s_pSchedulerFiber = IsThreadAFiber() ? GetCurrentFiber() : ConvertThreadToFiberEx(nullptr, FIBER_FLAG_FLOAT_SWITCH);
		if (!s_pSchedulerFiber)
		{
			Warning(eDLL_T::SERVER, "[PMOVE-SCHED] frame thread could not become a fiber (%lu)\n", GetLastError());
			return false;
		}
	}
	for (int i = 0; i < nTasks; ++i)
	{
		if (s_tasks[i].m_pFiber)
			continue;
		s_tasks[i].m_pFiber = CreateFiberEx(PMOVE_FIBER_COMMIT, PMOVE_FIBER_RESERVE, FIBER_FLAG_FLOAT_SWITCH,
			&PMove_FiberProc, &s_tasks[i]);
		if (!s_tasks[i].m_pFiber)
		{
			Warning(eDLL_T::SERVER, "[PMOVE-SCHED] fiber %d could not be created (%lu)\n", i, GetLastError());
			return false;
		}
	}
	return true;
}

//-----------------------------------------------------------------------------
// World lock: what movement reaches outside its own objects runs one worker at
// a time, as the frame thread, with the step's prediction globals in place.
//-----------------------------------------------------------------------------
static CRITICAL_SECTION s_worldLock;
static bool             s_bWorldLockInit = false;
static thread_local int t_nWorldDepth = 0;

static ConVar sv_parallel_world_spin("sv_parallel_world_spin", "1", FCVAR_RELEASE | FCVAR_ACCESSIBLE_FROM_THREADS,
	"Movement world lock: 1 = spin (holds are a microsecond, and a critical section sends queued workers "
	"to sleep in the kernel and pays a wake for each); 0 = critical section. Change it between frames only.");

// Spin lock for the world lock; the owner check is t_nWorldDepth.
static std::atomic<uint32_t> s_worldSpin{ 0 };
static thread_local bool     t_bWorldSpin = false;

static void PMove_WorldSpinEnter(void)
{
	for (uint32_t nSpins = 0;; ++nSpins)
	{
		if (s_worldSpin.load(std::memory_order_relaxed) == 0
			&& s_worldSpin.exchange(1, std::memory_order_acquire) == 0)
			return;
		if (nSpins < 4096)
			YieldProcessor();
		else
			SwitchToThread();
	}
}
static thread_local PMoveGlobals_s t_worldSaved;
static thread_local ThreadId_t t_nWorldPrevFrameThread = 0;
static thread_local JobID_t t_nWorldPrevFrameJob = 0;
static thread_local uint64_t t_nWorldHoldStart = 0;

CParallelMoveWorldLock::CParallelMoveWorldLock(void)
	: m_bHeld(ParallelMove_InWorkerTask())
{
	if (m_bHeld)
		ParallelMove_LockEnter();
}

CParallelMoveWorldLock::~CParallelMoveWorldLock(void)
{
	if (m_bHeld)
		ParallelMove_LockLeave();
}

bool ParallelMove_InWorkerStep(void)
{
	return t_pWorkerTask != nullptr;
}

void ParallelMove_GetEngine(ParallelMoveEngine_s& out)
{
	out.m_pMoveData = s_pMoveData;
	out.m_pGameMovement = s_pGameMovement;
	out.m_pProcessMovement = s_pProcessMovementEntry;
	out.m_pPredSlotA = s_pPredSlotA;
	out.m_pPredSlotB = s_pPredSlotB;
	out.m_pPredSeed = s_pPredSeed;
	out.m_pPredPlayer = s_pPredPlayer;
	out.m_pSimEntity = s_ppSimEntity;
	out.m_pflSimTime = s_pflPlayerSimTime;
	out.m_pbInSim = s_pbInPlayerSim;
	out.m_pSimPlayer = s_ppSimPlayer;
}

void ParallelMove_SetPostTask(const bool bActive)
{
	t_bPostTask = bActive;
}

bool ParallelMove_InWorkerTask(void)
{
	return t_pWorkerTask != nullptr || t_bPostTask;
}

CPredictionSuppressOff::CPredictionSuppressOff(void)
	: m_pSavedHost(nullptr), m_bSavedEvent(0)
{
	const uint8_t* const pSystem = s_ppPredictionSystems ? *s_ppPredictionSystems : nullptr;
	if (!pSystem)
		return;

	m_pSavedHost = *reinterpret_cast<void* const*>(pSystem + PREDSYS_OFF_SUPPRESS_HOST);
	m_bSavedEvent = pSystem[PREDSYS_OFF_SUPPRESS_EVENT];
	PMove_SetSuppress(nullptr, 0);
}

CPredictionSuppressOff::~CPredictionSuppressOff(void)
{
	if (s_ppPredictionSystems)
		PMove_SetSuppress(m_pSavedHost, m_bSavedEvent);
}

void ParallelMove_LockEnter(void)
{
	if (!ParallelMove_InWorkerTask())
		return;

	const bool bProfile = g_bBenchProfile.load(std::memory_order_relaxed);
	const uint64_t nWaitStart = bProfile ? __rdtsc() : 0;
	if (t_nWorldDepth == 0)
	{
		t_bWorldSpin = sv_parallel_world_spin.GetBool();
		if (t_bWorldSpin)
			PMove_WorldSpinEnter();
	}
	if (!t_bWorldSpin)
		EnterCriticalSection(&s_worldLock);
	if (t_nWorldDepth++ == 0)
	{
		if (bProfile)
		{
			t_nWorldHoldStart = __rdtsc();
			BenchProfile_Add(BENCH_WORLDWAIT, t_nWorldHoldStart - nWaitStart);
		}
		else
			t_nWorldHoldStart = 0;

		if (t_pWorkerTask && !t_pWorkerTask->m_bOwnState)
		{
			const PMoveGlobals_s& step = t_pWorkerTask->m_saved;
			t_worldSaved.m_nPredSlotA = *s_pPredSlotA;
			t_worldSaved.m_nPredSlotB = *s_pPredSlotB;
			t_worldSaved.m_nPredSeed = *s_pPredSeed;
			t_worldSaved.m_pPredPlayer = *s_pPredPlayer;
			*s_pPredSlotA = step.m_nPredSlotA;
			*s_pPredSlotB = step.m_nPredSlotB;
			*s_pPredSeed = step.m_nPredSeed;
			*s_pPredPlayer = step.m_pPredPlayer;
		}
		if (t_pWorkerTask)
		{
			PMove_SaveSuppress(t_worldSaved);
			PMove_LoadSuppress(t_pWorkerTask->m_saved);
		}

		// The frame-thread test also matches the running job against the server frame's.
		t_nWorldPrevFrameThread = *g_ThreadServerFrameThreadID;
		t_nWorldPrevFrameJob = *g_CurrentServerFrameJobID;
		*g_ThreadServerFrameThreadID = ThreadGetCurrentId();
		*g_CurrentServerFrameJobID = JT_GetCurrentJob();
	}
}

void ParallelMove_LockLeave(void)
{
	if (!ParallelMove_InWorkerTask())
		return;

	if (--t_nWorldDepth == 0)
	{
		*g_ThreadServerFrameThreadID = t_nWorldPrevFrameThread;
		*g_CurrentServerFrameJobID = t_nWorldPrevFrameJob;
		if (t_pWorkerTask)
		{
			// A whole command sets the host under the lock; keep it for the next hold.
			PMove_SaveSuppress(t_pWorkerTask->m_saved);
			PMove_LoadSuppress(t_worldSaved);
		}
		if (t_pWorkerTask && !t_pWorkerTask->m_bOwnState)
		{
			*s_pPredSlotA = t_worldSaved.m_nPredSlotA;
			*s_pPredSlotB = t_worldSaved.m_nPredSlotB;
			*s_pPredSeed = t_worldSaved.m_nPredSeed;
			*s_pPredPlayer = t_worldSaved.m_pPredPlayer;
		}
		if (t_nWorldHoldStart)
			BenchProfile_Add(BENCH_WORLDHOLD, __rdtsc() - t_nWorldHoldStart);
		if (t_bWorldSpin)
		{
			s_worldSpin.store(0, std::memory_order_release);
			return;
		}
	}
	if (!t_bWorldSpin)
		LeaveCriticalSection(&s_worldLock);
}

//-----------------------------------------------------------------------------
// Whole commands: the serial parts hold the world lock, a movement step holds
// the movement gate shared instead, and a weapon frame takes the gate
// exclusive (lag compensation moves other players). The gate is always taken
// with the world lock released, so neither waits on the other while holding it.
//-----------------------------------------------------------------------------
static SRWLOCK s_moveGate = SRWLOCK_INIT;

static bool PMove_InWholeCommand(void)
{
	return t_pWorkerTask && t_pWorkerTask->m_bWholeCommand;
}

static int PMove_WorldReleaseAll(void)
{
	const int nDepth = t_nWorldDepth;
	for (int i = 0; i < nDepth; ++i)
		ParallelMove_LockLeave();
	return nDepth;
}

static void PMove_WorldReacquire(const int nDepth)
{
	for (int i = 0; i < nDepth; ++i)
		ParallelMove_LockEnter();
}

static thread_local int t_nFireDepth = 0;

// Bots never rewind other players, so their weapon frames skip the gate.
static bool PMove_FireNeedsGate(void)
{
	const CPlayer* pPlayer = nullptr;
	if (PMove_InWholeCommand())
		pPlayer = t_pWorkerTask->m_pPlayer;
	else if (s_bPipeline && !t_pWorkerTask && s_pRunning && GetCurrentThreadId() == s_nPipelineThread)
		pPlayer = s_pRunning->m_pPlayer;
	return pPlayer && !pPlayer->IsBot();
}

void ParallelMove_FireEnter(void)
{
	if (!PMove_FireNeedsGate())
		return ParallelMove_LockEnter();
	if (t_nFireDepth++ == 0)
	{
		const int nWorldDepth = PMove_WorldReleaseAll();
		AcquireSRWLockExclusive(&s_moveGate);
		PMove_WorldReacquire(nWorldDepth);
	}
	ParallelMove_LockEnter();
}

void ParallelMove_FireLeave(void)
{
	ParallelMove_LockLeave();
	if (PMove_FireNeedsGate() && --t_nFireDepth == 0)
		ReleaseSRWLockExclusive(&s_moveGate);
}

// CGameMovement: +0x08 player. Step A returns at once unless this player bool is set, and
// only the player's own step writes it.
static constexpr ptrdiff_t GAMEMOVEMENT_OFF_PLAYER = 0x08;
static constexpr ptrdiff_t PLAYER_OFF_STEPA_ACTIVE = 0x67B8;

// The grapple steps write CMoveData both by absolute address and through
// CGameMovement::mv, and the step's own write lands last. A worker swaps its
// CMoveData into the engine object and points mv at it for the call, so both
// paths alias one buffer as they do on the frame thread.
class CPMoveEngineMoveData
{
public:
	CPMoveEngineMoveData(void* const pGameMovement)
		: m_ppMv(reinterpret_cast<uint8_t**>(reinterpret_cast<uint8_t*>(pGameMovement) + GAMEMOVEMENT_OFF_MV))
		, m_pWorkerMv(*m_ppMv)
	{
		memcpy(m_saved, s_pMoveData, MOVEDATA_SIZE);
		memcpy(s_pMoveData, m_pWorkerMv, MOVEDATA_SIZE);
		*m_ppMv = s_pMoveData;
	}

	~CPMoveEngineMoveData(void)
	{
		memcpy(m_pWorkerMv, s_pMoveData, MOVEDATA_SIZE);
		*m_ppMv = m_pWorkerMv;
		memcpy(s_pMoveData, m_saved, MOVEDATA_SIZE);
	}

private:
	uint8_t** const m_ppMv;
	uint8_t* const  m_pWorkerMv;
	alignas(16) uint8_t m_saved[MOVEDATA_SIZE];
};

static bool PMove_StepOnWorkerMoveData(void* const pGameMovement)
{
	if (!t_pWorkerTask)
		return false;
	const uint8_t* const pMv = *reinterpret_cast<uint8_t* const*>(reinterpret_cast<uint8_t*>(pGameMovement) + GAMEMOVEMENT_OFF_MV);
	return pMv && pMv != s_pMoveData;
}

static void Hook_MoveDataStepA(void* a1)
{
	if (!PMove_StepOnWorkerMoveData(a1))
		return v_MoveDataStepA(a1);

	const uint8_t* const pPlayer = *reinterpret_cast<uint8_t* const*>(reinterpret_cast<uint8_t*>(a1) + GAMEMOVEMENT_OFF_PLAYER);
	if (pPlayer && !pPlayer[PLAYER_OFF_STEPA_ACTIVE])
		return;

	const CParallelMoveWorldLock lock;
	const CPMoveEngineMoveData mv(a1);
	v_MoveDataStepA(a1);
}

static int64_t Hook_MoveDataStepB(void* a1, void* a2, void* a3, int64_t a4, int a5)
{
	if (!PMove_StepOnWorkerMoveData(a1))
		return v_MoveDataStepB(a1, a2, a3, a4, a5);

	const CParallelMoveWorldLock lock;
	const CPMoveEngineMoveData mv(a1);
	return v_MoveDataStepB(a1, a2, a3, a4, a5);
}

static void** Hook_EmitSound(int64_t a1, int64_t a2, float a3, float a4, int64_t a5)
{
	const CParallelMoveWorldLock lock;
	return v_EmitSound(a1, a2, a3, SoundBridge_EmitClass(a4), a5);
}

static int* Hook_TouchLinkAdd(int64_t a1, int64_t a2)
{
	const CParallelMoveWorldLock lock;
	return v_TouchLinkAdd(a1, a2);
}

static void Hook_TouchLinkRemove(int64_t a1, int64_t a2)
{
	const CParallelMoveWorldLock lock;
	v_TouchLinkRemove(a1, a2);
}

// Movement hashes the shared prediction seed straight out of the global; a step
// reading it on a worker gets whichever player the frame thread last parked.
static uint32_t (*v_SharedRandomHash)(uint32_t nSeed, uint32_t nSalt, uint32_t nExtra) = nullptr;
static std::atomic<uint32_t> s_nPhaseSeed{ 0 };

static uint32_t Hook_SharedRandomHash(uint32_t nSeed, uint32_t nSalt, uint32_t nExtra)
{
	const PMoveTask_s* const pTask = t_pWorkerTask;
	if (pTask && !pTask->m_bOwnState && (nSeed == s_nPhaseSeed.load(std::memory_order_relaxed)
		|| nSeed == static_cast<uint32_t>(*s_pPredSeed)))
		nSeed = static_cast<uint32_t>(pTask->m_saved.m_nPredSeed);
	return v_SharedRandomHash(nSeed, nSalt, nExtra);
}

//-----------------------------------------------------------------------------
// Movement step on a worker
//-----------------------------------------------------------------------------
static uint8_t* PMove_AllocTraceList(void)
{
	void* pList = nullptr;
	typedef void(__fastcall* AllocFn_t)(void* pThis, void** ppList);
	const AllocFn_t pfnAlloc = reinterpret_cast<AllocFn_t>(
		(*reinterpret_cast<void***>(g_pEngineTraceServer))[ENGINETRACE_SLOT_ALLOC_LIST]);
	pfnAlloc(g_pEngineTraceServer, &pList);
	return static_cast<uint8_t*>(pList);
}

template <typename T>
static inline T PMove_ListField(const uint8_t* pList, const ptrdiff_t nOffset)
{
	T v;
	memcpy(&v, pList + nOffset, sizeof(T));
	return v;
}

template <typename T>
static inline void PMove_SetListField(uint8_t* pList, const ptrdiff_t nOffset, const T v)
{
	memcpy(pList + nOffset, &v, sizeof(T));
}

// Takes back the heap the slot's list points at before the engine list is
// copied over it: this slot's buffer (perhaps reallocated by the last step),
// or one the engine allocated when the last step grew past the inline slots.
static void PMove_ReclaimListHeap(PMoveWork_s& w)
{
	uint8_t* const pList = w.m_pTraceList;
	uint8_t* const pElements = PMove_ListField<uint8_t*>(pList, TRACELIST_OFF_ELEMENTS);
	const bool bOnHeap = PMove_ListField<int64_t>(pList, TRACELIST_OFF_GROWSIZE) >= 0
		&& pElements && pElements != pList + TRACELIST_OFF_INLINE;

	if (bOnHeap)
	{
		if (!w.m_bListOnHeap && w.m_pListHeap && w.m_pListHeap != pElements)
			MemAllocSingleton()->Free(w.m_pListHeap);
		w.m_pListHeap = pElements;
		w.m_nListHeapCap = PMove_ListField<int64_t>(pList, TRACELIST_OFF_CAPACITY);
	}
	w.m_bListOnHeap = false;
}

static bool PMove_EnsureListHeap(PMoveWork_s& w, const int64_t nCount)
{
	if (w.m_pListHeap && w.m_nListHeapCap >= nCount)
		return true;
	if (w.m_pListHeap)
		MemAllocSingleton()->Free(w.m_pListHeap);
	const int64_t nCap = Max(nCount * 2, static_cast<int64_t>(128));
	w.m_pListHeap = static_cast<uint8_t*>(MemAllocSingleton()->Alloc(static_cast<size_t>(nCap) * TRACELIST_ENTRY_SIZE));
	w.m_nListHeapCap = w.m_pListHeap ? nCap : 0;
	return w.m_pListHeap != nullptr;
}

// The step moves against a copy of the entity list the engine gathered for it;
// a list past its inline slots is copied into this slot's own heap.
static bool PMove_PrepareWork(PMoveTask_s& task, void* pPlayer)
{
	PMoveWork_s& w = task.m_work;

	uint8_t* pEngineList;
	memcpy(&pEngineList, s_pGameMovement + GAMEMOVEMENT_OFF_LIST, sizeof(void*));
	if (!w.m_pTraceList)
		w.m_pTraceList = PMove_AllocTraceList();
	if (!w.m_pTraceList)
		return false;

	if (pEngineList)
	{
		const uint8_t* const pElements = PMove_ListField<uint8_t*>(pEngineList, TRACELIST_OFF_ELEMENTS);
		const bool bInline = pElements == pEngineList + TRACELIST_OFF_INLINE;
		const int64_t nCount = PMove_ListField<int64_t>(pEngineList, TRACELIST_OFF_COUNT);
		if (!bInline && (!pElements || nCount < 0 || nCount > TRACELIST_MAX_COPY))
			return false;

		PMove_ReclaimListHeap(w);
		if (!bInline && !PMove_EnsureListHeap(w, nCount))
		{
			PMove_SetListField<uint8_t*>(w.m_pTraceList, TRACELIST_OFF_ELEMENTS, w.m_pTraceList + TRACELIST_OFF_INLINE);
			PMove_SetListField<int64_t>(w.m_pTraceList, TRACELIST_OFF_CAPACITY, 64);
			PMove_SetListField<int64_t>(w.m_pTraceList, TRACELIST_OFF_GROWSIZE, -1);
			PMove_SetListField<int64_t>(w.m_pTraceList, TRACELIST_OFF_COUNT, 0);
			return false;
		}

		memcpy(w.m_pTraceList, pEngineList, TRACELIST_SIZE);
		if (bInline)
			PMove_SetListField<uint8_t*>(w.m_pTraceList, TRACELIST_OFF_ELEMENTS, w.m_pTraceList + TRACELIST_OFF_INLINE);
		else
		{
			if (g_bBenchProfile.load(std::memory_order_relaxed))
				BenchProfile_Add(BENCH_MOVELIST, 0);
			memcpy(w.m_pListHeap, pElements, static_cast<size_t>(nCount) * TRACELIST_ENTRY_SIZE);
			PMove_SetListField<uint8_t*>(w.m_pTraceList, TRACELIST_OFF_ELEMENTS, w.m_pListHeap);
			PMove_SetListField<int64_t>(w.m_pTraceList, TRACELIST_OFF_CAPACITY, w.m_nListHeapCap);
			w.m_bListOnHeap = true;
		}
	}

	memcpy(w.m_gameMovement, s_pGameMovement, GAMEMOVEMENT_SIZE);
	memcpy(w.m_gameMovement + GAMEMOVEMENT_OFF_LIST, &w.m_pTraceList, sizeof(void*));

	memcpy(w.m_moveData, s_pMoveData, MOVEDATA_SIZE);
	memcpy(w.m_globals, g_pEngineGlobals, GLOBALS_COPY_SIZE);
	w.m_pGlobals = reinterpret_cast<CGlobalVars*>(w.m_globals);

	// vtable and host from the engine helper; the touch list storage stays this slot's.
	memcpy(w.m_helper, s_MoveHelperServer, MOVEHELPER_OFF_TOUCH);
	w.m_pPlayer = pPlayer;
	return true;
}

static void PMove_RunWork(PMoveTask_s& task)
{
	PMoveWork_s& w = task.m_work;
	GameGlobals_SetThreadCell(&w.m_pGlobals);
	GameGlobals_SetThreadMoveHelper(w.m_helper);
	t_pWorkerTask = &task;

	w.m_nResult = v_ProcessMovement(w.m_gameMovement, w.m_pPlayer, w.m_moveData);

	t_pWorkerTask = nullptr;
	GameGlobals_SetThreadMoveHelper(nullptr);
	GameGlobals_SetThreadCell(nullptr);
}

// Back on the player's fiber: the step's results become the engine's.
static int64_t PMove_FinishWork(PMoveTask_s& task)
{
	PMoveWork_s& w = task.m_work;

	memcpy(s_pMoveData, w.m_moveData, MOVEDATA_SIZE);

	uint8_t* const pGm = s_pGameMovement;
	void* pEngineList;
	memcpy(&pEngineList, pGm + GAMEMOVEMENT_OFF_LIST, sizeof(void*));
	memcpy(pGm + 8, w.m_gameMovement + 8, GAMEMOVEMENT_SIZE - 8);
	memcpy(pGm + GAMEMOVEMENT_OFF_LIST, &pEngineList, sizeof(void*));
	void* const pMv = s_pMoveData;
	memcpy(pGm + GAMEMOVEMENT_OFF_MV, &pMv, sizeof(void*));

	memcpy(reinterpret_cast<uint8_t*>(g_pEngineGlobals) + GLOBALS_OFF_CLOCK, w.m_globals + GLOBALS_OFF_CLOCK, GLOBALS_CLOCK_SIZE);

	// The engine helper takes this step's touches; this slot keeps the helper's old storage.
	uint8_t* const pHelperTouch = reinterpret_cast<uint8_t*>(s_MoveHelperServer) + MOVEHELPER_OFF_TOUCH;
	uint8_t swap[MOVEHELPER_TOUCH_SIZE];
	memcpy(swap, pHelperTouch, MOVEHELPER_TOUCH_SIZE);
	memcpy(pHelperTouch, w.m_helper + MOVEHELPER_OFF_TOUCH, MOVEHELPER_TOUCH_SIZE);
	memcpy(w.m_helper + MOVEHELPER_OFF_TOUCH, swap, MOVEHELPER_TOUCH_SIZE);

	return w.m_nResult;
}

//-----------------------------------------------------------------------------
// Dispatch on the engine job pool. Its workers carry the engine thread index
// that per-thread engine state (the partition lock's reentrancy flags) is
// keyed by; a thread the engine never registered aliases the main thread's.
//-----------------------------------------------------------------------------
static PMoveTask_s* s_pItems[PMOVE_MAX_TASKS];
static int          s_nItems = 0;

static uint8_t* s_pJobType = nullptr; // job type the entity pack fans out on
static void (*v_JT_ArmJob)(uint8_t nType, uint32_t nJob) = nullptr;
static void (*v_JT_AddWork)(uint8_t nType, uint32_t nCount) = nullptr;

static std::atomic<int> s_nNextItem{ 0 };

// Steps are claimed in task order by whoever gets there first: a job worker,
// or the frame thread while it waits for the next task it has to resume.
static bool PMove_ClaimAndRun(void)
{
	const int k = s_nNextItem.fetch_add(1, std::memory_order_acq_rel);
	if (k >= s_nItems)
		return false;
	PMove_RunWork(*s_pItems[k]);
	s_pItems[k]->m_bStepDone.store(true, std::memory_order_release);
	return true;
}

static void PMove_JobItem(const int)
{
	PMove_ClaimAndRun();
}

// Arms nCount work units of pfnItem on the job type the entity pack fans out
// on, with the same job record its parallel-for builds; returns the job id.
// Wakes up to nWake idle workers (each a kernel call on this thread); awake
// workers and the job's waiter run the units nobody was woken for.
static uint64_t PMove_ArmJob(void (*pfnItem)(int), const int nCount, const int nWake = -1)
{
	const uint8_t nType = *s_pJobType;
	const uint32_t nJob = JT_AllocateJob();
	JobContext_s* const pJob = &job_JT_Context[nJob];
	uint64_t* const q = reinterpret_cast<uint64_t*>(pJob);
	const uint32_t nGen = static_cast<uint32_t>(q[4] >> 32) & 0xFFFFF000u;
	const uint64_t nJobId = nJob | nGen | JT_JOB_GROUP_BASE_ID;

	q[7] = 1;
	q[0] = 0;
	reinterpret_cast<uint8_t*>(pJob)[16] = nType;
	reinterpret_cast<uint8_t*>(pJob)[17] = 1;
	q[6] = (static_cast<uint64_t>(nCount) | ((nJobId & 0xFFFFFFFFFFFFC000ull) << 16)) << 24;
	q[1] = reinterpret_cast<uint64_t>(pfnItem);
	*reinterpret_cast<uint16_t*>(reinterpret_cast<uint8_t*>(pJob) + 18) = 0;
	*reinterpret_cast<uint64_t*>(reinterpret_cast<uint8_t*>(pJob) + 20) = 1;
	*reinterpret_cast<uint32_t*>(reinterpret_cast<uint8_t*>(pJob) + 28) = 0;
	q[5] = 0;
	v_JT_ArmJob(nType, nJob);
	const int nWakeCount = nWake < 0 ? nCount : Min(nWake, nCount);
	if (nWakeCount > 0)
		v_JT_AddWork(nType, static_cast<uint32_t>(nWakeCount));
	return nJobId;
}

// Hands every parked step not yet handed out to the job workers; returns the
// job to retire, or 0.
static uint64_t PMove_DispatchSteps(const int nTasks)
{
	s_nItems = 0;
	for (int i = 0; i < nTasks; ++i)
	{
		PMoveTask_s& task = s_tasks[i];
		if (task.m_eState == PMTASK_YIELDED && task.m_bWorkerStep && !task.m_bDispatched)
		{
			task.m_bDispatched = true;
			task.m_bStepDone.store(false, std::memory_order_relaxed);
			s_pItems[s_nItems++] = &task;
		}
	}
	if (!s_nItems)
		return 0;
	// Movement reads the player-sim flag and time; a round's steps share them.
	PMove_LoadSimGlobals(s_pItems[0]->m_saved);
	s_nPhaseSeed.store(static_cast<uint32_t>(*s_pPredSeed), std::memory_order_relaxed);
	s_nNextItem.store(0, std::memory_order_release);
	return PMove_ArmJob(&PMove_JobItem, s_nItems);
}

//-----------------------------------------------------------------------------
// Parallel-for on the same pool, for passes outside the movement rounds.
//-----------------------------------------------------------------------------
static ParallelMoveItem_t s_pfnForEach = nullptr;
static int                s_nForEachItems = 0;
static std::atomic<int>   s_nForEachNext{ 0 };
static std::atomic<int>   s_nForEachDone{ 0 };

static bool PMove_ForEachClaim(void)
{
	const int k = s_nForEachNext.fetch_add(1, std::memory_order_acq_rel);
	if (k >= s_nForEachItems)
		return false;
	s_pfnForEach(k);
	s_nForEachDone.fetch_add(1, std::memory_order_acq_rel);
	return true;
}

static void PMove_ForEachJobItem(const int)
{
	PMove_ForEachClaim();
}

bool ParallelMove_ForEachReady(void)
{
	return s_pJobType && v_JT_ArmJob && v_JT_AddWork && JT_AllocateJob
		&& JT_WaitForJobAndOnlyHelpWithJobTypes && job_JT_Context;
}

static std::atomic<bool> s_bForEachBusy{ false };

void ParallelMove_ForEach(const int nItems, const ParallelMoveItem_t pfnItem)
{
	if (nItems <= 0)
		return;

	// One fan-out at a time; a caller that finds it taken runs its items itself.
	if (s_bForEachBusy.exchange(true, std::memory_order_acquire))
	{
		for (int k = 0; k < nItems; ++k)
			pfnItem(k);
		return;
	}

	s_pfnForEach = pfnItem;
	s_nForEachItems = nItems;
	s_nForEachDone.store(0, std::memory_order_relaxed);
	s_nForEachNext.store(0, std::memory_order_release);

	const uint64_t nJobId = PMove_ArmJob(&PMove_ForEachJobItem, nItems);
	while (PMove_ForEachClaim())
		;
	while (s_nForEachDone.load(std::memory_order_acquire) < nItems)
		YieldProcessor();
	JT_WaitForJobAndOnlyHelpWithJobTypes(static_cast<JobID_t>(nJobId), 0, ~0ull);
	s_pfnForEach = nullptr;
	s_bForEachBusy.store(false, std::memory_order_release);
}

//-----------------------------------------------------------------------------
// ProcessMovement: park the fiber until the round's movement steps are due.
//-----------------------------------------------------------------------------
static int64_t Hook_ProcessMovement(void* pGameMovement, void* pPlayer, void* pMoveData)
{
	if (PMove_InWholeCommand() && !t_nFireDepth)
	{
		const int nWorldDepth = PMove_WorldReleaseAll();
		AcquireSRWLockShared(&s_moveGate);
		const int64_t nResult = v_ProcessMovement(pGameMovement, pPlayer, pMoveData);
		ReleaseSRWLockShared(&s_moveGate);
		PMove_WorldReacquire(nWorldDepth);
		return nResult;
	}

	PMoveTask_s* const pTask = s_pRunning;
	if (!pTask || GetCurrentFiber() != pTask->m_pFiber
		|| pGameMovement != s_pGameMovement || pMoveData != s_pMoveData)
		return v_ProcessMovement(pGameMovement, pPlayer, pMoveData);

	// Diagnostic modes: 3 prepares the step's copies here but runs it on resume
	// (copy logic without threads); 4 prepares and runs it on resume.
	PMove_SaveGlobals(pTask->m_saved);
	const bool bCopies = (s_nMode == 2 || s_nMode == 3) && PMove_PrepareWork(*pTask, pPlayer);
	pTask->m_bWorkerStep = bCopies && s_nMode == 2;

	pTask->m_eState = PMTASK_YIELDED;
	SwitchToFiber(s_pSchedulerFiber);
	PMove_LoadGlobals(pTask->m_saved);

	if (pTask->m_bWorkerStep)
		return PMove_FinishWork(*pTask);
	if (bCopies || (s_nMode == 4 && PMove_PrepareWork(*pTask, pPlayer)))
	{
		PMove_RunWork(*pTask);
		return PMove_FinishWork(*pTask);
	}
	return v_ProcessMovement(pGameMovement, pPlayer, pMoveData);
}

//-----------------------------------------------------------------------------
// Scheduler
//-----------------------------------------------------------------------------
static bool PMove_AnchorsResolved(void)
{
	return s_pMoveData && s_pGameMovement && s_pPredSlotA && s_pPredSlotB && s_pPredSeed && s_pPredPlayer
		&& v_ProcessMovement && v_MoveDataStepA && v_MoveDataStepB && v_EmitSound && v_TouchLinkAdd
		&& v_TouchLinkRemove && s_MoveHelperServer && g_ThreadServerFrameThreadID
		&& s_pJobType && v_JT_ArmJob && v_JT_AddWork && JT_AllocateJob && JT_WaitForJobAndOnlyHelpWithJobTypes && job_JT_Context
		&& s_ppSimEntity && s_ppSimPlayer && s_pflPlayerSimTime && s_pbInPlayerSim && s_ppPredictionSystems;
}

void ParallelMove_SetBootMode(const int nMode)
{
	s_nBootMode = nMode;
	Msg(eDLL_T::SERVER, "[PMOVE-SCHED] auto mode %d (120 Hz netmode; -noparallel_movement disables)\n", nMode);
}

//-----------------------------------------------------------------------------
// Whole commands on the job workers: each player's task runs start to finish
// on one thread with its own engine command state.
//-----------------------------------------------------------------------------
static bool PMove_PrepareCommand(PMoveTask_s& task)
{
	PMoveWork_s& w = task.m_work;
	if (!w.m_pTraceList)
		w.m_pTraceList = PMove_AllocTraceList();
	if (!w.m_pTraceList)
		return false;

	// The engine gathers straight into this slot's list; it starts each command empty.
	PMove_ReclaimListHeap(w);
	PMove_SetListField<uint8_t*>(w.m_pTraceList, TRACELIST_OFF_ELEMENTS, w.m_pTraceList + TRACELIST_OFF_INLINE);
	PMove_SetListField<int64_t>(w.m_pTraceList, TRACELIST_OFF_CAPACITY, 64);
	PMove_SetListField<int64_t>(w.m_pTraceList, TRACELIST_OFF_GROWSIZE, -1);
	PMove_SetListField<int64_t>(w.m_pTraceList, TRACELIST_OFF_COUNT, 0);

	memcpy(w.m_gameMovement, s_pGameMovement, GAMEMOVEMENT_SIZE);
	memcpy(w.m_gameMovement + GAMEMOVEMENT_OFF_LIST, &w.m_pTraceList, sizeof(void*));
	memcpy(w.m_moveData, s_pMoveData, MOVEDATA_SIZE);
	memcpy(w.m_globals, g_pEngineGlobals, GLOBALS_COPY_SIZE);
	w.m_pGlobals = reinterpret_cast<CGlobalVars*>(w.m_globals);
	memcpy(w.m_helper, s_MoveHelperServer, MOVEHELPER_OFF_TOUCH);

	PMoveCommandState_s& c = task.m_cmd;
	c.m_nPredSlotA = *s_pPredSlotA;
	c.m_nPredSlotB = *s_pPredSlotB;
	c.m_nPredSeed = *s_pPredSeed;
	c.m_pPredPlayer = *s_pPredPlayer;
	c.m_pSimEntity = task.m_pPlayer;
	c.m_flSimTime = *s_pflPlayerSimTime;
	c.m_bInSim = *s_pbInPlayerSim;
	c.m_pSimPlayer = *s_ppSimPlayer;
	PMove_SaveSuppress(task.m_saved);
	task.m_bOwnState = true;
	return true;
}

static void PMove_SetCommandThread(PMoveTask_s* const pTask)
{
	PMoveWork_s* const w = pTask ? &pTask->m_work : nullptr;
	PMoveCommandState_s* const c = pTask ? &pTask->m_cmd : nullptr;
	GameGlobals_SetThreadCell(w ? &w->m_pGlobals : nullptr);
	GameGlobals_SetThreadMoveHelper(w ? w->m_helper : nullptr);
	CommandRedirect_SetThread(CommandState_t::MOVEDATA, w ? w->m_moveData : nullptr);
	CommandRedirect_SetThread(CommandState_t::GAMEMOVEMENT, w ? w->m_gameMovement : nullptr);
	CommandRedirect_SetThread(CommandState_t::PRED_SLOT_A, c ? &c->m_nPredSlotA : nullptr);
	CommandRedirect_SetThread(CommandState_t::PRED_SLOT_B, c ? &c->m_nPredSlotB : nullptr);
	CommandRedirect_SetThread(CommandState_t::PRED_SEED, c ? &c->m_nPredSeed : nullptr);
	CommandRedirect_SetThread(CommandState_t::PRED_PLAYER, c ? &c->m_pPredPlayer : nullptr);
	CommandRedirect_SetThread(CommandState_t::SIM_ENTITY, c ? &c->m_pSimEntity : nullptr);
	CommandRedirect_SetThread(CommandState_t::SIM_TIME, c ? &c->m_flSimTime : nullptr);
	CommandRedirect_SetThread(CommandState_t::IN_SIM, c ? &c->m_bInSim : nullptr);
	CommandRedirect_SetThread(CommandState_t::SIM_PLAYER, c ? &c->m_pSimPlayer : nullptr);
	t_pWorkerTask = pTask;
}

static void PMove_CommandItem(const int k)
{
	PMoveTask_s& task = s_tasks[k];
	PMove_SetCommandThread(&task);
	ParallelMove_LockEnter();
	task.m_pfnTask(task.m_pPlayer);
	ParallelMove_LockLeave();
	PMove_SetCommandThread(nullptr);
}

static bool PMove_CommandsReady(void)
{
	return s_nMode == 2 && sv_parallel_commands.GetBool() && CommandRedirect_Installed() && ParallelMove_ForEachReady();
}

static void PMove_RunCommands(CPlayer* const* ppPlayers, const int nPlayers, const ParallelMoveTask_t pfnTask)
{
	uint8_t baseClock[GLOBALS_CLOCK_SIZE];
	memcpy(baseClock, reinterpret_cast<uint8_t*>(g_pEngineGlobals) + GLOBALS_OFF_CLOCK, GLOBALS_CLOCK_SIZE);
	PMoveGlobals_s base;
	PMove_SaveSimGlobals(base);

	for (int i = 0; i < nPlayers; ++i)
	{
		PMoveTask_s& task = s_tasks[i];
		task.m_pfnTask = pfnTask;
		task.m_pPlayer = ppPlayers[i];
		if (!PMove_PrepareCommand(task))
		{
			Warning(eDLL_T::SERVER, "[PMOVE-SCHED] command slot %d has no trace list -- sv_parallel_commands off\n", i);
			sv_parallel_commands.SetValue(0);
			for (int j = 0; j < nPlayers; ++j)
				pfnTask(ppPlayers[j]);
			return;
		}
		task.m_bWholeCommand = true;
	}

	ParallelMove_ForEach(nPlayers, &PMove_CommandItem);

	for (int i = 0; i < nPlayers; ++i)
	{
		s_tasks[i].m_bWholeCommand = false;
		s_tasks[i].m_bOwnState = false;
	}
	memcpy(reinterpret_cast<uint8_t*>(g_pEngineGlobals) + GLOBALS_OFF_CLOCK, baseClock, GLOBALS_CLOCK_SIZE);
	PMove_LoadSimGlobals(base);
}

//-----------------------------------------------------------------------------
// Pipelined fibers: serial code stays on the frame thread, under the world lock
// so it never overlaps a worker's locked side effects; a parked step goes to
// the workers at once and its player resumes as soon as it is done.
//-----------------------------------------------------------------------------
static constexpr int PIPE_QUEUE = PMOVE_MAX_TASKS * 16;
static constexpr int PIPE_BATCH = 8; // steps per armed job
static constexpr int PIPE_JOBS  = 32;  // past this the frame thread runs the steps itself

static PMoveTask_s*     s_pipeQueue[PIPE_QUEUE];
static std::atomic<int> s_nPipePublished{ 0 };
static std::atomic<int> s_nPipeClaimed{ 0 };
static uint64_t         s_pipeJobs[PIPE_JOBS];
static int              s_nPipeJobs = 0;
static int              s_nPipeArmed = 0; // published steps a job was armed for

static std::atomic<uint64_t> s_nStatPipeArms{ 0 };
static std::atomic<uint64_t> s_nStatPipeWakes{ 0 };
static std::atomic<uint64_t> s_nStatPipeSkipped{ 0 };
static double                s_flStatPipeNext = 0.0;

static std::atomic<bool>     s_bPipeDrain{ false };
static std::atomic<int>      s_nPipeDrainers{ 0 };  // drain workers on the queue right now
static uint64_t              s_nPipeDrainJob = 0;
static std::atomic<uint64_t> s_nStatDrainSteps{ 0 };
static std::atomic<uint64_t> s_nStatDrainIdleExits{ 0 };
static std::atomic<uint64_t> s_nStatDrainCovered{ 0 };  // batches not armed: drain workers covered them

static void PMove_PipeReportStats(void)
{
	if (!sv_parallel_pipe_wake_stats.GetBool())
		return;
	const double flNow = Plat_FloatTime();
	if (flNow < s_flStatPipeNext)
		return;
	s_flStatPipeNext = flNow + 5.0;
	Msg(eDLL_T::SERVER, "[PMOVE-WAKE] armed %llu | woken %llu (capped arms only) | single steps not armed %llu | "
		"drain: steps %llu, batches covered %llu, idle exits %llu\n",
		s_nStatPipeArms.exchange(0), s_nStatPipeWakes.exchange(0), s_nStatPipeSkipped.exchange(0),
		s_nStatDrainSteps.exchange(0), s_nStatDrainCovered.exchange(0), s_nStatDrainIdleExits.exchange(0));
}

// A pipelined step reads its own player's prediction and sim globals and holds
// the movement gate shared, so a human weapon frame can wait it out.
static void PMove_RunPipelinedStep(PMoveTask_s& task)
{
	const PMoveGlobals_s& g = task.m_saved;
	PMoveCommandState_s& c = task.m_cmd;
	c.m_nPredSlotA = g.m_nPredSlotA;
	c.m_nPredSlotB = g.m_nPredSlotB;
	c.m_nPredSeed = g.m_nPredSeed;
	c.m_pPredPlayer = g.m_pPredPlayer;
	c.m_pSimEntity = g.m_pSimEntity;
	c.m_flSimTime = g.m_flPlayerSimTime;
	c.m_bInSim = g.m_bInPlayerSim;
	c.m_pSimPlayer = g.m_pSimPlayer;
	task.m_bOwnState = true;

	CommandRedirect_SetThread(CommandState_t::PRED_SLOT_A, &c.m_nPredSlotA);
	CommandRedirect_SetThread(CommandState_t::PRED_SLOT_B, &c.m_nPredSlotB);
	CommandRedirect_SetThread(CommandState_t::PRED_SEED, &c.m_nPredSeed);
	CommandRedirect_SetThread(CommandState_t::PRED_PLAYER, &c.m_pPredPlayer);
	CommandRedirect_SetThread(CommandState_t::SIM_ENTITY, &c.m_pSimEntity);
	CommandRedirect_SetThread(CommandState_t::SIM_TIME, &c.m_flSimTime);
	CommandRedirect_SetThread(CommandState_t::IN_SIM, &c.m_bInSim);
	CommandRedirect_SetThread(CommandState_t::SIM_PLAYER, &c.m_pSimPlayer);

	AcquireSRWLockShared(&s_moveGate);
	PMove_RunWork(task);
	ReleaseSRWLockShared(&s_moveGate);

	for (int e = static_cast<int>(CommandState_t::PRED_SLOT_A); e < static_cast<int>(CommandState_t::COUNT); ++e)
		CommandRedirect_SetThread(static_cast<CommandState_t>(e), nullptr);
	task.m_bStepDone.store(true, std::memory_order_release);
}

static bool PMove_PipeClaimAndRun(void)
{
	int k = s_nPipeClaimed.load(std::memory_order_acquire);
	for (;;)
	{
		if (k >= s_nPipePublished.load(std::memory_order_acquire))
			return false;
		if (s_nPipeClaimed.compare_exchange_weak(k, k + 1, std::memory_order_acq_rel))
			break;
	}
	PMove_RunPipelinedStep(*s_pipeQueue[k]);
	return true;
}

static void PMove_PipeJobItem(const int)
{
	PMove_PipeClaimAndRun();
}

// Never on the frame thread: it runs the steps itself and resumes the fibers.
static void PMove_PipeDrainItem(const int)
{
	if (ThreadInMainOrServerFrameThread() || !s_bPipeDrain.load(std::memory_order_acquire))
		return;
	s_nPipeDrainers.fetch_add(1, std::memory_order_acq_rel);
	const double flIdle = sv_parallel_pipe_drain_spin_us.GetFloat() * 1e-6;
	double flIdleStart = Plat_FloatTime();
	uint64_t nSteps = 0;
	while (s_bPipeDrain.load(std::memory_order_acquire))
	{
		if (PMove_PipeClaimAndRun())
		{
			++nSteps;
			flIdleStart = Plat_FloatTime();
			continue;
		}
		if (Plat_FloatTime() - flIdleStart > flIdle)
		{
			s_nStatDrainIdleExits.fetch_add(1, std::memory_order_relaxed);
			break;
		}
		YieldProcessor();
	}
	s_nPipeDrainers.fetch_sub(1, std::memory_order_acq_rel);
	s_nStatDrainSteps.fetch_add(nSteps, std::memory_order_relaxed);
}

static void PMove_PipeArm(const bool bFlush)
{
	const int nPublished = s_nPipePublished.load(std::memory_order_relaxed);
	const int nNew = nPublished - s_nPipeArmed;
	if (nNew <= 0 || (!bFlush && nNew < PIPE_BATCH) || s_nPipeJobs >= PIPE_JOBS)
		return;

	// Steps nobody has claimed yet beyond what the spinning drain workers take.
	int nDrainWake = -1;
	if (const int nDrainers = s_nPipeDrainers.load(std::memory_order_acquire); nDrainers > 0)
	{
		const int nBacklog = nPublished - s_nPipeClaimed.load(std::memory_order_acquire) - nDrainers;
		if (nBacklog <= 0)
		{
			s_nPipeArmed = nPublished;
			s_nStatDrainCovered.fetch_add(1, std::memory_order_relaxed);
			return;
		}
		nDrainWake = Min(nBacklog, nNew);
	}

	int nWake = nDrainWake;
	if (sv_parallel_pipe_wake.GetBool())
	{
		// A flush is followed by this thread claiming a step itself.
		nWake = bFlush ? nNew - 1 : nNew;
		if (nDrainWake >= 0)
			nWake = Min(nWake, nDrainWake);
		const int nCap = sv_parallel_pipe_wake_cap.GetInt();
		if (nCap > 0)
			nWake = Min(nWake, nCap);
		if (nWake <= 0)
		{
			s_nPipeArmed = nPublished;
			s_nStatPipeSkipped.fetch_add(1, std::memory_order_relaxed);
			return;
		}
		s_nStatPipeWakes.fetch_add(static_cast<uint64_t>(nWake), std::memory_order_relaxed);
	}
	s_nStatPipeArms.fetch_add(1, std::memory_order_relaxed);
	s_pipeJobs[s_nPipeJobs++] = PMove_ArmJob(&PMove_PipeJobItem, nNew, nWake);
	s_nPipeArmed = nPublished;
}

// False when the queue is full; the step then runs on the frame thread at resume.
static bool PMove_PipePublish(PMoveTask_s& task)
{
	const int n = s_nPipePublished.load(std::memory_order_relaxed);
	if (n >= PIPE_QUEUE)
		return false;
	task.m_bDispatched = true;
	task.m_bStepDone.store(false, std::memory_order_relaxed);
	s_pipeQueue[n] = &task;
	s_nPipePublished.store(n + 1, std::memory_order_release);
	return true;
}

static void PMove_RunPipelined(CPlayer* const* ppPlayers, const int nPlayers, const ParallelMoveTask_t pfnTask)
{
	uint8_t baseClock[GLOBALS_CLOCK_SIZE];
	memcpy(baseClock, reinterpret_cast<uint8_t*>(g_pEngineGlobals) + GLOBALS_OFF_CLOCK, GLOBALS_CLOCK_SIZE);
	static PMoveGlobals_s s_pipeBase;
	PMove_SaveSimGlobals(s_pipeBase);

	s_nPipePublished.store(0, std::memory_order_relaxed);
	s_nPipeClaimed.store(0, std::memory_order_relaxed);
	s_nPipeJobs = 0;
	s_nPipeArmed = 0;
	s_nPipelineThread = GetCurrentThreadId();
	s_bPipeline = true;
	ParallelMove_SetPostTask(true);

	s_nPipeDrainJob = 0;
	if (const int nDrain = sv_parallel_pipe_drain.GetInt(); nDrain > 0)
	{
		s_bPipeDrain.store(true, std::memory_order_release);
		s_nPipeDrainJob = PMove_ArmJob(&PMove_PipeDrainItem, nDrain, nDrain);
	}

	int nRemaining = nPlayers;
	const auto resume = [&nRemaining, &baseClock](PMoveTask_s& task)
	{
		task.m_eState = PMTASK_READY;
		task.m_bDispatched = false;
		s_pRunning = &task;
		ParallelMove_LockEnter();
		SwitchToFiber(task.m_pFiber);
		ParallelMove_LockLeave();
		s_pRunning = nullptr;
		memcpy(reinterpret_cast<uint8_t*>(g_pEngineGlobals) + GLOBALS_OFF_CLOCK, baseClock, GLOBALS_CLOCK_SIZE);
		PMove_LoadSimGlobals(s_pipeBase);
		if (task.m_eState == PMTASK_DONE)
			--nRemaining;
		else if (task.m_eState == PMTASK_YIELDED && task.m_bWorkerStep && !PMove_PipePublish(task))
			task.m_bWorkerStep = false;
		PMove_PipeArm(false);
	};

	for (int i = 0; i < nPlayers; ++i)
	{
		PMoveTask_s& task = s_tasks[i];
		task.m_pfnTask = pfnTask;
		task.m_pPlayer = ppPlayers[i];
		task.m_bWorkerStep = false;
		task.m_bDispatched = false;
		task.m_nYieldTsc = 0;
		resume(task);
	}

	while (nRemaining > 0)
	{
		PMove_PipeArm(false);
		bool bResumed = false;
		for (int i = 0; i < nPlayers; ++i)
		{
			PMoveTask_s& task = s_tasks[i];
			if (task.m_eState != PMTASK_YIELDED)
				continue;
			if (task.m_bWorkerStep && !task.m_bStepDone.load(std::memory_order_acquire))
				continue;
			resume(task);
			bResumed = true;
		}
		if (bResumed)
			continue;
		PMove_PipeArm(true);
		if (!PMove_PipeClaimAndRun())
			YieldProcessor();
	}

	s_bPipeDrain.store(false, std::memory_order_release);
	if (s_nPipeDrainJob)
		JT_WaitForJobAndOnlyHelpWithJobTypes(static_cast<JobID_t>(s_nPipeDrainJob), 0, ~0ull);
	for (int j = 0; j < s_nPipeJobs; ++j)
		JT_WaitForJobAndOnlyHelpWithJobTypes(static_cast<JobID_t>(s_pipeJobs[j]), 0, ~0ull);

	ParallelMove_SetPostTask(false);
	s_bPipeline = false;
	s_nPipelineThread = 0;
	for (int i = 0; i < nPlayers; ++i)
		s_tasks[i].m_bOwnState = false;
	PMove_PipeReportStats();
}

bool ParallelMove_Enabled(void)
{
	return PMove_ConfiguredMode() > 0 && GameGlobals_EngineRedirected() && PMove_AnchorsResolved()
		&& g_pEngineGlobals && ThreadInMainOrServerFrameThread();
}

void ParallelMove_Run(CPlayer* const* ppPlayers, int nPlayers, ParallelMoveTask_t pfnTask)
{
	if (nPlayers <= 0)
		return;

	if (nPlayers > PMOVE_MAX_TASKS)
	{
		for (int i = PMOVE_MAX_TASKS; i < nPlayers; ++i)
			pfnTask(ppPlayers[i]);
		nPlayers = PMOVE_MAX_TASKS;
	}

	s_nMode = PMove_ConfiguredMode();
	if (PMove_CommandsReady())
	{
		static bool s_bAnnouncedCommands = false;
		if (!s_bAnnouncedCommands)
		{
			s_bAnnouncedCommands = true;
			Msg(eDLL_T::SERVER, "[PMOVE-SCHED] whole player commands on the job workers (%d players this tick)\n", nPlayers);
		}
		PMove_RunCommands(ppPlayers, nPlayers, pfnTask);
		return;
	}
	if (!PMove_EnsureFibers(nPlayers))
	{
		sv_parallel_movement.SetValue(0);
		for (int i = 0; i < nPlayers; ++i)
			pfnTask(ppPlayers[i]);
		return;
	}

	if (s_nMode == 2 && sv_parallel_pipeline.GetBool() && CommandRedirect_Installed() && ParallelMove_ForEachReady())
	{
		static bool s_bAnnouncedPipeline = false;
		if (!s_bAnnouncedPipeline)
		{
			s_bAnnouncedPipeline = true;
			Msg(eDLL_T::SERVER, "[PMOVE-SCHED] pipelined: movement steps to the job workers as players park, no round barrier (%d players this tick)\n", nPlayers);
		}
		PMove_RunPipelined(ppPlayers, nPlayers, pfnTask);
		return;
	}

	static int s_nAnnouncedMode = 0;
	if (s_nAnnouncedMode != s_nMode)
	{
		s_nAnnouncedMode = s_nMode;
		Msg(eDLL_T::SERVER, "[PMOVE-SCHED] mode %d: player simulations on fibers (%d players this tick)%s\n",
			s_nMode, nPlayers, s_nMode >= 2 ? ", movement steps on workers" : "");
	}

	// Player simulations move the clock for their commands and put it back when
	// they finish (bot batches step it back through the batch). A player that
	// pauses mid-batch must not hand its moved clock to the next one to start:
	// every switch back to the scheduler restores the tick's own clock.
	// The player-sim globals follow the same rule.
	uint8_t baseClock[GLOBALS_CLOCK_SIZE];
	memcpy(baseClock, reinterpret_cast<uint8_t*>(g_pEngineGlobals) + GLOBALS_OFF_CLOCK, GLOBALS_CLOCK_SIZE);
	static PMoveGlobals_s s_base;
	PMove_SaveSimGlobals(s_base);

	int nRemaining = nPlayers;
	const auto resume = [&nRemaining, &baseClock](PMoveTask_s& task)
	{
		task.m_eState = PMTASK_READY;
		task.m_bDispatched = false;
		s_pRunning = &task;
		if (task.m_nYieldTsc)
			task.m_nParkedTsc += __rdtsc() - task.m_nYieldTsc;
		g_pBenchParkedTsc = &task.m_nParkedTsc;
		const uint64_t nSwitchTsc = g_bBenchProfile.load(std::memory_order_relaxed) ? __rdtsc() : 0;
		SwitchToFiber(task.m_pFiber);
		g_pBenchParkedTsc = nullptr;
		task.m_nYieldTsc = __rdtsc();
		if (nSwitchTsc)
			BenchProfile_Add(BENCH_RESUME, task.m_nYieldTsc - nSwitchTsc);
		s_pRunning = nullptr;
		memcpy(reinterpret_cast<uint8_t*>(g_pEngineGlobals) + GLOBALS_OFF_CLOCK, baseClock, GLOBALS_CLOCK_SIZE);
		PMove_LoadSimGlobals(s_base);
		if (task.m_eState == PMTASK_DONE)
			--nRemaining;
	};

	for (int i = 0; i < nPlayers; ++i)
	{
		s_tasks[i].m_pfnTask = pfnTask;
		s_tasks[i].m_pPlayer = ppPlayers[i];
		s_tasks[i].m_bWorkerStep = false;
		s_tasks[i].m_bDispatched = false;
		s_tasks[i].m_nYieldTsc = 0;
		resume(s_tasks[i]);
	}

	// Each round hands the parked steps to the workers and finishes all of them
	// before any player resumes: serial code (weapons, lag compensation, script)
	// reads other players and must never overlap their movement.
	while (nRemaining > 0)
	{
		const bool bProfile = g_bBenchProfile.load(std::memory_order_relaxed);
		const uint64_t nRoundTsc = bProfile ? __rdtsc() : 0;
		const uint64_t nJobId = PMove_DispatchSteps(nPlayers);
		for (int k = 0; k < s_nItems; ++k)
		{
			while (!s_pItems[k]->m_bStepDone.load(std::memory_order_acquire))
			{
				const uint64_t nStepTsc = bProfile ? __rdtsc() : 0;
				if (!PMove_ClaimAndRun())
					YieldProcessor();
				else if (bProfile)
					BenchProfile_Add(BENCH_ROUNDSTEP, __rdtsc() - nStepTsc);
			}
		}
		if (nJobId)
			JT_WaitForJobAndOnlyHelpWithJobTypes(static_cast<JobID_t>(nJobId), 0, ~0ull);
		if (bProfile)
			BenchProfile_Add(BENCH_ROUNDWAIT, __rdtsc() - nRoundTsc);

		for (int i = 0; i < nPlayers; ++i)
		{
			if (s_tasks[i].m_eState == PMTASK_YIELDED)
				resume(s_tasks[i]);
		}
	}
}

//-----------------------------------------------------------------------------
// Player rounds
//-----------------------------------------------------------------------------
static constexpr ptrdiff_t PLAYER_OFF_SIMSTATE = 0x6300; // 2 = not simulated by the player loop

struct PMoveRoundSlot_s
{
	bool m_bActive;   // still holds commands this tick
	bool m_bPending;  // ran in the current round, result not yet collected
	bool m_bResult;
};

static PMoveRoundSlot_s        s_roundSlots[MAX_PLAYERS + 1];
static int                     s_nRoundTick = -1;
static int                     s_nRoundPerIteration = 0;
static bool                    s_bRoundFirst = false;
static ParallelMovePlayerSim_t s_pfnRoundSim = nullptr;

CPlayer* ParallelMove_LivePlayerByEdict(int nEdict)
{
	if (!g_pServer || nEdict < 1 || nEdict > MAX_PLAYERS)
		return nullptr;
	const CClient* const pClient = g_pServer->GetClient(nEdict - 1);
	if (!pClient || !pClient->IsActive())
		return nullptr;
	CPlayer* const pPlayer = UTIL_PlayerByIndex(pClient->GetHandle());
	if (!pPlayer || pPlayer->GetEdict() != static_cast<edict_t>(nEdict))
		return nullptr;
	if (!ServerScript_EntityIsPlayer(pPlayer))
		return nullptr;
	return pPlayer;
}

static void PMove_RoundTask(CPlayer* pPlayer)
{
	if (!pPlayer)
		return;
	const int nEdict = pPlayer->GetEdict();
	if (nEdict < 1 || nEdict > MAX_PLAYERS)
		return;
	if (ParallelMove_LivePlayerByEdict(nEdict) != pPlayer)
		return;
	PMoveRoundSlot_s& slot = s_roundSlots[nEdict];
	*s_ppSimEntity = pPlayer;
	slot.m_bResult = s_pfnRoundSim(pPlayer, s_nRoundPerIteration, s_bRoundFirst);
}

bool ParallelMove_PlayerRound(CPlayer* pCaller, int nPerIteration, bool bFirstIteration, ParallelMovePlayerSim_t pfnSim)
{
	if (!pCaller || ParallelMove_LivePlayerByEdict(pCaller->GetEdict()) != pCaller)
		return false;
	const int nCaller = pCaller->GetEdict();
	if (nCaller < 1 || nCaller > MAX_PLAYERS || s_pRunning)
		return pfnSim(pCaller, nPerIteration, bFirstIteration);

	PMoveRoundSlot_s& caller = s_roundSlots[nCaller];
	if (caller.m_bPending)
	{
		caller.m_bPending = false;
		return caller.m_bResult;
	}

	const int nMax = Min(g_pEngineGlobals->maxClients, static_cast<int>(MAX_PLAYERS));
	if (bFirstIteration && gpGlobals->tickCount != s_nRoundTick)
	{
		s_nRoundTick = gpGlobals->tickCount;
		for (int i = 1; i <= nMax; ++i)
		{
			CPlayer* const pPlayer = ParallelMove_LivePlayerByEdict(i);
			s_roundSlots[i].m_bPending = false;
			s_roundSlots[i].m_bActive = pPlayer
				&& *reinterpret_cast<const int*>(reinterpret_cast<const uint8_t*>(pPlayer) + PLAYER_OFF_SIMSTATE) != 2;
		}
	}
	caller.m_bActive = true;

	// The caller and every player of this round the loop has not reached yet.
	CPlayer* players[MAX_PLAYERS];
	int nPlayers = 0;
	players[nPlayers++] = pCaller;
	for (int i = 1; i <= nMax; ++i)
	{
		if (i == nCaller || !s_roundSlots[i].m_bActive || s_roundSlots[i].m_bPending)
			continue;
		if (CPlayer* const pPlayer = ParallelMove_LivePlayerByEdict(i))
			players[nPlayers++] = pPlayer;
	}

	s_nRoundPerIteration = nPerIteration;
	s_bRoundFirst = bFirstIteration;
	s_pfnRoundSim = pfnSim;
	ParallelMove_Run(players, nPlayers, &PMove_RoundTask);
	*s_ppSimEntity = pCaller;

	for (int i = 1; i < nPlayers; ++i)
	{
		const int nEdict = players[i]->GetEdict();
		if (nEdict < 1 || nEdict > MAX_PLAYERS)
			continue;
		PMoveRoundSlot_s& slot = s_roundSlots[nEdict];
		slot.m_bPending = true;
		slot.m_bActive = slot.m_bResult;
	}
	caller.m_bActive = caller.m_bResult;
	return caller.m_bResult;
}

//-----------------------------------------------------------------------------
void VParallelMovement::GetAdr(void) const
{
	LogFunAdr("CGameMovement::ProcessMovement", v_ProcessMovement);
	LogFunAdr("PMove_MoveDataStepA", v_MoveDataStepA);
	LogFunAdr("PMove_MoveDataStepB", v_MoveDataStepB);
	LogFunAdr("PMove_EmitSound", v_EmitSound);
	LogFunAdr("PMove_TouchLinkAdd", v_TouchLinkAdd);
	LogFunAdr("PMove_TouchLinkRemove", v_TouchLinkRemove);
	LogFunAdr("PMove_SharedRandomHash", v_SharedRandomHash);
	LogVarAdr("g_PlayerMoveData", s_pMoveData);
	LogVarAdr("g_GameMovement", s_pGameMovement);
}

void VParallelMovement::GetFun(void) const
{
	Module_FindPattern(g_GameDll, "48 89 5C 24 10 57 48 83 EC 50 80 3D ?? ?? ?? ?? 00 48 8B FA 48 8B D9 74 16 48 89 51 08")
		.GetPtr(v_ProcessMovement);
	s_pProcessMovementEntry = reinterpret_cast<uint8_t*>(v_ProcessMovement);
	Module_FindPattern(g_GameDll, "40 55 56 57 41 55 48 81 EC D8 00 00 00 48 8B F1 4C 8D 2D")
		.GetPtr(v_MoveDataStepA);
	Module_FindPattern(g_GameDll, "48 8B C4 48 89 58 20 4C 89 40 18 55 56 57 41 54 41 55 41 56 41 57 48 8D A8 48 FE FF FF 48 81 EC 80 02 00 00")
		.GetPtr(v_MoveDataStepB);
	Module_FindPattern(g_GameDll, "4C 8B DC 49 89 53 10 55 57 41 55 49 8D 6B D8 48 81 EC 10 01 00 00")
		.GetPtr(v_EmitSound);
	Module_FindPattern(g_GameDll, "48 89 6C 24 18 56 48 83 EC 20 48 8B F2 48 8B E9 48 3B CA 75 0D 33 C0")
		.GetPtr(v_TouchLinkAdd);
	Module_FindPattern(g_GameDll, "48 85 D2 0F 84 68 01 00 00 48 89 6C 24 20 56 48 83 EC 20 F6 82 2C 02 00")
		.GetPtr(v_TouchLinkRemove);
	Module_FindPattern(g_GameDll, "48 89 5C 24 08 48 89 6C 24 10 48 89 74 24 18 48 89 7C 24 20 41 54 41 56 41 57 48 83 EC 20 44 0F B6 F1 48 8D 05")
		.GetPtr(v_JT_ArmJob);
	Module_FindPattern(g_GameDll, "40 53 48 83 EC 20 41 BB 01 00 00 00 4C 8B D2 49 D3 E3 49 B8 00 00 00 00 01 00 00 00 F0 4C 0F C1 05")
		.GetPtr(v_JT_AddWork);
	Module_FindPattern(g_GameDll, "48 89 5C 24 08 0F B6 C1 44 8B D9 44 69 C8 01 04 00 00 8B DA")
		.GetPtr(v_SharedRandomHash);
}

void VParallelMovement::GetVar(void) const
{
	// RunCommand: +0x398 lea rcx, g_GameMovement; +0x667 lea r9, g_MoveData.
	const CMemory runCommand = Module_FindPattern(g_GameDll, "48 8B C4 55 53 56 57 41 57 48 8D A8 ?? ?? ?? ?? 48 81 EC ?? ?? ?? ?? 44 0F 29 50 ??");
	if (runCommand)
	{
		const CMemory leaGm = runCommand.Offset(0x398);
		const CMemory leaMv = runCommand.Offset(0x667);
		if (leaGm.CheckOpCodes({ 0x48, 0x8D, 0x0D }) && leaMv.CheckOpCodes({ 0x4C, 0x8D, 0x0D }))
		{
			s_pGameMovement = leaGm.ResolveRelativeAddress(0x3, 0x7).RCast<uint8_t*>();
			s_pMoveData = leaMv.ResolveRelativeAddress(0x3, 0x7).RCast<uint8_t*>();
		}
	}

	// StartCommand: two mov dword [rip], imm32 then mov [rip], eax and mov [rip], rdi.
	const CMemory startCommand = Module_FindPattern(g_GameDll, "48 89 5C 24 08 57 48 83 EC 20 49 8B 00 49 8B C8 49 8B D9 48 8B FA FF 50 08 C7 05");
	if (startCommand)
	{
		const CMemory a = startCommand.Offset(25);
		const CMemory b = startCommand.Offset(35);
		const CMemory seed = startCommand.Offset(63);
		const CMemory player = startCommand.Offset(69);
		if (a.CheckOpCodes({ 0xC7, 0x05 }) && b.CheckOpCodes({ 0xC7, 0x05 })
			&& seed.CheckOpCodes({ 0x89, 0x05 }) && player.CheckOpCodes({ 0x48, 0x89, 0x3D }))
		{
			s_pPredSlotA = a.ResolveRelativeAddress(0x2, 0xA).RCast<int32_t*>();
			s_pPredSlotB = b.ResolveRelativeAddress(0x2, 0xA).RCast<int32_t*>();
			s_pPredSeed = seed.ResolveRelativeAddress(0x2, 0x6).RCast<int32_t*>();
			s_pPredPlayer = player.ResolveRelativeAddress(0x3, 0x7).RCast<void**>();
		}
	}

	// Player loop: mov [rip+simEntity], rcx; test r14b, r14b; jnz; mov dword [rcx+228h], -1.
	const CMemory loop = Module_FindPattern(g_GameDll, "48 89 0D ?? ?? ?? ?? 45 84 F6 75 0A C7 81 28 02 00 00 FF FF FF FF");
	if (loop)
		s_ppSimEntity = loop.ResolveRelativeAddress(0x3, 0x7).RCast<void**>();

	// PhysicsSimulate (from its call in the player loop): +0x48 movss [rip+simTime], xmm6;
	// +0x50 mov byte [rip+inSim], 1; +0x8C mov [rip+simPlayer], rdi.
	const CMemory sim = Module_FindPattern(g_GameDll, "E8 ?? ?? ?? ?? 48 8B 15 ?? ?? ?? ?? 84 C0 74 06").FollowNearCall();
	if (sim && sim.Offset(0x48).CheckOpCodes({ 0xF3, 0x0F, 0x11, 0x35 })
		&& sim.Offset(0x50).CheckOpCodes({ 0xC6, 0x05 }) && sim.Offset(0x8C).CheckOpCodes({ 0x48, 0x89, 0x3D }))
	{
		s_pflPlayerSimTime = sim.Offset(0x48).ResolveRelativeAddress(0x4, 0x8).RCast<float*>();
		s_pbInPlayerSim = sim.Offset(0x50).ResolveRelativeAddress(0x2, 0x7).RCast<uint8_t*>();
		s_ppSimPlayer = sim.Offset(0x8C).ResolveRelativeAddress(0x3, 0x7).RCast<void**>();
	}

	// PhysicsSimulate +0x3E8: mov rax, [rip+predictionSystems]; cmp [rdi+6105h], r13b (predicts locally).
	if (sim && sim.Offset(0x3E8).CheckOpCodes({ 0x48, 0x8B, 0x05 })
		&& sim.Offset(0x3EF).CheckOpCodes({ 0x44, 0x38, 0xAF, 0x05, 0x61, 0x00, 0x00 }))
		s_ppPredictionSystems = sim.Offset(0x3E8).ResolveRelativeAddress(0x3, 0x7).RCast<uint8_t**>();
	else
		Warning(eDLL_T::SERVER, "[PMOVE-SCHED] prediction system list not found -- parallel movement stays off\n");

	// Entity pack fan-out: +0x44 movzx ebp, byte [job type].
	const CMemory pack = Module_FindPattern(g_GameDll, "40 53 55 56 57 41 56 48 83 EC 50 33 DB 48 8B FA 4C 8B F1 48 39 5A 10 0F 84");
	if (pack && pack.Offset(0x44).CheckOpCodes({ 0x0F, 0xB6, 0x2D }))
		s_pJobType = pack.Offset(0x44).ResolveRelativeAddress(0x3, 0x7).RCast<uint8_t*>();
}

void VParallelMovement::Detour(const bool bAttach) const
{
	if (!PMove_AnchorsResolved())
	{
		if (bAttach)
			Warning(eDLL_T::SERVER, "[PMOVE-SCHED] anchors unresolved (process %p movedata %p gamemovement %p seed %p "
				"stepA %p stepB %p sound %p touch %p/%p) -- sv_parallel_movement has no effect\n",
				v_ProcessMovement, s_pMoveData, s_pGameMovement, s_pPredSeed,
				v_MoveDataStepA, v_MoveDataStepB, v_EmitSound, v_TouchLinkAdd, v_TouchLinkRemove);
		return;
	}
	if (bAttach && !s_bWorldLockInit)
	{
		InitializeCriticalSectionAndSpinCount(&s_worldLock, 4000);
		s_bWorldLockInit = true;
	}
	DetourSetup(&v_ProcessMovement, &Hook_ProcessMovement, bAttach);
	DetourSetup(&v_MoveDataStepA, &Hook_MoveDataStepA, bAttach);
	DetourSetup(&v_MoveDataStepB, &Hook_MoveDataStepB, bAttach);
	DetourSetup(&v_EmitSound, &Hook_EmitSound, bAttach);
	DetourSetup(&v_TouchLinkAdd, &Hook_TouchLinkAdd, bAttach);
	DetourSetup(&v_TouchLinkRemove, &Hook_TouchLinkRemove, bAttach);
	if (v_SharedRandomHash)
		DetourSetup(&v_SharedRandomHash, &Hook_SharedRandomHash, bAttach);
}
