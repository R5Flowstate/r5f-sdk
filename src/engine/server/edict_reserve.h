//=============================================================================//
//
// Purpose: Place the reserved non-rewinding edict where the S21 client reads it.
//
//=============================================================================//
#ifndef ENGINE_SERVER_EDICT_RESERVE_H
#define ENGINE_SERVER_EDICT_RESERVE_H

#include "thirdparty/detours/include/idetour.h"

// Edicts the dynamic allocator can still hand out; INT_MAX when unresolved.
int EdictReserve_FreeCount(void);
// True when free edicts are below sv_edict_fx_reserve: optional creates (sound trackers,
// script projectiles) are refused so the engine never dereferences a failed create.
bool EdictReserve_Low(void);
// True when free edicts are below sv_edict_bolt_reserve: a weapon bolt is dropped rather
// than letting its create reach the engine's fatal AttachEdict error.
bool EdictReserve_RefuseBolt(void);

class VEdictReserve : public IDetour
{
	virtual void GetAdr(void) const;
	virtual void GetFun(void) const;
	virtual void GetVar(void) const;
	virtual void GetCon(void) const { }
	virtual void Detour(const bool bAttach) const;
};

#endif // ENGINE_SERVER_EDICT_RESERVE_H
