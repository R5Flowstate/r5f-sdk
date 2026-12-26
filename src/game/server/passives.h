//=============================================================================//
//
// Purpose: 320 player passives. The engine keeps 128 bits at CPlayer+0x5FF0;
// passives 128..319 live in the player sidecar and go out as m_passives[2..4].
//
//=============================================================================//
#ifndef PASSIVES_H
#define PASSIVES_H

#include "thirdparty/detours/include/idetour.h"

constexpr int PASSIVE_ENGINE_COUNT = 128;
constexpr int PASSIVE_MAX_COUNT = 320;
constexpr int PASSIVE_WIRE_WORDS = PASSIVE_MAX_COUNT / 64;

// Word 2..4 of the player's passive bits (0 for anything else).
uint64_t Passives_GetHighWord(const void* pPlayer, int nWord);

///////////////////////////////////////////////////////////////////////////////
class VPassives : public IDetour
{
	virtual void GetAdr(void) const;
	virtual void GetFun(void) const;
	virtual void GetVar(void) const { }
	virtual void GetCon(void) const { }
	virtual void Detour(const bool bAttach) const;
};
///////////////////////////////////////////////////////////////////////////////

#endif // PASSIVES_H
