//=============================================================================//
//
// Purpose: Cafe dedicated server-VM natives (Register* helpers)
//
//=============================================================================//
#ifndef VSCRIPT_SERVER_NATIVES_H
#define VSCRIPT_SERVER_NATIVES_H

#include "vscript/languages/squirrel_re/include/squirrel.h"
#include "vscript/ivscript.h"

class CSquirrelVM;
class CBaseEntity;
struct ScriptClassDescriptor_t;
struct ScriptVariant_t;

void Script_RegisterDedicatedS21ServerNatives(CSquirrelVM* s);
void Script_RegisterDedicatedEntityNatives(ScriptClassDescriptor_t* entityStruct);
void Script_RegisterDedicatedPlayerNatives(ScriptClassDescriptor_t* playerStruct);
bool ServerScript_IsDedicatedRuntime(void);
void* ServerScript_EntityPtrFromStackIdx(HSQUIRRELVM v, SQInteger sqIdx);
bool ServerScript_EntityIsPlayer(void* pEntity);
// The player on this server's own machine (host key + loopback) while sv_local_host_admin is on.
bool ServerNatives_IsLocalHostAdminClient(const int nClientIndex);
void ServerNatives_SetAbsOrigin(CBaseEntity* pEntity, const float xyz[3]);
bool ServerNatives_SetAbsOriginResolved(void);
bool ServerNatives_PutEntityInSafeSpot(CBaseEntity* pEntity, CBaseEntity* pReferenceEnt,
	CBaseEntity* pGroundEnt, const float* pSafeStartPos, const float* pEndPos);
SQRESULT ServerScript_FS_StatsIngest(HSQUIRRELVM v);
void Script_DedicatedTraceDetour(const bool bAttach);
SQRESULT Script_SetAimAssistAllowed(HSQUIRRELVM v);
bool BreachTrace_CallBoolCallback(const HSCRIPT hFunc, const ScriptVariant_t& arg);
void BreachTrace_LevelShutdown(void);

#endif // VSCRIPT_SERVER_NATIVES_H
