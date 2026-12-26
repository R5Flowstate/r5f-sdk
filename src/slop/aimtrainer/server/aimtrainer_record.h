//=============================================================================//
//
// Purpose: DEDI aim trainer run record. Captures a challenge run's usercmds,
// bolts, hits and target positions natively and drives the seeded target sim,
// then writes a sealed AIMTREC1 file the client posts with the run.
//
//=============================================================================//
#ifndef AIMTRAINER_RECORD_H
#define AIMTRAINER_RECORD_H

#include <cstdint>
#include "thirdparty/detours/include/idetour.h"

class CPlayer;
class CUserCmd;
class CSquirrelVM;
struct ScriptClassDescriptor_t;

void AimTRecord_PreRunCommand(CPlayer* pPlayer, const CUserCmd* pCmd);
void AimTRecord_PostRunCommand(CPlayer* pPlayer, const CUserCmd* pCmd);
void AimTRecord_OnBolt(int64_t owner, int64_t bolt, int64_t weapon, const float* pOrigin, const float* pDir,
	float flSpeed, float flHitSize, bool bGravity);
void AimTRecord_Frame(void);
void AimTRecord_LevelShutdown(void);
void AimTRecord_NoteScriptCommand(void);
// A script encoded entity handle: true and the raw handle when it names a live entity.
bool AimTRecord_ResolveScriptHandle(int64_t nEncoded, uint32_t& outHandle);

void AimTRecord_RegisterPlayerFuncs(ScriptClassDescriptor_t* pPlayerStruct);
void AimTRecord_RegisterServerFunctions(CSquirrelVM* s);

///////////////////////////////////////////////////////////////////////////////
class VAimTRecord : public IDetour
{
	virtual void GetAdr(void) const;
	virtual void GetFun(void) const { }
	virtual void GetVar(void) const;
	virtual void GetCon(void) const { }
	virtual void Detour(const bool bAttach) const { }
};
///////////////////////////////////////////////////////////////////////////////

#endif // AIMTRAINER_RECORD_H
