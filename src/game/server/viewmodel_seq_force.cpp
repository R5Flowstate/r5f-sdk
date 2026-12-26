//=============================================================================//
//
// Purpose: forces a viewmodel's rare sequence over the weighted pick while a
// lever is on. The owner of the selector detour calls in here.
//
//=============================================================================//
#include "core/stdafx.h"
#include "tier1/cvar.h"
#include "public/studio.h"
#include "game/shared/activity.h"
#include "game/shared/activity_s3_to_s21.h"
#include "viewmodel_seq_force.h"

static ConVar bridge_octane_churro("bridge_octane_churro", "0",
	FCVAR_RELEASE | FCVAR_ACCESSIBLE_FROM_THREADS,
	"Octane's heirloom knife always picks its churro draw and melee sequences. S30 clients only: "
	"they share the dedi's sequence order for this rig.");

struct ForcedSequence_t
{
	const char* pszActivity;
	const char* pszSequence;
	int nActivity;
};

static ForcedSequence_t s_forced[] = {
	{ "ACT_VM_MELEE_ATTACK2",  "animseq/weapons/octane_knife/ptpov_knife_octane/melee_churro.rseq", -1 },
	{ "ACT_VM_DRAW_TO_SPRINT", "animseq/weapons/octane_knife/ptpov_knife_octane/sprintdraw_churro.rseq", -1 },
};

static const ForcedSequence_t* FindForced(const int nActivity)
{
	for (ForcedSequence_t& forced : s_forced)
	{
		if (forced.nActivity < 0)
			forced.nActivity = FindActivityByName(forced.pszActivity);
		if (forced.nActivity == nActivity)
			return &forced;
	}
	return nullptr;
}

bool ViewmodelSeqForce_Wants(const int nActivity)
{
	return bridge_octane_churro.GetBool() && nActivity >= 0 && Bridge_ClientIsS30() && FindForced(nActivity);
}

bool ViewmodelSeqForce_Pick(void* const pStudioHdr, const int nActivity, int* const pSeq)
{
	if (!pStudioHdr || !ViewmodelSeqForce_Wants(nActivity))
		return false;

	const ForcedSequence_t* const pForced = FindForced(nActivity);
	const int nSeq = CStudioHdr::LookupSequence(static_cast<CStudioHdr*>(pStudioHdr), pForced->pszSequence);
	if (nSeq < 0)
		return false;

	static bool s_bAnnounced = false;
	if (!s_bAnnounced)
	{
		s_bAnnounced = true;
		DevMsg(eDLL_T::SERVER, "[SEQ-FORCE] %s -> %d '%s'\n", pForced->pszActivity, nSeq, pForced->pszSequence);
	}

	*pSeq = nSeq;
	return true;
}
