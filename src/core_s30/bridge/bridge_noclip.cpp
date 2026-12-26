//=============================================================================//
//
// Purpose: client noclip prediction (the S21 bridge's [NOCLIP-SIM] on S30).
//
// S30, like S21, has no sv_noclipspeed* convars and its PlayerMove does nothing
// for MOVETYPE_NOCLIP (9): the movetype switch at 0xB26E63 (inside PlayerMove,
// game movement in rsi: player +0x08, move data +0x10) sends case 9 to its exit
// 0xB27130 like the movetypes it does not simulate. So a noclipping client never
// moves itself; every snapshot snaps it to the dedi -- the noclip "lag" and its
// prediction errors (m_vecAbsVelocity). The dedi runs S3's FullNoClipMove there.
//
// Case 9's jump table slot is pointed at a stub that runs that step on the move
// data and continues at the switch exit, where the dedi's own PlayerMove goes on
// after FullNoClipMove. The step is the S21 bridge's NoClipSim_Run (its constants
// are the dedi's: sv_noclipspeed 5 / fast 30 / slow 0.25 x sv_maxspeed 320,
// sv_noclipaccelerate 10000 / fast 50000 / slow 10000, sv_friction 4).
//
// S30.1 offsets: move data (probed live in noclip against the player's origin,
// velocity and inputs; S30 inserts the forward/right/up vectors after the moves)
// view angles +0x04, buttons +0x1C, forward/side/up +0x28/+0x2C/+0x30, origin
// +0x10C, velocity +0x118; player m_MoveType +0x3AA, deadflag +0x2614,
// m_hovering +0x30CC, abs velocity +0x160, abs origin +0x16C; client globals
// pointer 0x1B4D4A0 (frametime +0x30). S30 has no m_surfaceFriction; the dedi's
// stays at its ground value while noclipping, 1.
//
//=============================================================================//
#include <windows.h>
#include <cstdint>
#include <cstring>
#include <cstdio>
#include <cmath>
#include "thirdparty/detours/include/detours.h"
#include "bridge_noclip.h"
#include "bridge_prederr.h"
#include "bridge_usercmd.h"
#include "game/shared/s30_noclip_step.h"
#include "s30_entity.h"
#include "s30_image.h"
#include "s30_log.h"
#include "s30_pattern.h"

// mov rdx,[rsi+8]; movzx eax,byte [rdx+3AAh]; cmp eax,0Fh; ja exit; lea r8,[image]; mov ecx,[r8+rax*4+table]; add rcx,r8; jmp rcx
static const char* const s_pszPatternMoveTypeSwitch =
	"48 8B 56 08 0F B6 82 AA 03 00 00 83 F8 0F 0F 87 ?? ?? ?? ?? 4C 8D 05 ?? ?? ?? ?? 41 8B 8C 80 ?? ?? ?? ?? 49 03 C8 FF E1";
static const int kMoveTypeWalk = 2;
static const int kMoveTypeNoclip = 9;
static const int kMoveTypeCount = 16;

static const int GM_PLAYER = 0x08;
static const int GM_MOVEDATA = 0x10;
static const int MV_ANGLES = 0x04;
static const int MV_BUTTONS = 0x1C;
static const int MV_FORWARD = 0x28;
static const int MV_SIDE = 0x2C;
static const int MV_UP = 0x30;
static const int MV_ORIGIN = 0x10C;
static const int MV_VELOCITY = 0x118;
static const int PL_MOVETYPE = 0x3AA;
static const int PL_DEADFLAG = 0x2614;
static const int PL_HOVERING = 0x30CC;
static const int PL_ABSVELOCITY = 0x160;
static const int PL_ABSORIGIN = 0x16C;
static const int PL_SURFACEFRICTION = 0x4200;
static const uintptr_t kGlobalsPtr = 0x1B4D4A0;
static const int GLOBALS_FRAMETIME = 0x30;
static const int GLOBALS_INTERVAL = 0x44;
// Engine AngleVectors (same SSE polynomial routine as the S3 dedi's).
static const uintptr_t kRvaAngleVectors = 0x56E060;
typedef void (__fastcall *AngleVectorsFn_t)(const float* ang, float* fwd, float* right, float* up);

// The S3 dedi's defaults (read from its convars).
static const float kNoclipSpeed = 5.0f, kNoclipSpeedFast = 30.0f, kNoclipSpeedSlow = 0.25f;
static const float kNoclipAccel = 10000.0f, kNoclipAccelFast = 50000.0f, kNoclipAccelSlow = 10000.0f;
static const float kMaxSpeed = 320.0f;

// The dedi's case 9: factor/accel from the buttons, then FullNoClipMove.
static void Noclip_Step(uint8_t* pGameMovement)
{
	uint8_t* const pPlayer = *reinterpret_cast<uint8_t**>(pGameMovement + GM_PLAYER);
	uint8_t* const pMove = *reinterpret_cast<uint8_t**>(pGameMovement + GM_MOVEDATA);
	if (!pPlayer || !pMove || pPlayer[PL_MOVETYPE] != kMoveTypeNoclip)
		return;

	const uint8_t* const pGlobals = *reinterpret_cast<uint8_t* const*>(S30Image_Base() + kGlobalsPtr);
	float flFrametime = pGlobals ? *reinterpret_cast<const float*>(pGlobals + GLOBALS_FRAMETIME) : 0.0f;
	if (!(flFrametime > 0.0f) || flFrametime > 0.25f)
		flFrametime = pGlobals ? *reinterpret_cast<const float*>(pGlobals + GLOBALS_INTERVAL) : 0.05f;

	const int nButtons = *reinterpret_cast<const int*>(pMove + MV_BUTTONS);
	float flFactor, flAccel;
	if (nButtons & 0x30000)
	{
		flFactor = kNoclipSpeedFast;
		flAccel = kNoclipAccelFast;
	}
	else if (nButtons & 0x4000004)
	{
		flFactor = kNoclipSpeedSlow;
		flAccel = kNoclipAccelSlow;
	}
	else
	{
		flFactor = kNoclipSpeed;
		flAccel = kNoclipAccel;
	}
	const float* const pAng = reinterpret_cast<const float*>(pMove + MV_ANGLES);
	float* const vel = reinterpret_cast<float*>(pMove + MV_VELOCITY);
	float* const org = reinterpret_cast<float*>(pMove + MV_ORIGIN);
	S30NoClipState_t st;
	memset(&st, 0, sizeof(st));
	st.ang[0] = pAng[0];
	st.ang[1] = pAng[1];
	st.ang[2] = pAng[2];
	st.forwardmove = *reinterpret_cast<const float*>(pMove + MV_FORWARD);
	st.sidemove = *reinterpret_cast<const float*>(pMove + MV_SIDE);
	st.upmove = *reinterpret_cast<const float*>(pMove + MV_UP);
	st.origin[0] = org[0];
	st.origin[1] = org[1];
	st.origin[2] = org[2];
	st.velocity[0] = vel[0];
	st.velocity[1] = vel[1];
	st.velocity[2] = vel[2];
	st.frametime = flFrametime;
	st.surfaceFriction = *reinterpret_cast<const float*>(pPlayer + PL_SURFACEFRICTION);
	st.dead = pPlayer[PL_DEADFLAG] != 0;
	st.hovering = pPlayer[PL_HOVERING] != 0;
	const float preOrg[3] = { org[0], org[1], org[2] };
	const float preVel[3] = { vel[0], vel[1], vel[2] };
	const AngleVectorsFn_t pfnAngleVectors = reinterpret_cast<AngleVectorsFn_t>(S30Image_Base() + kRvaAngleVectors);
	S30NoClip_Step(st, flFactor, flAccel, pfnAngleVectors);
	org[0] = st.origin[0];
	org[1] = st.origin[1];
	org[2] = st.origin[2];
	vel[0] = st.velocity[0];
	vel[1] = st.velocity[1];
	vel[2] = st.velocity[2];

	static volatile LONG s_nBitsLog = 0;
	if (InterlockedIncrement(&s_nBitsLog) <= 64)
	{
		uint32_t nCmd = 0, nRecBtns = 0, nSeen = 0;
		S30Usercmd_Recent(&nCmd, &nRecBtns, &nSeen);
		S30LogFile("[NOCLIP-BITS] cmd=%u ft=%08X buttons=%08X sf=%08X dead=%d hover=%d"
			" preO=%08X %08X %08X preV=%08X %08X %08X postO=%08X %08X %08X postV=%08X %08X %08X\n",
			nCmd, *reinterpret_cast<const uint32_t*>(&st.frametime), nButtons,
			*reinterpret_cast<const uint32_t*>(&st.surfaceFriction), st.dead ? 1 : 0, st.hovering ? 1 : 0,
			*reinterpret_cast<const uint32_t*>(&preOrg[0]), *reinterpret_cast<const uint32_t*>(&preOrg[1]),
			*reinterpret_cast<const uint32_t*>(&preOrg[2]),
			*reinterpret_cast<const uint32_t*>(&preVel[0]), *reinterpret_cast<const uint32_t*>(&preVel[1]),
			*reinterpret_cast<const uint32_t*>(&preVel[2]),
			*reinterpret_cast<const uint32_t*>(&org[0]), *reinterpret_cast<const uint32_t*>(&org[1]),
			*reinterpret_cast<const uint32_t*>(&org[2]),
			*reinterpret_cast<const uint32_t*>(&vel[0]), *reinterpret_cast<const uint32_t*>(&vel[1]),
			*reinterpret_cast<const uint32_t*>(&vel[2]));
	}

	static volatile LONG s_nSteps = 0;
	const LONG n = InterlockedIncrement(&s_nSteps);
	if (n <= 3 || n % 2000 == 0)
	{
		const float* const pAbsOrg = reinterpret_cast<const float*>(pPlayer + PL_ABSORIGIN);
		const float* const pAbsVel = reinterpret_cast<const float*>(pPlayer + PL_ABSVELOCITY);
		S30LogFile("[NOCLIP] step #%ld ft %.4f buttons 0x%X move %.2f %.2f %.2f ang %.1f %.1f | mv org %.1f %.1f %.1f vel %.1f %.1f %.1f"
			" | player org %.1f %.1f %.1f vel %.1f %.1f %.1f\n", n, flFrametime, nButtons,
			*reinterpret_cast<const float*>(pMove + MV_FORWARD), *reinterpret_cast<const float*>(pMove + MV_SIDE),
			*reinterpret_cast<const float*>(pMove + MV_UP), pAng[0], pAng[1], org[0], org[1], org[2], vel[0], vel[1], vel[2],
			pAbsOrg[0], pAbsOrg[1], pAbsOrg[2], pAbsVel[0], pAbsVel[1], pAbsVel[2]);
	}
}

static void Noclip_StepSafe(uint8_t* pGameMovement)
{
	__try
	{
		Noclip_Step(pGameMovement);
	}
	__except (EXCEPTION_EXECUTE_HANDLER)
	{
		static volatile LONG s_nFaults = 0;
		if (InterlockedIncrement(&s_nFaults) <= 3)
			S30Log("[NOCLIP] step faulted (0x%08lX)\n", GetExceptionCode());
	}
}

//-----------------------------------------------------------------------------
// Noclip requests on usercmds
//-----------------------------------------------------------------------------
// The console noclip goes out as a request on one command number instead of a
// string command. That command carries it to the dedi (impulse bits, dedi
// noclip_cmd.h), and prediction switches the movetype when it runs that same
// command, so both sides change mode on one command. The number is one neither
// the transcoder nor prediction has seen yet.

// RunCommand (prediction, per command): the predicted player, then the usercmd (command number at +0).
static const char* const s_pszPatternRunCommand =
	"48 8B C4 48 89 48 08 53 57 48 83 EC 68 48 89 70 18 49 8B F8 4C 89 60 20 45 33 C0 4C 89 68 E8 49 8B C9 4C 89 70 E0 "
	"4D 8B E1 4C 89 78 D8 48 8B DA 49 8B 01 FF 50 08 C7 05 ?? ?? ?? ?? FF FF FF FF 48 8D 8B C0 33 00 00";
static const int PL_HANDLE = 0x08;
static const uint8_t kNoclipCmdRequest = 0x20;
static const uint8_t kNoclipCmdEnable = 0x10;

typedef int64_t (*RunCommand_t)(void* pPrediction, uint8_t* pPlayer, uint8_t* pCmd, void* pMoveHelper);
static RunCommand_t v_RunCommand = nullptr;

struct NoclipRequest_t
{
	uint32_t nCmd;
	bool bEnable;
};

static SRWLOCK s_requestLock = SRWLOCK_INIT;
static NoclipRequest_t s_requests[16];
static uint32_t s_nRequestHead = 0;
static uint32_t s_nMaxCmdSeen = 0;
static uint32_t s_hPredPlayer = 0xFFFFFFFFu;
static volatile bool s_bRequestWire = false;

static void Noclip_ClearRequestsLocked(void)
{
	memset(s_requests, 0, sizeof(s_requests));
	s_nRequestHead = 0;
	s_nMaxCmdSeen = 0;
}

// Command numbers restart on reconnect.
static void Noclip_NoteCmdLocked(const uint32_t nCmd)
{
	if (nCmd + 1024u < s_nMaxCmdSeen)
		Noclip_ClearRequestsLocked();
	if (nCmd > s_nMaxCmdSeen)
		s_nMaxCmdSeen = nCmd;
}

static const NoclipRequest_t* Noclip_FindLocked(const uint32_t nCmd)
{
	for (const NoclipRequest_t& req : s_requests)
	{
		if (req.nCmd && req.nCmd == nCmd)
			return &req;
	}
	return nullptr;
}

void S30Noclip_SetRequestWire(bool bOn)
{
	if (s_bRequestWire != bOn)
		S30Log("[NOCLIP-CMD] server noclip request wire = %d\n", bOn ? 1 : 0);
	s_bRequestWire = bOn;
}

bool S30Noclip_TakeStringCmd(const char* pszCmd)
{
	if (!s_bRequestWire || !pszCmd)
		return false;

	// "noclip" with at most one argument, as the server command reads it.
	char szName[16] = {}, szArg[16] = {}, szExtra[4] = {};
	const int nTokens = sscanf_s(pszCmd, "%15s %15s %3s", szName, static_cast<unsigned>(sizeof(szName)),
		szArg, static_cast<unsigned>(sizeof(szArg)), szExtra, static_cast<unsigned>(sizeof(szExtra)));
	if (nTokens < 1 || nTokens > 2 || strcmp(szName, "noclip"))
		return false;

	int nWanted = -1;
	if (nTokens == 2)
	{
		if (!_stricmp(szArg, "1") || !_stricmp(szArg, "on"))
			nWanted = 1;
		else if (!_stricmp(szArg, "0") || !_stricmp(szArg, "off"))
			nWanted = 0;
	}

	AcquireSRWLockExclusive(&s_requestLock);
	const NoclipRequest_t& last = s_requests[(s_nRequestHead + 15) & 15];
	const bool bLastPending = last.nCmd > s_nMaxCmdSeen;
	bool bNoclipping;
	if (bLastPending)
		bNoclipping = last.bEnable;
	else
	{
		const uint8_t* const pPlayer = S30Entity_FromHandle(s_hPredPlayer);
		bNoclipping = pPlayer && pPlayer[PL_MOVETYPE] == kMoveTypeNoclip;
	}
	NoclipRequest_t& req = s_requests[s_nRequestHead++ & 15];
	req.nCmd = (bLastPending ? last.nCmd : s_nMaxCmdSeen) + 1;
	req.bEnable = nWanted < 0 ? !bNoclipping : nWanted == 1;
	const NoclipRequest_t logged = req;
	ReleaseSRWLockExclusive(&s_requestLock);

	static volatile LONG s_nLog = 0;
	if (InterlockedIncrement(&s_nLog) <= 64)
		S30Log("[NOCLIP-CMD] \"%s\" -> cmd %u asks %s\n", pszCmd, logged.nCmd, logged.bEnable ? "NOCLIP" : "WALK");
	return true;
}

uint8_t S30Noclip_CmdImpulse(uint32_t nCmd)
{
	AcquireSRWLockExclusive(&s_requestLock);
	Noclip_NoteCmdLocked(nCmd);
	const NoclipRequest_t* const pReq = Noclip_FindLocked(nCmd);
	const uint8_t nBits = pReq ? static_cast<uint8_t>(kNoclipCmdRequest | (pReq->bEnable ? kNoclipCmdEnable : 0)) : 0;
	ReleaseSRWLockExclusive(&s_requestLock);
	return nBits;
}

// Runs before the command is simulated; replays from an older acked state reapply it.
static int64_t h_RunCommand(void* pPrediction, uint8_t* pPlayer, uint8_t* pCmd, void* pMoveHelper)
{
	if (pPlayer && pCmd)
	{
		const uint32_t nCmd = *reinterpret_cast<const uint32_t*>(pCmd);
		AcquireSRWLockExclusive(&s_requestLock);
		s_hPredPlayer = *reinterpret_cast<const uint32_t*>(pPlayer + PL_HANDLE);
		Noclip_NoteCmdLocked(nCmd);
		const NoclipRequest_t* const pReq = s_bRequestWire ? Noclip_FindLocked(nCmd) : nullptr;
		const int nMoveType = pReq ? (pReq->bEnable ? kMoveTypeNoclip : kMoveTypeWalk) : -1;
		ReleaseSRWLockExclusive(&s_requestLock);
		if (nMoveType >= 0 && pPlayer[PL_MOVETYPE] != nMoveType)
		{
			static volatile LONG s_nLog = 0;
			if (InterlockedIncrement(&s_nLog) <= 64)
				S30Log("[NOCLIP-CMD] predicted cmd %u: movetype %d -> %d\n", nCmd, pPlayer[PL_MOVETYPE], nMoveType);
			pPlayer[PL_MOVETYPE] = static_cast<uint8_t>(nMoveType);
		}
	}
	const int64_t nResult = v_RunCommand(pPrediction, pPlayer, pCmd, pMoveHelper);
	if (pPlayer && pCmd)
		S30PredErr_OnCommandPredicted(pPlayer, reinterpret_cast<const uint8_t*>(pCmd));
	return nResult;
}

static bool Noclip_InstallRequests(void)
{
	int nMatches = 0;
	uint8_t* const pRunCommand = S30Pattern_FindUnique(s_pszPatternRunCommand, &nMatches);
	if (!pRunCommand)
	{
		S30Log("[NOCLIP-CMD] RunCommand unresolved (%d matches) -- noclip stays a string command\n", nMatches);
		return false;
	}
	v_RunCommand = reinterpret_cast<RunCommand_t>(pRunCommand);
	DetourTransactionBegin();
	DetourUpdateThread(GetCurrentThread());
	DetourAttach(&reinterpret_cast<PVOID&>(v_RunCommand), h_RunCommand);
	const LONG nError = DetourTransactionCommit();
	S30Log("[NOCLIP-CMD] RunCommand @ 0x%llX %s (commit %ld)\n",
		static_cast<unsigned long long>(S30Pattern_Rva(pRunCommand)), nError == NO_ERROR ? "hooked" : "FAILED", nError);
	if (nError != NO_ERROR)
		v_RunCommand = nullptr;
	return nError == NO_ERROR;
}

bool S30Noclip_Install(void)
{
	Noclip_InstallRequests();
	int nMatches = 0;
	uint8_t* const pSwitch = static_cast<uint8_t*>(S30Pattern_FindUnique(s_pszPatternMoveTypeSwitch, &nMatches));
	if (!pSwitch)
	{
		S30Log("[NOCLIP] movetype switch unresolved (%d matches) -- noclip not predicted\n", nMatches);
		return false;
	}
	const uintptr_t nBase = S30Image_Base();
	const uint8_t* const pExit = pSwitch + 20 + *reinterpret_cast<const int32_t*>(pSwitch + 16); // ja target
	int32_t* const pTable = reinterpret_cast<int32_t*>(nBase + *reinterpret_cast<const uint32_t*>(pSwitch + 31));
	if (reinterpret_cast<uintptr_t>(pExit) != nBase + static_cast<uint32_t>(pTable[kMoveTypeNoclip]))
	{
		S30Log("[NOCLIP] case %d is not the switch exit (0x%X vs 0x%llX) -- left alone\n", kMoveTypeNoclip,
			pTable[kMoveTypeNoclip], static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(pExit) - nBase));
		return false;
	}
	uint8_t* const pStub = S30Image_AllocNear(0x1000, PAGE_EXECUTE_READWRITE);
	if (!pStub)
	{
		S30Log("[NOCLIP] no stub page near the image -- noclip not predicted\n");
		return false;
	}
	// At a case entry the frame is 16-byte aligned and the game movement is in rsi;
	// the exit needs only rsi, rbp and the frame, all preserved by the call.
	uint8_t* p = pStub;
	const uint8_t movRcxRsi[] = { 0x48, 0x8B, 0xCE };             // mov rcx, rsi
	const uint8_t subRsp[] = { 0x48, 0x83, 0xEC, 0x20 };          // sub rsp, 20h
	const uint8_t addRsp[] = { 0x48, 0x83, 0xC4, 0x20 };          // add rsp, 20h
	memcpy(p, movRcxRsi, sizeof(movRcxRsi)); p += sizeof(movRcxRsi);
	memcpy(p, subRsp, sizeof(subRsp)); p += sizeof(subRsp);
	*p++ = 0x48; *p++ = 0xB8;                                     // mov rax, imm64
	const uint64_t nStep = reinterpret_cast<uint64_t>(&Noclip_StepSafe);
	memcpy(p, &nStep, 8); p += 8;
	*p++ = 0xFF; *p++ = 0xD0;                                     // call rax
	memcpy(p, addRsp, sizeof(addRsp)); p += sizeof(addRsp);
	*p++ = 0x48; *p++ = 0xB8;                                     // mov rax, imm64
	const uint64_t nExit = reinterpret_cast<uint64_t>(pExit);
	memcpy(p, &nExit, 8); p += 8;
	*p++ = 0xFF; *p++ = 0xE0;                                     // jmp rax
	FlushInstructionCache(GetCurrentProcess(), pStub, p - pStub);

	DWORD nOld = 0;
	if (!VirtualProtect(&pTable[kMoveTypeNoclip], 4, PAGE_EXECUTE_READWRITE, &nOld))
		return false;
	pTable[kMoveTypeNoclip] = static_cast<int32_t>(reinterpret_cast<uintptr_t>(pStub) - nBase);
	VirtualProtect(&pTable[kMoveTypeNoclip], 4, nOld, &nOld);
	S30Log("[NOCLIP] PlayerMove case %d (switch 0x%llX) -> noclip step stub %p\n", kMoveTypeNoclip,
		static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(pSwitch) - nBase), pStub);
	return true;
}
