//=============================================================================//
//
// Purpose: hover vehicle physics hull on the server -- the same convex body the
// client builds from CodeCallback_GetVehiclePhysicsModel, and its contacts
// with the world from the engine's own collide.
//
//=============================================================================//
#include "core/stdafx.h"

#include "hover_vehicle_physics.h"
#include "baseentity.h"
#include "engine/modelinfo.h"
#include "game/shared/sdk_entity_state.h"
#include "vscript/languages/squirrel_re/vsquirrel.h"
#include "game/shared/vscript_gamedll_defs.h"
#include "vscript_server.h"
#include "script_error_guard.h"
#include <cstring>
#include <mutex>
#include <unordered_map>
#include <vector>

// Server physics engine (dedi server half; every collide routine below has a
// byte-identical client twin, so each is found through a server-only anchor).
static void* (*v_PhysModelCreate)(void* pEntity, int nModelIndex, const Vector3D* pOrigin, const QAngle* pAngles, void* pSolid) = nullptr;
static void (*v_PhysDestroyObject)(void* pObject, void* pEntity) = nullptr;
static void (*v_Physics_GatherGeomCandidates)(void* pGeom) = nullptr;
static int (*v_Physics_GeomContacts)(void* pGeom, void* pOut) = nullptr;
static void*** s_ppPhysicsContext = nullptr; // [0] dynamic world, [2] static world

// IPhysicsObject (server PhysicsObject vtable).
static constexpr int kPhysObjSlotEnableMotion = 12;
static constexpr int kPhysObjSlotSetPosition = 35;
static constexpr ptrdiff_t kPhysObjBody = 0x8;

// dxBody / dxGeom.
static constexpr ptrdiff_t kBodyWorld = 0x0;
static constexpr ptrdiff_t kBodyGeoms = 208;      // dxGeom**
static constexpr ptrdiff_t kBodyGeomCount = 216;
static constexpr ptrdiff_t kGeomBody = 112;
static constexpr ptrdiff_t kGeomTunnelContact = 11872; // count of the step's tunnelling contact

// One engine contact, as the client's body step reads it.
struct PhysContact_t
{
	float depth;
	float normal[3];
	float pos[3];
	float pad;
	void* pOtherGeom;
	uint8_t flags;
	uint8_t pad2[7];
};
static_assert(sizeof(PhysContact_t) == 48, "engine contact is 48 bytes");
static constexpr int kPhysMaxContacts = 12;

static constexpr int kModelInfoSlotGetModelIndex = 2;

struct HoverPhysObject
{
	void* m_pObject = nullptr;
	bool m_bTried = false;
};
// Keyed by entity handle, but not an SDKEntityMap: the SDK level reset flushes those
// before HoverPhysics_LevelShutdown, and every hull must still be destroyed there.
static std::unordered_map<uint32_t, HoverPhysObject> s_physMap;
static std::mutex s_physLock;
static EntityDestroySubscription* s_pDestroySub = nullptr;

static void HoverPhysics_OnDestroy(SDKEntityHandle h, void* pEntity, ESide side, void* /*userData*/)
{
	if (side != ESide::Server || !h.IsValid())
		return; // FlushAll: hulls are destroyed in HoverPhysics_LevelShutdown
	void* pObject = nullptr;
	{
		std::lock_guard<std::mutex> lock(s_physLock);
		const auto it = s_physMap.find(h.Raw());
		if (it == s_physMap.end())
			return;
		pObject = it->second.m_pObject;
		s_physMap.erase(it);
	}
	if (pObject && v_PhysDestroyObject)
	{
		v_PhysDestroyObject(pObject, pEntity);
		DevMsg(eDLL_T::SERVER, "[HOVER-PHYS] vehicle %p removed, hull %p destroyed\n", pEntity, pObject);
	}
}

// The model the client builds its physics shadow from, asked of the same script callback.
static int HoverPhysics_ModelIndex(void)
{
	static const char* const kszCallback = "CodeCallback_GetVehiclePhysicsModel";
	if (!g_pServerScript || !g_pModelInfoServer)
		return -1;
	const HSCRIPT hFunc = g_pServerScript->FindFunction(kszCallback, nullptr, nullptr);
	if (!hFunc)
	{
		Warning(eDLL_T::SERVER, "[HOVER-PHYS] %s not found -- no physics hull\n", kszCallback);
		return -1;
	}
	ScriptVariant_t ret;
	if (!ScriptErrorGuard_Execute(hFunc, nullptr, 0, &ret, kszCallback))
		return -1;
	if (ret.m_type != FIELD_CSTRING || !ret.m_pszString || !ret.m_pszString[0])
	{
		Warning(eDLL_T::SERVER, "[HOVER-PHYS] %s returned no model name (type %d)\n", kszCallback, ret.m_type);
		return -1;
	}
	char szModel[MAX_PATH];
	V_strncpy(szModel, ret.m_pszString, sizeof(szModel));

	using GetModelIndex_t = int(__fastcall*)(void* pThis, const char* pszName);
	GetModelIndex_t* const pVtbl = *reinterpret_cast<GetModelIndex_t**>(g_pModelInfoServer);
	const int nIndex = pVtbl[kModelInfoSlotGetModelIndex](g_pModelInfoServer, szModel);
	if (nIndex < 0)
		Warning(eDLL_T::SERVER, "[HOVER-PHYS] '%s' is not precached -- no physics hull\n", szModel);
	return nIndex;
}

static void* HoverPhysics_Object(void* pVehicle, const Vector3D& origin, const QAngle& angles)
{
	if (!v_PhysModelCreate || !v_Physics_GeomContacts || !v_Physics_GatherGeomCandidates || !s_ppPhysicsContext)
		return nullptr;
	const SDKEntityHandle h = SDKEntityState_GetHandle(pVehicle);
	if (!h.IsValid())
		return nullptr;
	{
		std::lock_guard<std::mutex> lock(s_physLock);
		HoverPhysObject& phys = s_physMap[h.Raw()];
		if (phys.m_pObject || phys.m_bTried)
			return phys.m_pObject;
		phys.m_bTried = true;
	}

	const int nModel = HoverPhysics_ModelIndex();
	if (nModel < 0)
		return nullptr;
	void* const pObject = v_PhysModelCreate(pVehicle, nModel, &origin, &angles, nullptr);
	if (!pObject)
	{
		Warning(eDLL_T::SERVER, "[HOVER-PHYS] PhysModelCreate failed for model %d -- no physics hull\n", nModel);
		return nullptr;
	}
	// The hull is the vehicle's shadow: the hover sim moves it, the physics step never does.
	using EnableMotion_t = void(__fastcall*)(void* pThis, bool bEnable);
	(*reinterpret_cast<EnableMotion_t**>(pObject))[kPhysObjSlotEnableMotion](pObject, false);
	{
		std::lock_guard<std::mutex> lock(s_physLock);
		s_physMap[h.Raw()].m_pObject = pObject;
	}

	void* const pBody = *reinterpret_cast<void**>(reinterpret_cast<uint8_t*>(pObject) + kPhysObjBody);
	const int nGeoms = pBody ? *reinterpret_cast<int*>(reinterpret_cast<uint8_t*>(pBody) + kBodyGeomCount) : 0;
	Msg(eDLL_T::SERVER, "[HOVER-PHYS] vehicle %p hull from model %d: object %p body %p geoms %d\n",
		pVehicle, nModel, pObject, pBody, nGeoms);
	return pObject;
}

static void HoverPhysics_Pose(void* pObject, const Vector3D& origin, const QAngle& angles)
{
	using SetPosition_t = void(__fastcall*)(void* pThis, const Vector3D* pOrigin, const QAngle* pAngles, bool bTeleport);
	(*reinterpret_cast<SetPosition_t**>(pObject))[kPhysObjSlotSetPosition](pObject, &origin, &angles, true);
}

static bool HoverPhysics_IsStaticGeom(void* pGeom)
{
	if (!pGeom)
		return true;
	void* const pBody = *reinterpret_cast<void**>(reinterpret_cast<uint8_t*>(pGeom) + kGeomBody);
	if (!pBody)
		return true;
	void* const pWorld = *reinterpret_cast<void**>(reinterpret_cast<uint8_t*>(pBody) + kBodyWorld);
	return pWorld == (*s_ppPhysicsContext)[2];
}

int HoverPhysics_Contacts(void* pVehicle, const Vector3D& origin, const QAngle& angles,
	HoverEngineContact* pOut, int nMax)
{
	void* const pObject = HoverPhysics_Object(pVehicle, origin, angles);
	if (!pObject)
		return -1;
	HoverPhysics_Pose(pObject, origin, angles);

	void* const pBody = *reinterpret_cast<void**>(reinterpret_cast<uint8_t*>(pObject) + kPhysObjBody);
	if (!pBody)
		return -1;
	void** const ppGeoms = *reinterpret_cast<void***>(reinterpret_cast<uint8_t*>(pBody) + kBodyGeoms);
	const int nGeoms = *reinterpret_cast<int*>(reinterpret_cast<uint8_t*>(pBody) + kBodyGeomCount);
	if (!ppGeoms || nGeoms <= 0)
		return -1;

	int nCount = 0;
	for (int g = 0; g < nGeoms && nCount < nMax; ++g)
	{
		void* const pGeom = ppGeoms[g];
		if (!pGeom)
			continue;
		*reinterpret_cast<int*>(reinterpret_cast<uint8_t*>(pGeom) + kGeomTunnelContact) = 0;
		v_Physics_GatherGeomCandidates(pGeom);

		PhysContact_t contacts[kPhysMaxContacts];
		const int nFound = v_Physics_GeomContacts(pGeom, contacts);
		for (int i = 0; i < nFound && i < kPhysMaxContacts && nCount < nMax; ++i)
		{
			const PhysContact_t& c = contacts[i];
			HoverEngineContact& out = pOut[nCount++];
			out.pos = Vector3D(c.pos[0], c.pos[1], c.pos[2]);
			out.normal = Vector3D(c.normal[0], c.normal[1], c.normal[2]);
			out.depth = c.depth;
			out.bStatic = HoverPhysics_IsStaticGeom(c.pOtherGeom);
		}
	}
	return nCount;
}

// A removed vehicle does not always reach the entity-removal observer, so each frame drops
// the hulls whose vehicle no longer resolves.
void HoverPhysics_Frame(void)
{
	void* dead[16];
	int nDead = 0;
	{
		std::lock_guard<std::mutex> lock(s_physLock);
		if (s_physMap.empty())
			return;
		for (auto it = s_physMap.begin(); it != s_physMap.end();)
		{
			if (SDKEntityState_Resolve(SDKEntityHandle(it->first), ESide::Server))
			{
				++it;
				continue;
			}
			if (it->second.m_pObject && nDead < static_cast<int>(sizeof(dead) / sizeof(dead[0])))
				dead[nDead++] = it->second.m_pObject;
			else if (it->second.m_pObject)
			{
				++it; // next frame
				continue;
			}
			it = s_physMap.erase(it);
		}
	}
	for (int i = 0; i < nDead; ++i)
	{
		if (v_PhysDestroyObject)
			v_PhysDestroyObject(dead[i], nullptr);
		DevMsg(eDLL_T::SERVER, "[HOVER-PHYS] vehicle gone, hull %p destroyed\n", dead[i]);
	}
}

void HoverPhysics_Sync(void* pVehicle, const Vector3D& origin, const QAngle& angles)
{
	void* pObject = nullptr;
	{
		std::lock_guard<std::mutex> lock(s_physLock);
		const auto it = s_physMap.find(SDKEntityState_GetHandle(pVehicle).Raw());
		if (it != s_physMap.end())
			pObject = it->second.m_pObject;
	}
	if (pObject)
		HoverPhysics_Pose(pObject, origin, angles);
}

// Every hull is destroyed before the physics world: the world's own teardown would free
// the shared collide data the hull points at.
void HoverPhysics_LevelShutdown(void)
{
	std::vector<void*> objects;
	{
		std::lock_guard<std::mutex> lock(s_physLock);
		for (const auto& entry : s_physMap)
		{
			if (entry.second.m_pObject)
				objects.push_back(entry.second.m_pObject);
		}
		s_physMap.clear();
	}
	if (v_PhysDestroyObject)
	{
		for (void* const pObject : objects)
			v_PhysDestroyObject(pObject, nullptr);
	}
	if (!objects.empty())
		Msg(eDLL_T::SERVER, "[HOVER-PHYS] level shutdown destroyed %zu hull(s)\n", objects.size());
}

void HoverPhysics_GetFun(void)
{
	// Server PhysModelCreate( entity, modelIndex, origin, angles, solid ); its client twin
	// keeps the entity in rsi and the angles in r15.
	Module_FindPattern(g_GameDll,
		"40 55 56 41 54 41 55 41 57 48 81 EC 90 06 00 00 4C 8B F9 4D 8B E1 48 8B 0D ?? ?? ?? ?? "
		"4D 8B E8 8B F2 48 8B 01 FF 50 28")
		.GetPtr(v_PhysModelCreate);

	// Server PhysDestroyObject( object, entity ); defers the free while the physics step runs.
	const CMemory destroy = Module_FindPattern(g_GameDll,
		"48 89 5C 24 10 57 48 83 EC 20 48 8B 05 ?? ?? ?? ?? 48 8B FA 48 8B D9 48 8B D1 48 8D 0D ?? ?? ?? ?? "
		"FF 50 20 48 85 DB 74 0B 48 8B 03 33 D2 48 8B CB FF 50 68 48 8B 0D ?? ?? ?? ?? 48 8B D3 48 8B 01 "
		"FF 50 20 48 85 FF 74 19 F6 87 30 02 00 00 01");
	destroy.GetPtr(v_PhysDestroyObject);
	// mov rax, [physics context]
	if (destroy && destroy.Offset(0x62).GetValue<uint8_t>() == 0x48 && destroy.Offset(0x63).GetValue<uint8_t>() == 0x8B)
		s_ppPhysicsContext = destroy.Offset(0x62).ResolveRelativeAddress(3, 7).RCast<void***>();

	// The server collide job is registered as "PhysicsCollideServer"; the job body calls the
	// per-geom contact routine at +0x35.
	const CMemory jobName = g_GameDll.FindString("PhysicsCollideServer", 1, true);
	if (jobName)
	{
		// lea rdx, job ... lea rdx, "PhysicsCollideServer"; jobName points at the second lea's 0x8D.
		const CMemory jobLea = jobName.Offset(-0x14);
		if (jobLea.GetValue<uint8_t>() == 0x48 && jobLea.Offset(1).GetValue<uint8_t>() == 0x8D)
		{
			const CMemory job = jobLea.ResolveRelativeAddress(3, 7);
			if (job && job.Offset(0x35).GetValue<uint8_t>() == 0xE8)
				job.Offset(0x35).FollowNearCall().GetPtr(v_Physics_GeomContacts);
		}
	}

	// Candidate gather: the one twin that builds the server PhysicsDummyCollide partition enumerator.
	const CMemory enumVtbl = g_GameDll.GetVirtualMethodTable(".?AUPhysicsDummyCollide_PartitionEnumerator@@");
	if (enumVtbl)
	{
		const CModule::ModuleSections_t& text = g_GameDll.GetSectionByName(".text");
		const uint8_t* const pText = reinterpret_cast<const uint8_t*>(text.m_pSectionBase);
		static const uint8_t kHead[] = { 0x40, 0x53, 0x48, 0x81, 0xEC, 0xE0, 0x00, 0x00, 0x00, 0x33, 0xC0, 0x48, 0x8B, 0xD9,
			0x89, 0x81, 0x28, 0x05, 0x00, 0x00, 0x89, 0x81, 0x30, 0x2D, 0x00, 0x00, 0x89, 0x81, 0x58, 0x2E, 0x00, 0x00 };
		static constexpr size_t kLeaOffset = 0x49; // lea rax, [enumerator vtable]
		int nHits = 0;
		for (size_t i = 0; i + kLeaOffset + 7 < text.m_nSectionSize; ++i)
		{
			if (pText[i] != kHead[0] || memcmp(pText + i, kHead, sizeof(kHead)) != 0)
				continue;
			const uint8_t* const pLea = pText + i + kLeaOffset;
			if (pLea[0] != 0x48 || pLea[1] != 0x8D || pLea[2] != 0x05)
				continue;
			const uintptr_t target = reinterpret_cast<uintptr_t>(pLea + 7) + *reinterpret_cast<const int32_t*>(pLea + 3);
			if (target != enumVtbl.GetPtr())
				continue;
			v_Physics_GatherGeomCandidates = reinterpret_cast<void (*)(void*)>(const_cast<uint8_t*>(pText + i));
			++nHits;
		}
		if (nHits != 1)
		{
			Warning(eDLL_T::SERVER, "[HOVER-PHYS] candidate gather: %d matches (want 1)\n", nHits);
			v_Physics_GatherGeomCandidates = nullptr;
		}
	}

	if (!v_PhysModelCreate || !v_PhysDestroyObject || !s_ppPhysicsContext || !v_Physics_GeomContacts || !v_Physics_GatherGeomCandidates)
		Warning(eDLL_T::SERVER, "[HOVER-PHYS] unresolved (create %p destroy %p ctx %p contacts %p gather %p) -- "
			"Trident contacts fall back to the hull samples\n",
			v_PhysModelCreate, v_PhysDestroyObject, s_ppPhysicsContext, v_Physics_GeomContacts, v_Physics_GatherGeomCandidates);

	if (!s_pDestroySub)
		s_pDestroySub = SDKEntityState_SubscribeDestroy(&HoverPhysics_OnDestroy, nullptr, ESide::Server);
}

void HoverPhysics_GetAdr(void)
{
	LogFunAdr("PhysModelCreate", v_PhysModelCreate);
	LogFunAdr("PhysDestroyObject", v_PhysDestroyObject);
	LogFunAdr("Physics_GatherGeomCandidates", v_Physics_GatherGeomCandidates);
	LogFunAdr("Physics_GeomContacts", v_Physics_GeomContacts);
	LogVarAdr("PhysicsContext", s_ppPhysicsContext);
}
