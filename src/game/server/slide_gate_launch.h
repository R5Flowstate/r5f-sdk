//=============================================================================//
//
// Purpose: Nitro Gate launch for the dedicated server. The gate is a predicted
// trigger (TT_SLIDE_GATE); the touching player's movement pass sets horizontal
// velocity along their travel at the trigger's launch power and begins a real
// slide, on the same command the client predicts it.
//
//=============================================================================//
#ifndef SLIDE_GATE_LAUNCH_H
#define SLIDE_GATE_LAUNCH_H

#include "thirdparty/detours/include/idetour.h"

struct ScriptClassDescriptor_t;

constexpr int TRIGGER_TYPE_SLIDE_GATE = 0x40;

void SlideGateLaunch_RegisterScriptFunctions(ScriptClassDescriptor_t* playerStruct);

// The S21 scripts' launch natives and the movement pass that applies their request.
void SlideGateLaunchS21_RegisterScriptFunctions(ScriptClassDescriptor_t* playerStruct);
void SlideGateLaunchS21_BeginFullWalkMove(void* ctx);

void SlideGateLaunch_TryBeginSlide(void* ctx, const float* pGroundNormal);
bool SlideGateLaunch_TraceEnabled(void);

// Launch pass for one touched slide gate trigger; ctx is the movement context
// (+8 player, +16 move data). False when debounced or there is no travel direction.
bool SlideGateLaunch_Launch(void* pCtx, void* pPlayer, const void* pTrigger);

// Default-on, capped [SLIDEGATE] skip line for a touched gate that did not launch.
void SlideGateLaunch_LogSkip(const void* pPlayer, const char* pszReason);

///////////////////////////////////////////////////////////////////////////////
class VSlideGateLaunch : public IDetour
{
	virtual void GetAdr(void) const;
	virtual void GetFun(void) const;
	virtual void GetVar(void) const { }
	virtual void GetCon(void) const { }
	virtual void Detour(const bool bAttach) const { }
};
///////////////////////////////////////////////////////////////////////////////

#endif // SLIDE_GATE_LAUNCH_H
