//=============================================================================//
//
// Purpose: demo camera on the S30 client. Slots 8 and 9 of the view class's
// primary vtable are swapped for getters that return this module's origin and
// angles, but only for the main view and only while a demo camera mode is on.
//
//=============================================================================//
#include <windows.h>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <vector>
#include "bridge_usercmd.h"
#include "classvar.h"
#include "concommand.h"
#include "demo_play.h"
#include "demo_view.h"
#include "s30_entity.h"
#include "s30_image.h"
#include "s30_log.h"

namespace
{

// The view class's primary vtable and the head of the view list; the list is
// walked in the order the main setup builds it.
constexpr uintptr_t kRvaViewVtable = 0x18AB778;
constexpr uintptr_t kRvaViewListHead = 0xC4A61A8;
// Targets of vtable slots 8 (origin) and 9 (angles).
constexpr uintptr_t kRvaGetOrigin = 0x80B840;
constexpr uintptr_t kRvaGetAngles = 0x80B860;
constexpr int kSlotOrigin = 8;
constexpr int kSlotAngles = 9;

constexpr size_t kViewNext = 0x970;
constexpr size_t kViewLive = 0xA11;
constexpr size_t kViewEntity = 0xA14;
constexpr size_t kViewFlags = 0x88;
constexpr size_t kViewHandle = 0x138;
constexpr size_t kViewAngles = 0x154;
constexpr size_t kViewOrigin = 0x16C;
constexpr size_t kViewFov = 0x9D0;
constexpr uint32_t kViewFlagRecompute = 0x800;
constexpr int kMaxViewList = 8;
constexpr int kMaxEntityIndex = 8192;

constexpr float kFovMin = 10.0f;
constexpr float kFovMax = 150.0f;
constexpr float kDofRangeDefault = 150.0f;
constexpr float kSpeedDefault = 800.0f;
constexpr float kSpeedMin = 10.0f;
constexpr float kSpeedMax = 5000.0f;
constexpr float kChaseDist = 110.0f;
constexpr float kChaseHeight = 20.0f;
constexpr float kPi = 3.14159265358979323846f;

constexpr const char* kSpeedVar = "demo_freecam_speed";
constexpr int kDofVars = 5;
const char* const kDofNames[kDofVars] =
{
	"dof_overrideParams", "dof_nearDepthStart", "dof_nearDepthEnd", "dof_farDepthStart", "dof_farDepthEnd",
};

using ViewGetter_t = uintptr_t (*)(uintptr_t pView);

ViewGetter_t s_pfnOrigOrigin = nullptr;
ViewGetter_t s_pfnOrigAngles = nullptr;
bool s_bInstalled = false;
float* s_pflSpeed = nullptr;

// Main thread state, except the reset flag which the demo thread may raise.
int s_nMode = S30_DEMO_CAM_FIRST;
std::atomic<bool> s_bOverride{ false };
std::atomic<bool> s_bReset{ false };
bool s_bPoseFresh = false;
uintptr_t s_pView = 0;
double s_flLastSec = 0.0;
float s_outOrigin[3] = {};
float s_outAngles[3] = {};
float s_freeOrigin[3] = {};
float s_freeAngles[3] = {};
float s_cmdAngles[3] = {};
bool s_bCmdSeen = false;

bool s_bFovOwned = false;
bool s_bFovHeldWarned = false;
float s_flFovStock = 0.0f;
float s_flFovSet = 0.0f;
bool s_bDofOwned = false;
bool s_bDofMissingWarned = false;
float s_flDofStock[kDofVars] = {};
bool s_bHandleOwned = false;
uint32_t s_nHandleStock = 0xFFFFFFFFu;
int s_nViewIndex = -1;
bool s_bPovWarned = false;
std::vector<S30CamPathKey_t> s_path;
std::atomic<bool> s_bPathPlaying{ false };

float Clampf(const float v, const float lo, const float hi)
{
	return v < lo ? lo : (v > hi ? hi : v);
}

float WrapYaw(const float v)
{
	float r = fmodf(v + 180.0f, 360.0f);
	if (r < 0.0f)
		r += 360.0f;
	return r - 180.0f;
}

double NowSec(void)
{
	LARGE_INTEGER nNow = {}, nFreq = {};
	QueryPerformanceCounter(&nNow);
	QueryPerformanceFrequency(&nFreq);
	return static_cast<double>(nNow.QuadPart) / static_cast<double>(nFreq.QuadPart);
}

// Forward and right for the angles' pitch and yaw, degrees, roll ignored.
void AngleVectors(const float* const pAng, float* const pFwd, float* const pRight)
{
	const float flRad = kPi / 180.0f;
	const float sp = sinf(pAng[0] * flRad), cp = cosf(pAng[0] * flRad);
	const float sy = sinf(pAng[1] * flRad), cy = cosf(pAng[1] * flRad);
	pFwd[0] = cp * cy;
	pFwd[1] = cp * sy;
	pFwd[2] = -sp;
	pRight[0] = sy;
	pRight[1] = -cy;
	pRight[2] = 0.0f;
}

uintptr_t ViewListHead(void)
{
	return *reinterpret_cast<const uintptr_t*>(S30Image_Base() + kRvaViewListHead);
}

// The local view is the first live view in the list, the one the main setup
// builds first.
uintptr_t MainView(void)
{
	uintptr_t p = ViewListHead();
	for (int i = 0; p && i < kMaxViewList; ++i)
	{
		if (*reinterpret_cast<const uint8_t*>(p + kViewLive) && *reinterpret_cast<const int32_t*>(p + kViewEntity) != -1)
			return p;
		p = *reinterpret_cast<const uintptr_t*>(p + kViewNext);
	}
	return 0;
}

float* ViewFloat(const uintptr_t pView, const size_t nOff)
{
	return reinterpret_cast<float*>(pView + nOff);
}

void SetViewHandle(const uintptr_t pView, const uint32_t nHandle)
{
	*reinterpret_cast<uint32_t*>(pView + kViewHandle) = nHandle;
	*reinterpret_cast<uint32_t*>(pView + kViewFlags) |= kViewFlagRecompute;
}

void ReleaseFov(const uintptr_t pView)
{
	if (!s_bFovOwned)
		return;
	if (pView && pView == s_pView)
		*ViewFloat(pView, kViewFov) = s_flFovStock;
	s_bFovOwned = false;
	s_bFovHeldWarned = false;
}

void ApplyFov(const uintptr_t pView, const float flFov)
{
	if (!(flFov >= kFovMin))
	{
		ReleaseFov(pView);
		return;
	}
	float* const pField = ViewFloat(pView, kViewFov);
	if (s_bFovOwned && *pField != s_flFovSet && !s_bFovHeldWarned)
	{
		s_bFovHeldWarned = true;
		S30Log("[DEMOCAM] the engine rewrote the view fov between frames; the demo fov is not held\n");
	}
	if (!s_bFovOwned)
	{
		s_flFovStock = *pField;
		s_bFovOwned = true;
	}
	s_flFovSet = Clampf(flFov, kFovMin, kFovMax);
	*pField = s_flFovSet;
}

void ReleaseDof(void)
{
	if (!s_bDofOwned)
		return;
	s_bDofOwned = false;
	for (int i = 0; i < kDofVars; ++i)
	{
		if (float* const pVar = S30ConCommand_GetFloatSlot(kDofNames[i]))
			*pVar = s_flDofStock[i];
	}
}

// Sharp across the focus distance +- half the range, blurred one more range beyond.
void ApplyDof(const float flFocus, const float flRange)
{
	if (!(flFocus >= 1.0f))
	{
		ReleaseDof();
		return;
	}
	float* pVars[kDofVars] = {};
	for (int i = 0; i < kDofVars; ++i)
	{
		pVars[i] = S30ConCommand_GetFloatSlot(kDofNames[i]);
		if (!pVars[i])
		{
			if (!s_bDofMissingWarned)
			{
				s_bDofMissingWarned = true;
				S30Log("[DEMOCAM] depth of field convars not found; the focus is not applied\n");
			}
			return;
		}
	}
	if (!s_bDofOwned)
	{
		for (int i = 0; i < kDofVars; ++i)
			s_flDofStock[i] = *pVars[i];
		s_bDofOwned = true;
	}
	const float flHalf = flRange * 0.5f;
	*pVars[0] = 1.0f;
	*pVars[1] = fmaxf(0.0f, flFocus - flHalf - flRange);
	*pVars[2] = fmaxf(0.0f, flFocus - flHalf);
	*pVars[3] = flFocus + flHalf;
	*pVars[4] = flFocus + flHalf + flRange;
}

float FreeSpeed(void)
{
	return s_pflSpeed ? Clampf(*s_pflSpeed, kSpeedMin, kSpeedMax) : kSpeedDefault;
}

void SeedFree(const uintptr_t pView)
{
	for (int i = 0; i < 3; ++i)
	{
		s_freeOrigin[i] = *ViewFloat(pView, kViewOrigin + sizeof(float) * i);
		s_freeAngles[i] = *ViewFloat(pView, kViewAngles + sizeof(float) * i);
	}
	s_bCmdSeen = S30Usercmd_RecentViewAngles(s_cmdAngles);
}

// Mouse look is the newest command's view angle change; movement is the newest
// command's move, clamped to a unit stick on each axis.
void IntegrateFree(const float flDt)
{
	float cmd[3] = {};
	if (S30Usercmd_RecentViewAngles(cmd))
	{
		if (s_bCmdSeen)
		{
			s_freeAngles[0] = Clampf(s_freeAngles[0] + (cmd[0] - s_cmdAngles[0]), -89.0f, 89.0f);
			s_freeAngles[1] = WrapYaw(s_freeAngles[1] + WrapYaw(cmd[1] - s_cmdAngles[1]));
		}
		s_cmdAngles[0] = cmd[0];
		s_cmdAngles[1] = cmd[1];
		s_cmdAngles[2] = cmd[2];
		s_bCmdSeen = true;
	}
	float mv[3] = {};
	if (flDt <= 0.0f || !S30Usercmd_RecentMove(mv))
		return;
	float fwd[3], right[3];
	AngleVectors(s_freeAngles, fwd, right);
	const float flStep = FreeSpeed() * flDt;
	const float f = Clampf(mv[0], -1.0f, 1.0f);
	const float s = Clampf(mv[1], -1.0f, 1.0f);
	const float u = Clampf(mv[2], -1.0f, 1.0f);
	for (int i = 0; i < 3; ++i)
		s_freeOrigin[i] += (fwd[i] * f + right[i] * s) * flStep;
	s_freeOrigin[2] += u * flStep;
}

// The pose at replay time flT, interpolated between the path's keys; the ends hold.
void EvalPath(const float flT, S30CamPathKey_t& out)
{
	if (flT <= s_path.front().flTime)
	{
		out = s_path.front();
		return;
	}
	if (flT >= s_path.back().flTime)
	{
		out = s_path.back();
		return;
	}
	const auto hi = std::upper_bound(s_path.begin(), s_path.end(), flT,
		[](const float v, const S30CamPathKey_t& key) { return v < key.flTime; });
	const S30CamPathKey_t& a = *(hi - 1);
	const S30CamPathKey_t& b = *hi;
	const float flSpan = b.flTime - a.flTime;
	const float f = flSpan > 0.0f ? (flT - a.flTime) / flSpan : 1.0f;
	out.flTime = flT;
	for (int i = 0; i < 3; ++i)
		out.pos[i] = a.pos[i] + (b.pos[i] - a.pos[i]) * f;
	out.flPitch = a.flPitch + (b.flPitch - a.flPitch) * f;
	out.flYaw = a.flYaw + WrapYaw(b.flYaw - a.flYaw) * f;
	out.flRoll = a.flRoll + (b.flRoll - a.flRoll) * f;
	out.flFov = a.flFov + (b.flFov - a.flFov) * f;
	out.flFocus = a.flFocus + (b.flFocus - a.flFocus) * f;
}

void ResetAll(void)
{
	const uintptr_t pValid = (s_pView && MainView() == s_pView) ? s_pView : 0;
	ReleaseFov(pValid);
	ReleaseDof();
	if (s_bHandleOwned && pValid)
		SetViewHandle(pValid, s_nHandleStock);
	s_bHandleOwned = false;
	s_nViewIndex = -1;
	s_nMode = S30_DEMO_CAM_FIRST;
	s_bOverride.store(false);
	s_bPathPlaying.store(false);
	s_bPoseFresh = false;
	s_bCmdSeen = false;
	s_pView = 0;
}

void ProcessReset(void)
{
	if (s_bReset.exchange(false))
		ResetAll();
}

// Writes s_outOrigin / s_outAngles for the main view from the active mode.
void Refresh(const uintptr_t pView)
{
	s_pView = pView;
	const double flNow = NowSec();
	const float flDt = s_flLastSec > 0.0 ? Clampf(static_cast<float>(flNow - s_flLastSec), 0.0f, 0.1f) : 0.0f;
	s_flLastSec = flNow;

	float pos[3] = {}, ang[3] = {};
	float flRoll = S30DemoPlay_GetCamRoll();
	float flFov = S30DemoPlay_GetCamFov();
	float flFocus = S30DemoPlay_GetCamDof();
	if (s_bPathPlaying.load() && !s_path.empty())
	{
		S30CamPathKey_t p = {};
		EvalPath(S30DemoPlay_GetTime(), p);
		pos[0] = p.pos[0];
		pos[1] = p.pos[1];
		pos[2] = p.pos[2];
		ang[0] = p.flPitch;
		ang[1] = p.flYaw;
		ang[2] = p.flRoll;
		flRoll = p.flRoll;
		flFov = p.flFov;
		flFocus = p.flFocus;
		for (int i = 0; i < 3; ++i)
		{
			s_freeOrigin[i] = pos[i];
			s_freeAngles[i] = ang[i];
		}
	}
	else if (s_nMode == S30_DEMO_CAM_THIRD)
	{
		const float* const pBaseAng = ViewFloat(pView, kViewAngles);
		const float* const pBaseOrg = ViewFloat(pView, kViewOrigin);
		float fwd[3], right[3];
		AngleVectors(pBaseAng, fwd, right);
		for (int i = 0; i < 3; ++i)
		{
			pos[i] = pBaseOrg[i] - fwd[i] * kChaseDist;
			ang[i] = pBaseAng[i];
		}
		pos[2] += kChaseHeight;
	}
	else
	{
		IntegrateFree(flDt);
		for (int i = 0; i < 3; ++i)
		{
			pos[i] = s_freeOrigin[i];
			ang[i] = s_freeAngles[i];
		}
	}
	for (int i = 0; i < 3; ++i)
	{
		s_outOrigin[i] = pos[i];
		s_outAngles[i] = ang[i];
	}
	s_outAngles[2] = flRoll;
	ApplyFov(pView, flFov);
	const float flRange = S30DemoPlay_GetCamDofRange();
	ApplyDof(flFocus, flRange > 0.0f ? flRange : kDofRangeDefault);
}

uintptr_t Hook_ViewAngles(const uintptr_t pView)
{
	const uintptr_t pAngles = s_pfnOrigAngles(pView);
	ProcessReset();
	if (!s_bOverride.load() || pView != MainView())
	{
		s_bPoseFresh = false;
		return pAngles;
	}
	Refresh(pView);
	s_bPoseFresh = true;
	return reinterpret_cast<uintptr_t>(s_outAngles);
}

uintptr_t Hook_ViewOrigin(const uintptr_t pView)
{
	const uintptr_t pOrigin = s_pfnOrigOrigin(pView);
	ProcessReset();
	if (!s_bOverride.load() || pView != MainView())
	{
		s_bPoseFresh = false;
		return pOrigin;
	}
	if (!s_bPoseFresh)
		Refresh(pView);
	s_bPoseFresh = false;
	return reinterpret_cast<uintptr_t>(s_outOrigin);
}

void UpdateOverride(void)
{
	s_bOverride.store(s_nMode != S30_DEMO_CAM_FIRST || s_bPathPlaying.load());
}

}

bool S30DemoView_Install(void)
{
	if (s_bInstalled)
		return true;
	if (!S30Image_Get())
	{
		S30Log("[DEMOCAM] image not recognised; the demo camera is off\n");
		return false;
	}
	const uintptr_t nBase = S30Image_Base();
	uintptr_t* const pSlots = reinterpret_cast<uintptr_t*>(nBase + kRvaViewVtable);
	const uintptr_t nOrigin = nBase + kRvaGetOrigin;
	const uintptr_t nAngles = nBase + kRvaGetAngles;
	if (pSlots[kSlotOrigin] != nOrigin || pSlots[kSlotAngles] != nAngles)
	{
		S30Log("[DEMOCAM] view vtable slots 8/9 do not match; the demo camera is off\n");
		return false;
	}
	DWORD nOldProtect = 0;
	if (!VirtualProtect(&pSlots[kSlotOrigin], sizeof(uintptr_t) * 2, PAGE_READWRITE, &nOldProtect))
	{
		S30Log("[DEMOCAM] view vtable is not writable; the demo camera is off\n");
		return false;
	}
	s_pfnOrigOrigin = reinterpret_cast<ViewGetter_t>(nOrigin);
	s_pfnOrigAngles = reinterpret_cast<ViewGetter_t>(nAngles);
	pSlots[kSlotOrigin] = reinterpret_cast<uintptr_t>(&Hook_ViewOrigin);
	pSlots[kSlotAngles] = reinterpret_cast<uintptr_t>(&Hook_ViewAngles);
	DWORD nIgnored = 0;
	VirtualProtect(&pSlots[kSlotOrigin], sizeof(uintptr_t) * 2, nOldProtect, &nIgnored);
	s_bInstalled = true;
	S30Log("[DEMOCAM] view slots 8/9 swapped in the view class table\n");
	return true;
}

void S30DemoView_RegisterConVars(void)
{
	if (!S30ConCommand_RegisterConVarEx(kSpeedVar, "800",
		"Free camera speed in units per second.",
		S30_FCVAR_RELEASE | S30_FCVAR_CLIENTDLL, true, kSpeedMin, true, kSpeedMax))
	{
		S30Log("[DEMOCAM] %s not registered; the free camera uses %.0f\n", kSpeedVar, kSpeedDefault);
		return;
	}
	s_pflSpeed = S30ConCommand_GetFloatSlot(kSpeedVar);
}

void S30DemoView_OnDemoChange(void)
{
	s_bReset.store(true);
}

bool S30DemoView_SetCamera(const int nMode)
{
	ProcessReset();
	if (nMode < S30_DEMO_CAM_FIRST || nMode >= S30_DEMO_CAM_COUNT || !S30DemoPlay_IsActive())
		return false;
	const uintptr_t pView = MainView();
	if (nMode != S30_DEMO_CAM_FIRST && !pView)
		return false;
	if (nMode == S30_DEMO_CAM_FREE && s_nMode != S30_DEMO_CAM_FREE)
		SeedFree(pView);
	s_nMode = nMode;
	s_bPoseFresh = false;
	UpdateOverride();
	if (nMode == S30_DEMO_CAM_FIRST)
	{
		ReleaseFov(pView);
		ReleaseDof();
	}
	return true;
}

int S30DemoView_GetCamera(void)
{
	return s_nMode;
}

bool S30DemoView_SetView(const int nEntityIndex)
{
	ProcessReset();
	if (!S30DemoPlay_IsActive())
		return false;
	const uintptr_t pView = MainView();
	if (!pView)
		return false;
	if (nEntityIndex < 0)
	{
		if (s_bHandleOwned && s_pView == pView)
			SetViewHandle(pView, s_nHandleStock);
		s_bHandleOwned = false;
		s_nViewIndex = -1;
		return true;
	}
	if (nEntityIndex >= kMaxEntityIndex)
		return false;
	const uintptr_t pLocal = S30ClassVar_LocalPlayer();
	if (!pLocal)
		return false;
	const uint8_t* const pSlot = reinterpret_cast<const uint8_t*>(S30Image_Base() + kS30EntityHandleTable)
		+ 0x20 * static_cast<size_t>(nEntityIndex);
	const uint32_t nSerial = static_cast<uint16_t>(*reinterpret_cast<const uint32_t*>(pSlot + 8));
	const uint32_t nHandle = static_cast<uint32_t>(nEntityIndex) | (nSerial << 16);
	const uint8_t* const pEntity = S30Entity_FromHandle(nHandle);
	if (!pEntity || *reinterpret_cast<const uintptr_t*>(pEntity) != *reinterpret_cast<const uintptr_t*>(pLocal))
		return false;
	if (!s_bHandleOwned)
	{
		s_nHandleStock = *reinterpret_cast<const uint32_t*>(pView + kViewHandle);
		s_bHandleOwned = true;
		s_pView = pView;
	}
	SetViewHandle(pView, nHandle);
	s_nViewIndex = nEntityIndex;
	return true;
}

int S30DemoView_GetView(void)
{
	return s_nViewIndex;
}

bool S30DemoView_SetPov(const int nPov)
{
	if (nPov != 0)
	{
		if (!s_bPovWarned)
		{
			s_bPovWarned = true;
			S30Log("[DEMOCAM] an S30 demo records one pov (id 0); pov %d is not available\n", nPov);
		}
		return false;
	}
	return S30DemoView_SetView(-1);
}

void S30DemoView_CurrentPose(float* const pOrigin, float* const pPitch, float* const pYaw)
{
	ProcessReset();
	if (s_bOverride.load())
	{
		for (int i = 0; i < 3; ++i)
			pOrigin[i] = s_outOrigin[i];
		*pPitch = s_outAngles[0];
		*pYaw = s_outAngles[1];
		return;
	}
	const uintptr_t pView = MainView();
	for (int i = 0; i < 3; ++i)
		pOrigin[i] = pView ? *ViewFloat(pView, kViewOrigin + sizeof(float) * i) : 0.0f;
	*pPitch = pView ? *ViewFloat(pView, kViewAngles) : 0.0f;
	*pYaw = pView ? *ViewFloat(pView, kViewAngles + sizeof(float)) : 0.0f;
}

bool S30DemoView_SetPathPlaying(const bool bOn)
{
	ProcessReset();
	if (!bOn)
	{
		if (s_bPathPlaying.load())
		{
			s_bPathPlaying.store(false);
			if (s_nMode == S30_DEMO_CAM_FIRST)
			{
				s_nMode = S30_DEMO_CAM_FREE;
				s_bCmdSeen = S30Usercmd_RecentViewAngles(s_cmdAngles);
			}
			UpdateOverride();
		}
		return true;
	}
	if (s_bPathPlaying.load())
		return true;
	if (!S30DemoPlay_IsActive() || !S30DemoPlay_CopyCamPath(s_path))
		return false;
	s_bPoseFresh = false;
	s_bPathPlaying.store(true);
	UpdateOverride();
	return true;
}

bool S30DemoView_IsPathPlaying(void)
{
	return s_bPathPlaying.load();
}
