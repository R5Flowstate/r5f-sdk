#ifndef CORE_S30_SCRIPT_CONVAR_GUARD_H
#define CORE_S30_SCRIPT_CONVAR_GUARD_H
//=============================================================================//
//
// Purpose: keep secret convars away from script on the S30 client.
//
//=============================================================================//

// Guards the Get/SetConVar* and DevTextBufferDumpToFile script natives.
bool S30ScriptConVarGuard_Install(void);

#endif // CORE_S30_SCRIPT_CONVAR_GUARD_H
