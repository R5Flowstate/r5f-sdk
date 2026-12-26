//=============================================================================//
//
// Purpose: cubemap capture for the S30 client.
//
//=============================================================================//
#include <windows.h>
#include <d3d12.h>
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <utility>
#include <vector>
#include "cubemap_capture.h"
#include "overlay.h"
#include "s30_log.h"
#include "sceneview.h"
#include "sdk_commands.h"

namespace {

constexpr int kFaces = 6;
constexpr int kSettleFrames = 8;
constexpr int kSlot = 0;

// Pitch, yaw, roll in degrees, in the order the S21 capture writes its faces.
const float kFaceAngles[kFaces][3] = {
	{ 0.0f, 0.0f, 0.0f }, { 0.0f, 180.0f, 0.0f }, { 0.0f, 90.0f, 0.0f },
	{ 0.0f, 270.0f, 0.0f }, { -90.0f, 0.0f, 0.0f }, { 90.0f, 0.0f, 0.0f },
};

// Engine texture: slot 28 returns the texture asset for index 0. The asset's RHI
// objects sit at 0x80 (texture), 0x88 (render target), 0x90 (depth); each RHI object
// keeps its D3D12 resource at 0x70 and a parent at 0x50. Offsets as the DLSS path
// resolves them; a wrong one fails the QueryInterface below rather than reading a resource.
constexpr size_t kTexGetAssetSlot = 28;
constexpr size_t kTexAssetRhi[3] = { 0x80, 0x88, 0x90 };
constexpr size_t kRhiD3DResource = 0x70;
constexpr size_t kRhiParent = 0x50;
constexpr int kRhiHops = 4;

typedef void* (__fastcall* GetAsset_t)(void* pThis, int nIndex);

struct Capture_t
{
	bool bActive;
	bool bFaceLive;
	bool bLoggedFormat;
	int nFace;
	int nFrames;
	float origin[3];
	float flTanHalfFovX;
	char szName[32];
};

Capture_t s_cap = {};

struct Readback_t
{
	ID3D12CommandAllocator* pAlloc;
	ID3D12GraphicsCommandList* pList;
	ID3D12Fence* pFence;
	HANDLE hEvent;
	UINT64 nFenceValue;
};

Readback_t s_rb = {};

UINT BytesPerPixel(const DXGI_FORMAT eFormat)
{
	switch (eFormat)
	{
	case DXGI_FORMAT_R16G16B16A16_FLOAT:
		return 8;
	case DXGI_FORMAT_R8G8B8A8_UNORM:
	case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
	case DXGI_FORMAT_B8G8R8A8_UNORM:
	case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
		return 4;
	default:
		return 0;
	}
}

// Walks the engine objects with faults guarded. Plain-old-data only: MSVC rejects
// __try in a function whose locals need unwinding.
bool FindResource(const uintptr_t pTexture, ID3D12Resource** const ppResource)
{
	*ppResource = nullptr;
	uintptr_t pRhi[3] = { 0, 0, 0 };
	bool bReadOk = true;
	__try
	{
		void** const pVtable = *reinterpret_cast<void***>(pTexture);
		const GetAsset_t pGetAsset = reinterpret_cast<GetAsset_t>(pVtable[kTexGetAssetSlot]);
		const uintptr_t pAsset = reinterpret_cast<uintptr_t>(pGetAsset(reinterpret_cast<void*>(pTexture), 0));
		if (pAsset)
		{
			for (int i = 0; i < 3; ++i)
				pRhi[i] = *reinterpret_cast<const uintptr_t*>(pAsset + kTexAssetRhi[i]);
		}
	}
	__except (EXCEPTION_EXECUTE_HANDLER)
	{
		bReadOk = false;
	}
	if (!bReadOk)
		return false;

	for (int i = 0; i < 3; ++i)
	{
		uintptr_t pNode = pRhi[i];
		bReadOk = true;
		for (int hop = 0; hop < kRhiHops && pNode; ++hop)
		{
			uintptr_t pResource = 0;
			uintptr_t pParent = 0;
			__try
			{
				pResource = *reinterpret_cast<const uintptr_t*>(pNode + kRhiD3DResource);
				pParent = *reinterpret_cast<const uintptr_t*>(pNode + kRhiParent);
			}
			__except (EXCEPTION_EXECUTE_HANDLER)
			{
				bReadOk = false;
			}
			if (!bReadOk)
				break;
			if (pResource)
			{
				ID3D12Resource* pD3D = nullptr;
				__try
				{
					IUnknown* const pUnknown = reinterpret_cast<IUnknown*>(pResource);
					if (SUCCEEDED(pUnknown->QueryInterface(IID_PPV_ARGS(&pD3D))) && pD3D)
					{
						*ppResource = pD3D;
						return true;
					}
				}
				__except (EXCEPTION_EXECUTE_HANDLER)
				{
				}
			}
			pNode = pParent;
		}
	}
	return false;
}

bool EnsureReadback(ID3D12Device* const pDevice)
{
	if (s_rb.pList)
		return true;
	if (FAILED(pDevice->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&s_rb.pAlloc)))
		|| FAILED(pDevice->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, s_rb.pAlloc, nullptr, IID_PPV_ARGS(&s_rb.pList)))
		|| FAILED(pDevice->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&s_rb.pFence))))
	{
		S30Log("[CUBEMAP] readback objects could not be created\n");
		return false;
	}
	s_rb.pList->Close();
	s_rb.hEvent = CreateEventA(nullptr, FALSE, FALSE, nullptr);
	return s_rb.hEvent != nullptr;
}

// Copies the nSide square at (nX, nY) of pSource to CPU memory, rows padded to the
// copy pitch. Runs on the game's queue after the frame that drew it, then waits.
bool ReadCrop(ID3D12Resource* const pSource, const UINT nX, const UINT nY, const UINT nSide,
	std::vector<uint8_t>& out, UINT& nRowPitch)
{
	ID3D12Device* const pDevice = S30Overlay_Device();
	ID3D12CommandQueue* const pQueue = S30Overlay_GameQueue();
	if (!pDevice || !pQueue || !EnsureReadback(pDevice))
		return false;

	const D3D12_RESOURCE_DESC desc = pSource->GetDesc();
	const UINT nBpp = BytesPerPixel(desc.Format);
	if (!nBpp)
		return false;
	nRowPitch = (nSide * nBpp + D3D12_TEXTURE_DATA_PITCH_ALIGNMENT - 1) & ~(D3D12_TEXTURE_DATA_PITCH_ALIGNMENT - 1);
	const UINT64 nTotal = static_cast<UINT64>(nRowPitch) * nSide;

	D3D12_HEAP_PROPERTIES heap = {};
	heap.Type = D3D12_HEAP_TYPE_READBACK;
	D3D12_RESOURCE_DESC bufferDesc = {};
	bufferDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
	bufferDesc.Width = nTotal;
	bufferDesc.Height = 1;
	bufferDesc.DepthOrArraySize = 1;
	bufferDesc.MipLevels = 1;
	bufferDesc.SampleDesc.Count = 1;
	bufferDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
	ID3D12Resource* pReadback = nullptr;
	if (FAILED(pDevice->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &bufferDesc,
		D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&pReadback))))
		return false;

	D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint = {};
	footprint.Footprint.Format = desc.Format;
	footprint.Footprint.Width = nSide;
	footprint.Footprint.Height = nSide;
	footprint.Footprint.Depth = 1;
	footprint.Footprint.RowPitch = nRowPitch;

	// Render targets are read in RENDER_TARGET: the state the slot is left in after
	// its draw when nothing samples it later in the frame.
	D3D12_RESOURCE_BARRIER barrier = {};
	barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
	barrier.Transition.pResource = pSource;
	barrier.Transition.Subresource = 0;
	barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
	barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;

	D3D12_TEXTURE_COPY_LOCATION dst = {};
	dst.pResource = pReadback;
	dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
	dst.PlacedFootprint = footprint;
	D3D12_TEXTURE_COPY_LOCATION src = {};
	src.pResource = pSource;
	src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
	src.SubresourceIndex = 0;
	D3D12_BOX box = {};
	box.left = nX;
	box.top = nY;
	box.right = nX + nSide;
	box.bottom = nY + nSide;
	box.back = 1;

	s_rb.pAlloc->Reset();
	s_rb.pList->Reset(s_rb.pAlloc, nullptr);
	s_rb.pList->ResourceBarrier(1, &barrier);
	s_rb.pList->CopyTextureRegion(&dst, 0, 0, 0, &src, &box);
	std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
	s_rb.pList->ResourceBarrier(1, &barrier);
	s_rb.pList->Close();

	ID3D12CommandList* const lists[] = { s_rb.pList };
	pQueue->ExecuteCommandLists(1, lists);
	const UINT64 nValue = ++s_rb.nFenceValue;
	pQueue->Signal(s_rb.pFence, nValue);
	bool bDone = s_rb.pFence->GetCompletedValue() >= nValue;
	if (!bDone && SUCCEEDED(s_rb.pFence->SetEventOnCompletion(nValue, s_rb.hEvent)))
		bDone = WaitForSingleObject(s_rb.hEvent, 10000) == WAIT_OBJECT_0;

	bool bOk = false;
	if (bDone)
	{
		void* pMapped = nullptr;
		const D3D12_RANGE range = { 0, static_cast<SIZE_T>(nTotal) };
		if (SUCCEEDED(pReadback->Map(0, &range, &pMapped)) && pMapped)
		{
			out.resize(static_cast<size_t>(nTotal));
			memcpy(out.data(), pMapped, out.size());
			const D3D12_RANGE none = { 0, 0 };
			pReadback->Unmap(0, &none);
			bOk = true;
		}
	}
	pReadback->Release();
	return bOk;
}

void PutDword(uint8_t* const p, const uint32_t v)
{
	memcpy(p, &v, sizeof(v));
}

// DDS with a DX10 header for half-float, legacy masks for 8-bit RGBA and BGRA.
bool WriteDds(const char* const pszPath, const UINT nSide, const DXGI_FORMAT eFormat,
	const std::vector<uint8_t>& rows, const UINT nRowPitch)
{
	const UINT nBpp = BytesPerPixel(eFormat);
	const bool bHalf = eFormat == DXGI_FORMAT_R16G16B16A16_FLOAT;
	const bool bBgra = eFormat == DXGI_FORMAT_B8G8R8A8_UNORM || eFormat == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB;

	uint8_t header[4 + 124 + 20] = {};
	size_t nHeaderBytes = 4 + 124;
	PutDword(header + 0, 0x20534444); // "DDS "
	uint8_t* const h = header + 4;
	PutDword(h + 0, 124);
	PutDword(h + 4, 0x100F);
	PutDword(h + 8, nSide);
	PutDword(h + 12, nSide);
	PutDword(h + 16, nSide * nBpp);
	PutDword(h + 24, 1);
	uint8_t* const pf = h + 72;
	PutDword(pf + 0, 32);
	if (bHalf)
	{
		PutDword(pf + 4, 0x4);
		PutDword(pf + 8, 0x30315844); // "DX10"
		nHeaderBytes += 20;
		uint8_t* const dx10 = header + 4 + 124;
		PutDword(dx10 + 0, DXGI_FORMAT_R16G16B16A16_FLOAT);
		PutDword(dx10 + 4, 3);
		PutDword(dx10 + 12, 1);
	}
	else
	{
		PutDword(pf + 4, 0x41);
		PutDword(pf + 12, 32);
		PutDword(pf + 16, bBgra ? 0x00FF0000u : 0x000000FFu);
		PutDword(pf + 20, 0x0000FF00u);
		PutDword(pf + 24, bBgra ? 0x000000FFu : 0x00FF0000u);
		PutDword(pf + 28, 0xFF000000u);
	}
	PutDword(h + 104, 0x1000);

	FILE* pFile = nullptr;
	if (fopen_s(&pFile, pszPath, "wb") || !pFile)
		return false;
	bool bOk = fwrite(header, 1, nHeaderBytes, pFile) == nHeaderBytes;
	const size_t nRowBytes = static_cast<size_t>(nSide) * nBpp;
	for (UINT y = 0; bOk && y < nSide; ++y)
		bOk = fwrite(rows.data() + static_cast<size_t>(y) * nRowPitch, 1, nRowBytes, pFile) == nRowBytes;
	bOk = fclose(pFile) == 0 && bOk;
	return bOk;
}

bool WriteFace(const int nFace)
{
	const uintptr_t pTarget = S30SceneView_SlotTarget(kSlot);
	if (!pTarget)
		return false;
	ID3D12Resource* pResource = nullptr;
	if (!FindResource(pTarget, &pResource))
	{
		S30Log("[CUBEMAP] face %d: slot target %llX has no D3D12 resource (chain unresolved)\n", nFace,
			static_cast<unsigned long long>(pTarget));
		return false;
	}

	const D3D12_RESOURCE_DESC desc = pResource->GetDesc();
	const UINT nSide = static_cast<UINT>((std::min)(desc.Width, static_cast<UINT64>(desc.Height)));
	const UINT nX = static_cast<UINT>((desc.Width - nSide) / 2);
	const UINT nY = static_cast<UINT>((desc.Height - nSide) / 2);
	if (!s_cap.bLoggedFormat)
	{
		s_cap.bLoggedFormat = true;
		S30Log("[CUBEMAP] slot %d target %llux%u format %u, crop %u at %u,%u\n", kSlot,
			static_cast<unsigned long long>(desc.Width), desc.Height, static_cast<unsigned>(desc.Format), nSide, nX, nY);
	}

	std::vector<uint8_t> rows;
	UINT nRowPitch = 0;
	const bool bOk = nSide > 0 && ReadCrop(pResource, nX, nY, nSide, rows, nRowPitch);
	pResource->Release();
	if (!bOk)
	{
		S30Log("[CUBEMAP] face %d: GPU readback failed (format %u)\n", nFace, static_cast<unsigned>(desc.Format));
		return false;
	}

	char szPath[MAX_PATH];
	snprintf(szPath, sizeof(szPath), "platform\\cubemaps\\%s_face%d.dds", s_cap.szName, nFace);
	if (!WriteDds(szPath, nSide, desc.Format, rows, nRowPitch))
	{
		S30Log("[CUBEMAP] face %d: could not write %s\n", nFace, szPath);
		return false;
	}
	char szFull[MAX_PATH];
	if (GetFullPathNameA(szPath, sizeof(szFull), szFull, nullptr))
		S30Log("[CUBEMAP] face %d written: %s (%ux%u)\n", nFace, szFull, nSide, nSide);
	return true;
}

void RequestFace(void)
{
	if (!s_cap.bActive)
		return;
	s_cap.bFaceLive = S30SceneView_Request(kSlot, s_cap.origin, kFaceAngles[s_cap.nFace], s_cap.flTanHalfFovX,
		nullptr, nullptr, false);
}

void OnPresent(void)
{
	if (!s_cap.bActive || !s_cap.bFaceLive || !S30SceneView_SlotTarget(kSlot))
		return;
	s_cap.bFaceLive = false;
	if (++s_cap.nFrames < kSettleFrames)
		return;

	if (!WriteFace(s_cap.nFace))
	{
		s_cap.bActive = false;
		S30Log("[CUBEMAP] capture stopped at face %d\n", s_cap.nFace);
		return;
	}
	s_cap.nFrames = 0;
	if (++s_cap.nFace == kFaces)
	{
		s_cap.bActive = false;
		S30Log("[CUBEMAP] capture '%s' done: %d faces\n", s_cap.szName, kFaces);
	}
}

void SanitizeName(const char* const pszIn, char* const pszOut, const size_t nOut)
{
	size_t n = 0;
	for (const char* p = pszIn; *p && n + 1 < nOut; ++p)
	{
		const char c = *p;
		const bool bOk = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '-';
		pszOut[n++] = bOk ? c : '_';
	}
	pszOut[n] = '\0';
	if (n == 0)
		strcpy_s(pszOut, nOut, "cubemap");
}

void Cmd_CubemapCapture(const int nArgs, const char* const* const ppszArgs)
{
	if (s_cap.bActive)
	{
		S30Log("[CUBEMAP] capture '%s' already running (face %d)\n", s_cap.szName, s_cap.nFace);
		return;
	}
	float origin[3] = {};
	int nWidth = 0;
	int nHeight = 0;
	if (!S30SceneView_MainView(origin, &nWidth, &nHeight))
	{
		S30Log("[CUBEMAP] no main view yet\n");
		return;
	}

	CreateDirectoryA("platform", nullptr);
	CreateDirectoryA("platform\\cubemaps", nullptr);
	SanitizeName(nArgs > 1 ? ppszArgs[1] : "", s_cap.szName, sizeof(s_cap.szName));
	memcpy(s_cap.origin, origin, sizeof(origin));
	// A square crop of the main rect spans exactly 90 degrees when the rect is rendered
	// at tanHalfFovX = width / side.
	s_cap.flTanHalfFovX = static_cast<float>(nWidth) / static_cast<float>((std::min)(nWidth, nHeight));
	s_cap.nFace = 0;
	s_cap.nFrames = 0;
	s_cap.bFaceLive = false;
	s_cap.bLoggedFormat = false;
	s_cap.bActive = true;
	S30Log("[CUBEMAP] capture '%s' from %.1f %.1f %.1f, view %dx%d\n", s_cap.szName, origin[0], origin[1],
		origin[2], nWidth, nHeight);
}

} // namespace

bool S30Cubemap_Install(void)
{
	S30Commands_Register("cubemap_capture",
		"cubemap_capture [name] -- six-face cubemap at the main view origin, DDS under platform\\cubemaps",
		Cmd_CubemapCapture);
	S30SceneView_AddRequestProvider(RequestFace);
	S30Overlay_AddPresentCallback(OnPresent);
	return true;
}
