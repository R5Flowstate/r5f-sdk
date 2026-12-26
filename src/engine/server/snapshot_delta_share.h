//=============================================================================//
//
// Purpose: per-entity snapshot delta shared across clients.
//
// For every changed entity, each client's send walks the entity's whole field
// list against that client's baseline and appends the differing fields to its
// own delta arrays. Clients with the same baseline frame and the same view
// class get the same result, so sv_snapshot_delta_share 1 computes it once per
// tick and copies the appended slices into every later client.
//
//=============================================================================//
#ifndef SNAPSHOT_DELTA_SHARE_H
#define SNAPSHOT_DELTA_SHARE_H

#include "thirdparty/detours/include/idetour.h"

// Call at the start of SendClientMessages, after the previous tick's sends are done.
void SnapshotDeltaShare_NewTick(void);

///////////////////////////////////////////////////////////////////////////////
class VSnapshotDeltaShare : public IDetour
{
	virtual void GetAdr(void) const;
	virtual void GetFun(void) const;
	virtual void GetVar(void) const { }
	virtual void GetCon(void) const { }
	virtual void Detour(const bool bAttach) const;
};
///////////////////////////////////////////////////////////////////////////////

#endif // SNAPSHOT_DELTA_SHARE_H
