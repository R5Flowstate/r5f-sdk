#ifndef CORE_S30_CONVAR_STUBS_H
#define CORE_S30_CONVAR_STUBS_H
//=============================================================================//
//
// Purpose: convars the scripts read that the S30 client does not define.
//
//=============================================================================//

void S30ConVarStubs_Register(void);
// Engine convars whose shipped default we change; sets default and value.
void S30ConVarDefaults_Apply(void);

#endif // CORE_S30_CONVAR_STUBS_H
