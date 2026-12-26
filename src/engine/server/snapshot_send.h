//=============================================================================//
//
// Purpose: Live CClient::SendSnapshot / CServer::SendClientMessages path.
//
//=============================================================================//
#ifndef ENGINE_SERVER_SNAPSHOT_SEND_H
#define ENGINE_SERVER_SNAPSHOT_SEND_H

#include "thirdparty/detours/include/idetour.h"

inline int64_t (*v_CClient_SendSnapshot)(int64_t a1, int64_t a2, int a3, int a4) = nullptr;
inline int64_t (*v_CServer_SendClientMessages)(int64_t, char) = nullptr;

// When set, called each server frame just before the client snapshots are built.
inline void (*g_pfnSnapshotSend_BeforeClientSnapshots)(void) = nullptr;

void SnapshotSend_LevelShutdown(void);
// Bench: snapshots encoded since the last call whose tick was the current tick, the previous one, or other.
void SnapshotSend_TakeWireBias(int* pnSame, int* pnPrev, int* pnOther);
void SnapshotSend_OnPackFreezeReleased(void);
// net_SignonState from a client: a client reaching FULL after its FULL went out needs a new one.
void SnapshotSend_OnClientSignonState(const void* pChan, const int nState);
bool Bridge_SnapSyncSendActive(void);
// Bench: bots in the first N slots that get real snapshot encodes (bench_stress_recipients).
int SnapshotSend_StressRecipients(void);
// A client's last executed usercmd number when the last snapshot pack was taken.
int SnapshotSend_PackExecCmd(const int nSlot);

// Decide whether the engine fans per-client CClient::SendSnapshot out to job
// workers, and log which path the run will take. Call once the engine ConVars
// exist (SendTable_Init time).
void Bridge_ApplyParallelSendPolicy(void);

///////////////////////////////////////////////////////////////////////////////
class VCClientSendSnapshotDiag : public IDetour
{
	virtual void GetAdr(void) const
	{
		LogFunAdr("CClient::SendSnapshot", v_CClient_SendSnapshot);
		LogFunAdr("CServer::SendClientMessages", v_CServer_SendClientMessages);
	}
	virtual void GetFun(void) const;
	virtual void GetVar(void) const { }
	virtual void GetCon(void) const { }
	virtual void Detour(const bool bAttach) const;
};
///////////////////////////////////////////////////////////////////////////////

#endif // ENGINE_SERVER_SNAPSHOT_SEND_H
