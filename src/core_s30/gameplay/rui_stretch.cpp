//=============================================================================//
//
// Purpose: RUI stretch fit. See rui_stretch_s30.h.
//
// The RUI contain-fit scales full resolution by the reciprocal of the RUI's
// resolution before it picks the fit axis. A code cave multiplies the X term by
// the fit scale, which Rui_GetStretchFitScale reports. RuiSetResolution is
// registered on the CLIENT VM only.
//
//=============================================================================//
#include <windows.h>
#include <cstdint>
#include <cstring>
#include <cmath>
#include <vector>
#include "rui_stretch.h"
#include "concommand.h"
#include "script_natives.h"
#include "s30_log.h"
#include "s30_pattern.h"

// The landmark spans the shuffle that splits full resolution, the site, and the
// comiss that picks the contain-fit axis.
static const char* const s_pszPatternFit =
	"66 0F 70 C4 88 0F 28 C8 0F 28 D8 F3 0F 59 5B 10 0F C6 C9 55 F3 0F 59 4B 14 0F 2F D9 76";
static const ptrdiff_t kFitSiteOffset = 11;
static const char* const s_pszPatternSetResolution =
	"40 57 48 83 EC 40 33 D2 48 89 74 24 58 48 8B F9 E8 ?? ?? ?? ?? 48 8D 35 ?? ?? ?? ?? 83 F8 FF 0F 84 ?? ?? ?? ?? "
	"48 8B 57 40 25 FF 3F 00 00 4C 6B C0 38";

static const size_t kFitSiteLen = 14;
static const uint8_t s_fitSiteBytes[kFitSiteLen] =
{
	0xF3, 0x0F, 0x59, 0x5B, 0x10, // mulss xmm3, [rbx+10h]
	0x0F, 0xC6, 0xC9, 0x55,       // shufps xmm1, xmm1, 55h
	0xF3, 0x0F, 0x59, 0x4B, 0x14  // mulss xmm1, [rbx+14h]
};

// Multiplies the X reciprocal, i.e. widens the RUI's resolution X by 1/scale. 1.0 is stock.
static volatile float* s_pflFitScaleX = nullptr;
static const float* s_pflLever = nullptr;

//-----------------------------------------------------------------------------
// Purpose: current source mode, preferred (native) mode and scaling of the
//          output the window sits on
//-----------------------------------------------------------------------------
static bool Stretch_QueryOutput(const HWND hWnd, UINT32& nModeW, UINT32& nModeH, UINT32& nPanelW, UINT32& nPanelH,
	DISPLAYCONFIG_SCALING& eScaling)
{
	MONITORINFOEXW mi = {};
	mi.cbSize = sizeof(mi);
	if (!GetMonitorInfoW(MonitorFromWindow(hWnd, MONITOR_DEFAULTTONEAREST), &mi))
		return false;

	UINT32 nPaths = 0, nModes = 0;
	if (GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &nPaths, &nModes) != ERROR_SUCCESS || nPaths > 64 || nModes > 128)
		return false;

	std::vector<DISPLAYCONFIG_PATH_INFO> paths(nPaths);
	std::vector<DISPLAYCONFIG_MODE_INFO> modes(nModes);
	if (QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &nPaths, paths.data(), &nModes, modes.data(), nullptr) != ERROR_SUCCESS)
		return false;

	for (UINT32 i = 0; i < nPaths; i++)
	{
		const DISPLAYCONFIG_PATH_INFO& path = paths[i];
		DISPLAYCONFIG_SOURCE_DEVICE_NAME src = {};
		src.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME;
		src.header.size = sizeof(src);
		src.header.adapterId = path.sourceInfo.adapterId;
		src.header.id = path.sourceInfo.id;
		if (DisplayConfigGetDeviceInfo(&src.header) != ERROR_SUCCESS || wcscmp(src.viewGdiDeviceName, mi.szDevice) != 0)
			continue;

		const UINT32 nModeIdx = path.sourceInfo.modeInfoIdx;
		if (nModeIdx >= nModes || modes[nModeIdx].infoType != DISPLAYCONFIG_MODE_INFO_TYPE_SOURCE)
			return false;

		DISPLAYCONFIG_TARGET_PREFERRED_MODE pref = {};
		pref.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_TARGET_PREFERRED_MODE;
		pref.header.size = sizeof(pref);
		pref.header.adapterId = path.targetInfo.adapterId;
		pref.header.id = path.targetInfo.id;
		if (DisplayConfigGetDeviceInfo(&pref.header) != ERROR_SUCCESS || !pref.width || !pref.height)
			return false;

		nModeW = modes[nModeIdx].sourceMode.width;
		nModeH = modes[nModeIdx].sourceMode.height;
		nPanelW = pref.width;
		nPanelH = pref.height;
		eScaling = path.targetInfo.scaling;
		return nModeW && nModeH;
	}
	return false;
}

static BOOL CALLBACK Stretch_FindWindow(HWND hWnd, LPARAM lParam)
{
	DWORD nPid = 0;
	GetWindowThreadProcessId(hWnd, &nPid);
	RECT rc = {};
	if (nPid != GetCurrentProcessId() || !IsWindowVisible(hWnd) || !GetClientRect(hWnd, &rc))
		return TRUE;
	HWND* const pBest = reinterpret_cast<HWND*>(lParam);
	RECT rcBest = {};
	if (!*pBest || (GetClientRect(*pBest, &rcBest) && rc.right * rc.bottom > rcBest.right * rcBest.bottom))
		*pBest = hWnd;
	return TRUE;
}

//-----------------------------------------------------------------------------
// Purpose: the aspect the frame is actually seen at, and the matching scale.
// The swap chain covers the client area, so the client rect is the buffer.
//-----------------------------------------------------------------------------
static void Stretch_Evaluate(void)
{
	HWND hWnd = nullptr;
	EnumWindows(Stretch_FindWindow, reinterpret_cast<LPARAM>(&hWnd));
	RECT rcClient = {};
	if (!hWnd || !GetClientRect(hWnd, &rcClient) || rcClient.right <= 0 || rcClient.bottom <= 0)
		return;

	const float flLeverValue = s_pflLever ? *s_pflLever : 1.0f;
	const int nLever = std::isfinite(flLeverValue) ? static_cast<int>(flLeverValue) : 1;
	const float flClientAspect = float(rcClient.right) / float(rcClient.bottom);

	UINT32 nModeW = 0, nModeH = 0, nPanelW = 0, nPanelH = 0;
	DISPLAYCONFIG_SCALING eScaling = DISPLAYCONFIG_SCALING_IDENTITY;
	const bool bQueried = Stretch_QueryOutput(hWnd, nModeW, nModeH, nPanelW, nPanelH, eScaling);

	// The scaler maps the whole source mode onto the panel; centered and
	// aspect-preserving scaling keep pixels square.
	float flDisplayAspect = flClientAspect;
	if (bQueried && nLever != 0)
	{
		const float flModeAspect = float(nModeW) / float(nModeH);
		if (nLever == 2)
			flDisplayAspect = flClientAspect * (16.f / 9.f) / flModeAspect;
		else if (eScaling != DISPLAYCONFIG_SCALING_CENTERED && eScaling != DISPLAYCONFIG_SCALING_ASPECTRATIOCENTEREDMAX)
			flDisplayAspect = flClientAspect * (float(nPanelW) / float(nPanelH)) / flModeAspect;
	}

	float flScale = flClientAspect / flDisplayAspect;
	if (nLever == 0 || fabsf(flScale - 1.f) < 0.01f || flScale < 0.5f || flScale > 2.f)
		flScale = 1.f;

	const float flPrev = *s_pflFitScaleX;
	*s_pflFitScaleX = flScale;
	static bool s_bReported = false;
	if (s_bReported && flPrev == flScale)
		return;
	s_bReported = true;
	if (!bQueried)
		S30Log("[UI-STRETCH] display query failed; assuming square pixels (client %ldx%ld lever %d)\n",
			rcClient.right, rcClient.bottom, nLever);
	else
		S30Log("[UI-STRETCH] panel %ux%u mode %ux%u scaling %d client %ldx%ld lever %d -> HUD x %.3f\n",
			nPanelW, nPanelH, nModeW, nModeH, int(eScaling), rcClient.right, rcClient.bottom, nLever, flScale);
}

static DWORD WINAPI Stretch_Thread(LPVOID)
{
	for (;;)
	{
		Stretch_Evaluate();
		Sleep(2000);
	}
}

static int64_t Script_GetStretchFitScale(HSQUIRRELVM_S30 v)
{
	return S30Sq_ReturnFloat(v, s_pflFitScaleX ? *s_pflFitScaleX : 1.f);
}

void S30RuiStretch_RegisterConVars(void)
{
	if (!S30ConCommand_RegisterConVar("ui_stretch_correct", "1",
		"Keep the HUD round on a stretched display mode. 0 = off, 1 = auto (display stretches the mode), 2 = always assume a stretched 16:9 panel"))
		return;
	const int nFlags = S30ConCommand_GetFlags("ui_stretch_correct");
	if (nFlags >= 0)
		S30ConCommand_SetFlags("ui_stretch_correct", nFlags | S30_FCVAR_ARCHIVE);
	s_pflLever = S30ConCommand_GetFloatSlot("ui_stretch_correct");
}

//-----------------------------------------------------------------------------
// Purpose: route the contain-fit's X scale through a cave that also multiplies
//          by s_pflFitScaleX. Code and scale share one allocation so the cave
//          reads it rip-relative.
//-----------------------------------------------------------------------------
static bool Stretch_PatchFit(uint8_t* const pSite)
{
	if (memcmp(pSite, s_fitSiteBytes, kFitSiteLen) != 0)
	{
		S30Log("[UI-STRETCH] contain-fit site bytes unexpected at %p; not patched\n", pSite);
		return false;
	}
	uint8_t* const pAlloc = static_cast<uint8_t*>(VirtualAlloc(nullptr, 0x2000, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
	if (!pAlloc)
		return false;

	float* const pScale = reinterpret_cast<float*>(pAlloc + 0x1000);
	*pScale = 1.f;

	uint8_t* p = pAlloc;
	memcpy(p, s_fitSiteBytes, 5);
	p += 5;
	// mulss xmm3, [rip+rel32]
	const int32_t nRel = int32_t(reinterpret_cast<uint8_t*>(pScale) - (p + 8));
	*p++ = 0xF3; *p++ = 0x0F; *p++ = 0x59; *p++ = 0x1D;
	memcpy(p, &nRel, sizeof(nRel));
	p += sizeof(nRel);
	memcpy(p, s_fitSiteBytes + 5, kFitSiteLen - 5);
	p += kFitSiteLen - 5;
	// jmp [rip+0] -> site end
	const uint64_t nBack = reinterpret_cast<uint64_t>(pSite + kFitSiteLen);
	*p++ = 0xFF; *p++ = 0x25; *p++ = 0x00; *p++ = 0x00; *p++ = 0x00; *p++ = 0x00;
	memcpy(p, &nBack, sizeof(nBack));

	DWORD dwOld = 0;
	if (!VirtualProtect(pAlloc, 0x1000, PAGE_EXECUTE_READ, &dwOld))
	{
		VirtualFree(pAlloc, 0, MEM_RELEASE);
		return false;
	}
	FlushInstructionCache(GetCurrentProcess(), pAlloc, 0x1000);
	s_pflFitScaleX = pScale;

	uint8_t jmp[kFitSiteLen] = { 0xFF, 0x25, 0x00, 0x00, 0x00, 0x00 };
	const uint64_t nCave = reinterpret_cast<uint64_t>(pAlloc);
	memcpy(jmp + 6, &nCave, sizeof(nCave));
	if (!VirtualProtect(pSite, kFitSiteLen, PAGE_EXECUTE_READWRITE, &dwOld))
		return false;
	memcpy(pSite, jmp, kFitSiteLen);
	VirtualProtect(pSite, kFitSiteLen, dwOld, &dwOld);
	FlushInstructionCache(GetCurrentProcess(), pSite, kFitSiteLen);
	return true;
}

bool S30RuiStretch_Install(void)
{
	int nSetRes = 0;
	if (void* const pSetRes = S30Pattern_FindUnique(s_pszPatternSetResolution, &nSetRes))
		S30Natives_Add(S30_VM_UI, "RuiSetResolution", "void", "var uiInst, float resX, float resY",
			reinterpret_cast<S30NativeFn_t>(pSetRes));
	else
		S30Log("[UI-STRETCH] RuiSetResolution unresolved (%d matches); not registered in the UI VM\n", nSetRes);

	S30Natives_Add(S30_VM_CLIENT | S30_VM_UI, "Rui_GetStretchFitScale", "float", "", Script_GetStretchFitScale);

	int nFit = 0;
	uint8_t* const pHit = S30Pattern_FindUnique(s_pszPatternFit, &nFit);
	if (!pHit || !Stretch_PatchFit(pHit + kFitSiteOffset))
	{
		S30Log("[UI-STRETCH] contain-fit unresolved or unpatched (%d matches); HUD stays stock on stretched modes\n", nFit);
		return false;
	}
	CloseHandle(CreateThread(NULL, 0, Stretch_Thread, NULL, 0, NULL));
	S30Log("[UI-STRETCH] contain-fit routed through %p\n", const_cast<const float*>(s_pflFitScaleX));
	return true;
}
