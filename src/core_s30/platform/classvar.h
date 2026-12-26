#ifndef CORE_S30_CLASSVAR_H
#define CORE_S30_CLASSVAR_H
//=============================================================================//
//
// Purpose: read access to the local player's class-var block for the Movement
// Lab. Writes go through the engine's `set`/`setall`, never through here.
//
//=============================================================================//
#include <cstddef>
#include <cstdint>

struct S30ClassVarField_t
{
	const char* pszName;
	uint16_t nType;   // 0 bool, 1 int, 2 float, 3 float2, 4 float3, 5-7 string
	uint32_t nOffset;
	bool bSecondary;  // poseSettings table, indexed by the current pose
};

// Resolves the surface once; false (and logged) when the signature misses.
bool S30ClassVar_Init(void);
int S30ClassVar_EnumFields(S30ClassVarField_t* pOut, int nMax);
// Class-var block of the local player, 0 without one.
// The local player entity; 0 when there is none.
uintptr_t S30ClassVar_LocalPlayer(void);
uintptr_t S30ClassVar_LocalBlock(void);
// poseSettings row: 0 stand, 1 crouch, 2 without per-pose blocks; -1 without a player.
int S30ClassVar_LocalPoseIndex(void);
// Copies a field's live value; false without a player or on a bad read.
bool S30ClassVar_ReadNumber(const S30ClassVarField_t& field, float* pflOut);
const char* S30ClassVar_FormatValue(const S30ClassVarField_t& field, char* pszBuf, size_t nBufLen);

#endif // CORE_S30_CLASSVAR_H
