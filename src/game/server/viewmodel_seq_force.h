//=============================================================================//
//
// Purpose: forces a viewmodel's rare sequence over the weighted pick while a
// lever is on. The weapon's ideal sequence replicates, so the client plays it.
//
//=============================================================================//
#ifndef VIEWMODEL_SEQ_FORCE_H
#define VIEWMODEL_SEQ_FORCE_H

// O(1): true when this activity could be forced, so the caller can take its lock first.
bool ViewmodelSeqForce_Wants(int nActivity);

// True with the sequence index in *pSeq when this model has the forced sequence.
bool ViewmodelSeqForce_Pick(void* pStudioHdr, int nActivity, int* pSeq);

#endif // VIEWMODEL_SEQ_FORCE_H
