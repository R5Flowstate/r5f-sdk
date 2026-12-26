//=============================================================================//
//
// Purpose: spike_strip_info on the dedi: the networked Catalyst spike grid the
// S30 client builds its spike visuals from. State lives in a side table keyed
// by edict, so the info_target parent keeps its allocation.
//
//=============================================================================//
#ifndef SPIKE_STRIP_INFO_H
#define SPIKE_STRIP_INFO_H

#include <cstdint>

struct ClonePool;
struct ScriptClassDescriptor_t;

// Builds the flat DT_SpikeStripInfo. pServerClass is the class row it serves.
bool SpikeStripInfo_BuildWrapper(uint8_t* wrapperRoot, uint8_t* parentWrapper, ClonePool& pool,
	void** tables, int count, const void* pServerClass);

void SpikeStripInfo_RegisterScriptFunctions(ScriptClassDescriptor_t* entityStruct);
void SpikeStripInfo_LevelShutdown(void);

#endif // SPIKE_STRIP_INFO_H
