//=============================================================================//
//
// Purpose: [PREDSV-SV] diagnostic. See pred_server_event_diag.h.
//
//=============================================================================//
#include "core/stdafx.h"
#include "tier1/cvar.h"
#include "game/server/player.h"
#include "public/globalvars_base.h"
#include "game/shared/usercmd.h"
#include "pred_server_event_diag.h"

// Server CPlayer: a ring of 16 queued events, written by the event sender and
// drained at the top of RunCommand once the usercmd ack passes the sequence or
// the event's deadline expires.
static constexpr ptrdiff_t PSE_PLAYER_OFF_WRITTEN = 0x7A78;
static constexpr ptrdiff_t PSE_PLAYER_OFF_APPLIED = 0x7A7C;
static constexpr ptrdiff_t PSE_PLAYER_OFF_RING    = 8 * 3871;
static constexpr int PSE_RING_STRIDE = 24;                   // type, deadline, payload
static constexpr int PSE_RING_SIZE   = 16;

static ConVar sv_pred_server_event_diag("sv_pred_server_event_diag", "1", FCVAR_DEVELOPMENTONLY,
	"[PREDSV-SV] log each predicted server event a usercmd applies (command, ack, ack or deadline).");

static uint32_t s_nWrittenBefore = 0;
static uint32_t s_nAppliedBefore = 0;
static const CPlayer* s_pPlayer = nullptr;

static ConVar sdk_move_bits("sdk_move_bits", "0", FCVAR_DEVELOPMENTONLY,
	"[MOVE-BITS] log a human player's move state after each command as raw float bits; the client logs the same line.");

static constexpr LONG MOVE_BITS_MAX_LINES = 30000;

// Same fields, same order as the client's line.
static void MoveBits_PostRunCommand(const CPlayer* pPlayer, const CUserCmd* pCmd)
{
	if (!pPlayer || !pCmd || !sdk_move_bits.GetBool() || pPlayer->IsBot())
		return;
	static LONG s_nLines = 0;
	if (s_nLines >= MOVE_BITS_MAX_LINES)
		return;
	++s_nLines;

	const uint8_t* const p = reinterpret_cast<const uint8_t*>(pPlayer);
	const uint32_t* const pIn = reinterpret_cast<const uint32_t*>(reinterpret_cast<const uint8_t*>(pCmd) + 0xC);  // view angles
	const uint32_t* const pMove = reinterpret_cast<const uint32_t*>(reinterpret_cast<const uint8_t*>(pCmd) + 0x24); // forward, side
	const uint32_t* const pOrg = reinterpret_cast<const uint32_t*>(p + 0x554);    // m_localOrigin
	const uint32_t* const pVel = reinterpret_cast<const uint32_t*>(p + 0x3DC);    // m_vecAbsVelocity
	const uint32_t* const pFwd = reinterpret_cast<const uint32_t*>(p + 26324);    // m_traversalForwardDir
	const uint32_t* const pRef = reinterpret_cast<const uint32_t*>(p + 26336);    // m_traversalRefPos
	const uint32_t* const pBlend = reinterpret_cast<const uint32_t*>(p + 26368);  // m_traversalBlendOutStartOffset
	Warning(eDLL_T::SERVER, "[MOVE-BITS] cmd=%u btn=%08X ang=%08X %08X mv=%08X %08X org=%08X %08X %08X vel=%08X %08X %08X "
		"gnd=%08X scale=%08X trav=%d fwd=%08X %08X %08X ref=%08X %08X %08X prog=%08X blend=%08X %08X %08X\n",
		static_cast<uint32_t>(pCmd->command_number), static_cast<uint32_t>(pCmd->buttons), pIn[0], pIn[1], pMove[0], pMove[1],
		pOrg[0], pOrg[1], pOrg[2], pVel[0], pVel[1], pVel[2],
		*reinterpret_cast<const uint32_t*>(p + 0x3C4), *reinterpret_cast<const uint32_t*>(p + 0x6134), *reinterpret_cast<const int*>(p + 26280),
		pFwd[0], pFwd[1], pFwd[2], pRef[0], pRef[1], pRef[2], *reinterpret_cast<const uint32_t*>(p + 26348), pBlend[0], pBlend[1], pBlend[2]);
}

void PredServerEventDiag_PreRunCommand(const CPlayer* pPlayer, const CUserCmd* pCmd)
{
	s_pPlayer = nullptr;
	if (!pPlayer || !pCmd || !sv_pred_server_event_diag.GetBool())
		return;
	const uint8_t* const p = reinterpret_cast<const uint8_t*>(pPlayer);
	s_nWrittenBefore = *reinterpret_cast<const uint32_t*>(p + PSE_PLAYER_OFF_WRITTEN);
	s_nAppliedBefore = *reinterpret_cast<const uint32_t*>(p + PSE_PLAYER_OFF_APPLIED);
	s_pPlayer = pPlayer;
}

void PredServerEventDiag_PostRunCommand(const CPlayer* pPlayer, const CUserCmd* pCmd)
{
	MoveBits_PostRunCommand(pPlayer, pCmd);
	if (!pPlayer || !pCmd || pPlayer != s_pPlayer)
		return;
	s_pPlayer = nullptr;

	const uint8_t* const p = reinterpret_cast<const uint8_t*>(pPlayer);
	const uint32_t nWritten = *reinterpret_cast<const uint32_t*>(p + PSE_PLAYER_OFF_WRITTEN);
	const uint32_t nApplied = *reinterpret_cast<const uint32_t*>(p + PSE_PLAYER_OFF_APPLIED);
	if (nWritten == s_nWrittenBefore && nApplied == s_nAppliedBefore)
		return;

	static int s_nLog = 0;
	if (++s_nLog > 400 && (s_nLog % 100) != 0)
		return;

	const uint32_t nAck = static_cast<uint32_t>(pCmd->predicted_server_event_ack);
	const float flNow = gpGlobals ? gpGlobals->curTime : 0.0f;
	if (nWritten != s_nWrittenBefore)
		Msg(eDLL_T::SERVER, "[PREDSV-SV] cmd %d queued seq %u..%u (ack %u, now %.3f)\n",
			pCmd->command_number, s_nWrittenBefore, nWritten - 1, nAck, flNow);

	// A spawn reset zeroes both counters; nothing was applied then.
	if (nApplied < s_nAppliedBefore || nApplied - s_nAppliedBefore > PSE_RING_SIZE)
		return;
	for (uint32_t nSeq = s_nAppliedBefore; nSeq != nApplied; ++nSeq)
	{
		const uint8_t* const pEvent = p + PSE_PLAYER_OFF_RING + PSE_RING_STRIDE * (nSeq % PSE_RING_SIZE);
		const int nType = *reinterpret_cast<const int*>(pEvent);
		const float flDeadline = *reinterpret_cast<const float*>(pEvent + 4);
		const bool bByAck = static_cast<int>(nAck - nSeq) > 0;
		Msg(eDLL_T::SERVER, "[PREDSV-SV] cmd %d applied seq %u type %d by %s (ack %u, deadline %.3f, now %.3f)\n",
			pCmd->command_number, nSeq, nType, bByAck ? "ack" : "DEADLINE", nAck, flDeadline, flNow);
	}
}
