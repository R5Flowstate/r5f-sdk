//=============================================================================//
//
// Purpose: recoil practice capture. One hook on the local weapon's viewkick
// apply records the angles each bullet left with, the mouse, and the pattern
// state; recoil_practice_math.h turns them into the spray score.
//
//=============================================================================//
#ifndef GAME_CLIENT_RECOIL_PRACTICE_H
#define GAME_CLIENT_RECOIL_PRACTICE_H

#include "thirdparty/detours/include/idetour.h"

class CSquirrelVM;

void RecoilPractice_RegisterClientFunctions(CSquirrelVM* s);

// C_WeaponX::AddViewKickForAttack(weapon, kickScale, rollScale). Runs right
// after the attack in the fire path, so the aim at entry is the bullet's aim.
inline void (*v_RecoilPractice_AddViewKick)(void* pWeapon, float flKickScale, float flRollScale) = nullptr;

// Attack origin and angles the fire path hands to the primary-attack callback.
inline void (*v_RecoilPractice_AttackPosAngles)(void* pWeapon, void* pPlayer, float* pOrigin, float* pAngles) = nullptr;

// Per-axis kick scale: hip/ads lerp times duck, air and move (0 pitch, 1 yaw).
inline float (*v_RecoilPractice_ViewKickScale)(void* pWeapon, unsigned int nAxis) = nullptr;

// Pattern accumulator after decay.
inline float (*v_RecoilPractice_DecayedAccum)(void* pWeapon) = nullptr;

inline unsigned char* g_pRecoilPatterns = nullptr;
inline int* g_pRecoilPatternCount = nullptr;
inline unsigned char* g_pRecoilEntList = nullptr;
inline unsigned char** g_ppRecoilClock = nullptr;

///////////////////////////////////////////////////////////////////////////////
class VRecoilPractice : public IDetour
{
	virtual void GetAdr(void) const
	{
		LogFunAdr("RecoilPractice_AddViewKick", v_RecoilPractice_AddViewKick);
		LogFunAdr("RecoilPractice_AttackPosAngles", v_RecoilPractice_AttackPosAngles);
		LogFunAdr("RecoilPractice_ViewKickScale", v_RecoilPractice_ViewKickScale);
		LogFunAdr("RecoilPractice_DecayedAccum", v_RecoilPractice_DecayedAccum);
		LogVarAdr("g_RecoilPatterns", g_pRecoilPatterns);
		LogVarAdr("g_RecoilPatternCount", g_pRecoilPatternCount);
		LogVarAdr("g_RecoilEntList", g_pRecoilEntList);
		LogVarAdr("g_RecoilClock", g_ppRecoilClock);
	}
	virtual void GetFun(void) const;
	virtual void GetVar(void) const;
	virtual void GetCon(void) const { }
	virtual void Detour(const bool bAttach) const;
};
///////////////////////////////////////////////////////////////////////////////

#endif // GAME_CLIENT_RECOIL_PRACTICE_H
