#ifndef AKIMBO_BRIDGE_H
#define AKIMBO_BRIDGE_H

//=============================================================================//
//
// Purpose: Akimbo (dual pistol) dedi authors for S21 client props / toggle
//
//=============================================================================//

#ifndef CLIENT_DLL

#include "thirdparty/detours/include/idetour.h"

struct ScriptClassDescriptor_t;

enum AkimboState_e { AKIMBO_STATE_NONE = 0, AKIMBO_STATE_SINGLE = 1, AKIMBO_STATE_OFFHAND = 2, AKIMBO_STATE_ACTIVE = 3 };

bool AkimboBridge_IsAkimboWeapon(void* pWeapon);
void* AkimboBridge_GetOtherWeapon(void* pWeapon);
bool AkimboBridge_IsAlthand(void* pWeapon);
bool AkimboBridge_IsDisabled(void* pWeapon);
bool AkimboBridge_IsDualWielding(void* pPlayer);
void AkimboBridge_UpdateState(void* pPlayer);

int AkimboBridge_GetDisabledFromPlayerData(const void* pPlayerData);
int AkimboBridge_GetReloadStartedPairedFromPlayerData(const void* pPlayerData);
bool AkimboBridge_AltHandUsesAttack(void);
uint32_t AkimboBridge_GetModBitfieldDisabled(const void* pWeapon);
bool Weapon_GetFireInterval(void* pWeapon, float& interval);
bool Weapon_IsOffhand(const void* pWeapon);
// Engine mod-name lookup on the weapon's WeaponInfo; -1 if absent or unresolved.
int WeaponMods_FindBit(const void* pWeapon, const char* pszModName);

bool AkimboBridge_CanActivateAlthand(void* pPlayer, void* pWeapon);
void AkimboBridge_OnSetActiveWeapon(void* pPlayer, unsigned int hand, void* pWeapon);
void AkimboBridge_OnZiplineMountStart(void* pPlayer);
void AkimboBridge_OnZiplineStop(void* pPlayer);
// After a reload milestone anim event was applied to the weapon.
void AkimboBridge_OnReloadMilestone(void* pWeapon);

struct AkimboFrameMilestone_t
{
	int nOwn;
	int nBorrowed;
};
// Around the engine's per-weapon frame. End only when Begin returned true.
bool AkimboBridge_BeginWeaponFrame(void* pWeapon, AkimboFrameMilestone_t& saved);
void AkimboBridge_EndWeaponFrame(void* pWeapon, const AkimboFrameMilestone_t& saved);
void AkimboBridge_PostHolster(void* pWeapon, bool fastHolster, void* pCaller);
void* AkimboBridge_PreDeploy(void* pWeapon);
void AkimboBridge_PostDeploy(void* pWeapon, void* pRedeploy);
unsigned int AkimboBridge_AppendActivityModifiers(void* pWeapon, uint16_t* pMods,
	unsigned int count, unsigned int capacity);

void AkimboBridge_Think(void* pPlayer, void* pUserCmd);
void AkimboBridge_RegisterWeaponFuncs(ScriptClassDescriptor_t* weaponStruct);
void AkimboBridge_RegisterPlayerFuncs(ScriptClassDescriptor_t* playerStruct);
void AkimboBridge_LevelShutdown();

///////////////////////////////////////////////////////////////////////////////
class VAkimboBridge : public IDetour
{
	virtual void GetAdr(void) const;
	virtual void GetFun(void) const;
	virtual void GetVar(void) const;
	virtual void GetCon(void) const;
	virtual void Detour(const bool bAttach) const;
};
///////////////////////////////////////////////////////////////////////////////

#endif // !CLIENT_DLL

#endif // AKIMBO_BRIDGE_H
