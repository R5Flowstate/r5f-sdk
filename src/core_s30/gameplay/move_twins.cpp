//=============================================================================//
//
// Purpose: client prediction of the dedi's movement additions. See move_twins_s30.h.
//
// Hooks the movement steps the dedi's Source movement additions run in:
// FullWalkMove, CategorizePosition, the ground velocity step and AirAccelerate.
// The additions read the local player and its move data directly.
//
//=============================================================================//
#include <windows.h>
#include <cstdint>
#include <cstring>
#include <cmath>
#include "thirdparty/detours/include/detours.h"
#include "game/shared/source_push.h"
#include "game/shared/slope_launch_math.h"
#include "game/shared/jump_rise_hold.h"
#include "move_twins.h"
#include "bridge_handshake.h"
#include "concommand.h"
#include "script_natives.h"
#include "s30_image.h"
#include "s30_log.h"
#include "s30_pattern.h"

static const char* const s_pszPatternFullWalkMove =
	"48 8B C4 55 53 56 48 8D 68 A1 48 81 EC F0 00 00 00 4C 8B 49 08 48 8B D9 48 89 78 08 49 8B C9 4C 89 78 18";
// The surface-friction reset at player+0x4200 is the unique part.
static const char* const s_pszPatternCategorizePosition =
	"40 55 53 56 48 8D AC 24 ?? ?? ?? ?? 48 81 EC ?? ?? ?? ?? 48 8B 41 08 48 8B F1 0F B6 DA C7 80 00 42 00 00 00 00 80 3F";
static const char* const s_pszPatternSetGroundEntity =
	"48 89 5C 24 20 55 57 41 56 48 81 EC A0 00 00 00 48 89 B4 24 C8 00 00 00 48 8B EA 48 8B F9 48 85 D2 74 ?? 48 8B 5A 70";
static const char* const s_pszPatternGroundMoveStep =
	"40 57 48 81 EC A0 00 00 00 48 8B 41 08 48 8B F9 80 B8 7C 33 00 00 00 75";
static const char* const s_pszPatternAirAccelerate =
	"48 83 EC 68 48 8B 41 08 0F 28 E3 44 0F 29 54 24 10 44 0F 28 D2 80 B8 14 26 00 00 00 0F 85";

static const ptrdiff_t CTX_PLAYER = 0x08;
static const ptrdiff_t CTX_MOVEDATA = 0x10;
static const ptrdiff_t MV_BUTTONS = 0x1C;
static const ptrdiff_t MV_PRESSED = 0x24;
static const ptrdiff_t MV_ORIGIN = 0x10C;
static const ptrdiff_t MV_VELOCITY = 0x118;
static const ptrdiff_t PL_GROUNDENT = 0x320;
static const ptrdiff_t PL_GROUNDNORMAL = 0x2164;
static const ptrdiff_t PL_UPDIR = 0x2B38;
static const ptrdiff_t PL_CURRENTCOMMAND = 0x3610;
static const ptrdiff_t PL_TIMELASTJUMPED = 0x37E0;
static const ptrdiff_t PL_HASJUMPED = 0x381C;
static const ptrdiff_t PL_DODGINGINAIR = 0x381E;
static const uintptr_t kGlobalsPtr = 0x1B4D4A0;
static const uint32_t IN_JUMP_S30 = 0x2;

static const JumpRiseHoldLayout_t s_jumpRiseLayout =
{
	PL_GROUNDENT,
	PL_HASJUMPED,
	PL_TIMELASTJUMPED,
	PL_UPDIR,
	MV_VELOCITY,
};

typedef int64_t (*FullWalkMove_t)(void* ctx);
typedef int64_t (*CategorizePosition_t)(void* ctx, bool bStayOnGround);
typedef int64_t (*SetGroundEntity_t)(void* ctx, void* pTrace, int64_t nUnused);
typedef void (*GroundMoveStep_t)(void* ctx);
typedef int64_t (*AirAccelerate_t)(void* ctx, float* pWishDir, float flWishSpeed, float flAccel, float flDt);

static FullWalkMove_t v_FullWalkMove = nullptr;
static CategorizePosition_t v_CategorizePosition = nullptr;
static SetGroundEntity_t v_SetGroundEntity = nullptr;
static GroundMoveStep_t v_GroundMoveStep = nullptr;
static AirAccelerate_t v_AirAccelerate = nullptr;

//-----------------------------------------------------------------------------
// Replicated convars. The dedi registers the same names with the same defaults
// and sends its values on connect; until registration the defaults apply.
//-----------------------------------------------------------------------------
struct MoveConVar_t
{
	const char* pszName;
	const char* pszDefault;
	const char* pszHelp;
	float flDefault;
	const float* pflValue;
};

static MoveConVar_t s_cvAutoBhop = { "sv_autobunnyhopping", "0",
	"Players automatically re-jump while holding the jump button.", 0.0f, nullptr };
static MoveConVar_t s_cvPushBoost = { "sv_source_push_boost", "1",
	"1 = each push volume entered steers the player's speed into it and adds its speed (stacking, 3500 cap); "
	"0 = Source trigger_push: carried while inside, the last push kept on leaving.", 1.0f, nullptr };
static MoveConVar_t s_cvSlopeLaunch = { "sv_slope_launch", "0",
	"Grounded players running into a sloped floor fast enough are launched off it, as in Source.", 0.0f, nullptr };
static MoveConVar_t s_cvJumpRiseHold = { "sv_jump_rise_hold", "0.1",
	"Seconds after a jump during which a rising player cannot be re-grounded. 0 = retail (frame-rate dependent slidehop sticking).",
	0.1f, nullptr };

static MoveConVar_t* const s_pConVars[] = { &s_cvAutoBhop, &s_cvPushBoost, &s_cvSlopeLaunch, &s_cvJumpRiseHold };

static float MoveConVar_Get(const MoveConVar_t& cv)
{
	const float* const p = cv.pflValue;
	if (!p)
		return cv.flDefault;
	const float fl = *p;
	return std::isfinite(fl) ? fl : cv.flDefault;
}

void S30MoveTwins_RegisterConVars(void)
{
	static const int FCVAR_REPLICATED = 1 << 13;
	for (MoveConVar_t* const pCv : s_pConVars)
	{
		if (!S30ConCommand_RegisterConVar(pCv->pszName, pCv->pszDefault, pCv->pszHelp))
		{
			S30Log("[MOVE-TWINS] %s not registered (exists or no slot) -- default %s applies\n", pCv->pszName, pCv->pszDefault);
			continue;
		}
		// Replicated, so the dedi's net_SetConVar reaches it and the user cannot diverge from the server.
		const int nFlags = S30ConCommand_GetFlags(pCv->pszName);
		if (nFlags >= 0)
			S30ConCommand_SetFlags(pCv->pszName, nFlags | FCVAR_REPLICATED);
		pCv->pflValue = S30ConCommand_GetFloatSlot(pCv->pszName);
	}
}

static float Move_CurTime(void)
{
	const uint8_t* const pGlobals = *reinterpret_cast<const uint8_t* const*>(S30Image_Base() + kGlobalsPtr);
	return pGlobals ? *reinterpret_cast<const float*>(pGlobals + 0x10) : 0.0f;
}

static float Move_FrameTime(void)
{
	const uint8_t* const pGlobals = *reinterpret_cast<const uint8_t* const*>(S30Image_Base() + kGlobalsPtr);
	return pGlobals ? *reinterpret_cast<const float*>(pGlobals + 0x30) : 0.0f;
}

static uint8_t* Ctx_Player(void* ctx)
{
	return *reinterpret_cast<uint8_t**>(static_cast<uint8_t*>(ctx) + CTX_PLAYER);
}

static uint8_t* Ctx_MoveData(void* ctx)
{
	return *reinterpret_cast<uint8_t**>(static_cast<uint8_t*>(ctx) + CTX_MOVEDATA);
}

static int Player_CmdNumber(const uint8_t* pPlayer)
{
	const uint8_t* const pCmd = *reinterpret_cast<const uint8_t* const*>(pPlayer + PL_CURRENTCOMMAND);
	return pCmd ? *reinterpret_cast<const int*>(pCmd) : -1;
}

static bool Player_Grounded(const uint8_t* pPlayer)
{
	return *reinterpret_cast<const int*>(pPlayer + PL_GROUNDENT) != -1;
}

//-----------------------------------------------------------------------------
// Auto bunny hop: the jump check reads only the buttons pressed this command, so
// a grounded command with jump held is marked pressed before the move runs.
//-----------------------------------------------------------------------------
static void AutoBhop_BeforeFullWalkMove(void* ctx)
{
	if (MoveConVar_Get(s_cvAutoBhop) == 0.0f)
		return;
	const uint8_t* const pPlayer = Ctx_Player(ctx);
	uint8_t* const pMv = Ctx_MoveData(ctx);
	if (!pPlayer || !pMv || !Player_Grounded(pPlayer))
		return;
	if (*reinterpret_cast<const uint32_t*>(pMv + MV_BUTTONS) & IN_JUMP_S30)
		*reinterpret_cast<uint32_t*>(pMv + MV_PRESSED) |= IN_JUMP_S30;
}

//-----------------------------------------------------------------------------
// Source push. The state is kept per command so a replayed command starts from
// what the first prediction saw.
//-----------------------------------------------------------------------------
struct PushRing_t
{
	int nCmd = -1;
	SourcePushState_t st;
};

static const int kPushRingSize = 128;
static PushRing_t s_pushRing[kPushRingSize];
static SourcePushVolumes_t s_volumes;
static SourcePushState_t s_pushState;
static SourcePushMove_t s_pushMove;
static void* s_pPushCtx = nullptr;
static int s_nPushHighWater = -1;
static int s_nPushCmd = -1;
static char s_szVolumesMap[64] = {};
static const float s_flNoPush[2] = { 0.0f, 0.0f };

static void Push_ResetRing(void)
{
	s_nPushHighWater = -1;
	for (PushRing_t& e : s_pushRing)
		e.nCmd = -1;
	s_pushState = SourcePushState_t();
}

static void Push_CurrentMap(char* pszMap, int nMap)
{
	char szMode[64];
	S30Bridge_AcceptedLevel(pszMap, nMap, szMode, sizeof(szMode));
}

static void Push_ClearVolumes(void)
{
	s_volumes.m_nCount = 0;
	s_pPushCtx = nullptr;
	Push_ResetRing();
	Push_CurrentMap(s_szVolumesMap, sizeof(s_szVolumesMap));
}

static void Push_BeforeFullWalkMove(void* ctx)
{
	s_pPushCtx = nullptr;
	if (s_volumes.m_nCount <= 0)
		return;

	// Volumes belong to the map whose script added them.
	char szMap[64];
	Push_CurrentMap(szMap, sizeof(szMap));
	if (strcmp(szMap, s_szVolumesMap) != 0)
	{
		S30Log("[SOURCE-PUSH] map changed (%s -> %s): %d volumes dropped\n", s_szVolumesMap, szMap, s_volumes.m_nCount);
		Push_ClearVolumes();
		return;
	}

	uint8_t* const pPlayer = Ctx_Player(ctx);
	uint8_t* const pMv = Ctx_MoveData(ctx);
	if (!pPlayer || !pMv)
		return;

	s_nPushCmd = Player_CmdNumber(pPlayer);
	if (s_nPushCmd < 0)
		return;

	// A new session restarts command numbering far below the old high water.
	if (s_nPushHighWater - s_nPushCmd > 100000)
		Push_ResetRing();

	if (s_nPushCmd <= s_nPushHighWater)
	{
		const PushRing_t& prev = s_pushRing[(s_nPushCmd - 1) & (kPushRingSize - 1)];
		s_pushState = (prev.nCmd == s_nPushCmd - 1) ? prev.st : SourcePushState_t();
	}

	float* const pOrigin = reinterpret_cast<float*>(pMv + MV_ORIGIN);
	float* const pVel = reinterpret_cast<float*>(pMv + MV_VELOCITY);
	const bool bLift = SourcePush_BeforeMove(s_pushState, s_pushMove, s_volumes, pOrigin, pVel, Player_Grounded(pPlayer),
		Move_FrameTime(), MoveConVar_Get(s_cvPushBoost) != 0.0f);
	s_pPushCtx = ctx;

	if (bLift)
	{
		v_SetGroundEntity(ctx, nullptr, 0);
		pOrigin[2] += 1.0f;
	}
}

static const float* Push_GroundUsed(void* ctx)
{
	return (ctx && ctx == s_pPushCtx) ? s_pushMove.m_flGroundUsed : s_flNoPush;
}

static void Push_AfterFullWalkMove(void* ctx)
{
	if (ctx != s_pPushCtx)
		return;

	if (uint8_t* const pMv = Ctx_MoveData(ctx))
		SourcePush_AfterMove(s_pushMove, reinterpret_cast<float*>(pMv + MV_VELOCITY));

	PushRing_t& slot = s_pushRing[s_nPushCmd & (kPushRingSize - 1)];
	slot.nCmd = s_nPushCmd;
	slot.st = s_pushState;
	if (s_nPushCmd > s_nPushHighWater)
		s_nPushHighWater = s_nPushCmd;
}

static void h_GroundMoveStep(void* ctx)
{
	v_GroundMoveStep(ctx);
	if (ctx && ctx == s_pPushCtx)
	{
		if (uint8_t* const pMv = Ctx_MoveData(ctx))
			SourcePush_IntoVelocity(s_pushMove, reinterpret_cast<float*>(pMv + MV_VELOCITY), true);
	}
}

static int64_t h_AirAccelerate(void* ctx, float* pWishDir, float flWishSpeed, float flAccel, float flDt)
{
	const int64_t nResult = v_AirAccelerate(ctx, pWishDir, flWishSpeed, flAccel, flDt);
	if (ctx && ctx == s_pPushCtx)
	{
		if (uint8_t* const pMv = Ctx_MoveData(ctx))
			SourcePush_IntoVelocity(s_pushMove, reinterpret_cast<float*>(pMv + MV_VELOCITY), false);
	}
	return nResult;
}

//-----------------------------------------------------------------------------
// Slope launch: the post-move check reads only state the move produced.
//-----------------------------------------------------------------------------
static void SlopeLaunch_AfterFullWalkMove(void* ctx)
{
	if (MoveConVar_Get(s_cvSlopeLaunch) == 0.0f)
		return;
	uint8_t* const pPlayer = Ctx_Player(ctx);
	uint8_t* const pMv = Ctx_MoveData(ctx);
	if (!pPlayer || !pMv || !Player_Grounded(pPlayer))
		return;

	float normal[3];
	memcpy(normal, pPlayer + PL_GROUNDNORMAL, sizeof(normal));
	float* const pVel = reinterpret_cast<float*>(pMv + MV_VELOCITY);
	float out[3];
	if (!SlopeLaunch_Velocity(pVel, Push_GroundUsed(ctx), normal, out))
		return;

	v_SetGroundEntity(ctx, nullptr, 0);
	pVel[0] = out[0];
	pVel[1] = out[1];
	pVel[2] = out[2];
}

static const int kMaxMoveCallbacks = 4;
static MoveTwinsMoveFn_t s_apfnPreMove[kMaxMoveCallbacks] = {};
static MoveTwinsMoveFn_t s_apfnPostMove[kMaxMoveCallbacks] = {};
static int s_nPreMove = 0;
static int s_nPostMove = 0;

bool S30MoveTwins_AddPreMove(const MoveTwinsMoveFn_t pfn)
{
	if (!pfn || s_nPreMove >= kMaxMoveCallbacks)
		return false;
	s_apfnPreMove[s_nPreMove++] = pfn;
	return true;
}

bool S30MoveTwins_AddPostMove(const MoveTwinsMoveFn_t pfn)
{
	if (!pfn || s_nPostMove >= kMaxMoveCallbacks)
		return false;
	s_apfnPostMove[s_nPostMove++] = pfn;
	return true;
}

static int64_t h_FullWalkMove(void* ctx)
{
	if (!ctx)
		return v_FullWalkMove(ctx);

	for (int i = 0; i < s_nPreMove; ++i)
		s_apfnPreMove[i](ctx);
	AutoBhop_BeforeFullWalkMove(ctx);
	Push_BeforeFullWalkMove(ctx);
	const int64_t nResult = v_FullWalkMove(ctx);
	Push_AfterFullWalkMove(ctx);
	SlopeLaunch_AfterFullWalkMove(ctx);
	for (int i = 0; i < s_nPostMove; ++i)
		s_apfnPostMove[i](ctx);
	return nResult;
}

//-----------------------------------------------------------------------------
// Jump rise hold: a just-jumped, still-rising player stays airborne through
// CategorizePosition, which skips its ground trace while dodging in air is set.
//-----------------------------------------------------------------------------
static int64_t h_CategorizePosition(void* ctx, bool bStayOnGround)
{
	if (!JumpRiseHold_Decide(reinterpret_cast<uintptr_t>(ctx), s_jumpRiseLayout, Move_CurTime(), MoveConVar_Get(s_cvJumpRiseHold)))
		return v_CategorizePosition(ctx, bStayOnGround);

	uint8_t& bDodgingInAir = Ctx_Player(ctx)[PL_DODGINGINAIR];
	const uint8_t bSaved = bDodgingInAir;
	bDodgingInAir = 1;
	const int64_t nResult = v_CategorizePosition(ctx, bStayOnGround);
	bDodgingInAir = bSaved;
	return nResult;
}

//-----------------------------------------------------------------------------
// Natives (CLIENT VM): the local prediction of the dedi's push volumes.
//-----------------------------------------------------------------------------
static uint64_t const* const* s_ppSharedStates = nullptr;

// A vector argument (tag 9 in bits 59..63): [shared state (bits 56..58)] + 0x4320 -> slab table;
// slab[(u32)value >> 7] + 16 * (value & 0x7F) -> x, y, z.
static bool Sq_GetVector(HSQUIRRELVM_S30 v, const int nArg, float out[3])
{
	if (!s_ppSharedStates)
		return false;
	const uint64_t* const pBase = *reinterpret_cast<const uint64_t* const*>(static_cast<const uint8_t*>(v) + 0x40);
	const uint64_t nValue = pBase[nArg];
	if ((nValue >> 59) != 9)
		return false;
	const uint8_t* const pState = reinterpret_cast<const uint8_t*>(s_ppSharedStates[(nValue >> 56) & 7]);
	if (!pState)
		return false;
	const uint8_t* const* const pSlabs = *reinterpret_cast<const uint8_t* const* const*>(pState + 0x4320);
	if (!pSlabs)
		return false;
	const uint8_t* const pSlab = pSlabs[static_cast<uint32_t>(nValue) >> 7];
	if (!pSlab)
		return false;
	memcpy(out, pSlab + 16 * (nValue & 0x7F), 3 * sizeof(float));
	return true;
}

static int64_t ClientScript_SourcePush_ClearVolumes(HSQUIRRELVM_S30 v)
{
	Push_ClearVolumes();
	return S30Sq_ReturnVoid(v);
}

static int64_t ClientScript_SourcePush_AddVolume(HSQUIRRELVM_S30 v)
{
	float mins[3], maxs[3], push[3];
	if (!Sq_GetVector(v, 1, mins) || !Sq_GetVector(v, 2, maxs) || !Sq_GetVector(v, 3, push))
		return S30Sq_ReturnBool(v, false);

	if (s_volumes.m_nCount == 0)
		Push_CurrentMap(s_szVolumesMap, sizeof(s_szVolumesMap));
	const bool bAdded = SourcePush_AddVolume(s_volumes, mins, maxs, push);
	if (!bAdded)
		S30Log("[SOURCE-PUSH] volume refused (count=%d, bad value or full)\n", s_volumes.m_nCount);
	return S30Sq_ReturnBool(v, bAdded);
}

//-----------------------------------------------------------------------------
// Install
//-----------------------------------------------------------------------------
template <typename T>
static bool Move_Resolve(T& pfn, const char* pszPattern, const char* pszName)
{
	int nMatches = 0;
	pfn = reinterpret_cast<T>(S30Pattern_FindUnique(pszPattern, &nMatches));
	if (!pfn)
		S30Log("[MOVE-TWINS] %s unresolved (%d matches)\n", pszName, nMatches);
	return pfn != nullptr;
}

bool S30MoveTwins_Install(void)
{
	// sq_throwerror: lea rcx, [shared states] at +0x0D.
	int nMatches = 0;
	if (uint8_t* const pThrow = S30Pattern_FindUnique("40 53 48 83 EC 20 0F B6 41 14 48 8B D9 48 8D 0D ?? ?? ?? ?? 41 B8 FF FF FF FF", &nMatches))
		s_ppSharedStates = reinterpret_cast<uint64_t const* const*>(pThrow + 0x14 + *reinterpret_cast<const int32_t*>(pThrow + 0x10));
	if (s_ppSharedStates)
	{
		S30Natives_Add(S30_VM_CLIENT, "SourcePush_ClearVolumes", "void", "", ClientScript_SourcePush_ClearVolumes);
		S30Natives_Add(S30_VM_CLIENT, "SourcePush_AddVolume", "bool", "vector mins, vector maxs, vector push", ClientScript_SourcePush_AddVolume);
	}
	else
		S30Log("[SOURCE-PUSH] VM shared-state table unresolved (%d matches) -- push natives not registered\n", nMatches);

	bool bOk = Move_Resolve(v_FullWalkMove, s_pszPatternFullWalkMove, "FullWalkMove");
	bOk &= Move_Resolve(v_CategorizePosition, s_pszPatternCategorizePosition, "CategorizePosition");
	bOk &= Move_Resolve(v_SetGroundEntity, s_pszPatternSetGroundEntity, "SetGroundEntity");
	bOk &= Move_Resolve(v_GroundMoveStep, s_pszPatternGroundMoveStep, "GroundMoveStep");
	bOk &= Move_Resolve(v_AirAccelerate, s_pszPatternAirAccelerate, "AirAccelerate");
	if (!bOk)
	{
		S30Log("[MOVE-TWINS] movement unresolved -- bunny hop, push, slope launch and rise hold are not predicted\n");
		return false;
	}

	DetourTransactionBegin();
	DetourUpdateThread(GetCurrentThread());
	DetourAttach(&reinterpret_cast<PVOID&>(v_FullWalkMove), h_FullWalkMove);
	DetourAttach(&reinterpret_cast<PVOID&>(v_CategorizePosition), h_CategorizePosition);
	DetourAttach(&reinterpret_cast<PVOID&>(v_GroundMoveStep), h_GroundMoveStep);
	DetourAttach(&reinterpret_cast<PVOID&>(v_AirAccelerate), h_AirAccelerate);
	const LONG nError = DetourTransactionCommit();
	S30Log("[MOVE-TWINS] bunny hop, push, slope launch, rise hold %s\n", nError == NO_ERROR ? "hooked" : "FAILED");
	return nError == NO_ERROR;
}
