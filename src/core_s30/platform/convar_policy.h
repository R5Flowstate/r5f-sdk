#ifndef CORE_S30_CONVAR_POLICY_H
#define CORE_S30_CONVAR_POLICY_H
//=============================================================================//
//
// Purpose: who may touch which convar or command on the S30 client. The local
// console and the player's cfg files are not restricted here.
//
//=============================================================================//

// Scripts read these back empty.
bool S30ConVarPolicy_IsSecret(const char* pszName);
// Script Set/SetToDefault natives and mod autoload cfg lines.
bool S30ConVarPolicy_ScriptMayWrite(const char* pszName);
// First token of a command the server sent.
bool S30ConVarPolicy_ServerMayRun(const char* pszName);
// Name of a net_SetConVar pair the server sent, with that convar's flags.
bool S30ConVarPolicy_ServerMaySet(const char* pszName, int nFlags);
// Convars a mod or plugin lists; a protected name would shadow the SDK's own.
bool S30ConVarPolicy_MayDefine(const char* pszName);
// Takes FCVAR_SERVER_CAN_EXECUTE off every engine command a server may not run. Call once
// the engine's commands are registered.
void S30ConVarPolicy_ApplyToEngine(void);

#endif // CORE_S30_CONVAR_POLICY_H
