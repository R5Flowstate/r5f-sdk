//=============================================================================//
//
// Purpose: Extend script pose-parameter accessors past the dedi native 12 slots.
// Indices 12..23 live in a side table keyed by edict; wire via dt_extend.
// Also authors move_yaw onto the native array after server animstate Update.
//
//=============================================================================//
#ifndef POSEPARAM_EXT_DEDI_H
#define POSEPARAM_EXT_DEDI_H

#include "thirdparty/detours/include/idetour.h"

// Wire value proxy for m_flPoseParameter elements 12..23. Installed by
// dt_extend's grow pass on the grown child SendTable; the element index is
// read back from the prop's stashed SP_OFFSET.
void __fastcall PoseParamExt_WireProxy(void* pProp, void* pStruct,
	void* pData, void* pOut, int iElement, int objectID);

// Extended slots published on the wire (24 - 12).
int PoseParamExt_GetWireSlotCount(void);

// Native callers: the script accessors' behaviour (silent miss, script-space value).
int PoseParamExt_Lookup(void* pEntity, const char* pszName);
void PoseParamExt_Set(void* pEntity, int idx, float value);
bool PoseParamExt_AuthorRiderMoveYaw(void* player, float flDt);
void PoseParamExt_AuthorRiderAim(void* player, float yawDeg, float pitchDeg);
void PoseParamExt_LevelShutdown(void);

// Control values of slots 12..23 (12 floats); false and zeros when none were set.
bool PoseParamExt_ReadExtended(const void* pEntity, float* pOut);

///////////////////////////////////////////////////////////////////////////////
class VPoseParamExt : public IDetour
{
	virtual void GetAdr(void) const;
	virtual void GetFun(void) const;
	virtual void GetVar(void) const { }
	virtual void GetCon(void) const { }
	virtual void Detour(const bool bAttach) const;
};
///////////////////////////////////////////////////////////////////////////////

#endif // POSEPARAM_EXT_DEDI_H
