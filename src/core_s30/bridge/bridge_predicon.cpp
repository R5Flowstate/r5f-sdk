//=============================================================================//
//
// Purpose: prediction-error icon around a player class change.
//
// S30.1 0x9E1580 PerformPrediction(pred, slot, player, receivedUpdate, ack,
// outgoing) stamps pred +0x534 with curtime when the eye predicted for the
// acknowledged command is off by more than cl_predict_error_icon_threshold_dist;
// the stamp is what shows the icon. Legend stand heights differ (viewheight 56 to
// 70) and the server applies a class change between commands, so the first
// acknowledgement after one always moves the eye. The correction is kept; only
// the stamp is dropped for that pass and the next.
//
//=============================================================================//
#include <windows.h>
#include <cstdint>
#include "thirdparty/detours/include/detours.h"
#include "bridge_predicon.h"
#include "s30_log.h"
#include "s30_pattern.h"

static const char* const s_pszPatternPerformPrediction =
	"48 8B C4 44 88 48 20 89 50 10 48 89 48 08 55 53 56 57 41 54 41 55 41 56 41 57 48 8D A8 D8 FC FF FF 48 81 EC E8 03 00 00";

static const ptrdiff_t PRED_ICON_STAMP = 0x534;  // float, curtime of the last icon-worthy correction
static const ptrdiff_t PRED_SLOT_STRIDE = 0x3E0;
static const ptrdiff_t PRED_SLOT_CLASS = 0x498;  // int, player class seen on the previous pass
static const ptrdiff_t PLAYER_CLASS = 0x25B8;    // int, current player class
static const int kMaxSlots = 2;
static const int kSuppressPasses = 2;

typedef bool (*PerformPrediction_t)(uint8_t* pPred, int nSlot, uint8_t* pPlayer, bool bReceivedUpdate, int nAck, int nOutgoing);
static PerformPrediction_t v_PerformPrediction = nullptr;

static int s_nPassesSinceClassChange[kMaxSlots] = { kSuppressPasses, kSuppressPasses };
static volatile LONG s_nLogged = 0;

static bool h_PerformPrediction(uint8_t* pPred, int nSlot, uint8_t* pPlayer, bool bReceivedUpdate, int nAck, int nOutgoing)
{
	if (!pPred || !pPlayer || nSlot < 0 || nSlot >= kMaxSlots)
		return v_PerformPrediction(pPred, nSlot, pPlayer, bReceivedUpdate, nAck, nOutgoing);

	const int nOldClass = *reinterpret_cast<const int*>(pPred + PRED_SLOT_STRIDE * nSlot + PRED_SLOT_CLASS);
	const int nNewClass = *reinterpret_cast<const int*>(pPlayer + PLAYER_CLASS);
	if (nOldClass != nNewClass)
		s_nPassesSinceClassChange[nSlot] = 0;

	float* const pStamp = reinterpret_cast<float*>(pPred + PRED_ICON_STAMP);
	const float flStamp = *pStamp;

	const bool bResult = v_PerformPrediction(pPred, nSlot, pPlayer, bReceivedUpdate, nAck, nOutgoing);

	const int nPasses = s_nPassesSinceClassChange[nSlot];
	const float flNewStamp = *pStamp;
	if (flNewStamp != flStamp)
	{
		const bool bDrop = nPasses < kSuppressPasses;
		if (bDrop)
			*pStamp = flStamp;
		if (InterlockedIncrement(&s_nLogged) <= 200)
		{
			S30Log("[PRED-ICON] %s t=%.3f ack %d class %d -> %d, %d passes since a class change\n",
				bDrop ? "class change, icon dropped" : "lit", flNewStamp, nAck, nOldClass, nNewClass, nPasses);
		}
	}
	if (nPasses < kSuppressPasses)
		s_nPassesSinceClassChange[nSlot] = nPasses + 1;
	return bResult;
}

bool S30PredIcon_Install(void)
{
	int nMatches = 0;
	v_PerformPrediction = reinterpret_cast<PerformPrediction_t>(S30Pattern_FindUnique(s_pszPatternPerformPrediction, &nMatches));
	if (!v_PerformPrediction)
	{
		S30Log("[PRED-ICON] PerformPrediction unresolved (%d matches) -- class-change icon stays\n", nMatches);
		return false;
	}
	DetourTransactionBegin();
	DetourUpdateThread(GetCurrentThread());
	DetourAttach(&reinterpret_cast<PVOID&>(v_PerformPrediction), h_PerformPrediction);
	const LONG nError = DetourTransactionCommit();
	S30Log("[PRED-ICON] PerformPrediction 0x%llX %s\n",
		static_cast<unsigned long long>(S30Pattern_Rva(reinterpret_cast<void*>(v_PerformPrediction))), nError == NO_ERROR ? "hooked" : "FAILED");
	return nError == NO_ERROR;
}
