//=============================================================================//
//
// Purpose: per-thread engine state for player commands.
//
// A player command runs on engine state reached by absolute address: the
// CMoveData RunCommand fills, the CGameMovement singleton, the prediction
// globals StartCommand sets and the player-sim globals PhysicsSimulate sets.
// With -parallel_commands every engine instruction that addresses that state
// goes through this thread's pointer, so commands can run on several threads
// at once. Every thread starts on the engine's own
// storage, so a thread that never sets its own behaves as before.
//
//=============================================================================//
#ifndef COMMAND_REDIRECT_H
#define COMMAND_REDIRECT_H

#include "thirdparty/detours/include/idetour.h"

enum class CommandState_t
{
	MOVEDATA = 0,
	GAMEMOVEMENT,
	PRED_SLOT_A,
	PRED_SLOT_B,
	PRED_SEED,
	PRED_PLAYER,
	SIM_ENTITY,
	SIM_TIME,
	IN_SIM,
	SIM_PLAYER,

	COUNT
};

bool CommandRedirect_Installed(void);

// The engine's own storage for one piece of command state.
void* CommandRedirect_Engine(CommandState_t eState);

// The storage this thread's engine code uses; pEngine when nothing is redirected.
void* CommandRedirect_ThreadStorage(CommandState_t eState, void* pEngine);

// Points this thread's engine code at pStorage; nullptr restores the engine's.
void CommandRedirect_SetThread(CommandState_t eState, void* pStorage);

// DLL_THREAD_ATTACH: give a new thread the engine's storage.
void CommandRedirect_OnThreadAttach(void);

// After the detour transaction commits; patches the engine under -parallel_commands.
void CommandRedirect_InstallAfterDetours(void);

///////////////////////////////////////////////////////////////////////////////
class VCommandRedirect : public IDetour
{
	virtual void GetAdr(void) const { }
	virtual void GetFun(void) const { }
	virtual void GetVar(void) const { }
	virtual void GetCon(void) const { }
	virtual void Detour(const bool bAttach) const;
};
///////////////////////////////////////////////////////////////////////////////

#endif // COMMAND_REDIRECT_H
