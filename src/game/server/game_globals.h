//=============================================================================//
//
// Purpose: per-thread view of the engine's CGlobalVars.
//
// gpGlobals reads the calling thread's globals: the engine's object, unless a
// parallel movement task has pointed this thread at its own copy.
//
//=============================================================================//
#ifndef GAME_GLOBALS_H
#define GAME_GLOBALS_H

#if !defined(CLIENT_DLL)
#include "thirdparty/detours/include/idetour.h"

class CGlobalVars;

inline CGlobalVars* g_pEngineGlobals = nullptr;
inline thread_local CGlobalVars** t_ppThreadGlobals = nullptr;

inline CGlobalVars*& GameGlobals_Ref(void)
{
	return t_ppThreadGlobals ? *t_ppThreadGlobals : g_pEngineGlobals;
}

#define gpGlobals (GameGlobals_Ref())

// Engine reads of its own gpGlobals pointer, redirected per thread when the
// -parallel_movement launch option patched them in.
bool GameGlobals_EngineRedirected(void);

// Points this thread's engine and SDK reads at *ppGlobals; nullptr restores the engine object.
void GameGlobals_SetThreadCell(CGlobalVars** ppGlobals);

// Points this thread's engine move-helper uses at pHelper; nullptr restores the engine object.
void GameGlobals_SetThreadMoveHelper(void* pHelper);

// DLL_THREAD_ATTACH: give a new thread the engine object as its default.
void GameGlobals_OnThreadAttach(void);

// After the detour transaction commits; patches the engine reads under -parallel_movement.
void GameGlobals_InstallAfterDetours(void);

// Shared by the engine redirects.
// Sets pSlots[i] = pValues[i] in every live thread's TEB; false if a thread was unreachable.
bool GameGlobals_SeedThreadSlots(const DWORD* pSlots, void* const* pValues, int nSlots, int* pnSeeded);
// Read-write pages below 2 GB, for `call [abs32]` tables.
uint8_t** GameGlobals_AllocLow(size_t nSize);
void GameGlobals_WriteCode(uint8_t* p, const uint8_t* pBytes, size_t n);

///////////////////////////////////////////////////////////////////////////////
class VGameGlobals : public IDetour
{
	virtual void GetAdr(void) const;
	virtual void GetFun(void) const { }
	virtual void GetVar(void) const;
	virtual void GetCon(void) const { }
	virtual void Detour(const bool bAttach) const;
};
///////////////////////////////////////////////////////////////////////////////
#endif // !CLIENT_DLL

#endif // GAME_GLOBALS_H
