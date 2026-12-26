//=============================================================================//
//
// Purpose: server score for recoil practice. Scores the sprays of players a
// script opted in, from the server's own shots, with the same math the client
// HUD uses (recoil_practice_math.h).
//
//=============================================================================//
#ifndef GAME_SERVER_RECOIL_PRACTICE_H
#define GAME_SERVER_RECOIL_PRACTICE_H

#include "thirdparty/detours/include/idetour.h"

struct ScriptClassDescriptor_t;

// Called by the FireWeaponBolt owner after each bolt; dir is the aim before spread.
void RecoilPracticeServer_OnShot(void* pWeapon, const float* pPos, const float* pDir, int nProjectileIndex);

void RecoilPractice_RegisterScriptFunctions(ScriptClassDescriptor_t* pPlayerStruct);

inline unsigned char* g_pRecoilPatternsServer = nullptr;
inline int* g_pRecoilPatternCountServer = nullptr;

///////////////////////////////////////////////////////////////////////////////
class VRecoilPracticeServer : public IDetour
{
	virtual void GetAdr(void) const
	{
		LogVarAdr("g_RecoilPatternsServer", g_pRecoilPatternsServer);
		LogVarAdr("g_RecoilPatternCountServer", g_pRecoilPatternCountServer);
	}
	virtual void GetFun(void) const { }
	virtual void GetVar(void) const;
	virtual void GetCon(void) const { }
	virtual void Detour(const bool bAttach) const { }
};
///////////////////////////////////////////////////////////////////////////////

#endif // GAME_SERVER_RECOIL_PRACTICE_H
