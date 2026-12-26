//=============================================================================//
//
// Purpose: dedi half of the melee lunge-boost probe. Twin of
// src\game\client\melee_lunge_probe.cpp -- same measurement, same log shape.
//
//=============================================================================//
#ifndef MELEE_LUNGE_PROBE_SERVER_H
#define MELEE_LUNGE_PROBE_SERVER_H

#include "thirdparty/detours/include/idetour.h"

// CGameMovement::MeleeWalkMove -- the sole writer of m_melee.lungeBoost.
// ctx: +8 CPlayer*, +16 CMoveData*.
inline void (*CGameMovement__MeleeWalkMove)(void* ctx) = nullptr;

// The two scalars behind the lunge speed cap: maxSpeed = 2 * range / duration.
inline float (*GetLungeDuration)(void* player) = nullptr;
inline float (*GetLungeNoTargetRange)(void* player) = nullptr;

// The ordinary walk-speed cap -- candidate for the plateau the engines settle at.
inline float (*CPlayer__GetPlayerMoveMaxSpeed)(void* player) = nullptr;

// The status-effect severity walker: (ent, typeIndex, &severity, &time,
// ignorePaused). No getTotal flag on this engine.
inline void (*GetStatusEffectSeverityAndTime)(void* ent, int type, float* sev,
	float* time, bool ignorePaused) = nullptr;

// Registry index of the speed-boost status-effect type.
inline int* g_pStatusEffectTypeIndex_SpeedBoost = nullptr;

// The two remaining move-scale factors.
inline float (*GetStatusEffectSeverity_MoveSlow)(void* player) = nullptr;
inline float (*CPlayer__GetRecentLandingMoveSpeedScale)(void* player) = nullptr;

// PlayerMelee_ItemPreFrame -- the melee press machine. Unlike the client's, this
// one has no launch-state gate on the press queue and no held-melee re-trigger.
inline void (*PlayerMelee_ItemPreFrame)(void* player) = nullptr;

// CPlayer::PlayerMelee_SetAttackHitEntity -- the only writer of
// m_melee.attackHitEntity / attackHitEntityTime / attackLastHitNonWorldEntity.
inline int (*CPlayer__PlayerMelee_SetAttackHitEntity)(void* player, void* ent) = nullptr;

// CPlayer::Lunge_SetTargetEntity -- writes the networked lunge start/end offsets.
inline char (*CPlayer__Lunge_SetTargetEntity)(void* player, void* target) = nullptr;

// Lag-comp ring walk that rewinds a player's origin history for the lunge setter.
// First arg is unused by the engine body; writes 3 floats into outVec3 and returns it.
inline float* (*LungeLagCompBacktrack)(void* unused, float* outVec3, void* player) = nullptr;

// CGameMovement::MeleeLungeMove (server half). ctx: +8 CPlayer*, +16 CMoveData*.
inline void (*CGameMovement__MeleeLungeMove)(void* ctx) = nullptr;

// Called by the lag-comp start owner after it rewinds; records the lunge target's
// rewound origin while a lunge move runs on this thread.
void MeleeLunge_OnLagCompStarted(void);

// Called by the lag-comp finish owner; true = skip this finish, the lunge move
// restores the target itself once it has moved.
bool MeleeLunge_HoldLagCompFinish(void);

// Called by the lag-comp finish owner after a finish that ran: an unrelated rewind
// inside a player move is over, the move's own targets go back to their rewound place.
void MeleeLunge_OnLagCompFinished(void);

// Called by the player-move owner around the engine's PlayerMove: keeps the lunge
// target and the players and NPCs around the player rewound for the whole move.
void MeleeLunge_OnPlayerMoveBegin(void* ctx);
void MeleeLunge_OnPlayerMoveEnd(void* ctx);

// Lag-comp start, outer entry (clears the restore list, then rewinds by type).
inline void (*LagComp_StartOuter)(int64_t a1, int64_t player, int nType, void* a4, void* a5, int a6) = nullptr;
// Lag-comp start for one target: sets the target filter, then the outer start.
inline void (*LagComp_StartForTarget)(int64_t unused, uintptr_t player, int nType, uintptr_t target) = nullptr;
// Lag-comp finish: restores every rewound entity.
inline int64_t (*LagComp_Finish)(void) = nullptr;
// Writes one entity's lag-comp record for this tick.
inline void (*LagComp_WriteRecord)(int64_t unused, uintptr_t ent, uintptr_t records) = nullptr;
// Rewinds one entity inside a lag-comp pass.
inline void (*LagComp_RewindEntity)(int64_t manager, uintptr_t ent, uintptr_t records, uintptr_t player, int stamp, int64_t transmit, int slot) = nullptr;
// Puts an origin on the network grid (1/8 players, 1/32 others). Lag-comp records
// and the spawn-time origin snaps go through it.
inline void (*Entity_WireGridOrigin)(void* ent, float* origin) = nullptr;

///////////////////////////////////////////////////////////////////////////////
class VMeleeLungeProbeServer : public IDetour
{
	virtual void GetAdr(void) const
	{
		LogFunAdr("CGameMovement::MeleeWalkMove", CGameMovement__MeleeWalkMove);
		LogFunAdr("GetLungeDuration", GetLungeDuration);
		LogFunAdr("GetLungeNoTargetRange", GetLungeNoTargetRange);
		LogFunAdr("CPlayer::GetPlayerMoveMaxSpeed", CPlayer__GetPlayerMoveMaxSpeed);
		LogFunAdr("GetStatusEffectSeverityAndTime", GetStatusEffectSeverityAndTime);
		LogFunAdr("GetStatusEffectSeverity_MoveSlow", GetStatusEffectSeverity_MoveSlow);
		LogFunAdr("CPlayer::GetRecentLandingMoveSpeedScale", CPlayer__GetRecentLandingMoveSpeedScale);
		LogVarAdr("StatusEffectTypeIndex_SpeedBoost", g_pStatusEffectTypeIndex_SpeedBoost);
		LogFunAdr("PlayerMelee_ItemPreFrame", PlayerMelee_ItemPreFrame);
		LogFunAdr("CPlayer::PlayerMelee_SetAttackHitEntity", CPlayer__PlayerMelee_SetAttackHitEntity);
		LogFunAdr("CPlayer::Lunge_SetTargetEntity", CPlayer__Lunge_SetTargetEntity);
		LogFunAdr("LungeLagCompBacktrack", LungeLagCompBacktrack);
		LogFunAdr("CGameMovement::MeleeLungeMove", CGameMovement__MeleeLungeMove);
		LogFunAdr("LagComp_StartOuter", LagComp_StartOuter);
		LogFunAdr("LagComp_StartForTarget", LagComp_StartForTarget);
		LogFunAdr("LagComp_Finish", LagComp_Finish);
		LogFunAdr("LagComp_WriteRecord", LagComp_WriteRecord);
		LogFunAdr("LagComp_RewindEntity", LagComp_RewindEntity);
		LogFunAdr("Entity_WireGridOrigin", Entity_WireGridOrigin);
	}
	virtual void GetFun(void) const;
	virtual void GetVar(void) const { }
	virtual void GetCon(void) const { }
	virtual void Detour(const bool bAttach) const;
};
///////////////////////////////////////////////////////////////////////////////

#endif // MELEE_LUNGE_PROBE_SERVER_H
