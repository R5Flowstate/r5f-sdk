//=============================================================================//
//
// Purpose: dedicated-server job pool size.
//
// The engine sizes its worker pool from physical cores minus two, so a 6-core
// 12-thread host runs 4 workers while per-client snapshot sends and entity
// packing queue behind them. -sv_jobworkers sizes the pool from logical cores.
//
//=============================================================================//
#ifndef JOBPOOL_H
#define JOBPOOL_H

#include "thirdparty/detours/include/idetour.h"

// Worker threads the engine started (0 before the job system is up).
int JobPool_WorkerCount(void);

///////////////////////////////////////////////////////////////////////////////
class VJobPool : public IDetour
{
	virtual void GetAdr(void) const;
	virtual void GetFun(void) const;
	virtual void GetVar(void) const { }
	virtual void GetCon(void) const { }
	virtual void Detour(const bool bAttach) const;
};
///////////////////////////////////////////////////////////////////////////////

#endif // JOBPOOL_H
