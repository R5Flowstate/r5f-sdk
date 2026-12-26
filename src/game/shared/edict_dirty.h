//=============================================================================//
//
// Purpose: Mark an entity's edict dirty so the DT encoder re-encodes it next tick.
//
//=============================================================================//
#ifndef EDICT_DIRTY_H
#define EDICT_DIRTY_H

#include "public/edict.h"
#include <cstdint>
#include <intrin.h>

#include "game/server/game_globals.h"

inline void MarkEntityEdictDirty(void* entity)
{
	if (!entity || !gpGlobals || !gpGlobals->m_pEdicts) return;

	int16_t edictIdx = *reinterpret_cast<int16_t*>(
		reinterpret_cast<uintptr_t>(entity) + 0x58);
	if (edictIdx == -1) return;

	_InterlockedOr16(
		(SHORT*)gpGlobals->m_pEdicts + edictIdx + 32,
		0x200);
}

// Edict state word bits: 0x4 always send, 0x8 never send (info_target Spawn writes the same word).
constexpr uint16_t EDICT_STATE_TRANSMIT_ALWAYS = 0x4;
constexpr uint16_t EDICT_STATE_TRANSMIT_NEVER  = 0x8;

inline volatile SHORT* EdictState_Word(const void* entity)
{
	if (!entity || !gpGlobals || !gpGlobals->m_pEdicts) return nullptr;
	const int16_t edictIdx = *reinterpret_cast<const int16_t*>(
		reinterpret_cast<uintptr_t>(entity) + 0x58);
	if (edictIdx == -1) return nullptr;
	return reinterpret_cast<volatile SHORT*>(gpGlobals->m_pEdicts) + edictIdx + 32;
}

// Returns false when the entity has no edict.
inline bool EdictState_SetTransmitNever(void* entity)
{
	volatile SHORT* const pState = EdictState_Word(entity);
	if (!pState) return false;
	_InterlockedAnd16(pState, static_cast<SHORT>(~EDICT_STATE_TRANSMIT_ALWAYS));
	_InterlockedOr16(pState, EDICT_STATE_TRANSMIT_NEVER);
	return true;
}

#endif // EDICT_DIRTY_H
