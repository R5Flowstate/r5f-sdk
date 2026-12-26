//=============================================================================//
//
// Purpose: portal face material binding for the S30 client (see portal_surface_s30.h).
//
//=============================================================================//
#include <windows.h>
#include <cstdint>
#include "portal_surface.h"
#include "datatable_disk.h"
#include "portal_class.h"
#include "sceneview.h"
#include "s30_log.h"

namespace {

struct Face_t
{
	const char* pszMaterial;
	int nSlot;
};

const Face_t kFaces[] = {
	{ "material/portal/portal_surface_rgdp.rpak", S30PORTAL_VIEW_SLOT_BLUE },
	{ "material/portal/portal_surface_orange_rgdp.rpak", S30PORTAL_VIEW_SLOT_ORANGE },
};
constexpr int kFaceCount = sizeof(kFaces) / sizeof(kFaces[0]);

// The asset lookup returns a CMaterialGlue; its MaterialGlue_s starts after the vtable and reserved bytes.
constexpr uintptr_t kGlueMaterial = 0x10;
constexpr uintptr_t kMaterialShaderset = 0x48;
constexpr uintptr_t kMaterialTextureHandles = 0x50;
// CShaderGlue::m_nTextureInputCount; the handle array holds at least this many entries.
constexpr uintptr_t kShaderTextureInputs = 0x1A;
constexpr uint16_t kMaxTextureInputs = 32;
// The emissive (_ilm) input of the rgdp texture order.
constexpr int kViewTextureIndex = 4;
// Engine texture: slot 28 returns the texture asset for index 0.
constexpr size_t kTexGetAssetSlot = 28;

typedef void* (__fastcall* GetAsset_t)(void* pThis, int nIndex);

struct FaceState_t
{
	uint64_t nGuid;
	void** pHandles;
	void* pOriginal;
	void* pBound;
	bool bLoggedMissing;
	bool bLoggedLayout;
	bool bLoggedInputs;
	bool bLoggedBound;
};

FaceState_t s_faces[kFaceCount] = {};

void* TextureAsset(const uintptr_t pTexture)
{
	void* const* const pVtable = *reinterpret_cast<void* const* const*>(pTexture);
	const GetAsset_t pGetAsset = reinterpret_cast<GetAsset_t>(pVtable[kTexGetAssetSlot]);
	return pGetAsset(reinterpret_cast<void*>(pTexture), 0);
}

// The material's live texture handle array, or null while the material is absent or its layout is not the expected one.
void** LookupHandles(const Face_t& face, FaceState_t& f)
{
	if (!f.nGuid)
		f.nGuid = S30DatatableDisk_HashName(face.pszMaterial);
	if (!f.nGuid)
		return nullptr;

	const uint8_t* const pGlue = static_cast<const uint8_t*>(S30DatatableDisk_FindPacked(f.nGuid));
	if (!pGlue)
	{
		if (!f.bLoggedMissing)
		{
			f.bLoggedMissing = true;
			S30Log("[PORTAL-SURF] material '%s' is not in the paks -- portal face not bound\n", face.pszMaterial);
		}
		return nullptr;
	}

	const uint8_t* const pMaterial = pGlue + kGlueMaterial;
	const uint64_t nHead = *reinterpret_cast<const uint64_t*>(pMaterial);
	if (nHead != f.nGuid)
	{
		if (!f.bLoggedLayout)
		{
			f.bLoggedLayout = true;
			S30Log("[PORTAL-SURF] material '%s' guid at +0x10 is %016llX, expected %016llX -- not bound\n",
				face.pszMaterial, static_cast<unsigned long long>(nHead), static_cast<unsigned long long>(f.nGuid));
		}
		return nullptr;
	}

	void** const pHandles = *reinterpret_cast<void** const*>(pMaterial + kMaterialTextureHandles);
	const uint8_t* const pShaderset = *reinterpret_cast<const uint8_t* const*>(pMaterial + kMaterialShaderset);
	if (!pHandles || !pShaderset)
		return nullptr;

	const uint16_t nInputs = *reinterpret_cast<const uint16_t*>(pShaderset + kShaderTextureInputs);
	if (nInputs <= kViewTextureIndex || nInputs > kMaxTextureInputs)
	{
		if (!f.bLoggedInputs)
		{
			f.bLoggedInputs = true;
			S30Log("[PORTAL-SURF] material '%s' has %u texture inputs, the view needs input %d -- not bound\n",
				face.pszMaterial, static_cast<unsigned>(nInputs), kViewTextureIndex);
		}
		return nullptr;
	}
	return pHandles;
}

void BindFace(const Face_t& face, FaceState_t& f)
{
	void** const pHandles = LookupHandles(face, f);
	if (!pHandles)
	{
		f.pHandles = nullptr;
		f.pBound = nullptr;
		return;
	}
	if (f.pHandles != pHandles)
	{
		f.pHandles = pHandles;
		f.pOriginal = pHandles[kViewTextureIndex];
		f.pBound = nullptr;
	}
	if (!f.pOriginal)
		return;

	void* const pCur = pHandles[kViewTextureIndex];
	if (pCur != f.pOriginal && pCur != f.pBound)
		return;

	void* pWant = f.pOriginal;
	const uintptr_t nTarget = S30SceneView_SlotTarget(face.nSlot);
	if (nTarget)
	{
		void* const pAsset = TextureAsset(nTarget);
		if (pAsset)
			pWant = pAsset;
	}
	if (pCur == pWant)
		return;

	pHandles[kViewTextureIndex] = pWant;
	f.pBound = pWant == f.pOriginal ? nullptr : pWant;
	if (f.pBound && !f.bLoggedBound)
	{
		f.bLoggedBound = true;
		S30Log("[PORTAL-SURF] bound view slot %d to '%s'\n", face.nSlot, face.pszMaterial);
	}
}

void Frame(void)
{
	for (int i = 0; i < kFaceCount; i++)
		BindFace(kFaces[i], s_faces[i]);
}

// Restores the baked texture before the slot's target is released.
void OnRelease(const int nSlot)
{
	for (int i = 0; i < kFaceCount; i++)
	{
		FaceState_t& f = s_faces[i];
		if (kFaces[i].nSlot != nSlot || !f.pBound)
			continue;
		void** const pHandles = LookupHandles(kFaces[i], f);
		if (pHandles && pHandles[kViewTextureIndex] == f.pBound)
			pHandles[kViewTextureIndex] = f.pOriginal;
		f.pBound = nullptr;
	}
}

} // namespace

void S30PortalSurface_Install(void)
{
	if (!S30SceneView_AddRequestProvider(Frame) || !S30SceneView_AddReleaseCallback(OnRelease))
		S30Log("[PORTAL-SURF] scene view hooks full -- portal faces not bound\n");
}
