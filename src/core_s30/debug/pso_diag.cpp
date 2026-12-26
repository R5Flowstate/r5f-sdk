//=============================================================================//
//
// Purpose: report every failed ID3D12Device::CreateGraphicsPipelineState.
//
// The engine stores a failed PSO in its pipeline library anyway and D3D12 then
// faults on the null object, so the failure itself is never visible. Each
// failure logs the HRESULT, both shaders' DXIL hashes and the fixed-function
// state. -d3d12debug enables the D3D12 debug layer first and drains its
// messages after a failure.
//
//=============================================================================//
#include <windows.h>
#include <d3d12.h>
#include <cstdio>
#include <cctype>
#include <cstring>
#include "thirdparty/detours/include/detours.h"
#include "pso_diag.h"
#include "s30_image.h"
#include "s30_log.h"

typedef HRESULT (STDMETHODCALLTYPE* CreateGraphicsPipelineState_t)(ID3D12Device* pThis,
	const D3D12_GRAPHICS_PIPELINE_STATE_DESC* pDesc, REFIID riid, void** ppPipelineState);
static CreateGraphicsPipelineState_t v_CreateGraphicsPipelineState = nullptr;
static volatile LONG s_nFailures = 0;
static const LONG kMaxReported = 32;
static volatile LONG64 s_nLastCreateMs = 0;

unsigned long long S30PsoDiag_LastCreateMs(void)
{
	return static_cast<unsigned long long>(InterlockedCompareExchange64(&s_nLastCreateMs, 0, 0));
}

// DXBC container: the HASH part holds the 16-byte digest at +4 of its data.
static void PsoDiag_ShaderId(const D3D12_SHADER_BYTECODE& code, char (&szOut)[64])
{
	const uint8_t* const p = static_cast<const uint8_t*>(code.pShaderBytecode);
	const size_t n = code.BytecodeLength;
	if (!p || n < 32 || memcmp(p, "DXBC", 4) != 0)
	{
		snprintf(szOut, sizeof(szOut), "%s(%zu bytes)", p ? "non-DXBC" : "none", n);
		return;
	}
	const uint32_t nParts = *reinterpret_cast<const uint32_t*>(p + 28);
	for (uint32_t i = 0; i < nParts && 32 + 4 * (i + 1) <= n; ++i)
	{
		const uint32_t off = *reinterpret_cast<const uint32_t*>(p + 32 + 4 * i);
		if (off > n || n - off < 8 + 20 || memcmp(p + off, "HASH", 4) != 0)
			continue;
		const uint8_t* const h = p + off + 8 + 4;
		snprintf(szOut, sizeof(szOut), "%02X%02X%02X%02X%02X%02X%02X%02X%02X%02X%02X%02X%02X%02X%02X%02X/%zu",
			h[0], h[1], h[2], h[3], h[4], h[5], h[6], h[7], h[8], h[9], h[10], h[11], h[12], h[13], h[14], h[15], n);
		return;
	}
	snprintf(szOut, sizeof(szOut), "nohash/%zu", n);
}

// Each failing shader's bytecode, once per name, for offline signature checks.
static void PsoDiag_DumpShader(const D3D12_SHADER_BYTECODE& code, const char* pszId)
{
	if (!code.pShaderBytecode || !code.BytecodeLength || code.BytecodeLength > (16u << 20))
		return;
	char szName[64];
	size_t n = 0;
	for (; pszId[n] && pszId[n] != '/' && n + 1 < sizeof(szName); ++n)
		szName[n] = (isalnum(static_cast<unsigned char>(pszId[n])) ? pszId[n] : '_');
	szName[n] = '\0';
	char szPath[MAX_PATH];
	snprintf(szPath, sizeof(szPath), "platform\\logs\\client_s30\\pso_%s.dxil", szName);
	const HANDLE h = CreateFileA(szPath, GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
	if (h == INVALID_HANDLE_VALUE)
		return;
	DWORD nWritten = 0;
	WriteFile(h, code.pShaderBytecode, static_cast<DWORD>(code.BytecodeLength), &nWritten, nullptr);
	CloseHandle(h);
	S30Log("[PSO-DIAG]   dumped %s\n", szPath);
}

static volatile LONG s_nDebugLines = 0;
static bool s_bDebugLayer = false;

static void PsoDiag_DrainInfoQueue(ID3D12Device* pDevice, D3D12_MESSAGE_SEVERITY nWorst = D3D12_MESSAGE_SEVERITY_WARNING)
{
	ID3D12InfoQueue* pQueue = nullptr;
	if (FAILED(pDevice->QueryInterface(IID_PPV_ARGS(&pQueue))))
		return;
	const UINT64 nCount = pQueue->GetNumStoredMessages();
	for (UINT64 i = 0; i < nCount; ++i)
	{
		SIZE_T nLen = 0;
		if (FAILED(pQueue->GetMessage(i, nullptr, &nLen)) || nLen == 0 || nLen > 65536)
			continue;
		D3D12_MESSAGE* const pMsg = static_cast<D3D12_MESSAGE*>(malloc(nLen));
		if (pMsg && SUCCEEDED(pQueue->GetMessage(i, pMsg, &nLen)) && pMsg->Severity <= nWorst && InterlockedIncrement(&s_nDebugLines) <= 400)
			S30Log("[PSO-DIAG]   d3d12: %.*s\n", static_cast<int>(pMsg->DescriptionByteLength), pMsg->pDescription);
		free(pMsg);
	}
	pQueue->ClearStoredMessages();
	pQueue->Release();
}

static HRESULT STDMETHODCALLTYPE h_CreateGraphicsPipelineState(ID3D12Device* pThis,
	const D3D12_GRAPHICS_PIPELINE_STATE_DESC* pDesc, REFIID riid, void** ppPipelineState)
{
	const HRESULT hr = v_CreateGraphicsPipelineState(pThis, pDesc, riid, ppPipelineState);
	InterlockedExchange64(&s_nLastCreateMs, static_cast<LONG64>(GetTickCount64()));
	if (SUCCEEDED(hr) || !pDesc)
		return hr;
	const LONG n = InterlockedIncrement(&s_nFailures);
	if (n > kMaxReported)
		return hr;

	char szVs[64], szPs[64];
	PsoDiag_ShaderId(pDesc->VS, szVs);
	PsoDiag_ShaderId(pDesc->PS, szPs);
	S30Log("[PSO-DIAG] #%ld CreateGraphicsPipelineState failed hr=0x%08X VS %s PS %s\n",
		n, static_cast<unsigned>(hr), szVs, szPs);
	S30Log("[PSO-DIAG]   rts %u fmt %u %u %u %u dsv %u samples %u topo %u cull %d fill %d blend0 %d/%d/%d mask %X\n",
		pDesc->NumRenderTargets, pDesc->RTVFormats[0], pDesc->RTVFormats[1], pDesc->RTVFormats[2], pDesc->RTVFormats[3],
		pDesc->DSVFormat, pDesc->SampleDesc.Count, pDesc->PrimitiveTopologyType, pDesc->RasterizerState.CullMode,
		pDesc->RasterizerState.FillMode, pDesc->BlendState.RenderTarget[0].BlendEnable,
		pDesc->BlendState.RenderTarget[0].SrcBlend, pDesc->BlendState.RenderTarget[0].DestBlend,
		pDesc->BlendState.RenderTarget[0].RenderTargetWriteMask);
	char szLayout[512] = {};
	size_t nUsed = 0;
	for (UINT i = 0; i < pDesc->InputLayout.NumElements && nUsed + 48 < sizeof(szLayout); ++i)
	{
		const D3D12_INPUT_ELEMENT_DESC& e = pDesc->InputLayout.pInputElementDescs[i];
		nUsed += snprintf(szLayout + nUsed, sizeof(szLayout) - nUsed, "%s%u:%u@%u/%u ",
			e.SemanticName ? e.SemanticName : "?", e.SemanticIndex, e.Format, e.InputSlot, e.AlignedByteOffset);
	}
	S30Log("[PSO-DIAG]   input layout (%u): %s\n", pDesc->InputLayout.NumElements, szLayout);
	PsoDiag_DumpShader(pDesc->VS, szVs);
	PsoDiag_DumpShader(pDesc->PS, szPs);
	PsoDiag_DrainInfoQueue(pThis);
	return hr;
}

//-----------------------------------------------------------------------------
// DRED: on a hung or removed device, report each unfinished command list's
// last completed operation and the GPU page fault, so a hang names its draw.
// Opt-in with -dred or -d3d12debug: breadcrumbs cost GPU time on every command list.
//-----------------------------------------------------------------------------
static ID3D12Device* s_pDredDevices[4] = {};

static bool PsoDiag_DredWanted(void)
{
	const char* pCmd = GetCommandLineA();
	return strstr(pCmd, "-dred") || strstr(pCmd, "-d3d12debug");
}
static volatile LONG s_nDredDevices = 0;

static const char* PsoDiag_OpName(D3D12_AUTO_BREADCRUMB_OP op)
{
	static const char* const kNames[] = {"SetMarker", "BeginEvent", "EndEvent", "DrawInstanced", "DrawIndexedInstanced",
		"ExecuteIndirect", "Dispatch", "CopyBufferRegion", "CopyTextureRegion", "CopyResource", "CopyTiles",
		"ResolveSubresource", "ClearRenderTargetView", "ClearUnorderedAccessView", "ClearDepthStencilView",
		"ResourceBarrier", "ExecuteBundle", "Present", "ResolveQueryData", "BeginSubmission", "EndSubmission"};
	return static_cast<unsigned>(op) < sizeof(kNames) / sizeof(kNames[0]) ? kNames[op] : "op";
}

static void PsoDiag_DredReport(ID3D12Device* pDevice)
{
	ID3D12DeviceRemovedExtendedData1* pDred = nullptr;
	if (FAILED(pDevice->QueryInterface(IID_PPV_ARGS(&pDred))))
	{
		S30Log("[DRED] no DRED data on this device\n");
		return;
	}
	D3D12_DRED_AUTO_BREADCRUMBS_OUTPUT1 bc = {};
	if (SUCCEEDED(pDred->GetAutoBreadcrumbsOutput1(&bc)))
	{
		int nNodes = 0, nOpen = 0;
		for (const D3D12_AUTO_BREADCRUMB_NODE1* pNode = bc.pHeadAutoBreadcrumbNode; pNode && nNodes < 256; pNode = pNode->pNext, ++nNodes)
		{
			const UINT nLast = pNode->pLastBreadcrumbValue ? *pNode->pLastBreadcrumbValue : 0;
			if (nLast >= pNode->BreadcrumbCount || ++nOpen > 8)
				continue;
			S30Log("[DRED] unfinished list '%ls' on queue '%ls': %u of %u ops done\n",
				pNode->pCommandListDebugNameW ? pNode->pCommandListDebugNameW : L"?",
				pNode->pCommandQueueDebugNameW ? pNode->pCommandQueueDebugNameW : L"?", nLast, pNode->BreadcrumbCount);
			const UINT nFrom = nLast > 12 ? nLast - 12 : 0;
			const UINT nTo = nLast + 4 < pNode->BreadcrumbCount ? nLast + 4 : pNode->BreadcrumbCount;
			for (UINT i = nFrom; i < nTo; ++i)
			{
				const wchar_t* pszContext = L"";
				for (UINT k = 0; k < pNode->BreadcrumbContextsCount; ++k)
					if (pNode->pBreadcrumbContexts[k].BreadcrumbIndex == i)
						pszContext = pNode->pBreadcrumbContexts[k].pContextString;
				S30Log("[DRED]   %s%u %s %ls\n", i == nLast ? ">> " : "   ", i, PsoDiag_OpName(pNode->pCommandHistory[i]), pszContext);
			}
		}
		S30Log("[DRED] %d command lists tracked, %d unfinished\n", nNodes, nOpen);
	}
	D3D12_DRED_PAGE_FAULT_OUTPUT1 pf = {};
	if (SUCCEEDED(pDred->GetPageFaultAllocationOutput1(&pf)))
	{
		S30Log("[DRED] page fault VA 0x%llX\n", static_cast<unsigned long long>(pf.PageFaultVA));
		int n = 0;
		for (const D3D12_DRED_ALLOCATION_NODE1* p = pf.pHeadExistingAllocationNode; p && n < 16; p = p->pNext, ++n)
			S30Log("[DRED]   live allocation '%ls' type %d\n", p->ObjectNameW ? p->ObjectNameW : L"?", p->AllocationType);
		n = 0;
		for (const D3D12_DRED_ALLOCATION_NODE1* p = pf.pHeadRecentFreedAllocationNode; p && n < 16; p = p->pNext, ++n)
			S30Log("[DRED]   recently freed '%ls' type %d\n", p->ObjectNameW ? p->ObjectNameW : L"?", p->AllocationType);
	}
	pDred->Release();
}

static DWORD WINAPI PsoDiag_DredWatch(LPVOID)
{
	for (;;)
	{
		Sleep(250);
		const LONG n = InterlockedCompareExchange(&s_nDredDevices, 0, 0);
		for (LONG i = 0; i < n; ++i)
		{
			ID3D12Device* const pDevice = s_pDredDevices[i];
			if (pDevice && s_bDebugLayer)
				PsoDiag_DrainInfoQueue(pDevice, D3D12_MESSAGE_SEVERITY_ERROR);
			const HRESULT hr = pDevice ? pDevice->GetDeviceRemovedReason() : S_OK;
			if (hr == S_OK)
				continue;
			if (s_bDebugLayer)
				PsoDiag_DrainInfoQueue(pDevice);
			S30Log("[DRED] device %ld removed, reason 0x%08lX\n", i, static_cast<unsigned long>(hr));
			PsoDiag_DredReport(pDevice);
			return 0;
		}
	}
}

void S30PsoDiag_EnableDebugLayerIfAsked(void)
{
	if (PsoDiag_DredWanted())
	{
		ID3D12DeviceRemovedExtendedDataSettings1* pDred = nullptr;
		if (SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&pDred))))
		{
			pDred->SetAutoBreadcrumbsEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
			pDred->SetPageFaultEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
			pDred->SetBreadcrumbContextEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
			pDred->Release();
			S30Log("[DRED] breadcrumbs and page fault reporting on\n");
		}
		else
			S30Log("[DRED] settings interface unavailable\n");
	}
	if (!strstr(GetCommandLineA(), "-d3d12debug"))
		return;
	ID3D12Debug* pDebug = nullptr;
	if (SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&pDebug))))
	{
		pDebug->EnableDebugLayer();
		s_bDebugLayer = true;
		ID3D12Debug1* pDebug1 = nullptr;
		if (strstr(GetCommandLineA(), "-d3d12gbv") && SUCCEEDED(pDebug->QueryInterface(IID_PPV_ARGS(&pDebug1))))
		{
			pDebug1->SetEnableGPUBasedValidation(TRUE);
			pDebug1->Release();
			S30Log("[PSO-DIAG] GPU-based validation enabled (-d3d12gbv)\n");
		}
		pDebug->Release();
		S30Log("[PSO-DIAG] D3D12 debug layer enabled (-d3d12debug)\n");
	}
	else
		S30Log("[PSO-DIAG] -d3d12debug: debug layer unavailable (Graphics Tools not installed)\n");
}

typedef HRESULT (WINAPI* D3D12CreateDevice_t)(IUnknown* pAdapter, D3D_FEATURE_LEVEL nMinimumLevel, REFIID riid, void** ppDevice);
static D3D12CreateDevice_t v_D3D12CreateDevice = nullptr;
static volatile LONG s_bWatchInstalled = 0;

// The engine's own device supplies the vtable; a probe device of our own costs seconds of driver init.
static HRESULT WINAPI h_D3D12CreateDevice(IUnknown* pAdapter, D3D_FEATURE_LEVEL nMinimumLevel, REFIID riid, void** ppDevice)
{
	const HRESULT hr = v_D3D12CreateDevice(pAdapter, nMinimumLevel, riid, ppDevice);
	if (SUCCEEDED(hr) && ppDevice && *ppDevice && PsoDiag_DredWanted())
	{
		ID3D12Device* pWatch = nullptr;
		const LONG nSlot = InterlockedCompareExchange(&s_nDredDevices, 0, 0);
		if (nSlot < 4 && SUCCEEDED(static_cast<IUnknown*>(*ppDevice)->QueryInterface(IID_PPV_ARGS(&pWatch))))
		{
			s_pDredDevices[nSlot] = pWatch;
			if (InterlockedIncrement(&s_nDredDevices) == 1)
				CloseHandle(CreateThread(NULL, 0, PsoDiag_DredWatch, NULL, 0, NULL));
		}
	}
	if (FAILED(hr) || !ppDevice || !*ppDevice || InterlockedCompareExchange(&s_bWatchInstalled, 1, 0) != 0)
		return hr;

	ID3D12Device* pDevice = nullptr;
	if (FAILED(static_cast<IUnknown*>(*ppDevice)->QueryInterface(IID_PPV_ARGS(&pDevice))))
	{
		S30Log("[PSO-DIAG] engine device is not an ID3D12Device -- PSO failures go unreported\n");
		return hr;
	}
	// ID3D12Device vtable slot 10.
	v_CreateGraphicsPipelineState = reinterpret_cast<CreateGraphicsPipelineState_t>((*reinterpret_cast<void***>(pDevice))[10]);
	pDevice->Release();

	DetourTransactionBegin();
	DetourUpdateThread(GetCurrentThread());
	DetourAttach(&reinterpret_cast<PVOID&>(v_CreateGraphicsPipelineState), h_CreateGraphicsPipelineState);
	const LONG nError = DetourTransactionCommit();
	S30Log("[PSO-DIAG] CreateGraphicsPipelineState %s (commit %ld)\n", nError == NO_ERROR ? "watched" : "FAILED", nError);
	return hr;
}

bool S30PsoDiag_Install(void)
{
	if (!S30Image_PatchImport("d3d12.dll", "D3D12CreateDevice", reinterpret_cast<void*>(h_D3D12CreateDevice),
		reinterpret_cast<void**>(&v_D3D12CreateDevice)))
	{
		S30Log("[PSO-DIAG] host does not import D3D12CreateDevice -- PSO failures go unreported\n");
		return false;
	}
	return true;
}
