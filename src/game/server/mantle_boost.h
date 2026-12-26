//=============================================================================//
//
// Purpose: mantle_boost on dedi TraversalMove -- sweet-spot trigger pre-orig,
// Region-3 finish boost post-orig.
//
//=============================================================================//
#ifndef MANTLE_BOOST_BRIDGE_H
#define MANTLE_BOOST_BRIDGE_H

#include "thirdparty/detours/include/idetour.h"

class CPlayer;

// Gap B query: does THIS player currently have lurch/tap-strafe suppressed by
// mantle_boost (state==4)? Called from tapstrafe.cpp at its own hook
// entry -- see mantle_boost.cpp's banner above the implementation.
bool MantleBoost_ShouldSuppressTapStrafe(const CPlayer* const player);
// After each command: the first landing from airborne walking ends a full boost (state 4).
void MantleBoost_PostRunCommand(const CPlayer* const player);
// A glide or jetpack start ends a full boost (state 4).
void MantleBoost_OnAirAbilityStart(const CPlayer* const player);

// Status-effect type index for a name in status_effect_types.txt, -1 when unknown.
int StatusEffect_LookupTypeByName(const char* const pszName);

// Per-player FSM state: 0 idle, 1 hang, 3 mantle jump, 4 boost armed/airborne.
int MantleBoost_GetState(const CPlayer* const player);

// Zero per-slot climb state. Call from ServerGameDLL_RunSdkLevelReset.
void MantleBoost_LevelReset(void);

// Wraps CGameMovement::Duck: no crouch from a decided climb until it lands.
struct MantleBoostDuckGate_t
{
	bool     m_bActive;
	uint8_t  m_nSliding;
	uint32_t m_nButtons;
	uint32_t m_nOldButtons;
};
void MantleBoost_BeforeDuck(void* const ctx, MantleBoostDuckGate_t& gate);
void MantleBoost_AfterDuck(void* const ctx, const MantleBoostDuckGate_t& gate);

struct ScriptClassDescriptor_t;
void MantleBoost_RegisterScriptFunctions(ScriptClassDescriptor_t* playerStruct);

///////////////////////////////////////////////////////////////////////////////
class VMantleBoostBridge : public IDetour
{
	virtual void GetAdr(void) const;
	virtual void GetFun(void) const;
	virtual void GetVar(void) const { }
	virtual void GetCon(void) const { }
	virtual void Detour(const bool bAttach) const;
};
///////////////////////////////////////////////////////////////////////////////

#endif // MANTLE_BOOST_BRIDGE_H
