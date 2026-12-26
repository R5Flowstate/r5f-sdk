//=============================================================================//
//
// Purpose: Arsenal Stations on the dedi: the prop_arsenal entity state, its flat
// send table, the console use test and the script natives.
//
//=============================================================================//
#ifndef ARSENAL_PROP_H
#define ARSENAL_PROP_H

#include <cstdint>
#include "mathlib/vector.h"

struct ClonePool;
struct ScriptClassDescriptor_t;

// Grown allocation range owned by this class, past the prop_dynamic parent.
constexpr int ARSENAL_STATE_OFFSET = 0x1600;
constexpr int ARSENAL_STATE_SIZE = 0xC0;

// Builds the flat DT_ArsenalProp from the parent's cloned tree. pServerClass is the class row it serves.
bool ArsenalProp_BuildWrapper(uint8_t* wrapperRoot, uint8_t* parentWrapper, ClonePool& pool,
	void** tables, int count, const void* pServerClass);

// Zeroes the raw state of a freshly created entity.
void ArsenalProp_OnCreate(uintptr_t entity);

bool ArsenalProp_IsArsenal(const void* entity);

// Same test the client runs on the use path. Called per use candidate, so O(1) and no engine calls.
bool ArsenalProp_CanUse(const void* entity, const Vector3D& eyePos, const QAngle& eyeAngles);

void ArsenalProp_RegisterScriptFunctions(ScriptClassDescriptor_t* entityStruct);

#endif // ARSENAL_PROP_H
