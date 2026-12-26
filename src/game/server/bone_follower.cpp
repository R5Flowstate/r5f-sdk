//=============================================================================//
//
// Purpose: Bone-follower props on the dedi -- owner lookup and traversal anchor.
//
//=============================================================================//
#include "core/stdafx.h"
#include "tier1/cvar.h"
#include "bone_follower.h"
#include "entitylist.h" // g_serverEntityList

static ConVar bridge_traversal_follower_owner("bridge_traversal_follower_owner", "1", FCVAR_RELEASE,
	"Anchor a mantle on a bone follower (loot bin, door) to the prop that owns it. The "
	"S30 client has no bone-follower class, so traversal positions stored local to the "
	"follower decode as world positions and the mantle runs near the map origin.");

static constexpr ptrdiff_t ENT_OFF_HANDLE = 0x8;
static constexpr ptrdiff_t ENT_OFF_OWNER = 0x3A0;          // follower's owning prop (CreatePhysicsFollower sets it)
static constexpr ptrdiff_t ENT_OFF_SOLIDFLAGS = 0x350;     // m_Collision (0x328) + m_usSolidFlags (0x28)
static constexpr ptrdiff_t ENT_OFF_FOLLOWER_COUNT = 0x12F8;
static constexpr ptrdiff_t ENT_OFF_FOLLOWERS = 0x1300;     // { int bone; EHANDLE follower; }
static constexpr int VT_SLOT_CREATEVPHYSICS = 173;
static constexpr int FSOLID_NOT_SOLID_FLAG = 0x4;
static constexpr int MAX_FOLLOWERS = 64;

static uintptr_t s_pFollowerCreateVPhysics = 0;

static const uint8_t* BoneFollower_Resolve(const uint32_t rawHandle)
{
	if (rawHandle == INVALID_EHANDLE_INDEX || !g_serverEntityList)
		return nullptr;

	return reinterpret_cast<const uint8_t*>(
		g_serverEntityList->LookupEntity(CBaseHandle::UnsafeFromIndex(static_cast<int>(rawHandle))));
}

bool BoneFollower_IsResolved(void)
{
	return s_pFollowerCreateVPhysics != 0;
}

bool BoneFollower_IsOwner(const uint8_t* const pEntity)
{
	if (!pEntity || !s_pFollowerCreateVPhysics)
		return false;

	const uintptr_t* const vtable = *reinterpret_cast<const uintptr_t* const*>(pEntity);
	return vtable && vtable[VT_SLOT_CREATEVPHYSICS] == s_pFollowerCreateVPhysics;
}

bool BoneFollower_AnySolid(const uint8_t* const pOwner)
{
	const int nFollowers = *reinterpret_cast<const int*>(pOwner + ENT_OFF_FOLLOWER_COUNT);
	const uint8_t* const pFollowers = *reinterpret_cast<const uint8_t* const*>(pOwner + ENT_OFF_FOLLOWERS);
	if (nFollowers <= 0 || !pFollowers)
		return false;

	for (int i = 0; i < nFollowers && i < MAX_FOLLOWERS; ++i)
	{
		const uint8_t* const pFollower = BoneFollower_Resolve(*reinterpret_cast<const uint32_t*>(pFollowers + 8 * i + 4));
		if (pFollower && !(*reinterpret_cast<const int*>(pFollower + ENT_OFF_SOLIDFLAGS) & FSOLID_NOT_SOLID_FLAG))
			return true;
	}

	return false;
}

uint8_t* BoneFollower_GetOwner(const uint8_t* const pEntity)
{
	if (!pEntity)
		return nullptr;

	const uint8_t* const pOwner = BoneFollower_Resolve(*reinterpret_cast<const uint32_t*>(pEntity + ENT_OFF_OWNER));
	if (!BoneFollower_IsOwner(pOwner))
		return nullptr;

	// Only a listed follower of that prop counts; anything else merely owned by it is left alone.
	const uint32_t handle = *reinterpret_cast<const uint32_t*>(pEntity + ENT_OFF_HANDLE);
	const int nFollowers = *reinterpret_cast<const int*>(pOwner + ENT_OFF_FOLLOWER_COUNT);
	const uint8_t* const pFollowers = *reinterpret_cast<const uint8_t* const*>(pOwner + ENT_OFF_FOLLOWERS);
	if (nFollowers <= 0 || !pFollowers)
		return nullptr;

	for (int i = 0; i < nFollowers && i < MAX_FOLLOWERS; ++i)
	{
		if (*reinterpret_cast<const uint32_t*>(pFollowers + 8 * i + 4) == handle)
			return const_cast<uint8_t*>(pOwner);
	}

	return nullptr;
}

static char __fastcall h_Traversal_Begin(int64_t movement, int traversalType, float* a3, float* a4,
	float* a5, int64_t pTarget, float* pBegin, float* pMid, float* pEnd, float midFrac, float* a11,
	char a12)
{
	if (pTarget && bridge_traversal_follower_owner.GetBool())
	{
		if (uint8_t* const pOwner = BoneFollower_GetOwner(reinterpret_cast<const uint8_t*>(pTarget)))
			pTarget = reinterpret_cast<int64_t>(pOwner);
	}

	return v_Traversal_Begin(movement, traversalType, a3, a4, a5, pTarget, pBegin, pMid, pEnd, midFrac, a11, a12);
}

void VBoneFollower::GetFun(void) const
{
	s_pFollowerCreateVPhysics = Module_FindPattern(g_GameDll,
		"40 56 48 83 EC 30 80 B9 54 03 00 00 06 48 8B F1 0F 85 ?? ?? ?? ?? 80 B9 F0 12 00 00 00").GetPtr();

	// Stores the traversal positions in the target's frame and makes it the ground entity.
	Module_FindPattern(g_GameDll,
		"48 8B C4 48 89 58 08 48 89 70 10 48 89 78 18 55 41 54 41 55 41 56 41 57 48 8D 68 D1 48 81 EC A0 00 00 00 "
		"48 8B 79 08 48 8B D9 0F 29 70 C8 48 8B CF 0F 29 78 B8 49 8B F1 44 0F 29 40 A8 4D 8B F8 44 8B F2 E8")
		.GetPtr(v_Traversal_Begin);

	if (!s_pFollowerCreateVPhysics)
		Warning(eDLL_T::SERVER, "[BONE-FOLLOWER] CreateVPhysics pattern unresolved -- follower props stay server-only solid for the S30 client\n");
	if (!v_Traversal_Begin)
		Warning(eDLL_T::SERVER, "[BONE-FOLLOWER] traversal begin pattern unresolved -- mantles on loot bins keep a follower anchor\n");
}

void VBoneFollower::Detour(const bool bAttach) const
{
	if (v_Traversal_Begin && s_pFollowerCreateVPhysics)
		DetourSetup(&v_Traversal_Begin, &h_Traversal_Begin, bAttach);
}
