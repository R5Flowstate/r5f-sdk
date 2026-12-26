//=============================================================================//
//
// Purpose: server netcode mode -- Original (stock 20Hz) or Overhauled (120Hz).
//
// The mode is latched from the launch line (+bridge_netmode 1) because the
// pieces it reshapes are fixed at boot or at map load: the tick interval, the
// snapshot rate and the lag-compensation history layout. Clients follow the
// tick interval the server announces, so one client build joins either mode.
//
//=============================================================================//
#ifndef NETMODE_H
#define NETMODE_H

#include "thirdparty/detours/include/idetour.h"

bool NetMode_Overhauled(void);

// A -1 lever follows the mode: on when Overhauled, off in the stock 20Hz mode.
inline bool NetMode_LeverOn(const int nValue)
{
	return nValue < 0 ? NetMode_Overhauled() : nValue != 0;
}

// Tick interval the mode runs at; valid before the level convars are applied.
int NetMode_TickRate(void);
float NetMode_TickInterval(void);

// Pushes the mode's tick/snapshot/rate settings; call before a map loads.
void NetMode_ApplyLevelConvars(void);

// Engine frame pacing (Overhauled only).
bool NetMode_PacerActive(void);
void NetMode_PacerWait(void);
void NetMode_PacerAfterFrame(const bool bRanFrame);
long long NetMode_PacerTakeSpinUs(void);
int NetMode_PacerTakeMisses(void);
// How late the pacer released frames past their scheduled start since the last call.
void NetMode_PacerTakeOvershoot(double* pflSumMs, double* pflMaxMs, int* pnFrames, int* pnLate);

// Ground-displacement history: buckets entries to the 20Hz spacing the
// 16-entry ring was sized for (Overhauled only).
struct NetModeBaseVelHistory_t
{
	float* m_pTime;
	float  m_flSaved;
};
void NetMode_BaseVelHistoryPre(void* pPlayer, NetModeBaseVelHistory_t& state);
void NetMode_BaseVelHistoryPost(const NetModeBaseVelHistory_t& state);

///////////////////////////////////////////////////////////////////////////////
class VNetMode : public IDetour
{
	virtual void GetAdr(void) const;
	virtual void GetFun(void) const;
	virtual void GetVar(void) const { }
	virtual void GetCon(void) const { }
	virtual void Detour(const bool bAttach) const;
};
///////////////////////////////////////////////////////////////////////////////

#endif // NETMODE_H
