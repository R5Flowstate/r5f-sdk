//=============================================================================//
//
// Purpose: parallel animation pass of the player post pass.
//
// At the first post wrapper the human loop calls in a tick, the frame advance
// and anim state update of that player and every later player are run on the
// engine job workers. Each player's post body then runs as usual, with the
// two calls already made this tick skipped at their call sites. A player whose
// block could reach model setup, or whose post wrapper moves it first, keeps
// the block in place.
//
//=============================================================================//
#include "core/stdafx.h"
#include "tier0/dbg.h"
#include "tier0/threadtools.h"
#include "tier0/jobthread.h"
#include "tier1/cvar.h"
#include "public/tier0/memaddr.h"
#include "public/edict.h"
#include "engine/server/server_bench.h"
#include "engine/server/netmode.h"
#include "game/server/player.h"
#include "game/server/util_server.h"
#include "game/server/entitylist.h"
#include "game/server/game_globals.h"
#include "game/server/parallel_movement.h"
#include "game/server/viewmodel_seq_force.h"
#include "game/server/poseparam_ext.h"
#include "game/shared/activity.h"
#include "game/server/touch_prefill.h"
#include "game/server/vscript_server_natives.h"
#include "engine/server/server.h"
#include "engine/client/client.h"
#include "parallel_postthink.h"

#include <atomic>
#include <intrin.h>

static ConVar sv_parallel_postthink("sv_parallel_postthink", "-1", FCVAR_RELEASE,
	"Player post pass: 1 = every player's frame advance and anim state update run on the engine job workers "
	"ahead of the pass; 2 = the same, run in order on the frame thread; 0 = in the pass; "
	"-1 = auto (1 in the 120 Hz netmode, else 0).",
	true, -1.f, true, 2.f);
static ConVar sv_parallel_postthink_group("sv_parallel_postthink_group", "32", FCVAR_RELEASE,
	"Players per job item of the parallel post pass, taken from one cache line of the engine's edict flags "
	"(every update sets its player's changed bit there with a locked write; threads sharing a line stall each "
	"other). 1 = one player per item.", true, 1.f, true, 32.f);
static ConVar sv_parallel_postthink_stats("sv_parallel_postthink_stats", "0", FCVAR_DEVELOPMENTONLY,
	"Logs [POSTTHINK] every 5 s: animation blocks run ahead and in place, and why.");
static ConVar sv_parallel_postthink_digest("sv_parallel_postthink_digest", "0", FCVAR_DEVELOPMENTONLY,
	"Logs [PT-DIGEST] every tick: a hash of every player's animation state after the think pass.");
static ConVar sv_parallel_bone_prefill("sv_parallel_bone_prefill", "1", FCVAR_RELEASE,
	"After the human player loop: player hitbox bone caches are built on the engine job workers, so the projectile "
	"and trace hitbox tests later in the tick find them current. 1 = builds nobody used by the end of the think pass "
	"are put back (IK keeps state across frames); 2 = no put back, not exact; 0 = the first test of the tick builds them.",
	true, 0.f, true, 2.f);
static ConVar sv_parallel_bone_prefill_recent("sv_parallel_bone_prefill_recent", "2", FCVAR_RELEASE,
	"Bone prefill only for players whose bones were asked for within this many ticks; 0 = every player.",
	true, 0.f, true, 1000.f);
static ConVar sv_parallel_bone_prefill_verify("sv_parallel_bone_prefill_verify", "0", FCVAR_DEVELOPMENTONLY,
	"Logs [BONE-PREFILL] every 5 s: players prefilled and skipped, and at the end of the think pass how many "
	"prefilled caches were still current and rebuild to different bones (any is a bug). 2 = also logs "
	"[BONE-PREFILL-WRITES]: the player and IK context bytes the prefill builds wrote.", true, 0.f, true, 2.f);

//-----------------------------------------------------------------------------
// Server CPlayer layout
//-----------------------------------------------------------------------------
static constexpr ptrdiff_t PLAYER_OFF_ABSORIGIN       = 0x450;
static constexpr ptrdiff_t PLAYER_OFF_INVALIDATE_BITS = 0x5D0;  // InvalidatePhysicsRecursive bits held back
static constexpr ptrdiff_t PLAYER_OFF_INVALIDATE_HOLD = 0x5D4;  // set: those bits are held back
static constexpr ptrdiff_t PLAYER_OFF_POSEPARAM       = 0xD08;
static constexpr ptrdiff_t PLAYER_OFF_NO_ANIMATION    = 0xDC0;  // set: the post body skips the whole block
static constexpr ptrdiff_t PLAYER_OFF_MODEL           = 0xFD8;  // studio model wrapper, null until set up
static constexpr ptrdiff_t PLAYER_OFF_SEQUENCE        = 0xFE0;  // sequence .. playback rate
static constexpr ptrdiff_t PLAYER_OFF_LAYER_COUNT     = 0x11F0;
static constexpr ptrdiff_t PLAYER_OFF_LAYERS          = 0x11F8;
static constexpr ptrdiff_t PLAYER_OFF_EYE_ANGLES      = 0x5E60;
static constexpr ptrdiff_t PLAYER_OFF_ANIM_TIME       = 0x6664;  // curTime of the last anim state update
static constexpr ptrdiff_t PLAYER_OFF_ANIM_EYE        = 0x6668;  // eye pitch, yaw copied for the update
static constexpr ptrdiff_t PLAYER_OFF_SIMSTATE        = 0x6300;  // 2 = not simulated by the player loop
static constexpr ptrdiff_t PLAYER_OFF_ANIMSTATE       = 0x7238;
static constexpr ptrdiff_t PLAYER_OFF_BONE_JOB        = 0x7258;  // engine bone setup job of this tick
static constexpr ptrdiff_t PLAYER_OFF_WRAPPER_MOVE    = 0x7B60;  // non-zero: the post wrapper may set the origin first

static constexpr size_t    LAYER_STRIDE      = 0x30;
static constexpr ptrdiff_t LAYER_OFF_OWNER   = 0x28;  // entity whose model the layer plays
static constexpr int       LAYER_MAX         = 9;

static constexpr ptrdiff_t ANIMSTATE_OFF_PLAYER  = 0x1C0;
static constexpr ptrdiff_t ANIMSTATE_DIGEST_FROM = 0x60;
static constexpr ptrdiff_t ANIMSTATE_DIGEST_TO   = 0x148;

static constexpr ptrdiff_t MODEL_OFF_STUDIOHDR = 0x08;
static constexpr ptrdiff_t MODEL_OFF_VMODEL    = 0x10;
static constexpr ptrdiff_t MODEL_OFF_SEQMAP    = 0x858;  // activity -> sequence map, built on first use
static constexpr ptrdiff_t SEQMAP_OFF_STUDIOHDR = 0x38;  // model the map was built for
static constexpr ptrdiff_t SEQMAP_OFF_VMODEL    = 0x40;

static constexpr ptrdiff_t CONVAR_OFF_INTVALUE = 0x6C;

static constexpr ptrdiff_t ENT_OFF_EFFECTS = 0xC8;   // 1 = bone merged onto its parent
static constexpr ptrdiff_t ENT_OFF_EFLAGS  = 0x230;
static constexpr int32_t   EFL_DIRTY_ABSTRANSFORM = 0x800;
static constexpr int32_t   EFL_BONECACHE_DIRTY    = 0x10000000;

// Bone cache the getter returns: build time, bone mask, cached bones, offset of their 3x4 matrices.
static constexpr ptrdiff_t BONECACHE_OFF_TIME     = 0x0;
static constexpr ptrdiff_t BONECACHE_OFF_COUNT    = 0xC;
static constexpr ptrdiff_t BONECACHE_OFF_MATRICES = 0xE;
static constexpr size_t    BONE_MATRIX_SIZE       = 48;
static constexpr int       BONECACHE_MAX_BONES    = 256;
static constexpr uint32_t  BONE_SETUP_HITBOX      = 5;  // the hitbox test's reason; only a bone-merge parent sees it

// Bone setup runs IK when the model has IK chains and this byte is clear. IK
// keeps per-entity state across frames, so an extra build in a frame that would
// not have had one changes later builds.
static constexpr ptrdiff_t PLAYER_OFF_IK_OFF        = 0x498;
static constexpr ptrdiff_t MODEL_OFF_VIRTUALINFO    = 0x10;
static constexpr ptrdiff_t VIRTUALINFO_OFF_IKCHAINS = 0xC0;
static constexpr ptrdiff_t STUDIOHDR_OFF_IKCHAINS   = 0x124;

template <typename T>
static inline T& PT_Field(void* p, const ptrdiff_t nOffset)
{
	return *reinterpret_cast<T*>(reinterpret_cast<uint8_t*>(p) + nOffset);
}

template <typename T>
static inline T PT_Read(const void* p, const ptrdiff_t nOffset)
{
	return *reinterpret_cast<const T*>(reinterpret_cast<const uint8_t*>(p) + nOffset);
}

//-----------------------------------------------------------------------------
// Engine anchors
//-----------------------------------------------------------------------------
static void    (*v_PostWrapper)(void* pPlayer) = nullptr;
static void**  (*v_FrameAdvance)(void* pEntity) = nullptr;
static void    (*v_InvalidatePhysics)(void* pEntity, int nBits) = nullptr;
static void*   (*v_EyeAnglesForAnim)(void* pPlayer, float* pOut, void* pAngles) = nullptr;
static int64_t (*v_DirtyAnimListAdd)(void* pEntity) = nullptr;
static int64_t (*v_ThinkRegister)(void* pEntity, int64_t a2, int64_t a3, int64_t a4) = nullptr;
static int64_t (*v_SelectSequence)(int64_t a1, int64_t a2, void* pModel, int64_t a4,
	int64_t a5, int64_t a6, int64_t a7, int64_t a8) = nullptr;
static int64_t (*v_SequenceRandom)(int64_t a1, int64_t a2, int64_t a3, int64_t a4) = nullptr;

// Returns the entity's bone cache, rebuilt first unless built at the current
// time and not marked dirty since. Takes the entity's own lock.
static uint8_t* (*v_GetBoneCache)(void* pEntity, bool bLockHierarchy, uint32_t nReason) = nullptr;

// The anim state update, called at its entry so the hook chain on it runs.
static int64_t (*s_pfnAnimStateUpdate)(void* pAnimState, float flDt, float flEyeYaw, float flEyePitch) = nullptr;

static const void* s_pLoopReturn = nullptr;          // human loop, after its post wrapper call
static const void* s_pFrameAdvanceReturn = nullptr;  // post body, after its frame advance call
static const void* s_pAnimStateReturn = nullptr;     // post body, after its anim state update call
static void**      s_ppAnimationConVar = nullptr;    // gates the block in the post body
static uint8_t*    s_pbAnimStateOff = nullptr;       // set: the post body skips the anim state update

static bool PT_AnchorsResolved(void)
{
	return v_PostWrapper && v_FrameAdvance && v_InvalidatePhysics && v_EyeAnglesForAnim
		&& v_DirtyAnimListAdd && v_ThinkRegister && v_SelectSequence && v_SequenceRandom
		&& s_pfnAnimStateUpdate && s_pLoopReturn && s_pFrameAdvanceReturn && s_pAnimStateReturn
		&& s_ppAnimationConVar && s_pbAnimStateOff;
}

//-----------------------------------------------------------------------------
// Stats
//-----------------------------------------------------------------------------
enum PostThinkInPlace_t
{
	PT_INPLACE_MODEL,    // model wrapper not set up on the player or a layer owner
	PT_INPLACE_LAYERS,   // layer count outside the array
	PT_INPLACE_WRAPPER,  // the post wrapper may move the player first
	PT_INPLACE_NOSTATE,  // no anim state
	PT_INPLACE_COUNT
};

static std::atomic<uint64_t> s_nStatHoisted{ 0 };
static std::atomic<uint64_t> s_nStatInPlace[PT_INPLACE_COUNT];
static std::atomic<uint64_t> s_nStatLockedSelect{ 0 };
static std::atomic<uint64_t> s_nStatRandom{ 0 };
static std::atomic<uint64_t> s_nStatDirtyList{ 0 };
static std::atomic<uint64_t> s_nStatThinkRegister{ 0 };
static double s_flStatNext = 0.0;

static void PT_ReportStats(void)
{
	if (!sv_parallel_postthink_stats.GetBool())
		return;
	const double flNow = Plat_FloatTime();
	if (flNow < s_flStatNext)
		return;
	s_flStatNext = flNow + 5.0;
	Msg(eDLL_T::SERVER, "[POSTTHINK] ahead %llu | in place: model %llu, layers %llu, wrapper move %llu, no state %llu | "
		"under the world lock: sequence select %llu, sequence random %llu, dirty list %llu, think register %llu\n",
		s_nStatHoisted.exchange(0), s_nStatInPlace[PT_INPLACE_MODEL].exchange(0),
		s_nStatInPlace[PT_INPLACE_LAYERS].exchange(0), s_nStatInPlace[PT_INPLACE_WRAPPER].exchange(0),
		s_nStatInPlace[PT_INPLACE_NOSTATE].exchange(0), s_nStatLockedSelect.exchange(0),
		s_nStatRandom.exchange(0), s_nStatDirtyList.exchange(0), s_nStatThinkRegister.exchange(0));
}

//-----------------------------------------------------------------------------
// Engine state the animation block reaches outside its own player. Only worker
// tasks race on these (the frame thread waits while they run), so a plain lock
// between them is enough; it is never held across a call that can take another.
//-----------------------------------------------------------------------------
static SRWLOCK s_animSharedLock = SRWLOCK_INIT;

class CPostThinkSharedLock
{
public:
	CPostThinkSharedLock(void) { AcquireSRWLockExclusive(&s_animSharedLock); }
	~CPostThinkSharedLock(void) { ReleaseSRWLockExclusive(&s_animSharedLock); }

	CPostThinkSharedLock(const CPostThinkSharedLock&) = delete;
	CPostThinkSharedLock& operator=(const CPostThinkSharedLock&) = delete;
};

// Appends the entity to a global list, guarded by a flag on the entity.
static int64_t Hook_DirtyAnimListAdd(void* pEntity)
{
	if (!ParallelMove_InWorkerTask())
		return v_DirtyAnimListAdd(pEntity);
	s_nStatDirtyList.fetch_add(1, std::memory_order_relaxed);
	const CPostThinkSharedLock lock;
	return v_DirtyAnimListAdd(pEntity);
}

static int64_t Hook_ThinkRegister(void* pEntity, int64_t a2, int64_t a3, int64_t a4)
{
	if (!ParallelMove_InWorkerTask())
		return v_ThinkRegister(pEntity, a2, a3, a4);
	s_nStatThinkRegister.fetch_add(1, std::memory_order_relaxed);
	const CPostThinkSharedLock lock;
	return v_ThinkRegister(pEntity, a2, a3, a4);
}

// Seeds and draws from the engine's shared random stream; a total weight of 1
// or less returns 0 without touching it.
static int64_t Hook_SequenceRandom(int64_t a1, int64_t a2, int64_t a3, int64_t a4)
{
	if (!ParallelMove_InWorkerTask() || static_cast<int32_t>(a4) <= 1)
		return v_SequenceRandom(a1, a2, a3, a4);
	s_nStatRandom.fetch_add(1, std::memory_order_relaxed);
	const CPostThinkSharedLock lock;
	return v_SequenceRandom(a1, a2, a3, a4);
}

// Sequence selection links the model's activities into the global activity
// table and builds its activity map on first use. Models that went through
// one locked selection at the current table version are read-only after it.
static constexpr int PT_WARM_SLOTS = 512;

struct PostThinkWarmModel_s
{
	std::atomic<const void*> m_pModel;
	std::atomic<int>         m_nVersion;
};

static PostThinkWarmModel_s s_warmModels[PT_WARM_SLOTS];

static int PT_WarmSlot(const void* pModel)
{
	return static_cast<int>((reinterpret_cast<uintptr_t>(pModel) >> 4) * 0x9E3779B1u >> 23) & (PT_WARM_SLOTS - 1);
}

static bool PT_ModelSelectReady(const void* pModel)
{
	if (!pModel || !g_pActivityListVersion_Server)
		return false;

	const void* const pMap = PT_Read<const void*>(pModel, MODEL_OFF_SEQMAP);
	if (!pMap || PT_Read<const void*>(pMap, SEQMAP_OFF_STUDIOHDR) != PT_Read<const void*>(pModel, MODEL_OFF_STUDIOHDR)
		|| PT_Read<const void*>(pMap, SEQMAP_OFF_VMODEL) != PT_Read<const void*>(pModel, MODEL_OFF_VMODEL))
		return false;

	const int nVersion = *g_pActivityListVersion_Server;
	for (int i = 0, k = PT_WarmSlot(pModel); i < 8; ++i, k = (k + 1) & (PT_WARM_SLOTS - 1))
	{
		const void* const pSlot = s_warmModels[k].m_pModel.load(std::memory_order_acquire);
		if (pSlot == pModel)
			return s_warmModels[k].m_nVersion.load(std::memory_order_acquire) == nVersion;
		if (!pSlot)
			return false;
	}
	return false;
}

// World lock held.
static void PT_MarkModelSelectReady(const void* pModel)
{
	if (!pModel || !g_pActivityListVersion_Server)
		return;
	const int nVersion = *g_pActivityListVersion_Server;
	for (int i = 0, k = PT_WarmSlot(pModel); i < 8; ++i, k = (k + 1) & (PT_WARM_SLOTS - 1))
	{
		const void* const pSlot = s_warmModels[k].m_pModel.load(std::memory_order_acquire);
		if (pSlot && pSlot != pModel)
			continue;
		s_warmModels[k].m_nVersion.store(nVersion, std::memory_order_release);
		if (!pSlot)
			s_warmModels[k].m_pModel.store(pModel, std::memory_order_release);
		return;
	}
}

static int64_t PT_SelectOrForce(int64_t a1, int64_t a2, void* pModel, int64_t a4,
	int64_t a5, int64_t a6, int64_t a7, int64_t a8)
{
	int nForced;
	if (ViewmodelSeqForce_Pick(pModel, static_cast<int>(a4), &nForced))
		return nForced;
	return v_SelectSequence(a1, a2, pModel, a4, a5, a6, a7, a8);
}

// a4 is the activity. The forced lookup can fill the model's sequence cache, so workers lock for it.
static int64_t Hook_SelectSequence(int64_t a1, int64_t a2, void* pModel, int64_t a4,
	int64_t a5, int64_t a6, int64_t a7, int64_t a8)
{
	if (!ParallelMove_InWorkerTask())
		return PT_SelectOrForce(a1, a2, pModel, a4, a5, a6, a7, a8);

	if (PT_ModelSelectReady(pModel) && !ViewmodelSeqForce_Wants(static_cast<int>(a4)))
		return v_SelectSequence(a1, a2, pModel, a4, a5, a6, a7, a8);

	s_nStatLockedSelect.fetch_add(1, std::memory_order_relaxed);
	const CParallelMoveWorldLock lock;
	const int64_t r = PT_SelectOrForce(a1, a2, pModel, a4, a5, a6, a7, a8);
	PT_MarkModelSelectReady(pModel);
	return r;
}

//-----------------------------------------------------------------------------
// The animation block, as the post body runs it
//-----------------------------------------------------------------------------
static void PT_AnimationBlock(uint8_t* const p)
{
	PT_Field<int32_t>(p, PLAYER_OFF_INVALIDATE_BITS) = 0;
	PT_Field<uint8_t>(p, PLAYER_OFF_INVALIDATE_HOLD) = 1;
	v_FrameAdvance(p);
	const int32_t nBits = PT_Field<int32_t>(p, PLAYER_OFF_INVALIDATE_BITS);
	PT_Field<uint8_t>(p, PLAYER_OFF_INVALIDATE_HOLD) = 0;
	if (nBits)
	{
		v_InvalidatePhysics(p, nBits);
		PT_Field<int32_t>(p, PLAYER_OFF_INVALIDATE_BITS) = 0;
	}

	if (PT_Field<uint8_t>(p, PLAYER_OFF_NO_ANIMATION) || *s_pbAnimStateOff)
		return;

	float eye[4];
	v_EyeAnglesForAnim(p, eye, p + PLAYER_OFF_EYE_ANGLES);
	PT_Field<float>(p, PLAYER_OFF_ANIM_EYE + 4) = eye[1];
	PT_Field<float>(p, PLAYER_OFF_ANIM_EYE) = eye[0];

	// The update takes the eye yaw and pitch after dt, as the post body passes them.
	const float flCurTime = g_pEngineGlobals->curTime;
	s_pfnAnimStateUpdate(PT_Field<void*>(p, PLAYER_OFF_ANIMSTATE), flCurTime - PT_Field<float>(p, PLAYER_OFF_ANIM_TIME), eye[1], eye[0]);
	PT_Field<float>(p, PLAYER_OFF_ANIM_TIME) = flCurTime;
}

static bool PT_ModelReady(const void* pEntity)
{
	const void* const pModel = PT_Read<const void*>(pEntity, PLAYER_OFF_MODEL);
	return pModel && PT_Read<const void*>(pModel, MODEL_OFF_STUDIOHDR);
}

// -1 when the block can run ahead of the pass, else why it stays in place.
static int PT_InPlaceReason(const uint8_t* p)
{
	if (PT_Read<int32_t>(p, PLAYER_OFF_WRAPPER_MOVE))
		return PT_INPLACE_WRAPPER;
	if (!PT_Read<const void*>(p, PLAYER_OFF_ANIMSTATE))
		return PT_INPLACE_NOSTATE;
	if (!PT_ModelReady(p))
		return PT_INPLACE_MODEL;

	const int nLayers = PT_Read<int32_t>(p, PLAYER_OFF_LAYER_COUNT);
	if (nLayers < 0 || nLayers > LAYER_MAX)
		return PT_INPLACE_LAYERS;
	for (int i = 0; i < nLayers; ++i)
	{
		const void* const pOwner = PT_Read<const void*>(p, PLAYER_OFF_LAYERS + i * LAYER_STRIDE + LAYER_OFF_OWNER);
		if (pOwner && !PT_ModelReady(pOwner))
			return PT_INPLACE_MODEL;
	}
	return -1;
}

//-----------------------------------------------------------------------------
// Running ahead of the pass
//-----------------------------------------------------------------------------
static uint8_t* s_pItems[MAX_PLAYERS];
static int      s_nItems = 0;
static int      s_nGroupStart[MAX_PLAYERS + 1];  // job item k runs players [start[k], start[k + 1])
static int      s_nGroups = 0;
static int      s_nAheadTick = INT_MIN;
static int      s_nAheadStamp[MAX_PLAYERS + 1];  // tick + 1 the player's block ran ahead in

static thread_local const void* t_pSkipPlayer = nullptr;

static constexpr ptrdiff_t EDICTS_OFF_FLAGS = 0x40;  // uint16 per edict; 0x200 = state changed

static void PT_RunGroup(const int nGroup)
{
	ParallelMove_SetPostTask(true);
	for (int k = s_nGroupStart[nGroup]; k < s_nGroupStart[nGroup + 1]; ++k)
	{
		const uint64_t nStart = g_bBenchProfile.load(std::memory_order_relaxed) ? __rdtsc() : 0;
		PT_AnimationBlock(s_pItems[k]);
		if (nStart)
			BenchProfile_Add(BENCH_POSTANIM, __rdtsc() - nStart);
	}
	ParallelMove_SetPostTask(false);
}

// Players in edict order, cut where their edict flags change cache line or the group is full.
static void PT_BuildGroups(void)
{
	const int nMaxGroup = sv_parallel_postthink_group.GetInt();
	const uintptr_t nFlags = reinterpret_cast<uintptr_t>(g_pEngineGlobals->m_pEdicts) + EDICTS_OFF_FLAGS;
	s_nGroups = 0;
	uintptr_t nPrevLine = UINTPTR_MAX;
	int nInGroup = 0;
	for (int k = 0; k < s_nItems; ++k)
	{
		const uintptr_t nLine = (nFlags + 2 * reinterpret_cast<CPlayer*>(s_pItems[k])->GetEdict()) >> 6;
		if (nLine != nPrevLine || nInGroup >= nMaxGroup)
		{
			s_nGroupStart[s_nGroups++] = k;
			nPrevLine = nLine;
			nInGroup = 0;
		}
		++nInGroup;
	}
	s_nGroupStart[s_nGroups] = s_nItems;
}

static void PT_RunAhead(const int nMode, const int nFirst, const int nTick)
{
	if (!PT_Read<int32_t>(*s_ppAnimationConVar, CONVAR_OFF_INTVALUE))
		return;

	s_nItems = 0;
	const int nMax = Min(g_pEngineGlobals->maxClients, static_cast<int>(MAX_PLAYERS));
	for (int i = nFirst; i <= nMax; ++i)
	{
		uint8_t* const p = reinterpret_cast<uint8_t*>(ParallelMove_LivePlayerByEdict(i));
		if (!p || PT_Read<int32_t>(p, PLAYER_OFF_SIMSTATE) == 2 || PT_Read<uint8_t>(p, PLAYER_OFF_NO_ANIMATION))
			continue;

		const int nReason = PT_InPlaceReason(p);
		if (nReason >= 0)
		{
			s_nStatInPlace[nReason].fetch_add(1, std::memory_order_relaxed);
			continue;
		}

		const JobID_t nBoneJob = PT_Read<JobID_t>(p, PLAYER_OFF_BONE_JOB);
		if (nBoneJob)
		{
			JT_WaitForJobAndOnlyHelpWithJobTypes(nBoneJob, 0, ~0ull);
			PT_Field<JobID_t>(p, PLAYER_OFF_BONE_JOB) = 0;
		}
		s_pItems[s_nItems++] = p;
	}
	if (!s_nItems)
		return;

	{
		const CBenchScope bench(BENCH_POSTHOIST);
		PT_BuildGroups();
		if (nMode == 1)
			ParallelMove_ForEach(s_nGroups, &PT_RunGroup);
		else
		{
			for (int g = 0; g < s_nGroups; ++g)
				PT_RunGroup(g);
		}
	}

	for (int k = 0; k < s_nItems; ++k)
		s_nAheadStamp[reinterpret_cast<CPlayer*>(s_pItems[k])->GetEdict()] = nTick + 1;
	s_nStatHoisted.fetch_add(static_cast<uint64_t>(s_nItems), std::memory_order_relaxed);
}

static void Hook_PostWrapper(void* pPlayer)
{
	if (!pPlayer || _ReturnAddress() != s_pLoopReturn)
		return v_PostWrapper(pPlayer);

	const CBenchScope bench(BENCH_POSTPASS);
	const int nTick = g_pEngineGlobals->tickCount;
	const int nEdict = reinterpret_cast<CPlayer*>(pPlayer)->GetEdict();
	if (nTick != s_nAheadTick)
	{
		s_nAheadTick = nTick;
		const int nSet = sv_parallel_postthink.GetInt();
		const int nMode = nSet < 0 ? (NetMode_Overhauled() ? 1 : 0) : nSet;
		if (nMode > 0 && nEdict >= 1 && nEdict <= MAX_PLAYERS && (nMode == 2 || ParallelMove_ForEachReady()))
			PT_RunAhead(nMode, nEdict, nTick);
		if (nEdict >= 1 && nEdict <= MAX_PLAYERS)
			TouchPrefill_RunAhead(nEdict, nTick);
		PT_ReportStats();
	}

	if (nEdict >= 1 && nEdict <= MAX_PLAYERS && s_nAheadStamp[nEdict] == nTick + 1)
	{
		s_nAheadStamp[nEdict] = 0;
		t_pSkipPlayer = pPlayer;
		v_PostWrapper(pPlayer);
		t_pSkipPlayer = nullptr;
		return;
	}
	v_PostWrapper(pPlayer);
}

static void** Hook_FrameAdvance(void* pEntity)
{
	if (pEntity == t_pSkipPlayer && _ReturnAddress() == s_pFrameAdvanceReturn)
		return nullptr;
	return v_FrameAdvance(pEntity);
}

bool ParallelPostThink_SkipAnimState(const void* pAnimState, const void* pReturn)
{
	return t_pSkipPlayer && pReturn == s_pAnimStateReturn && pAnimState
		&& PT_Read<const void*>(pAnimState, ANIMSTATE_OFF_PLAYER) == t_pSkipPlayer;
}

//-----------------------------------------------------------------------------
// Bone prefill. Hitbox tests build a player's bones on first use each tick, and
// projectiles reach most players in the entity pass on the frame thread. The
// build depends only on the player's own state, so after the human loop every
// player's cache is built at once on the workers.
//-----------------------------------------------------------------------------
enum BonePrefillSkip_t
{
	BP_SKIP_BONEJOB,   // the engine's own bone job of this tick builds it
	BP_SKIP_MERGED,    // bones come from the parent's
	BP_SKIP_TRANSFORM, // abs transform dirty; the build would recompute it
	BP_SKIP_MODEL,
	BP_SKIP_NOIK,      // IK context not created yet; the first build allocates it
	BP_SKIP_COLD,      // bones not asked for in the recent ticks
	BP_SKIP_COUNT
};

static bool PT_BoneSetupRunsIK(const uint8_t* p)
{
	if (PT_Read<uint8_t>(p, PLAYER_OFF_IK_OFF))
		return false;
	const uint8_t* const pModel = PT_Read<const uint8_t*>(p, PLAYER_OFF_MODEL);
	const uint8_t* const pVirtual = PT_Read<const uint8_t*>(pModel, MODEL_OFF_VIRTUALINFO);
	const int nChains = pVirtual ? PT_Read<int32_t>(pVirtual, VIRTUALINFO_OFF_IKCHAINS)
		: PT_Read<int32_t>(PT_Read<const uint8_t*>(pModel, MODEL_OFF_STUDIOHDR), STUDIOHDR_OFF_IKCHAINS);
	return nChains != 0;
}

// What a build writes that outlives it: the IK targets and the IK frame stamp,
// and the sequence IK last reset its targets for. A prefilled build nobody
// asked for this tick is put back, so IK sees the same frames it would have.
static constexpr ptrdiff_t PLAYER_OFF_IKCONTEXT    = 0xCE8;
static constexpr ptrdiff_t PLAYER_OFF_IK_SEQUENCE  = 0xCF0;
static constexpr ptrdiff_t ENT_OFF_EDICT           = 0x58;
static constexpr size_t    IKCONTEXT_TARGETS_SIZE  = 0x1508;  // targets and their count
static constexpr ptrdiff_t IKCONTEXT_OFF_FRAME     = 0x1550;  // root transform, frame counter, time
static constexpr size_t    IKCONTEXT_FRAME_SIZE    = 0x50;
static constexpr ptrdiff_t IKCONTEXT_OFF_BUILD_PTRS  = 0x1588;  // the builder's buffers, set by every build
static constexpr size_t    IKCONTEXT_BUILD_PTRS_SIZE = 0x10;

struct BonePrefillSnapshot_s
{
	uint8_t* m_pIk;
	int32_t  m_nIkSequence;
	bool     m_bWasDirty;
	uint8_t  m_ikTargets[IKCONTEXT_TARGETS_SIZE];
	uint8_t  m_ikFrame[IKCONTEXT_FRAME_SIZE];
};

static uint8_t* s_pBoneItems[MAX_PLAYERS];
static int      s_nBoneSlots[MAX_PLAYERS];
static int      s_nBoneItems = 0;
static int      s_nBoneTick = INT_MIN;
static float    s_flBoneTime = 0.f;
static BonePrefillSnapshot_s s_boneSnap[MAX_PLAYERS];
static int      s_nBoneItemOf[MAX_PLAYERS + 1];  // item + 1 of a player's edict while the window is open, else 0
static std::atomic<int> s_nBoneLastUse[MAX_PLAYERS + 1];  // tick a player's bones were last asked for
static std::atomic<uint8_t> s_bBoneUsed[MAX_PLAYERS];
static std::atomic<bool>    s_bBoneWindow{ false };

static std::atomic<uint64_t> s_nBpPrefilled{ 0 };
static std::atomic<uint64_t> s_nBpSkip[BP_SKIP_COUNT];
static std::atomic<uint64_t> s_nBpUsed{ 0 };
static std::atomic<uint64_t> s_nBpUsedRebuilt{ 0 };  // first use found the cache dirty again: put back before it rebuilt
static uint64_t s_nBpRolledBack = 0;
static uint64_t s_nBpRollbackLost = 0;  // IK context replaced since the prefill
static uint64_t s_nBpVerDirty = 0;    // marked dirty again before the end of the pass
static uint64_t s_nBpVerRetimed = 0;  // rebuilt at a later time before the end of the pass
static uint64_t s_nBpVerSame = 0;
static uint64_t s_nBpVerDiffer = 0;
static double   s_flBpStatNext = 0.0;

static constexpr size_t PLAYER_SIZE    = 0x7EF0;
static constexpr size_t IKCONTEXT_SIZE = 0x15A0;

static uint8_t s_bpWritten[PLAYER_SIZE + IKCONTEXT_SIZE];
static bool    s_bBpWrittenAny = false;

static void PT_BoneItemDiffed(uint8_t* const p)
{
	static thread_local uint8_t t_before[PLAYER_SIZE + IKCONTEXT_SIZE];
	uint8_t* const pIk = PT_Read<uint8_t*>(p, PLAYER_OFF_IKCONTEXT);
	memcpy(t_before, p, PLAYER_SIZE);
	if (pIk)
		memcpy(t_before + PLAYER_SIZE, pIk, IKCONTEXT_SIZE);

	v_GetBoneCache(p, true, BONE_SETUP_HITBOX);

	for (size_t i = 0; i < PLAYER_SIZE; ++i)
		if (p[i] != t_before[i])
			s_bpWritten[i] = 1;
	uint8_t* const pIkAfter = PT_Read<uint8_t*>(p, PLAYER_OFF_IKCONTEXT);
	if (pIk && pIkAfter == pIk)
	{
		for (size_t i = 0; i < IKCONTEXT_SIZE; ++i)
			if (pIk[i] != t_before[PLAYER_SIZE + i])
				s_bpWritten[PLAYER_SIZE + i] = 1;
	}
	s_bBpWrittenAny = true;
}

static void PT_BoneSnapshotOf(const uint8_t* const p, BonePrefillSnapshot_s& s)
{
	s.m_pIk = PT_Read<uint8_t*>(p, PLAYER_OFF_IKCONTEXT);
	s.m_nIkSequence = PT_Read<int32_t>(p, PLAYER_OFF_IK_SEQUENCE);
	s.m_bWasDirty = (PT_Read<int32_t>(p, ENT_OFF_EFLAGS) & EFL_BONECACHE_DIRTY) != 0;
	if (s.m_pIk)
	{
		memcpy(s.m_ikTargets, s.m_pIk, IKCONTEXT_TARGETS_SIZE);
		memcpy(s.m_ikFrame, s.m_pIk + IKCONTEXT_OFF_FRAME, IKCONTEXT_FRAME_SIZE);
	}
}

// Puts back what the prefill build wrote; false when the IK context is no longer the one saved.
// bInvalidate marks the cache dirty even if it was clean before the build.
static bool PT_BoneRollbackOf(uint8_t* const p, const BonePrefillSnapshot_s& s, const bool bInvalidate)
{
	if (PT_Read<uint8_t*>(p, PLAYER_OFF_IKCONTEXT) != s.m_pIk)
		return false;
	if (s.m_pIk)
	{
		memcpy(s.m_pIk, s.m_ikTargets, IKCONTEXT_TARGETS_SIZE);
		memcpy(s.m_pIk + IKCONTEXT_OFF_FRAME, s.m_ikFrame, IKCONTEXT_FRAME_SIZE);
	}
	PT_Field<int32_t>(p, PLAYER_OFF_IK_SEQUENCE) = s.m_nIkSequence;
	if (s.m_bWasDirty || bInvalidate)
		PT_Field<int32_t>(p, ENT_OFF_EFLAGS) |= EFL_BONECACHE_DIRTY;
	return true;
}

static void PT_BoneSnapshot(const int k)
{
	PT_BoneSnapshotOf(s_pBoneItems[k], s_boneSnap[k]);
}

static bool PT_BoneRollback(const int k)
{
	return PT_BoneRollbackOf(s_pBoneItems[k], s_boneSnap[k], false);
}

// -1 when a prefill build of this player's bones is safe, else why not.
static int PT_BonePrefillSkip(const uint8_t* const p)
{
	if (PT_Read<JobID_t>(p, PLAYER_OFF_BONE_JOB))
		return BP_SKIP_BONEJOB;
	if (PT_Read<int32_t>(p, ENT_OFF_EFFECTS) & 1)
		return BP_SKIP_MERGED;
	if (PT_Read<int32_t>(p, ENT_OFF_EFLAGS) & EFL_DIRTY_ABSTRANSFORM)
		return BP_SKIP_TRANSFORM;
	if (!PT_ModelReady(p))
		return BP_SKIP_MODEL;
	if (!PT_Read<const void*>(p, PLAYER_OFF_IKCONTEXT) && PT_BoneSetupRunsIK(p))
		return BP_SKIP_NOIK;
	return -1;
}

static void PT_BoneItem(const int k)
{
	const uint64_t nStart = g_bBenchProfile.load(std::memory_order_relaxed) ? __rdtsc() : 0;
	PT_BoneSnapshot(k);
	if (sv_parallel_bone_prefill_verify.GetInt() == 2)
		PT_BoneItemDiffed(s_pBoneItems[k]);
	else
		v_GetBoneCache(s_pBoneItems[k], true, BONE_SETUP_HITBOX);
	if (nStart)
		BenchProfile_Add(BENCH_BONEITEM, __rdtsc() - nStart);
}

//-----------------------------------------------------------------------------
// Parent prefill. The partition flush at the start of the human loop computes
// the bounds of entities whose abs transform is dirty; one following a player
// attachment builds that player's bones there, one player at a time. Those
// players' caches are built on the workers first; builds the flush did not use
// are put back and marked dirty, so the next use rebuilds as it would have.
//-----------------------------------------------------------------------------
static ConVar sv_parallel_bone_prefill_parents("sv_parallel_bone_prefill_parents", "1", FCVAR_RELEASE,
	"Before the human player loop's partition flush: bone caches of players that entities attached to them will "
	"ask for in the flush are built on the engine job workers. Builds the flush did not use are put back. 0 = off.");

static constexpr ptrdiff_t ENT_OFF_PARENT_BONE       = 0x2F8;  // 1 = follows a parent bone
static constexpr ptrdiff_t ENT_OFF_PARENT_ATTACHMENT = 0x2FC;  // > 0 = follows a parent attachment
static constexpr ptrdiff_t ENT_OFF_MOVEPARENT        = 0x310;
static constexpr ptrdiff_t ENT_OFF_SOLID_FLAGS       = 0x350;
static constexpr ptrdiff_t ENT_OFF_SURROUND_DIRTY    = 0x354;
static constexpr int32_t   EFL_DIRTY_SURROUNDING     = 0x40000;
static constexpr ptrdiff_t ENT_OFF_BONECACHE_HANDLE  = 0xDB0;
static constexpr ptrdiff_t BONECACHE_OFF_MASK        = 0x4;
static constexpr uint32_t  BONECACHE_HITBOX_MASK     = 0x80300;

// Partition dirty list: entity handles, then per-entry partition masks, then the entry count.
static constexpr ptrdiff_t DIRTYLIST_OFF_MASKS   = 0x10400;
static constexpr ptrdiff_t DIRTYLIST_OFF_COUNT   = 0x18638;
static constexpr uint32_t  DIRTYLIST_MAX         = 16640;
static constexpr uint16_t  PARTITION_FLUSH_ALL   = 0x1FF;

static char     (*v_PartitionFlush)(int nList, uint16_t nMask) = nullptr;
static uint8_t* (*v_BoneCacheLookup)(uint32_t nHandle) = nullptr;
static const void*     s_pFlushLoopReturn = nullptr;  // human loop, after its partition flush call
static const uint32_t* s_pDirtyHandles = nullptr;
static const uint16_t* s_pnDirtyPending = nullptr;    // union of the masks still in the list

static uint8_t* s_pParentItems[MAX_PLAYERS];
static int      s_nParentSlots[MAX_PLAYERS];
static int      s_nParentItems = 0;
static int      s_nParentItemOf[MAX_PLAYERS + 1];
static int      s_nParentSeen[MAX_PLAYERS + 1];
static int      s_nParentStamp = 0;
static BonePrefillSnapshot_s s_parentSnap[MAX_PLAYERS];
static std::atomic<uint8_t> s_bParentUsed[MAX_PLAYERS];
static std::atomic<bool>    s_bParentWindow{ false };

static uint64_t s_nPpChildren = 0;
static uint64_t s_nPpPrefilled = 0;
static uint64_t s_nPpSkip[BP_SKIP_COUNT];
static uint64_t s_nPpCurrent = 0;
static std::atomic<uint64_t> s_nPpUsed{ 0 };
static uint64_t s_nPpPutBack = 0;
static uint64_t s_nPpLost = 0;
static uint64_t s_nPpVerSame = 0;
static uint64_t s_nPpVerDiffer = 0;
static uint64_t s_nPpVerIkDiffer = 0;
static double   s_flPpStatNext = 0.0;

static uint8_t* PT_EntityFromHandle(const uint32_t nHandle)
{
	if (nHandle == 0xFFFFFFFFu)
		return nullptr;
	return reinterpret_cast<uint8_t*>(g_serverEntityList->LookupEntity(CBaseHandle::UnsafeFromIndex(static_cast<int>(nHandle))));
}

static bool PT_BoneCacheCurrent(const uint8_t* const p, const float flCurTime)
{
	if (PT_Read<int32_t>(p, ENT_OFF_EFLAGS) & EFL_BONECACHE_DIRTY)
		return false;
	const uint32_t nHandle = PT_Read<uint32_t>(p, ENT_OFF_BONECACHE_HANDLE);
	if (!nHandle)
		return false;
	const uint8_t* const pCache = v_BoneCacheLookup(nHandle);
	return pCache && flCurTime - PT_Read<float>(pCache, BONECACHE_OFF_TIME) <= 0.f
		&& (PT_Read<uint32_t>(pCache, BONECACHE_OFF_MASK) & BONECACHE_HITBOX_MASK) == BONECACHE_HITBOX_MASK;
}

// The flush computes this entity's bounds, which reads its abs transform.
static bool PT_FlushComputesBounds(const uint8_t* const pChild)
{
	const int32_t nEFlags = PT_Read<int32_t>(pChild, ENT_OFF_EFLAGS);
	if (!(nEFlags & EFL_DIRTY_ABSTRANSFORM))
		return false;
	return (PT_Read<uint8_t>(pChild, ENT_OFF_SURROUND_DIRTY) && !(PT_Read<uint8_t>(pChild, ENT_OFF_SOLID_FLAGS) & 0x44))
		|| (PT_Read<uint32_t>(pChild, ENT_OFF_SOLID_FLAGS) & 8) || (nEFlags & EFL_DIRTY_SURROUNDING);
}

static void PT_ParentItem(const int k)
{
	const uint64_t nStart = g_bBenchProfile.load(std::memory_order_relaxed) ? __rdtsc() : 0;
	PT_BoneSnapshotOf(s_pParentItems[k], s_parentSnap[k]);
	v_GetBoneCache(s_pParentItems[k], true, BONE_SETUP_HITBOX);
	if (nStart)
		BenchProfile_Add(BENCH_PARENTITEM, __rdtsc() - nStart);
}

static void PT_ParentPrefill(void)
{
	s_nParentItems = 0;
	if (!sv_parallel_bone_prefill_parents.GetBool() || !v_GetBoneCache || !v_BoneCacheLookup || !s_pDirtyHandles
		|| !g_pEngineGlobals || !g_serverEntityList || !(*s_pnDirtyPending & PARTITION_FLUSH_ALL) || !ParallelMove_ForEachReady())
		return;

	const uint32_t* const pHandles = s_pDirtyHandles;
	const uint16_t* const pMasks = reinterpret_cast<const uint16_t*>(reinterpret_cast<const uint8_t*>(pHandles) + DIRTYLIST_OFF_MASKS);
	const uint32_t nCount = Min(*reinterpret_cast<const uint32_t*>(reinterpret_cast<const uint8_t*>(pHandles) + DIRTYLIST_OFF_COUNT), DIRTYLIST_MAX);
	const int nMax = Min(g_pEngineGlobals->maxClients, static_cast<int>(MAX_PLAYERS));
	const float flCurTime = g_pEngineGlobals->curTime;
	++s_nParentStamp;

	for (uint32_t i = 0; i < nCount && s_nParentItems < MAX_PLAYERS; ++i)
	{
		if (!(pMasks[i] & PARTITION_FLUSH_ALL))
			continue;
		const uint8_t* const pChild = PT_EntityFromHandle(pHandles[i]);
		if (!pChild || !PT_FlushComputesBounds(pChild))
			continue;
		if (PT_Read<int32_t>(pChild, ENT_OFF_PARENT_BONE) != 1 && PT_Read<int32_t>(pChild, ENT_OFF_PARENT_ATTACHMENT) <= 0)
			continue;
		uint8_t* const p = PT_EntityFromHandle(PT_Read<uint32_t>(pChild, ENT_OFF_MOVEPARENT));
		if (!p)
			continue;
		const int nEdict = PT_Read<int16_t>(p, ENT_OFF_EDICT);
		if (nEdict < 1 || nEdict > nMax || reinterpret_cast<uint8_t*>(ParallelMove_LivePlayerByEdict(nEdict)) != p)
			continue;
		++s_nPpChildren;
		if (s_nParentSeen[nEdict] == s_nParentStamp)
			continue;
		s_nParentSeen[nEdict] = s_nParentStamp;

		const int nSkip = PT_BonePrefillSkip(p);
		if (nSkip >= 0)
		{
			++s_nPpSkip[nSkip];
			continue;
		}
		if (PT_BoneCacheCurrent(p, flCurTime))
		{
			++s_nPpCurrent;
			continue;
		}
		s_nParentSlots[s_nParentItems] = nEdict;
		s_pParentItems[s_nParentItems++] = p;
	}
	if (!s_nParentItems)
		return;

	{
		const CBenchScope bench(BENCH_PARENTPREFILL);
		ParallelMove_ForEach(s_nParentItems, &PT_ParentItem);
	}
	s_nPpPrefilled += static_cast<uint64_t>(s_nParentItems);
	for (int k = 0; k < s_nParentItems; ++k)
	{
		s_bParentUsed[k].store(0, std::memory_order_relaxed);
		s_nParentItemOf[s_nParentSlots[k]] = k + 1;
	}
	s_bParentWindow.store(true, std::memory_order_release);
}

// Rebuilds a used parent cache from the state before its prefill and compares
// both the bones and the IK state the rebuild leaves.
static void PT_ParentVerify(const int k)
{
	static uint8_t s_saved[BONECACHE_MAX_BONES * BONE_MATRIX_SIZE];
	static BonePrefillSnapshot_s s_after;
	static BonePrefillSnapshot_s s_rebuilt;

	uint8_t* const p = s_pParentItems[k];
	if (PT_Read<int32_t>(p, ENT_OFF_EFLAGS) & EFL_BONECACHE_DIRTY)
		return;
	const uint8_t* const pCache = v_GetBoneCache(p, true, BONE_SETUP_HITBOX);
	if (!pCache)
		return;
	const size_t nBytes = Min<size_t>(PT_Read<uint16_t>(pCache, BONECACHE_OFF_COUNT), BONECACHE_MAX_BONES) * BONE_MATRIX_SIZE;
	memcpy(s_saved, pCache + PT_Read<uint16_t>(pCache, BONECACHE_OFF_MATRICES), nBytes);
	PT_BoneSnapshotOf(p, s_after);

	if (!PT_BoneRollbackOf(p, s_parentSnap[k], true))
		return;
	const uint8_t* const pRebuilt = v_GetBoneCache(p, true, BONE_SETUP_HITBOX);
	if (!pRebuilt)
		return;
	const size_t nRebuilt = Min<size_t>(PT_Read<uint16_t>(pRebuilt, BONECACHE_OFF_COUNT), BONECACHE_MAX_BONES) * BONE_MATRIX_SIZE;
	if (nRebuilt != nBytes || memcmp(s_saved, pRebuilt + PT_Read<uint16_t>(pRebuilt, BONECACHE_OFF_MATRICES), nBytes) != 0)
		++s_nPpVerDiffer;
	else
		++s_nPpVerSame;

	PT_BoneSnapshotOf(p, s_rebuilt);
	for (size_t i = 0; i < IKCONTEXT_BUILD_PTRS_SIZE; ++i)
		s_rebuilt.m_ikFrame[IKCONTEXT_OFF_BUILD_PTRS - IKCONTEXT_OFF_FRAME + i] = s_after.m_ikFrame[IKCONTEXT_OFF_BUILD_PTRS - IKCONTEXT_OFF_FRAME + i];
	if (s_rebuilt.m_nIkSequence != s_after.m_nIkSequence || (s_after.m_pIk
		&& (memcmp(s_rebuilt.m_ikTargets, s_after.m_ikTargets, IKCONTEXT_TARGETS_SIZE) != 0
			|| memcmp(s_rebuilt.m_ikFrame, s_after.m_ikFrame, IKCONTEXT_FRAME_SIZE) != 0)))
	{
		static int s_nLogged = 0;
		if (s_nLogged < 4)
		{
			++s_nLogged;
			char szLine[512];
			int nLen = snprintf(szLine, sizeof(szLine), "[BONE-PREFILL-PARENTS] ik differs: sequence %d/%d",
				s_after.m_nIkSequence, s_rebuilt.m_nIkSequence);
			for (size_t i = 0; i < IKCONTEXT_TARGETS_SIZE && nLen < 440; ++i)
				if (s_after.m_ikTargets[i] != s_rebuilt.m_ikTargets[i])
					nLen += snprintf(szLine + nLen, sizeof(szLine) - nLen, " ik+%zx", i);
			for (size_t i = 0; i < IKCONTEXT_FRAME_SIZE && nLen < 440; ++i)
				if (s_after.m_ikFrame[i] != s_rebuilt.m_ikFrame[i])
					nLen += snprintf(szLine + nLen, sizeof(szLine) - nLen, " ik+%zx", IKCONTEXT_OFF_FRAME + i);
			Msg(eDLL_T::SERVER, "%s\n", szLine);
		}
		++s_nPpVerIkDiffer;
	}
}

static void PT_ParentCloseWindow(void)
{
	if (!s_bParentWindow.load(std::memory_order_acquire))
		return;
	s_bParentWindow.store(false, std::memory_order_release);

	const bool bVerify = sv_parallel_bone_prefill_verify.GetBool();
	for (int k = 0; k < s_nParentItems; ++k)
	{
		s_nParentItemOf[s_nParentSlots[k]] = 0;
		if (reinterpret_cast<uint8_t*>(ParallelMove_LivePlayerByEdict(s_nParentSlots[k])) != s_pParentItems[k])
			continue;
		if (s_bParentUsed[k].load(std::memory_order_acquire))
		{
			if (bVerify)
				PT_ParentVerify(k);
			continue;
		}
		if (PT_BoneRollbackOf(s_pParentItems[k], s_parentSnap[k], true))
			++s_nPpPutBack;
		else
			++s_nPpLost;
	}
	s_nParentItems = 0;
}

static char Hook_PartitionFlush(const int nList, const uint16_t nMask)
{
	if (nList || nMask != PARTITION_FLUSH_ALL || _ReturnAddress() != s_pFlushLoopReturn)
		return v_PartitionFlush(nList, nMask);

	PT_ParentPrefill();
	const char r = v_PartitionFlush(nList, nMask);
	PT_ParentCloseWindow();
	return r;
}

static void PT_ReportParentStats(void)
{
	if (!sv_parallel_bone_prefill_verify.GetBool() || !sv_parallel_bone_prefill_parents.GetBool())
		return;
	const double flNow = Plat_FloatTime();
	if (flNow < s_flPpStatNext)
		return;
	s_flPpStatNext = flNow + 5.0;
	Msg(eDLL_T::SERVER, "[BONE-PREFILL-PARENTS] attached children %llu | prefilled %llu | skipped: engine bone job %llu, "
		"merged %llu, transform %llu, model %llu, no ik context %llu, already current %llu | used in flush %llu, "
		"put back %llu, lost %llu | rebuilt: same %llu, DIFFERENT %llu, ik DIFFERENT %llu\n",
		s_nPpChildren, s_nPpPrefilled, s_nPpSkip[BP_SKIP_BONEJOB], s_nPpSkip[BP_SKIP_MERGED], s_nPpSkip[BP_SKIP_TRANSFORM],
		s_nPpSkip[BP_SKIP_MODEL], s_nPpSkip[BP_SKIP_NOIK], s_nPpCurrent, s_nPpUsed.exchange(0), s_nPpPutBack, s_nPpLost,
		s_nPpVerSame, s_nPpVerDiffer, s_nPpVerIkDiffer);
	s_nPpChildren = s_nPpPrefilled = s_nPpCurrent = s_nPpPutBack = s_nPpLost = 0;
	s_nPpVerSame = s_nPpVerDiffer = s_nPpVerIkDiffer = 0;
	memset(s_nPpSkip, 0, sizeof(s_nPpSkip));
}

// The first use of a prefilled cache keeps the prefill build. A first use that
// finds it dirty again rebuilds, so the prefill build is put back first and the
// rebuild starts from the state it would have had.
static uint8_t* Hook_GetBoneCache(void* pEntity, bool bLockHierarchy, uint32_t nReason)
{
	const int nEdict = pEntity ? PT_Read<int16_t>(pEntity, ENT_OFF_EDICT) : 0;
	if (nEdict >= 1 && nEdict <= MAX_PLAYERS && g_pEngineGlobals)
		s_nBoneLastUse[nEdict].store(g_pEngineGlobals->tickCount, std::memory_order_relaxed);

	if (pEntity && s_bBoneWindow.load(std::memory_order_acquire))
	{
		const int k = (nEdict >= 1 && nEdict <= MAX_PLAYERS) ? s_nBoneItemOf[nEdict] - 1 : -1;
		if (k >= 0 && s_pBoneItems[k] == pEntity && !s_bBoneUsed[k].exchange(1, std::memory_order_acq_rel))
		{
			s_nBpUsed.fetch_add(1, std::memory_order_relaxed);
			if ((PT_Read<int32_t>(pEntity, ENT_OFF_EFLAGS) & EFL_BONECACHE_DIRTY) && ThreadInMainOrServerFrameThread()
				&& PT_BoneRollback(k))
				s_nBpUsedRebuilt.fetch_add(1, std::memory_order_relaxed);
		}
	}
	if (pEntity && s_bParentWindow.load(std::memory_order_acquire))
	{
		const int k = (nEdict >= 1 && nEdict <= MAX_PLAYERS) ? s_nParentItemOf[nEdict] - 1 : -1;
		if (k >= 0 && s_pParentItems[k] == pEntity && !s_bParentUsed[k].exchange(1, std::memory_order_acq_rel))
			s_nPpUsed.fetch_add(1, std::memory_order_relaxed);
	}
	return v_GetBoneCache(pEntity, bLockHierarchy, nReason);
}

static void PT_ReportBoneWrites(void)
{
	if (!s_bBpWrittenAny)
		return;
	char szLine[2048];
	int nLen = snprintf(szLine, sizeof(szLine), "[BONE-PREFILL-WRITES]");
	for (size_t i = 0; i < PLAYER_SIZE + IKCONTEXT_SIZE && nLen < static_cast<int>(sizeof(szLine)) - 32; )
	{
		if (!s_bpWritten[i])
		{
			++i;
			continue;
		}
		size_t j = i;
		while (j < PLAYER_SIZE + IKCONTEXT_SIZE && s_bpWritten[j] && (j < PLAYER_SIZE) == (i < PLAYER_SIZE))
			++j;
		const size_t nBase = i < PLAYER_SIZE ? 0 : PLAYER_SIZE;
		nLen += snprintf(szLine + nLen, sizeof(szLine) - nLen, " %s+%zx..%zx", nBase ? "ik" : "player", i - nBase, j - nBase);
		i = j;
	}
	Msg(eDLL_T::SERVER, "%s\n", szLine);
}

static void PT_BoneCloseWindow(void);

void ParallelPostThink_AfterPlayerLoop(const float flCurTime)
{
	PT_BoneCloseWindow();
	s_nBoneItems = 0;
	if (!sv_parallel_bone_prefill.GetBool() || !v_GetBoneCache || !g_pEngineGlobals
		|| g_pEngineGlobals->curTime != flCurTime || !ParallelMove_ForEachReady())
		return;

	const int nRecent = sv_parallel_bone_prefill_recent.GetInt();
	const int nMax = Min(g_pEngineGlobals->maxClients, static_cast<int>(MAX_PLAYERS));
	for (int i = 1; i <= nMax; ++i)
	{
		uint8_t* const p = reinterpret_cast<uint8_t*>(ParallelMove_LivePlayerByEdict(i));
		if (!p || PT_Read<int32_t>(p, PLAYER_OFF_SIMSTATE) == 2)
			continue;

		const int nSkip = (nRecent && g_pEngineGlobals->tickCount - s_nBoneLastUse[i].load(std::memory_order_relaxed) > nRecent)
			? BP_SKIP_COLD : PT_BonePrefillSkip(p);
		if (nSkip >= 0)
		{
			s_nBpSkip[nSkip].fetch_add(1, std::memory_order_relaxed);
			continue;
		}
		s_nBoneSlots[s_nBoneItems] = i;
		s_pBoneItems[s_nBoneItems++] = p;
	}
	if (!s_nBoneItems)
		return;

	{
		const CBenchScope bench(BENCH_BONEPREFILL);
		ParallelMove_ForEach(s_nBoneItems, &PT_BoneItem);
	}
	s_nBoneTick = g_pEngineGlobals->tickCount;
	s_flBoneTime = flCurTime;
	s_nBpPrefilled.fetch_add(static_cast<uint64_t>(s_nBoneItems), std::memory_order_relaxed);

	if (sv_parallel_bone_prefill.GetInt() == 1)
	{
		for (int k = 0; k < s_nBoneItems; ++k)
		{
			s_bBoneUsed[k].store(0, std::memory_order_relaxed);
			s_nBoneItemOf[s_nBoneSlots[k]] = k + 1;
		}
		s_bBoneWindow.store(true, std::memory_order_release);
	}
}

// End of the think pass: prefilled builds nobody used this tick are put back.
static void PT_BoneCloseWindow(void)
{
	if (!s_bBoneWindow.load(std::memory_order_acquire))
		return;
	s_bBoneWindow.store(false, std::memory_order_release);

	for (int k = 0; k < s_nBoneItems; ++k)
	{
		s_nBoneItemOf[s_nBoneSlots[k]] = 0;
		if (s_bBoneUsed[k].load(std::memory_order_acquire))
			continue;
		if (reinterpret_cast<uint8_t*>(ParallelMove_LivePlayerByEdict(s_nBoneSlots[k])) != s_pBoneItems[k])
			continue;
		if (PT_BoneRollback(k))
			++s_nBpRolledBack;
		else
			++s_nBpRollbackLost;
	}
}

// Rebuilds every prefilled cache still current and compares it with the prefilled bones.
static void PT_BoneVerify(void)
{
	static uint8_t s_saved[BONECACHE_MAX_BONES * BONE_MATRIX_SIZE];

	if (s_nBoneTick == g_pEngineGlobals->tickCount)
	{
		for (int k = 0; k < s_nBoneItems; ++k)
		{
			uint8_t* const p = s_pBoneItems[k];
			if (reinterpret_cast<uint8_t*>(ParallelMove_LivePlayerByEdict(s_nBoneSlots[k])) != p)
				continue;
			if (PT_Read<int32_t>(p, ENT_OFF_EFLAGS) & EFL_BONECACHE_DIRTY)
			{
				++s_nBpVerDirty;
				continue;
			}
			const uint8_t* const pCache = v_GetBoneCache(p, true, BONE_SETUP_HITBOX);
			if (!pCache)
				continue;
			if (PT_Read<float>(pCache, BONECACHE_OFF_TIME) != s_flBoneTime)
			{
				++s_nBpVerRetimed;
				continue;
			}

			const size_t nBytes = Min<size_t>(PT_Read<uint16_t>(pCache, BONECACHE_OFF_COUNT), BONECACHE_MAX_BONES) * BONE_MATRIX_SIZE;
			memcpy(s_saved, pCache + PT_Read<uint16_t>(pCache, BONECACHE_OFF_MATRICES), nBytes);
			PT_Field<int32_t>(p, ENT_OFF_EFLAGS) |= EFL_BONECACHE_DIRTY;
			const uint8_t* const pRebuilt = v_GetBoneCache(p, true, BONE_SETUP_HITBOX);
			if (!pRebuilt)
				continue;
			const size_t nRebuilt = Min<size_t>(PT_Read<uint16_t>(pRebuilt, BONECACHE_OFF_COUNT), BONECACHE_MAX_BONES) * BONE_MATRIX_SIZE;
			if (nRebuilt != nBytes || memcmp(s_saved, pRebuilt + PT_Read<uint16_t>(pRebuilt, BONECACHE_OFF_MATRICES), nBytes) != 0)
				++s_nBpVerDiffer;
			else
				++s_nBpVerSame;
		}
	}
}

void ParallelPostThink_AfterGameFrame(void)
{
	PT_ReportParentStats();
	if (!s_nBoneItems || !g_pEngineGlobals)
		return;
	if (sv_parallel_bone_prefill_verify.GetBool() && v_GetBoneCache)
		PT_BoneVerify();
	PT_BoneCloseWindow();
	s_nBoneItems = 0;

	if (!sv_parallel_bone_prefill_verify.GetBool())
		return;
	const double flNow = Plat_FloatTime();
	if (flNow < s_flBpStatNext)
		return;
	s_flBpStatNext = flNow + 5.0;
	Msg(eDLL_T::SERVER, "[BONE-PREFILL] prefilled %llu | skipped: engine bone job %llu, merged %llu, transform %llu, model %llu, "
		"no ik context %llu, cold %llu | used %llu (dirty again at first use %llu), put back %llu, lost %llu | "
		"end of pass: dirty again %llu, rebuilt later %llu, same %llu, DIFFERENT %llu\n",
		s_nBpPrefilled.exchange(0), s_nBpSkip[BP_SKIP_BONEJOB].exchange(0), s_nBpSkip[BP_SKIP_MERGED].exchange(0),
		s_nBpSkip[BP_SKIP_TRANSFORM].exchange(0), s_nBpSkip[BP_SKIP_MODEL].exchange(0), s_nBpSkip[BP_SKIP_NOIK].exchange(0), s_nBpSkip[BP_SKIP_COLD].exchange(0),
		s_nBpUsed.exchange(0), s_nBpUsedRebuilt.exchange(0), s_nBpRolledBack, s_nBpRollbackLost,
		s_nBpVerDirty, s_nBpVerRetimed, s_nBpVerSame, s_nBpVerDiffer);
	s_nBpRolledBack = s_nBpRollbackLost = 0;
	s_nBpVerDirty = s_nBpVerRetimed = s_nBpVerSame = s_nBpVerDiffer = 0;
	PT_ReportBoneWrites();
}

//-----------------------------------------------------------------------------
// Determinism check: compare two runs' [PT-DIGEST] lines (lever 0 against 1).
//-----------------------------------------------------------------------------
static uint32_t PT_Hash(uint32_t h, const void* pData, const size_t nBytes)
{
	const uint8_t* const b = static_cast<const uint8_t*>(pData);
	for (size_t i = 0; i < nBytes; ++i)
		h = (h ^ b[i]) * 16777619u;
	return h;
}

void ParallelPostThink_Digest(void)
{
	if (!g_pEngineGlobals)
		return;
	if (!sv_parallel_postthink_digest.GetBool())
		return;

	char szLine[MAX_PLAYERS * 20 + 64];
	int nLen = snprintf(szLine, sizeof(szLine), "[PT-DIGEST] t=%d", g_pEngineGlobals->tickCount);
	const int nMax = Min(g_pEngineGlobals->maxClients, static_cast<int>(MAX_PLAYERS));
	for (int i = 1; i <= nMax && nLen < static_cast<int>(sizeof(szLine)) - 24; ++i)
	{
		const uint8_t* const p = reinterpret_cast<const uint8_t*>(ParallelMove_LivePlayerByEdict(i));
		if (!p || PT_Read<int32_t>(p, PLAYER_OFF_SIMSTATE) == 2)
			continue;

		float extPose[12] = {};
		PoseParamExt_ReadExtended(p, extPose);
		uint32_t hPose = PT_Hash(2166136261u, p + PLAYER_OFF_POSEPARAM, 12 * sizeof(float));
		hPose = PT_Hash(hPose, extPose, sizeof(extPose));

		uint32_t hSeq = PT_Hash(2166136261u, p + PLAYER_OFF_SEQUENCE, 0x20);
		const int nLayers = Min(Max(PT_Read<int32_t>(p, PLAYER_OFF_LAYER_COUNT), 0), LAYER_MAX);
		hSeq = PT_Hash(hSeq, &nLayers, sizeof(nLayers));
		for (int l = 0; l < nLayers; ++l)
			hSeq = PT_Hash(hSeq, p + PLAYER_OFF_LAYERS + l * LAYER_STRIDE, LAYER_OFF_OWNER);

		uint32_t hState = PT_Hash(2166136261u, p + PLAYER_OFF_ANIM_TIME, 12);
		if (const uint8_t* const pState = PT_Read<const uint8_t*>(p, PLAYER_OFF_ANIMSTATE))
			hState = PT_Hash(hState, pState + ANIMSTATE_DIGEST_FROM, ANIMSTATE_DIGEST_TO - ANIMSTATE_DIGEST_FROM);

		const uint32_t hOrigin = PT_Hash(2166136261u, p + PLAYER_OFF_ABSORIGIN, 12);

		nLen += snprintf(szLine + nLen, sizeof(szLine) - nLen, " %d:%04x%04x%04x%04x", i,
			hPose & 0xFFFF, hSeq & 0xFFFF, hState & 0xFFFF, hOrigin & 0xFFFF);
	}
	Msg(eDLL_T::SERVER, "%s\n", szLine);
}

//-----------------------------------------------------------------------------
void VParallelPostThink::GetAdr(void) const
{
	LogFunAdr("PostThink_Wrapper", v_PostWrapper);
	LogFunAdr("PostThink_FrameAdvance", v_FrameAdvance);
	LogFunAdr("PostThink_AnimStateUpdate", s_pfnAnimStateUpdate);
	LogFunAdr("PostThink_DirtyAnimListAdd", v_DirtyAnimListAdd);
	LogFunAdr("PostThink_ThinkRegister", v_ThinkRegister);
	LogFunAdr("PostThink_SelectSequence", v_SelectSequence);
	LogFunAdr("PostThink_SequenceRandom", v_SequenceRandom);
	LogVarAdr("PostThink_AnimStateOff", s_pbAnimStateOff);
	LogFunAdr("PostThink_GetBoneCache", v_GetBoneCache);
	LogFunAdr("PostThink_BoneCacheLookup", v_BoneCacheLookup);
	LogFunAdr("PostThink_PartitionFlush", v_PartitionFlush);
	LogVarAdr("PostThink_PartitionDirtyList", s_pDirtyHandles);
}

void VParallelPostThink::GetFun(void) const
{
	// Human loop: mov [rip+simEntity], rbx; movss [rax+10h], xmm7 (curTime); call PostWrapper.
	const CMemory loopCall = Module_FindPattern(g_GameDll,
		"48 89 1D ?? ?? ?? ?? F3 0F 11 78 10 E8 ?? ?? ?? ?? 48 8B 15 ?? ?? ?? ?? 8B 42 34 FF C6 3B F0");
	if (loopCall)
	{
		loopCall.Offset(0xC).FollowNearCall().GetPtr(v_PostWrapper);
		s_pLoopReturn = loopCall.Offset(0x11).RCast<const void*>();
	}

	Module_FindPattern(g_GameDll, "40 53 48 83 EC 20 80 B9 10 0B 00 00 00 48 8B D9 0F 85 ?? ?? ?? ?? 4C 8B 05")
		.GetPtr(v_DirtyAnimListAdd);
	Module_FindPattern(g_GameDll, "44 8B 81 30 02 00 00 44 0F B6 CA 41 8B C0 48 8B D1 C1 E8 16 A8 01 74 16")
		.GetPtr(v_ThinkRegister);
	Module_FindPattern(g_GameDll, "48 89 5C 24 18 55 41 56 41 57 48 83 EC 50 41 8B E9 49 8B D8 4C 8B FA 44 8B F1 4D 85 C0 75 17")
		.GetPtr(v_SelectSequence);
	Module_FindPattern(g_GameDll, "48 83 EC 28 4C 8B D2 41 83 F9 01 7F 07 33 C0 48 83 C4 28 C3 48 89 7C 24 20 83 F9 01 75")
		.GetPtr(v_SequenceRandom);
	Module_FindPattern(g_GameDll, "48 89 5C 24 08 48 89 6C 24 10 48 89 74 24 18 57 41 56 41 57 B8 40 30 00 00 E8 ?? ?? ?? ?? "
		"48 2B E0 48 83 B9 D8 0F 00 00 00 41 8B F0 0F B6 DA 4C 8B F1")
		.GetPtr(v_GetBoneCache);
	if (!v_GetBoneCache)
		Warning(eDLL_T::SERVER, "[BONE-PREFILL] bone cache getter unresolved -- sv_parallel_bone_prefill has no effect\n");

	Module_FindPattern(g_GameDll, "48 89 5C 24 08 48 89 74 24 10 57 48 83 EC 20 48 8B 05 ?? ?? ?? ?? 48 8D 3D ?? ?? ?? ?? "
		"48 8B F1 48 8D 0D ?? ?? ?? ?? 83 78 6C 00 48 0F 45 F9 48 8D 9F 80 00 00 00 48 8B CB FF 15")
		.GetPtr(v_BoneCacheLookup);

	// Partition flush: +0x1E lea r12, [rip+dirty list]; +0x3C test [rip+pending masks], dx.
	const CMemory flush = Module_FindPattern(g_GameDll,
		"66 89 54 24 10 53 55 56 57 41 54 48 81 EC 80 00 00 00 65 48 8B 04 25 58 00 00 00 0F B7 F2 4C 8D 25");
	// Human loop start: test al, al; jz; mov edx, 1FFh; xor ecx, ecx; call flush.
	const CMemory loopFlush = Module_FindPattern(g_GameDll,
		"84 C0 74 ?? BA FF 01 00 00 33 C9 E8 ?? ?? ?? ?? 65 48 8B 04 25 58 00 00 00");
	if (flush && loopFlush && flush.Offset(0x3C).CheckOpCodes({ 0x66, 0x85, 0x15 })
		&& loopFlush.Offset(0xB).FollowNearCall().GetPtr() == flush.GetPtr())
	{
		flush.GetPtr(v_PartitionFlush);
		s_pDirtyHandles = flush.Offset(0x1E).ResolveRelativeAddress(0x3, 0x7).RCast<const uint32_t*>();
		s_pnDirtyPending = flush.Offset(0x3C).ResolveRelativeAddress(0x3, 0x7).RCast<const uint16_t*>();
		s_pFlushLoopReturn = loopFlush.Offset(0x10).RCast<const void*>();
	}
	if (!v_PartitionFlush || !v_BoneCacheLookup)
		Warning(eDLL_T::SERVER, "[BONE-PREFILL] partition flush %p or bone cache lookup %p unresolved -- "
			"sv_parallel_bone_prefill_parents has no effect\n", v_PartitionFlush, v_BoneCacheLookup);
}

void VParallelPostThink::GetVar(void) const
{
	// Post body: +0xA5 mov rax, [rip+animation convar]; +0xD7 call FrameAdvance;
	// +0xF0 call InvalidatePhysics; +0x104 cmp [rip+anim state off], dil;
	// +0x11C call EyeAngles; +0x158 call AnimStateUpdate (xmm1 = curTime - last update).
	const CMemory body = Module_FindPattern(g_GameDll,
		"48 8B C4 53 48 83 EC 60 48 89 68 08 48 8B D9 48 89 70 10 48 89 78 18 0F 29 70 D8 E8 ?? ?? ?? ?? E8 ?? ?? ?? ?? 48 8D 54 24 20 48 8B CB E8");
	if (!body)
		return;
	if (!body.Offset(0xA5).CheckOpCodes({ 0x48, 0x8B, 0x05 }) || !body.Offset(0xD7).CheckOpCodes({ 0xE8 })
		|| !body.Offset(0xF0).CheckOpCodes({ 0xE8 }) || !body.Offset(0x104).CheckOpCodes({ 0x40, 0x38, 0x3D })
		|| !body.Offset(0x11C).CheckOpCodes({ 0xE8 }) || !body.Offset(0x150).CheckOpCodes({ 0xF3, 0x0F, 0x5C, 0x8B })
		|| !body.Offset(0x158).CheckOpCodes({ 0xE8 }))
	{
		Warning(eDLL_T::SERVER, "[POSTTHINK] post body layout changed -- sv_parallel_postthink has no effect\n");
		return;
	}

	s_ppAnimationConVar = body.Offset(0xA5).ResolveRelativeAddress(0x3, 0x7).RCast<void**>();
	body.Offset(0xD7).FollowNearCall().GetPtr(v_FrameAdvance);
	s_pFrameAdvanceReturn = body.Offset(0xDC).RCast<const void*>();
	body.Offset(0xF0).FollowNearCall().GetPtr(v_InvalidatePhysics);
	s_pbAnimStateOff = body.Offset(0x104).ResolveRelativeAddress(0x3, 0x7).RCast<uint8_t*>();
	body.Offset(0x11C).FollowNearCall().GetPtr(v_EyeAnglesForAnim);
	body.Offset(0x158).FollowNearCall().GetPtr(s_pfnAnimStateUpdate);
	s_pAnimStateReturn = body.Offset(0x15D).RCast<const void*>();
}

void VParallelPostThink::Detour(const bool bAttach) const
{
	if (v_GetBoneCache)
		DetourSetup(&v_GetBoneCache, &Hook_GetBoneCache, bAttach);
	if (v_GetBoneCache && v_PartitionFlush)
		DetourSetup(&v_PartitionFlush, &Hook_PartitionFlush, bAttach);

	if (!PT_AnchorsResolved())
	{
		if (bAttach)
			Warning(eDLL_T::SERVER, "[POSTTHINK] anchors unresolved (wrapper %p body calls %p/%p/%p select %p random %p list %p think %p) "
				"-- sv_parallel_postthink has no effect\n",
				v_PostWrapper, v_FrameAdvance, s_pfnAnimStateUpdate, v_EyeAnglesForAnim,
				v_SelectSequence, v_SequenceRandom, v_DirtyAnimListAdd, v_ThinkRegister);
		return;
	}
	DetourSetup(&v_PostWrapper, &Hook_PostWrapper, bAttach);
	DetourSetup(&v_FrameAdvance, &Hook_FrameAdvance, bAttach);
	DetourSetup(&v_DirtyAnimListAdd, &Hook_DirtyAnimListAdd, bAttach);
	DetourSetup(&v_ThinkRegister, &Hook_ThinkRegister, bAttach);
	DetourSetup(&v_SelectSequence, &Hook_SelectSequence, bAttach);
	DetourSetup(&v_SequenceRandom, &Hook_SequenceRandom, bAttach);
}
