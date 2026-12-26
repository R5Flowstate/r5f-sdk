//=============================================================================//
//
// Purpose: Bone-follower props (loot bins, doors) on the dedi. Such a prop is
// not solid itself; its phys_bone_follower children carry the collision, and
// the S30 client has no class for them. Traces and traversal therefore land on
// an entity the client cannot resolve; these helpers map it back to the prop.
//
//=============================================================================//
#ifndef GAME_SERVER_BONE_FOLLOWER_H
#define GAME_SERVER_BONE_FOLLOWER_H

#include "thirdparty/detours/include/idetour.h"
#include <cstdint>

bool BoneFollower_IsResolved(void);
// The entity owns bone followers (its CreateVPhysics is the bone-follower one).
bool BoneFollower_IsOwner(const uint8_t* pEntity);
bool BoneFollower_AnySolid(const uint8_t* pOwner);
// The owning prop when pEntity is one of its followers, else nullptr.
uint8_t* BoneFollower_GetOwner(const uint8_t* pEntity);

inline char(__fastcall* v_Traversal_Begin)(int64_t movement, int traversalType, float* a3, float* a4,
	float* a5, int64_t pTarget, float* pBegin, float* pMid, float* pEnd, float midFrac, float* a11,
	char a12) = nullptr;

///////////////////////////////////////////////////////////////////////////////
class VBoneFollower : public IDetour
{
	virtual void GetAdr(void) const
	{
		LogFunAdr("Traversal_Begin", v_Traversal_Begin);
	}
	virtual void GetFun(void) const;
	virtual void GetVar(void) const { }
	virtual void GetCon(void) const { }
	virtual void Detour(const bool bAttach) const;
};
///////////////////////////////////////////////////////////////////////////////

#endif // GAME_SERVER_BONE_FOLLOWER_H
