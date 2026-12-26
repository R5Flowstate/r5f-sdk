//=============================================================================//
//
// Purpose: scene views for portal surfaces. A slot renders the world from its
// own camera into a render target this client owns, through the steps the
// stock monitor draw takes for one view. The stock monitor views and their
// render targets are never used.
//
//=============================================================================//
#include <windows.h>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include "thirdparty/detours/include/detours.h"
#include "concommand.h"
#include "s30_image.h"
#include "s30_log.h"
#include "s30_pattern.h"
#include "sceneview.h"

namespace
{
// RenderViewSetup, at offset 0 of a view.
constexpr uintptr_t kSetupOrigin = 0x000;
constexpr uintptr_t kSetupWorldToView = 0x040;
constexpr uintptr_t kSetupViewToProj = 0x080;
constexpr uintptr_t kSetupWorldToProj = 0x0C0;
constexpr uintptr_t kSetupWorldToViewPrev = 0x100;
constexpr uintptr_t kSetupViewToProjPrev = 0x140;
constexpr uintptr_t kSetupOriginPrev = 0x180;
constexpr uintptr_t kSetupBasisForward = 0x010;
constexpr uintptr_t kSetupBasisUp = 0x030;
constexpr uintptr_t kSetupTanFovX = 0x190;
constexpr uintptr_t kSetupTanFovY = 0x194;
constexpr uintptr_t kSetupZNear = 0x198;
constexpr uintptr_t kSetupZFar = 0x19C;
constexpr uintptr_t kSetupRect = 0x1A0;
constexpr uintptr_t kSetupSeedOrigin = 0x1B0;

// Per-view state that follows the setup.
constexpr size_t kViewSize = 0x2B1C0;
constexpr uintptr_t kViewSkyOffset = 0x15880;
constexpr uintptr_t kViewSkySetup = 0x2B140;
constexpr uintptr_t kViewTsaa = 0x2B149;
constexpr uintptr_t kViewCamera = 0x2B180;
constexpr uintptr_t kViewPvsJob = 0x2B188;

// Engine render state reached from the frame's view bundle.
constexpr uintptr_t kBundleMainView = 0x81700;
constexpr uintptr_t kBundleSkyGate = 0x11A3BD;
constexpr uintptr_t kBundleSkySetup = 0x11A3C0;
constexpr uintptr_t kBundlePassState = 0x11A390;
constexpr size_t kBundlePassStateSize = 24;

// Image-relative engine globals and helpers. The S30 image is pinned by
// S30Image_Get, so these hold for the one build this client loads on.
constexpr uintptr_t kRvaDevice = 0x3F83A20;
constexpr uintptr_t kRvaLightsGate = 0x500963C;
constexpr uintptr_t kRvaViewMatrixCopy = 0x6004DB0;
constexpr uintptr_t kRvaRetailMonitorsConVar = 0x2665738;
constexpr uintptr_t kRvaBeginMonitorPass = 0xA64710;
constexpr uintptr_t kRvaEndMonitorPass = 0xA648B0;
constexpr uintptr_t kRvaRemoveRenderTarget = 0x4FABD0;
constexpr uintptr_t kConVarIntOffset = 0x5C;

// Render device and context vtable byte offsets.
constexpr uintptr_t kDeviceContext = 1000;
constexpr uintptr_t kDeviceRendererConfig = 400;
constexpr uintptr_t kDeviceBufferFormat = 488;
constexpr uintptr_t kDeviceStateObject = 864;
constexpr uintptr_t kContextRelease = 8;
constexpr uintptr_t kContextSetRenderTarget = 80;
constexpr uintptr_t kContextGetRenderTarget = 136;
constexpr uintptr_t kContextViewBegin = 1416;
constexpr uintptr_t kContextViewState = 528;
constexpr uint8_t kRendererTsaaMode = 12;

constexpr uint32_t kTargetFlags = 0x0108000C;
constexpr int kTargetType = 2;
constexpr int kTargetSizeAbsolute = 0;
constexpr int kTargetUnk = 9;

constexpr int kSceneViewMaxActive = S30SCENEVIEW_MAX_ACTIVE;
constexpr uint32_t kRequestLifetimeFrames = 2;

typedef int64_t (*SetupMonitors_t)(uintptr_t pViewRender, uintptr_t pViewBundle);
typedef int64_t (*DrawMonitors_t)(uintptr_t pViewRender, uintptr_t pMonitors, int nMonitors);
typedef uintptr_t (*DrawScene_t)(uintptr_t pViewRender, uintptr_t pLogView, uintptr_t pSetup, uint32_t nPvsJob,
	uintptr_t pRenderTarget, uintptr_t pFogParams, uint8_t bMonitor);
typedef int64_t (*BuildSetup_t)(uintptr_t pSetup, uintptr_t nViewId, const int* pOrigin, uintptr_t pAngles,
	float flTanHalfFovX, int nNearBits, int nFarBits, uintptr_t pRect);
typedef uint32_t (*StartRenderLists_t)(uintptr_t pLogView, uintptr_t pPvsSetup);
typedef void (*ApplyJitter_t)(uintptr_t pSetup);
typedef void (*InitSubsystems_t)(uintptr_t pSingleView);
typedef uintptr_t (*CreateRenderTarget_t)(const char* pszName, int nWidth, int nHeight, int nSizeMode, int nFormat,
	int nType, uint32_t nFlags, int nUnk);
typedef int64_t (*MonitorPass_t)(void);
typedef int64_t (*RemoveRenderTarget_t)(uintptr_t pTarget);

SetupMonitors_t v_SetupMonitors = nullptr;
DrawMonitors_t v_DrawMonitors = nullptr;
DrawScene_t v_DrawScene = nullptr;
BuildSetup_t v_BuildSetup = nullptr;
StartRenderLists_t v_StartRenderLists = nullptr;
ApplyJitter_t v_ApplyJitter = nullptr;
InitSubsystems_t v_InitSubsystems = nullptr;
CreateRenderTarget_t v_CreateRenderTarget = nullptr;

struct Request_t
{
	uint32_t nRequestFrame;
	bool bEverRequested;
	float origin[3];
	float angles[3];
	float flTanHalfFovX;
	bool bHasClip;
	float clipPlane[4];
	bool bHasRect;
	float rect[4][3];
	bool bFitRect;
	float visStart[3];
	bool bHasVisStart;
};

struct Slot_t
{
	uint8_t* pView;
	uintptr_t pTarget;
	int nTargetWidth;
	int nTargetHeight;
	uint32_t nSetupFrame;
	uint32_t nDrawnFrame;
	bool bHistoryValid;
	bool bLoggedDraw;
	float prevWorldToView[16];
	float prevViewToProj[16];
	float prevOrigin[4];
};

Request_t s_requests[S30SCENEVIEW_MAX_SLOTS];
Slot_t s_slots[S30SCENEVIEW_MAX_SLOTS];
uint32_t s_nFrame = 0;
float* s_pflEnable = nullptr;
float* s_pflTest = nullptr;
constexpr int kMaxRequestProviders = 4;
S30SceneViewRequestProvider_t s_apfnRequestProviders[kMaxRequestProviders] = {};
int s_nRequestProviders = 0;
constexpr int kMaxReleaseCallbacks = 4;
S30SceneViewReleaseFn_t s_apfnReleaseCallbacks[kMaxReleaseCallbacks] = {};
int s_nReleaseCallbacks = 0;
uintptr_t s_pViewRenderLast = 0;
bool s_bLightsWarned = false;

uintptr_t ImageAddress(const uintptr_t nRva)
{
	return S30Image_Base() + nRva;
}

template <typename R, typename... A>
R CallVirtual(const uintptr_t pObject, const uintptr_t nOffset, A... args)
{
	const uintptr_t pVtbl = *reinterpret_cast<const uintptr_t*>(pObject);
	return reinterpret_cast<R (*)(uintptr_t, A...)>(*reinterpret_cast<const uintptr_t*>(pVtbl + nOffset))(pObject, args...);
}

bool Enabled(void)
{
	return s_pflEnable && *s_pflEnable >= 0.5f;
}

bool RetailMonitorsEnabled(void)
{
	const uintptr_t pConVar = *reinterpret_cast<const uintptr_t*>(ImageAddress(kRvaRetailMonitorsConVar));
	return pConVar && *reinterpret_cast<const int*>(pConVar + kConVarIntOffset) != 0;
}

bool Finite(const float* const p, const int n)
{
	for (int i = 0; i < n; i++)
	{
		if (!std::isfinite(p[i]))
			return false;
	}
	return true;
}

void ForwardFromAngles(const float* const pAngles, float* const pForward)
{
	const float pitch = pAngles[0] * (3.14159265f / 180.0f);
	const float yaw = pAngles[1] * (3.14159265f / 180.0f);
	const float cp = cosf(pitch);
	pForward[0] = cp * cosf(yaw);
	pForward[1] = cp * sinf(yaw);
	pForward[2] = -sinf(pitch);
}

void Multiply4x4(const float* const pA, const float* const pB, float* const pOut)
{
	for (int r = 0; r < 4; r++)
	{
		for (int c = 0; c < 4; c++)
		{
			pOut[r * 4 + c] = pA[r * 4 + 0] * pB[0 * 4 + c] + pA[r * 4 + 1] * pB[1 * 4 + c]
				+ pA[r * 4 + 2] * pB[2 * 4 + c] + pA[r * 4 + 3] * pB[3 * 4 + c];
		}
	}
}

// Rebuilds the world-to-projection of a view for a near plane through the clip
// plane, in the view's own projection (reversed-Z oblique).
void ApplyClip(uint8_t* const pView, const Request_t& req)
{
	if (!req.bHasClip)
		return;
	const float* const n = req.clipPlane;
	float* const w2v = reinterpret_cast<float*>(pView + kSetupWorldToView);
	const float nv[3] = {
		w2v[0] * n[0] + w2v[4] * n[1] + w2v[8] * n[2],
		w2v[1] * n[0] + w2v[5] * n[1] + w2v[9] * n[2],
		w2v[2] * n[0] + w2v[6] * n[1] + w2v[10] * n[2] };
	const float dv = req.clipPlane[3] - (nv[0] * w2v[12] + nv[1] * w2v[13] + nv[2] * w2v[14]);

	float* const v2p = reinterpret_cast<float*>(pView + kSetupViewToProj);
	const float tanX = *reinterpret_cast<const float*>(pView + kSetupTanFovX);
	const float tanY = *reinterpret_cast<const float*>(pView + kSetupTanFovY);
	float maxOverW = 0.0f;
	for (int i = 0; i < 4; i++)
	{
		const float dx = (i & 1) ? tanX : -tanX;
		const float dy = (i & 2) ? tanY : -tanY;
		const float w = v2p[12] * dx + v2p[13] * dy - v2p[14] + v2p[15];
		const float cp = nv[0] * dx + nv[1] * dy - nv[2] + dv;
		if (w > 1e-6f && cp / w > maxOverW)
			maxOverW = cp / w;
	}
	if (maxOverW <= 1e-6f)
		return;
	const float a = 1.0f / maxOverW;
	const float clipRow[4] = { nv[0], nv[1], nv[2], dv };
	for (int j = 0; j < 4; j++)
		v2p[8 + j] = v2p[12 + j] - a * clipRow[j];

	float w2p[16];
	Multiply4x4(v2p, w2v, w2p);
	memcpy(pView + kSetupWorldToProj, w2p, sizeof(w2p));
}

// Scales the x/y rows so the portal rect's projection fills the image.
void FitRect(uint8_t* const pView, const Request_t& req)
{
	const float* const w2p = reinterpret_cast<const float*>(pView + kSetupWorldToProj);
	float minX = 1e9f, maxX = -1e9f, minY = 1e9f, maxY = -1e9f;
	for (int i = 0; i < 4; i++)
	{
		const float* const p = req.rect[i];
		const float cx = w2p[0] * p[0] + w2p[1] * p[1] + w2p[2] * p[2] + w2p[3];
		const float cy = w2p[4] * p[0] + w2p[5] * p[1] + w2p[6] * p[2] + w2p[7];
		const float cw = w2p[12] * p[0] + w2p[13] * p[1] + w2p[14] * p[2] + w2p[15];
		if (cw <= 1e-4f)
			return;
		const float x = cx / cw, y = cy / cw;
		minX = x < minX ? x : minX;
		maxX = x > maxX ? x : maxX;
		minY = y < minY ? y : minY;
		maxY = y > maxY ? y : maxY;
	}
	const float sx = (maxX - minX) * 0.5f, sy = (maxY - minY) * 0.5f;
	if (sx < 1e-5f || sy < 1e-5f)
		return;
	const float ox = (maxX + minX) * 0.5f, oy = (maxY + minY) * 0.5f;

	float* const v2p = reinterpret_cast<float*>(pView + kSetupViewToProj);
	for (int j = 0; j < 4; j++)
	{
		v2p[0 + j] = (v2p[0 + j] - ox * v2p[12 + j]) / sx;
		v2p[4 + j] = (v2p[4 + j] - oy * v2p[12 + j]) / sy;
	}
	float out[16];
	Multiply4x4(v2p, reinterpret_cast<const float*>(pView + kSetupWorldToView), out);
	memcpy(pView + kSetupWorldToProj, out, sizeof(out));
}

void ApplySeed(uint8_t* const pView, const Request_t& req)
{
	if (!req.bHasVisStart)
		return;
	memcpy(pView + kSetupOrigin, req.visStart, 3 * sizeof(float));
	memcpy(pView + kSetupSeedOrigin, req.visStart, 3 * sizeof(float));
}

void WriteHistory(Slot_t& slot, uint8_t* const pView)
{
	if (slot.bHistoryValid)
	{
		memcpy(pView + kSetupWorldToViewPrev, slot.prevWorldToView, sizeof(slot.prevWorldToView));
		memcpy(pView + kSetupViewToProjPrev, slot.prevViewToProj, sizeof(slot.prevViewToProj));
		memcpy(pView + kSetupOriginPrev, slot.prevOrigin, sizeof(slot.prevOrigin));
	}
	else
	{
		memcpy(pView + kSetupWorldToViewPrev, pView + kSetupWorldToView, 16 * sizeof(float));
		memcpy(pView + kSetupViewToProjPrev, pView + kSetupViewToProj, 16 * sizeof(float));
		memcpy(pView + kSetupOriginPrev, pView + kSetupOrigin, 4 * sizeof(float));
	}
	memcpy(slot.prevWorldToView, pView + kSetupWorldToView, sizeof(slot.prevWorldToView));
	memcpy(slot.prevViewToProj, pView + kSetupViewToProj, sizeof(slot.prevViewToProj));
	memcpy(slot.prevOrigin, pView + kSetupOrigin, sizeof(slot.prevOrigin));
}

bool SlotLive(const int nSlot)
{
	const Request_t& req = s_requests[nSlot];
	return req.bEverRequested && s_nFrame - req.nRequestFrame < kRequestLifetimeFrames;
}

void FreeTarget(const int nSlot)
{
	Slot_t& slot = s_slots[nSlot];
	if (!slot.pTarget)
		return;
	for (int i = 0; i < s_nReleaseCallbacks; i++)
		s_apfnReleaseCallbacks[i](nSlot);
	reinterpret_cast<RemoveRenderTarget_t>(ImageAddress(kRvaRemoveRenderTarget))(slot.pTarget);
	slot.pTarget = 0;
	slot.nTargetWidth = 0;
	slot.nTargetHeight = 0;
	slot.nDrawnFrame = 0;
}

// The slot's target matches the main view's render rect; created on first use or
// recreated when that rect changes size.
bool EnsureTarget(Slot_t& slot, const int nSlot, const uintptr_t pMainView)
{
	const int nWidth = *reinterpret_cast<const int*>(pMainView + kSetupRect + 8);
	const int nHeight = *reinterpret_cast<const int*>(pMainView + kSetupRect + 12);
	if (nWidth <= 0 || nHeight <= 0)
		return false;
	if (slot.pTarget && slot.nTargetWidth == nWidth && slot.nTargetHeight == nHeight)
		return true;
	FreeTarget(nSlot);

	const uintptr_t pDevice = *reinterpret_cast<const uintptr_t*>(ImageAddress(kRvaDevice));
	if (!pDevice)
		return false;
	const int nFormat = CallVirtual<int>(pDevice, kDeviceBufferFormat);
	char szName[32];
	snprintf(szName, sizeof(szName), "_rt_SceneView%d", nSlot);
	slot.pTarget = v_CreateRenderTarget(szName, nWidth, nHeight, kTargetSizeAbsolute, nFormat, kTargetType,
		kTargetFlags, kTargetUnk);
	if (!slot.pTarget)
	{
		S30Log("[SCENEVIEW] slot %d target %dx%d not created\n", nSlot, nWidth, nHeight);
		return false;
	}
	slot.nTargetWidth = nWidth;
	slot.nTargetHeight = nHeight;
	return true;
}

bool SetupSlot(const uintptr_t pViewRender, const int nSlot)
{
	Slot_t& slot = s_slots[nSlot];
	const uintptr_t pMainView = pViewRender + kBundleMainView;
	if (s_nFrame - slot.nSetupFrame > kRequestLifetimeFrames)
		slot.bHistoryValid = false;
	if (!slot.pView)
	{
		slot.pView = static_cast<uint8_t*>(calloc(1, kViewSize));
		if (!slot.pView)
			return false;
	}
	if (!EnsureTarget(slot, nSlot, pMainView))
		return false;

	const Request_t& req = s_requests[nSlot];
	uint8_t* const pView = slot.pView;
	const float flTanX = req.bFitRect ? req.flTanHalfFovX : *reinterpret_cast<const float*>(pMainView + kSetupTanFovX);
	v_BuildSetup(reinterpret_cast<uintptr_t>(pView), 0, reinterpret_cast<const int*>(req.origin),
		reinterpret_cast<uintptr_t>(req.angles), flTanX, *reinterpret_cast<const int*>(pMainView + kSetupZNear),
		*reinterpret_cast<const int*>(pMainView + kSetupZFar), pMainView + kSetupRect);
	ApplyClip(pView, req);
	if (req.bFitRect && req.bHasRect)
		FitRect(pView, req);
	ApplySeed(pView, req);
	WriteHistory(slot, pView);

	const uintptr_t pDevice = *reinterpret_cast<const uintptr_t*>(ImageAddress(kRvaDevice));
	const uintptr_t pConfig = CallVirtual<uintptr_t>(pDevice, kDeviceRendererConfig);
	pView[kViewTsaa] = pConfig && *reinterpret_cast<const uint8_t*>(pConfig + 64) == kRendererTsaaMode ? 1 : 0;
	*reinterpret_cast<uintptr_t*>(pView + kViewSkySetup) =
		*reinterpret_cast<const uint8_t*>(pViewRender + kBundleSkyGate) ? pViewRender + kBundleSkySetup : 0;
	*reinterpret_cast<uintptr_t*>(pView + kViewCamera) = 0;
	*reinterpret_cast<uint32_t*>(pView + kViewPvsJob) =
		v_StartRenderLists(reinterpret_cast<uintptr_t>(pView), reinterpret_cast<uintptr_t>(pView));

	slot.nSetupFrame = s_nFrame;
	slot.bHistoryValid = true;
	return true;
}

void SetupAll(const uintptr_t pViewRender)
{
	if (!Enabled())
		return;
	for (int i = 0; i < S30SCENEVIEW_MAX_SLOTS; i++)
	{
		if (SlotLive(i))
			SetupSlot(pViewRender, i);
	}
}

void DrawOne(const uintptr_t pViewRender, const uintptr_t pDevice, const uintptr_t pContext, const int nSlot)
{
	Slot_t& slot = s_slots[nSlot];
	uint8_t* const pView = slot.pView;
	const uintptr_t pView64 = reinterpret_cast<uintptr_t>(pView);

	memcpy(reinterpret_cast<void*>(ImageAddress(kRvaViewMatrixCopy)), pView + kSetupWorldToProj, 64);
	CallVirtual<void>(pContext, kContextViewBegin);
	if (*reinterpret_cast<const uint16_t*>(ImageAddress(kRvaLightsGate)) != 0 && !s_bLightsWarned)
	{
		s_bLightsWarned = true;
		S30Log("[SCENEVIEW] monitor light lists are active; scene views draw without them\n");
	}
	const uintptr_t pState = CallVirtual<uintptr_t>(pDevice, kDeviceStateObject, static_cast<uintptr_t>(64));
	CallVirtual<void>(pContext, kContextViewState, pState, static_cast<uintptr_t>(0));
	if (pView[kViewTsaa])
	{
		v_ApplyJitter(pView64);
		v_ApplyJitter(pView64 + kViewSkyOffset);
	}
	v_InitSubsystems(pView64);

	CallVirtual<void>(pContext, kContextSetRenderTarget, slot.pTarget);
	v_DrawScene(pViewRender, pView64, pView64, *reinterpret_cast<const uint32_t*>(pView + kViewPvsJob), 0, 0, 1);
	slot.nDrawnFrame = s_nFrame;
	if (!slot.bLoggedDraw)
	{
		slot.bLoggedDraw = true;
		S30Log("[SCENEVIEW] slot %d first draw into %dx%d target 0x%llX\n", nSlot, slot.nTargetWidth,
			slot.nTargetHeight, static_cast<unsigned long long>(slot.pTarget));
	}
}

// Test view for slot 0: the main camera's origin, looking down +X.
void RequestTestView(const uintptr_t pViewRender)
{
	if (!s_pflTest || *s_pflTest < 0.5f)
		return;
	const uintptr_t pMainView = pViewRender + kBundleMainView;
	const float* const pOrigin = reinterpret_cast<const float*>(pMainView + kSetupOrigin);
	const float angles[3] = { 0.0f, 0.0f, 0.0f };
	S30SceneView_Request(0, pOrigin, angles, *reinterpret_cast<const float*>(pMainView + kSetupTanFovX), nullptr,
		nullptr, false);
}

void DrawAll(const uintptr_t pViewRender)
{
	if (!Enabled())
		return;
	bool bAny = false;
	for (int i = 0; i < S30SCENEVIEW_MAX_SLOTS; i++)
	{
		const Slot_t& slot = s_slots[i];
		if (slot.pTarget && slot.nSetupFrame == s_nFrame)
			bAny = true;
	}
	if (!bAny)
		return;

	const uintptr_t pDevice = *reinterpret_cast<const uintptr_t*>(ImageAddress(kRvaDevice));
	if (!pDevice)
		return;
	const uintptr_t pContext = CallVirtual<uintptr_t>(pDevice, kDeviceContext);
	if (!pContext)
		return;

	const uintptr_t pSavedTarget = CallVirtual<uintptr_t>(pContext, kContextGetRenderTarget);
	uint8_t savedPassState[kBundlePassStateSize];
	memcpy(savedPassState, reinterpret_cast<const void*>(pViewRender + kBundlePassState), sizeof(savedPassState));

	reinterpret_cast<MonitorPass_t>(ImageAddress(kRvaBeginMonitorPass))();
	for (int i = 0; i < S30SCENEVIEW_MAX_SLOTS; i++)
	{
		const Slot_t& slot = s_slots[i];
		if (slot.pTarget && slot.nSetupFrame == s_nFrame)
			DrawOne(pViewRender, pDevice, pContext, i);
	}
	reinterpret_cast<MonitorPass_t>(ImageAddress(kRvaEndMonitorPass))();

	CallVirtual<void>(pContext, kContextSetRenderTarget, pSavedTarget);
	memcpy(reinterpret_cast<void*>(pViewRender + kBundlePassState), savedPassState, sizeof(savedPassState));
	CallVirtual<void>(pContext, kContextRelease);
}

int64_t h_SetupMonitors(const uintptr_t pViewRender, const uintptr_t pViewBundle)
{
	const int64_t nResult = v_SetupMonitors(pViewRender, pViewBundle);
	++s_nFrame;
	s_pViewRenderLast = pViewRender;
	RequestTestView(pViewRender);
	for (int i = 0; i < s_nRequestProviders; ++i)
		s_apfnRequestProviders[i]();
	SetupAll(pViewRender);
	return nResult;
}

int64_t h_DrawMonitors(const uintptr_t pViewRender, const uintptr_t pMonitors, const int nMonitors)
{
	int64_t nResult = 0;
	if (nMonitors > 0 && RetailMonitorsEnabled())
		nResult = v_DrawMonitors(pViewRender, pMonitors, nMonitors);
	DrawAll(pViewRender);
	return nResult;
}

// Turns the draw gate's two conditional jumps into nops, so the caller always reaches
// the draw hook (which runs the stock call under the same conditions).
bool PatchDrawGate(uint8_t* const pGate)
{
	const ptrdiff_t kJumps[2] = { 10, 23 };
	for (const ptrdiff_t nOff : kJumps)
	{
		if (pGate[nOff] != 0x74)
			return false;
	}
	for (const ptrdiff_t nOff : kJumps)
	{
		DWORD nOld = 0;
		if (!VirtualProtect(pGate + nOff, 2, PAGE_EXECUTE_READWRITE, &nOld))
			return false;
		pGate[nOff] = 0x90;
		pGate[nOff + 1] = 0x90;
		VirtualProtect(pGate + nOff, 2, nOld, &nOld);
	}
	FlushInstructionCache(GetCurrentProcess(), pGate, 32);
	return true;
}

const char* const kPatternSetupMonitors =
	"48 8B C4 48 89 58 08 48 89 70 10 48 89 78 18 55 41 54 41 55 41 56 41 57 48 81 EC 10 03 00 00 0F 29 70 C8 0F 29 78 B8";
const char* const kPatternDrawMonitors =
	"48 89 5C 24 08 48 89 6C 24 10 48 89 74 24 18 57 41 54 41 55 41 56 41 57 48 83 EC 60 44 0F B6 25 ?? ?? ?? ?? 48 8D 2D";
const char* const kPatternDrawScene =
	"4C 89 44 24 18 48 89 4C 24 08 53 55 56 57 41 54 41 55 41 56 41 57 48 81 EC 38 01 00 00 48 8B 0D";
const char* const kPatternBuildSetup =
	"48 89 5C 24 08 48 89 6C 24 10 48 89 74 24 18 57 41 54 41 55 41 56 41 57 48 83 EC 20 "
	"F3 41 0F 10 48 08 48 8D 51 10 F3 41 0F 10 40 04 4D 8B D1";
const char* const kPatternStartRenderLists =
	"48 89 5C 24 08 48 89 6C 24 10 48 89 74 24 18 48 89 7C 24 20 41 56 48 83 EC 60 48 8B B1 40 B1 02 00";
const char* const kPatternApplyJitter =
	"40 53 48 83 EC 20 48 63 91 AC 01 00 00 4C 8D 89 98 00 00 00";
const char* const kPatternInitSubsystems =
	"40 53 48 83 EC 20 83 B9 D0 01 00 00 00 48 8B D9 75 3F 80 3D ?? ?? ?? ?? 00";
const char* const kPatternCreateRenderTarget =
	"48 89 5C 24 10 48 89 6C 24 18 56 57 41 56 48 83 EC 50 41 8B F1 41 8B E8 44 8B F2 48 8B F9 48 85 C9 74";
const char* const kPatternDrawGate =
	"45 8B 85 B4 01 00 00 45 85 C0 74 1C 48 8B 05 ?? ?? ?? ?? 83 78 5C 00 74 0F 49 8D";

uint8_t* ResolveUnique(const char* const pszName, const char* const pszPattern)
{
	int nMatches = 0;
	uint8_t* const pFunc = S30Pattern_FindUnique(pszPattern, &nMatches);
	if (!pFunc)
		S30Log("[SCENEVIEW] %s unresolved (%d matches)\n", pszName, nMatches);
	return pFunc;
}

} // namespace

bool S30SceneView_Install(void)
{
	uint8_t* const pSetup = ResolveUnique("SetupMonitors", kPatternSetupMonitors);
	uint8_t* const pDraw = ResolveUnique("DrawMonitors", kPatternDrawMonitors);
	uint8_t* const pScene = ResolveUnique("DrawScene", kPatternDrawScene);
	uint8_t* const pBuild = ResolveUnique("BuildSetup", kPatternBuildSetup);
	uint8_t* const pStart = ResolveUnique("StartRenderLists", kPatternStartRenderLists);
	uint8_t* const pJitter = ResolveUnique("ApplyJitter", kPatternApplyJitter);
	uint8_t* const pInit = ResolveUnique("InitSubsystems", kPatternInitSubsystems);
	uint8_t* const pCreate = ResolveUnique("CreateRenderTarget", kPatternCreateRenderTarget);
	uint8_t* const pGate = ResolveUnique("DrawGate", kPatternDrawGate);
	if (!pSetup || !pDraw || !pScene || !pBuild || !pStart || !pJitter || !pInit || !pCreate || !pGate)
	{
		S30Log("[SCENEVIEW] scene views off: an anchor did not resolve\n");
		return false;
	}

	v_SetupMonitors = reinterpret_cast<SetupMonitors_t>(pSetup);
	v_DrawMonitors = reinterpret_cast<DrawMonitors_t>(pDraw);
	v_DrawScene = reinterpret_cast<DrawScene_t>(pScene);
	v_BuildSetup = reinterpret_cast<BuildSetup_t>(pBuild);
	v_StartRenderLists = reinterpret_cast<StartRenderLists_t>(pStart);
	v_ApplyJitter = reinterpret_cast<ApplyJitter_t>(pJitter);
	v_InitSubsystems = reinterpret_cast<InitSubsystems_t>(pInit);
	v_CreateRenderTarget = reinterpret_cast<CreateRenderTarget_t>(pCreate);

	DetourTransactionBegin();
	DetourUpdateThread(GetCurrentThread());
	DetourAttach(&reinterpret_cast<PVOID&>(v_SetupMonitors), h_SetupMonitors);
	DetourAttach(&reinterpret_cast<PVOID&>(v_DrawMonitors), h_DrawMonitors);
	const LONG nError = DetourTransactionCommit();
	if (nError != NO_ERROR)
	{
		S30Log("[SCENEVIEW] monitor hooks FAILED\n");
		return false;
	}

	const bool bGate = PatchDrawGate(pGate);
	S30Log("[SCENEVIEW] hooks on SetupMonitors 0x%llX DrawMonitors 0x%llX, draw gate %s\n",
		static_cast<unsigned long long>(S30Pattern_Rva(pSetup)), static_cast<unsigned long long>(S30Pattern_Rva(pDraw)),
		bGate ? "patched" : "NOT patched (scene views skip zero-monitor frames)");
	return true;
}

void S30SceneView_RegisterConVars(void)
{
	if (!S30ConCommand_RegisterConVarEx("sceneview_enable", "0",
		"Renders scene views into the slot targets used by portal surfaces.",
		S30_FCVAR_DEVELOPMENTONLY, true, 0.0f, true, 1.0f))
	{
		S30Log("[SCENEVIEW] sceneview_enable not registered\n");
		return;
	}
	s_pflEnable = S30ConCommand_GetFloatSlot("sceneview_enable");
	if (!S30ConCommand_RegisterConVarEx("sceneview_test", "0",
		"Requests scene view slot 0 from the main camera origin each frame (development check).",
		S30_FCVAR_DEVELOPMENTONLY, true, 0.0f, true, 1.0f))
	{
		S30Log("[SCENEVIEW] sceneview_test not registered\n");
		return;
	}
	s_pflTest = S30ConCommand_GetFloatSlot("sceneview_test");
}

bool S30SceneView_AddRequestProvider(const S30SceneViewRequestProvider_t fn)
{
	if (!fn || s_nRequestProviders >= kMaxRequestProviders)
		return false;
	s_apfnRequestProviders[s_nRequestProviders++] = fn;
	return true;
}

void S30SceneView_OnClientVmStart(void)
{
	for (int i = 0; i < S30SCENEVIEW_MAX_SLOTS; i++)
	{
		FreeTarget(i);
		s_slots[i].bHistoryValid = false;
	}
}

bool S30SceneView_AddReleaseCallback(const S30SceneViewReleaseFn_t fn)
{
	if (!fn || s_nReleaseCallbacks >= kMaxReleaseCallbacks)
		return false;
	s_apfnReleaseCallbacks[s_nReleaseCallbacks++] = fn;
	return true;
}

bool S30SceneView_Request(const int nSlot, const float* const pOrigin, const float* const pAngles,
	const float flTanHalfFovX, const float* const pClipPlane, const float (*const pPortalRect)[3], const bool bFitRect)
{
	if (nSlot < 0 || nSlot >= S30SCENEVIEW_MAX_SLOTS || !pOrigin || !pAngles)
		return false;
	if (!Finite(pOrigin, 3) || !Finite(pAngles, 3) || !std::isfinite(flTanHalfFovX)
		|| flTanHalfFovX <= 0.0f || flTanHalfFovX > 4.0f)
		return false;
	if (pClipPlane && !Finite(pClipPlane, 4))
		return false;

	int nActive = 0;
	for (int i = 0; i < S30SCENEVIEW_MAX_SLOTS; i++)
	{
		if (i != nSlot && SlotLive(i))
			nActive++;
	}
	if (nActive >= kSceneViewMaxActive)
		return false;

	Request_t& req = s_requests[nSlot];
	req.nRequestFrame = s_nFrame;
	req.bEverRequested = true;
	memcpy(req.origin, pOrigin, sizeof(req.origin));
	memcpy(req.angles, pAngles, sizeof(req.angles));
	req.flTanHalfFovX = flTanHalfFovX;
	req.bHasClip = pClipPlane != nullptr;
	if (pClipPlane)
		memcpy(req.clipPlane, pClipPlane, sizeof(req.clipPlane));
	req.bHasRect = pPortalRect != nullptr;
	req.bFitRect = bFitRect && pPortalRect != nullptr;
	if (pPortalRect)
		memcpy(req.rect, pPortalRect, sizeof(req.rect));

	req.bHasVisStart = false;
	if (req.bHasRect)
	{
		const float e0[3] = { req.rect[1][0] - req.rect[0][0], req.rect[1][1] - req.rect[0][1], req.rect[1][2] - req.rect[0][2] };
		const float e1[3] = { req.rect[3][0] - req.rect[0][0], req.rect[3][1] - req.rect[0][1], req.rect[3][2] - req.rect[0][2] };
		const float n[3] = { e0[1] * e1[2] - e0[2] * e1[1], e0[2] * e1[0] - e0[0] * e1[2], e0[0] * e1[1] - e0[1] * e1[0] };
		const float len = sqrtf(n[0] * n[0] + n[1] * n[1] + n[2] * n[2]);
		if (len > 1e-6f)
		{
			for (int k = 0; k < 3; k++)
				req.visStart[k] = (req.rect[0][k] + req.rect[1][k] + req.rect[2][k] + req.rect[3][k]) * 0.25f + n[k] / len;
			req.bHasVisStart = true;
		}
	}
	else
	{
		float fwd[3];
		ForwardFromAngles(pAngles, fwd);
		for (int k = 0; k < 3; k++)
			req.visStart[k] = pOrigin[k] + fwd[k];
		req.bHasVisStart = true;
	}
	return true;
}

uintptr_t S30SceneView_SlotTarget(const int nSlot)
{
	if (nSlot < 0 || nSlot >= S30SCENEVIEW_MAX_SLOTS)
		return 0;
	return s_slots[nSlot].nDrawnFrame ? s_slots[nSlot].pTarget : 0;
}

bool S30SceneView_MainCamera(float* const pOrigin, float* const pForward, float* const pUp,
	float* const pTanHalfFovX, int* const pWidth, int* const pHeight)
{
	if (!s_pViewRenderLast || !pOrigin || !pForward || !pUp || !pTanHalfFovX || !pWidth || !pHeight)
		return false;
	const uintptr_t pMainView = s_pViewRenderLast + kBundleMainView;
	memcpy(pOrigin, reinterpret_cast<const void*>(pMainView + kSetupOrigin), 3 * sizeof(float));
	memcpy(pForward, reinterpret_cast<const void*>(pMainView + kSetupBasisForward), 3 * sizeof(float));
	memcpy(pUp, reinterpret_cast<const void*>(pMainView + kSetupBasisUp), 3 * sizeof(float));
	*pTanHalfFovX = *reinterpret_cast<const float*>(pMainView + kSetupTanFovX);
	*pWidth = *reinterpret_cast<const int*>(pMainView + kSetupRect + 8);
	*pHeight = *reinterpret_cast<const int*>(pMainView + kSetupRect + 12);
	return *pWidth > 0 && *pHeight > 0;
}

bool S30SceneView_MainView(float* const pOrigin, int* const pWidth, int* const pHeight)
{
	if (!s_pViewRenderLast || !pOrigin || !pWidth || !pHeight)
		return false;
	const uintptr_t pMainView = s_pViewRenderLast + kBundleMainView;
	memcpy(pOrigin, reinterpret_cast<const void*>(pMainView + kSetupOrigin), 3 * sizeof(float));
	*pWidth = *reinterpret_cast<const int*>(pMainView + kSetupRect + 8);
	*pHeight = *reinterpret_cast<const int*>(pMainView + kSetupRect + 12);
	return *pWidth > 0 && *pHeight > 0;
}
