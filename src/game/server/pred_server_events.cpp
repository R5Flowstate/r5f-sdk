//=============================================================================//
//
// Purpose: script ViewPunch on a player as predicted server events.
//
// The S30 client never predicts a script punch. It applies a server punch only
// through PredSVEvent (type 1 adds to m_vecPunchBase_Angle, type 2 to
// m_vecPunchBase_AngleVel, pitch and yaw as raw floats) at the usercmd whose
// ack passes the event. Written straight into the networked punch, it lands
// commands before the client applies it, the client repredicts with a jump in
// view angles, and the HUD flags a prediction error.
//
// So for an S30 client the punch goes through the engine's predicted event
// ring like the damage punch: queued with the engine's deadline, sent as dedi
// type 3, applied by the engine's drain once the ack passes it.
// Dedi wire type 3: [kind 1 bit: 0 angle, 1 angle velocity][pitch 32][yaw 32].
//
//=============================================================================//
#include "core/stdafx.h"
#include "tier1/cvar.h"
#include "game/shared/activity_s3_to_s21.h"
#include "game/server/gameinterface.h"
#include "game/server/recipientfilter.h"
#include "game/server/player.h"
#include "pred_server_events.h"
#include "pred_watch.h"

static constexpr ptrdiff_t PSE_PLAYER_OFF_EDICT          = 0x58;   // short, -1 = none
static constexpr ptrdiff_t PSE_PLAYER_OFF_PUNCH_NOTIFY   = 0x6B48; // local-player frame; vtable[0](this, field) marks a field changed
static constexpr ptrdiff_t PSE_PLAYER_OFF_PUNCH_ANGLE    = 0x6B74; // m_vecPunchBase_Angle
static constexpr ptrdiff_t PSE_PLAYER_OFF_PUNCH_ANGLEVEL = 0x6B80; // m_vecPunchBase_AngleVel
static constexpr ptrdiff_t PSE_PLAYER_OFF_RING           = 0x78F8; // 16 x PredEvent_t
static constexpr ptrdiff_t PSE_PLAYER_OFF_RING_WRITTEN   = 0x7A78;
static constexpr ptrdiff_t PSE_PLAYER_OFF_RING_APPLIED   = 0x7A7C;
static constexpr uint32_t  PSE_RING_SIZE = 16;

static constexpr int PSE_TYPE_RAW_PUNCH = 3;
static constexpr int PSE_KIND_ANGLE = 0;
static constexpr int PSE_KIND_ANGLEVEL = 1;
static constexpr float PSE_SOFT_PUNCH_SCALE = 20.0f;

struct PredEvent_t
{
	int nType;
	float flDeadline;
	float vec[3];
	int nKind;
};
static_assert(sizeof(PredEvent_t) == 24);

static ConVar bridge_viewpunch_predicted("bridge_viewpunch_predicted", "1", FCVAR_RELEASE,
	"Script ViewPunch on an S30 client's player goes through predicted server events (applied at the usercmd ack) "
	"instead of being written straight into the networked punch. 0 = engine behaviour.");

static void (__fastcall* v_Player_ViewPunch)(void* pPlayer, const float* pOrigin, float flSoft, float flHard, float flBoost) = nullptr;
static float* (__fastcall* v_Player_ViewPunchDelta)(void* pPlayer, float* pOut, const float* pOrigin, float flAmount, float flBoost) = nullptr;
static void (__fastcall* v_PredEvent_Apply)(void* pPlayer, PredEvent_t* pEvent) = nullptr;

// Read out of the engine's own event writer.
static void** s_ppEngine = nullptr;               // latency at vtable +0x50
static const float* s_pflCommandTime = nullptr;
static const bool* s_pbAltTimeActive = nullptr;
static const float* s_pflAltTime = nullptr;
static const int* s_pnTypeBits = nullptr;

static inline float* PredEvents_Field(void* pPlayer, const ptrdiff_t off)
{
	return reinterpret_cast<float*>(static_cast<uint8_t*>(pPlayer) + off);
}

// Same clock the engine's writer stamps deadlines with.
static float PredEvents_TimeBase(void)
{
	const float flCommand = *s_pflCommandTime;
	if (flCommand != 0.0f)
		return flCommand;
	if (*s_pbAltTimeActive)
		return *s_pflAltTime;
	return gpGlobals->curTime;
}

// The engine writer queues only in these server modes and while pred_server_events is on.
static bool PredEvents_Deferred(void)
{
	const int nMode = *reinterpret_cast<const int*>(reinterpret_cast<const uint8_t*>(gpGlobals) + 0x3C);
	if (static_cast<unsigned int>(nMode - 1) > 1)
		return false;
	static ConVar* s_pVar = nullptr;
	if (!s_pVar && g_pCVar)
		s_pVar = g_pCVar->FindVar("pred_server_events");
	return !s_pVar || s_pVar->GetInt() != 0;
}

static void PredEvents_ApplyPunch(void* pPlayer, const PredEvent_t& ev)
{
	float* const pField = PredEvents_Field(pPlayer, ev.nKind == PSE_KIND_ANGLEVEL ? PSE_PLAYER_OFF_PUNCH_ANGLEVEL : PSE_PLAYER_OFF_PUNCH_ANGLE);
	const float x = pField[0] + ev.vec[0];
	const float y = pField[1] + ev.vec[1];
	const float z = pField[2] + ev.vec[2];
	if (x == pField[0] && y == pField[1] && z == pField[2])
		return;
	uint8_t* const pNotify = static_cast<uint8_t*>(pPlayer) + PSE_PLAYER_OFF_PUNCH_NOTIFY;
	(*reinterpret_cast<void (__fastcall***)(void*, void*)>(pNotify))[0](pNotify, pField);
	pField[0] = x;
	pField[1] = y;
	pField[2] = z;
}

static void __fastcall h_PredEvent_Apply(void* pPlayer, PredEvent_t* pEvent)
{
	if (!pPlayer || !pEvent || pEvent->nType != PSE_TYPE_RAW_PUNCH)
	{
		v_PredEvent_Apply(pPlayer, pEvent);
		return;
	}

	static int s_nLate = 0;
	const float flNow = PredEvents_TimeBase();
	if (flNow >= pEvent->flDeadline && pEvent->flDeadline > 0.0f && s_nLate < 32)
	{
		++s_nLate;
		Warning(eDLL_T::SERVER, "[PRED-PUNCH] kind %d applied at its deadline (%.3f >= %.3f): the client's ack came late, "
			"so the client applies it at a later command\n", pEvent->nKind, flNow, pEvent->flDeadline);
	}
	if (PredWatch_ShouldLog())
		Msg(eDLL_T::SERVER, "[PUNCH-APPLY] kind %d delta %.3f %.3f now %.4f deadline %.4f\n",
			pEvent->nKind, pEvent->vec[0], pEvent->vec[1], flNow, pEvent->flDeadline);
	PredEvents_ApplyPunch(pPlayer, *pEvent);
}

static void PredEvents_Send(void* pPlayer, const PredEvent_t& ev)
{
	CSingleUserRecipientFilter filter(static_cast<CPlayer*>(pPlayer));
	filter.MakeReliable();
	v_UserMessageBegin(&filter, "PredSVEvent", 2);
	bf_write* const pBuf = *g_ppUsrMessageBuffer;
	if (!pBuf)
		return;
	uint32_t nPitch, nYaw;
	memcpy(&nPitch, &ev.vec[0], sizeof(nPitch));
	memcpy(&nYaw, &ev.vec[1], sizeof(nYaw));
	pBuf->WriteUBitLong(PSE_TYPE_RAW_PUNCH, *s_pnTypeBits);
	pBuf->WriteUBitLong(static_cast<uint32_t>(ev.nKind), 1);
	pBuf->WriteUBitLong(nPitch, 32);
	pBuf->WriteUBitLong(nYaw, 32);
	MessageEnd();
}

// Mirrors the engine writer for the dedi's own type: ring full -> apply the
// oldest, stamp the deadline, send reliably to the owner.
static void PredEvents_Queue(void* pPlayer, const int nKind, const float* pDelta)
{
	if (pDelta[0] == 0.0f && pDelta[1] == 0.0f)
		return;

	PredEvent_t ev = {};
	ev.nType = PSE_TYPE_RAW_PUNCH;
	ev.vec[0] = pDelta[0];
	ev.vec[1] = pDelta[1];
	ev.nKind = nKind;
	// The client bridge reads a 2-bit dedi type.
	if (*s_pnTypeBits != 2)
	{
		static bool s_bWarned = false;
		if (!s_bWarned)
		{
			s_bWarned = true;
			Warning(eDLL_T::SERVER, "[PRED-PUNCH] PredSVEvent type field is %d bits, expected 2 -- punch applied immediately\n", *s_pnTypeBits);
		}
		PredEvents_ApplyPunch(pPlayer, ev);
		return;
	}
	if (!PredEvents_Deferred())
	{
		PredEvents_ApplyPunch(pPlayer, ev);
		return;
	}

	uint8_t* const pBytes = static_cast<uint8_t*>(pPlayer);
	uint32_t& nWritten = *reinterpret_cast<uint32_t*>(pBytes + PSE_PLAYER_OFF_RING_WRITTEN);
	uint32_t& nApplied = *reinterpret_cast<uint32_t*>(pBytes + PSE_PLAYER_OFF_RING_APPLIED);
	PredEvent_t* const pRing = reinterpret_cast<PredEvent_t*>(pBytes + PSE_PLAYER_OFF_RING);
	for (uint32_t nSafety = 0; nWritten - nApplied >= PSE_RING_SIZE && nSafety < PSE_RING_SIZE; ++nSafety)
	{
		h_PredEvent_Apply(pPlayer, &pRing[nApplied % PSE_RING_SIZE]);
		++nApplied;
	}

	const short nEdict = *reinterpret_cast<const short*>(pBytes + PSE_PLAYER_OFF_EDICT);
	void* const pEngine = *s_ppEngine;
	const float flLatency = (*reinterpret_cast<float (__fastcall***)(void*, int, int)>(pEngine))[0x50 / 8](pEngine, nEdict == -1 ? 0 : nEdict, 0);
	ev.flDeadline = PredEvents_TimeBase() + fminf(0.59f, flLatency + 0.07f);

	const uint32_t nSlot = nWritten;
	pRing[nSlot % PSE_RING_SIZE] = ev;
	++nWritten;
	PredEvents_Send(pPlayer, ev);

	static int s_nLog = 0;
	if (s_nLog < 16)
	{
		++s_nLog;
		Msg(eDLL_T::SERVER, "[PRED-PUNCH] event %u kind %d (%.3f, %.3f) deadline %.3f (latency %.3f)\n",
			nSlot + 1, nKind, ev.vec[0], ev.vec[1], ev.flDeadline, flLatency);
	}
}

static void __fastcall h_Player_ViewPunch(void* pPlayer, const float* pOrigin, float flSoft, float flHard, float flBoost)
{
	if (!pPlayer || !pOrigin || !bridge_viewpunch_predicted.GetBool() || !Bridge_ClientIsS30())
	{
		v_Player_ViewPunch(pPlayer, pOrigin, flSoft, flHard, flBoost);
		return;
	}

	// Same two draws, same order as the engine (the delta uses the server random stream).
	const float origin[3] = { pOrigin[0], pOrigin[1], pOrigin[2] };
	float soft[3] = {};
	float hard[3] = {};
	v_Player_ViewPunchDelta(pPlayer, soft, origin, flSoft, flBoost);
	v_Player_ViewPunchDelta(pPlayer, hard, origin, flHard, flBoost);
	soft[0] *= PSE_SOFT_PUNCH_SCALE;
	soft[1] *= PSE_SOFT_PUNCH_SCALE;
	PredEvents_Queue(pPlayer, PSE_KIND_ANGLEVEL, soft);
	PredEvents_Queue(pPlayer, PSE_KIND_ANGLE, hard);
}

static bool PredEvents_ResolveWriter(CMemory writer)
{
	const uint8_t* const p = writer.RCast<const uint8_t*>();
	if (!p)
		return false;
	// mov rcx,[engine] / movss xmm0,[cmd time] / cmp [alt flag],r15b / movss xmm0,[alt time] / mov ebp,[type bits]
	const bool bShape = p[0x24] == 0x48 && p[0x25] == 0x8B && p[0x26] == 0x0D
		&& p[0x144] == 0xF3 && p[0x145] == 0x0F && p[0x146] == 0x10 && p[0x147] == 0x05
		&& p[0x153] == 0x44 && p[0x154] == 0x38 && p[0x155] == 0x3D
		&& p[0x15C] == 0xF3 && p[0x15D] == 0x0F && p[0x15E] == 0x10 && p[0x15F] == 0x05
		&& p[0x1DD] == 0x8B && p[0x1DE] == 0x2D;
	if (!bShape)
		return false;
	s_ppEngine = writer.Offset(0x24).ResolveRelativeAddress(0x3, 0x7).RCast<void**>();
	s_pflCommandTime = writer.Offset(0x144).ResolveRelativeAddress(0x4, 0x8).RCast<const float*>();
	s_pbAltTimeActive = writer.Offset(0x153).ResolveRelativeAddress(0x3, 0x7).RCast<const bool*>();
	s_pflAltTime = writer.Offset(0x15C).ResolveRelativeAddress(0x4, 0x8).RCast<const float*>();
	s_pnTypeBits = writer.Offset(0x1DD).ResolveRelativeAddress(0x2, 0x6).RCast<const int*>();
	return s_ppEngine && s_pflCommandTime && s_pbAltTimeActive && s_pflAltTime && s_pnTypeBits;
}

void VPredServerEvents::GetAdr(void) const
{
	LogFunAdr("Player_ViewPunch", v_Player_ViewPunch);
	LogFunAdr("Player_ViewPunchDelta", v_Player_ViewPunchDelta);
	LogFunAdr("PredEvent_Apply", v_PredEvent_Apply);
}

void VPredServerEvents::GetFun(void) const
{
	// Server half: punch angle velocity at +0x6B80, angle at +0x6B74.
	const CMemory viewPunch = Module_FindPattern(g_GameDll,
		"48 8B C4 48 89 58 08 48 89 70 10 57 48 81 EC A0 00 00 00 F2 0F 10 02 4C 8D 44 24 40 0F 29 70 E8 48 8B FA");
	viewPunch.GetPtr(v_Player_ViewPunch);
	if (v_Player_ViewPunch)
		viewPunch.Offset(0x62).FollowNearCallSelf().GetPtr(v_Player_ViewPunchDelta);
	Module_FindPattern(g_GameDll,
		"48 83 EC 78 44 8B 02 4C 8B C9 45 85 C0 0F 84 ?? ?? ?? ?? 41 83 E8 01 74 ?? 41 83 F8 01 0F 85")
		.GetPtr(v_PredEvent_Apply);
	const CMemory writer = Module_FindPattern(g_GameDll,
		"40 53 57 48 81 EC 88 00 00 00 48 8B 05 ?? ?? ?? ?? 48 8B FA 48 8B D9 44 8B 40 3C 41 FF C8 41 83 F8 01 77");
	const bool bWriter = PredEvents_ResolveWriter(writer);

	if (!v_Player_ViewPunch || !v_Player_ViewPunchDelta || !v_PredEvent_Apply || !bWriter)
	{
		Warning(eDLL_T::SERVER, "[PRED-PUNCH] unresolved (punch %p delta %p apply %p writer %d) -- script ViewPunch stays immediate, "
			"S30 clients see a prediction error on every punch\n", v_Player_ViewPunch, v_Player_ViewPunchDelta, v_PredEvent_Apply, bWriter);
		v_Player_ViewPunch = nullptr;
		v_PredEvent_Apply = nullptr;
	}
}

void VPredServerEvents::Detour(const bool bAttach) const
{
	if (!v_Player_ViewPunch || !v_PredEvent_Apply)
		return;
	DetourSetup(&v_Player_ViewPunch, &h_Player_ViewPunch, bAttach);
	DetourSetup(&v_PredEvent_Apply, &h_PredEvent_Apply, bAttach);
}
