//=============================================================================//
//
// Purpose: lay RUI out in display space when the display scaler stretches the
//          frame (a 4:3 / 5:4 mode on a 16:9 panel), so HUD shapes stay round
//          after the stretch. Square-pixel presentation is left untouched.
//
//=============================================================================//
#include "core/stdafx.h"
#include "tier1/cvar.h"
#include "rui_stretch.h"
#include "vscript/vsquirrel_s21.h"
#include <dxgi.h>

static void RuiStretch_Changed_f(IConVar* pConVar, const char* pOldString, float flOldValue, ChangeUserData_t pUserData)
{
	(void)pConVar;
	(void)pOldString;
	(void)flOldValue;
	(void)pUserData;
	RuiStretch_MarkDirty();
}

static ConVar ui_stretch_correct("ui_stretch_correct", "1", FCVAR_RELEASE | FCVAR_ARCHIVE,
	"Keep the HUD round on a stretched display mode.",
	true, 0.f, true, 2.f, &RuiStretch_Changed_f, "0 = off, 1 = auto (display stretches the mode), 2 = always assume a stretched 16:9 panel");

static constexpr size_t RUI_FIT_SITE_LEN = 14;
static const uint8_t s_fitSiteBytes[RUI_FIT_SITE_LEN] =
{
	0xF3, 0x0F, 0x59, 0x5B, 0x10, // mulss xmm3, [rbx+10h]
	0x0F, 0xC6, 0xC9, 0x55,       // shufps xmm1, xmm1, 55h
	0xF3, 0x0F, 0x59, 0x4B, 0x14  // mulss xmm1, [rbx+14h]
};

// Multiplies the X reciprocal, i.e. widens actualRes.x by 1/scale. 1.0 is stock.
static volatile float* s_pflFitScaleX = nullptr;
static std::atomic<bool> s_bDirty = true;

void RuiStretch_MarkDirty(void)
{
	s_bDirty.store(true, std::memory_order_release);
}

//-----------------------------------------------------------------------------
// Purpose: current source mode, preferred (native) mode and scaling of the
//          output the window sits on
//-----------------------------------------------------------------------------
static bool RuiStretch_QueryOutput(const HWND hWnd, UINT32& nModeW, UINT32& nModeH,
	UINT32& nPanelW, UINT32& nPanelH, DISPLAYCONFIG_SCALING& eScaling)
{
	MONITORINFOEXW mi = {};
	mi.cbSize = sizeof(mi);
	if (!GetMonitorInfoW(MonitorFromWindow(hWnd, MONITOR_DEFAULTTONEAREST), &mi))
		return false;

	UINT32 nPaths = 0, nModes = 0;
	if (GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &nPaths, &nModes) != ERROR_SUCCESS)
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

//-----------------------------------------------------------------------------
// Purpose: aspect the backbuffer is actually seen at, and the matching scale
//-----------------------------------------------------------------------------
static void RuiStretch_Evaluate(IDXGISwapChain* const pSwapChain)
{
	DXGI_SWAP_CHAIN_DESC desc = {};
	RECT rcClient = {};
	if (FAILED(pSwapChain->GetDesc(&desc)) || !desc.BufferDesc.Width || !desc.BufferDesc.Height
		|| !desc.OutputWindow || !GetClientRect(desc.OutputWindow, &rcClient)
		|| rcClient.right <= 0 || rcClient.bottom <= 0)
	{
		RuiStretch_MarkDirty();
		return;
	}

	const int nLever = ui_stretch_correct.GetInt();
	const float flBufferAspect = float(desc.BufferDesc.Width) / float(desc.BufferDesc.Height);
	const float flClientAspect = float(rcClient.right) / float(rcClient.bottom);

	UINT32 nModeW = 0, nModeH = 0, nPanelW = 0, nPanelH = 0;
	DISPLAYCONFIG_SCALING eScaling = DISPLAYCONFIG_SCALING_IDENTITY;
	const bool bQueried = RuiStretch_QueryOutput(desc.OutputWindow, nModeW, nModeH, nPanelW, nPanelH, eScaling);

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

	float flScale = flBufferAspect / flDisplayAspect;
	if (nLever == 0 || fabsf(flScale - 1.f) < 0.01f || flScale < 0.5f || flScale > 2.f)
		flScale = 1.f;

	const float flPrev = *s_pflFitScaleX;
	*s_pflFitScaleX = flScale;

	static bool s_bReported = false;
	if (s_bReported && flPrev == flScale)
		return;

	s_bReported = true;
	if (!bQueried)
		Warning(eDLL_T::RTECH, "[UI-STRETCH] display query failed; assuming square pixels (client %ldx%ld buffer %ux%u lever %d)\n",
			rcClient.right, rcClient.bottom, desc.BufferDesc.Width, desc.BufferDesc.Height, nLever);
	else
		Msg(eDLL_T::RTECH, "[UI-STRETCH] panel %ux%u mode %ux%u scaling %d client %ldx%ld buffer %ux%u lever %d -> stretch %d (HUD x %.3f)\n",
			nPanelW, nPanelH, nModeW, nModeH, int(eScaling), rcClient.right, rcClient.bottom,
			desc.BufferDesc.Width, desc.BufferDesc.Height, nLever, flScale != 1.f, flScale);
}

float RuiStretch_GetFitScale(void)
{
	return s_pflFitScaleX ? *s_pflFitScaleX : 1.f;
}

//-----------------------------------------------------------------------------
// Purpose: UI VM float the contain-fit multiplies x by; a menu RUI that sets
//          its resolution to (1080 * 16/9 * scale, 1080) fills its panel on
//          every mode, stretched or square-pixel
//-----------------------------------------------------------------------------
static SQRESULT Script_GetStretchFitScale(HSQUIRRELVM v)
{
	sq_pushfloat(v, RuiStretch_GetFitScale());
	return SQ_OK;
}

// The client VM already has the engine's RuiSetResolution.
void RuiStretch_RegisterClientFunctions(CSquirrelVM* s)
{
	if (!s)
		return;

	if (Script_RegisterFuncTC_S21(s, "Rui_GetStretchFitScale", (void*)Script_GetStretchFitScale, "float", "") == SQ_ERROR)
		Warning(eDLL_T::CLIENT, "[S21-REG] Rui_GetStretchFitScale (client) registration FAILED\n");
}

void RuiStretch_RegisterUIFunctions(CSquirrelVM* s)
{
	if (!s)
		return;

	if (Script_RegisterFuncTC_S21(s, "Rui_GetStretchFitScale", (void*)Script_GetStretchFitScale, "float", "") == SQ_ERROR)
		Warning(eDLL_T::CLIENT, "[S21-REG] Rui_GetStretchFitScale registration FAILED\n");

	if (!v_Rui_SetResolution)
	{
		Warning(eDLL_T::CLIENT, "[S21-REG] RuiSetResolution unresolved; not registered in the UI VM\n");
		return;
	}

	if (Script_RegisterFuncTC_S21(s, "RuiSetResolution", v_Rui_SetResolution, "void", "var uiInst, float resX, float resY") == SQ_ERROR)
		Warning(eDLL_T::CLIENT, "[S21-REG] RuiSetResolution registration FAILED\n");
}

void RuiStretch_OnPresent(IDXGISwapChain* const pSwapChain)
{
	if (!s_pflFitScaleX || !pSwapChain || !s_bDirty.exchange(false, std::memory_order_acq_rel))
		return;

	RuiStretch_Evaluate(pSwapChain);
}

void VRuiStretch::GetFun(void) const
{
	// The landmark spans the shuffle that splits fullRes.xy, the site, and the
	// comiss that picks the contain-fit axis.
	const CMemory hit = Module_FindPattern(g_GameDll,
		"66 0F 70 C4 88 0F 28 C8 0F 28 D8 F3 0F 59 5B 10 0F C6 C9 55 F3 0F 59 4B 14 0F 2F D9 76");
	if (!hit)
	{
		Warning(eDLL_T::RTECH, "[UI-STRETCH] contain-fit pattern unresolved; HUD stays stock on stretched modes\n");
		return;
	}

	g_pRuiContainFitSite = hit.Offset(11).RCast<uint8_t*>();

	// Handle decode, the 0x3FFF slot mask, and the float-or-int read of resX at stack +0x28.
	v_Rui_SetResolution = Module_FindPattern(g_GameDll,
		"40 57 48 83 EC 40 33 D2 48 8B F9 E8 ?? ?? ?? ?? 83 F8 FF 0F 84 ?? ?? ?? ?? 25 FF 3F 00 00 "
		"0F 29 7C 24 20 48 8D 0C 80 48 8B 47 48 81 78 20 04 00 00 40").RCast<void*>();
	if (!v_Rui_SetResolution)
		Warning(eDLL_T::RTECH, "[UI-STRETCH] RuiSetResolution pattern unresolved; menu RUIs keep the engine fit\n");
}

//-----------------------------------------------------------------------------
// Purpose: route the contain-fit's X scale through a cave that also multiplies
//          by s_pflFitScaleX. Code page and the scale share one allocation so
//          the cave reads it rip-relative.
//-----------------------------------------------------------------------------
void VRuiStretch::Detour(const bool bAttach) const
{
	uint8_t* const pSite = g_pRuiContainFitSite;
	if (!pSite)
		return;

	static uint8_t* s_pCave = nullptr;

	if (!bAttach)
	{
		if (s_pCave && pSite[0] == 0xFF)
			CMemory(pSite).Patch(std::vector<uint8_t>(s_fitSiteBytes, s_fitSiteBytes + RUI_FIT_SITE_LEN));
		return;
	}

	if (memcmp(pSite, s_fitSiteBytes, RUI_FIT_SITE_LEN) != 0)
	{
		Warning(eDLL_T::RTECH, "[UI-STRETCH] contain-fit site bytes unexpected at %p; not patched\n", pSite);
		return;
	}

	if (!s_pCave)
	{
		uint8_t* const pAlloc = static_cast<uint8_t*>(VirtualAlloc(nullptr, 0x2000, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
		if (!pAlloc)
		{
			Warning(eDLL_T::RTECH, "[UI-STRETCH] cave allocation failed (%lu)\n", GetLastError());
			return;
		}

		float* const pScale = reinterpret_cast<float*>(pAlloc + 0x1000);
		*pScale = 1.f;

		uint8_t* p = pAlloc;
		memcpy(p, s_fitSiteBytes, 5); p += 5;

		// mulss xmm3, [rip+rel32]
		const int32_t nRel = int32_t(reinterpret_cast<uint8_t*>(pScale) - (p + 8));
		*p++ = 0xF3; *p++ = 0x0F; *p++ = 0x59; *p++ = 0x1D;
		memcpy(p, &nRel, sizeof(nRel)); p += sizeof(nRel);

		memcpy(p, s_fitSiteBytes + 5, RUI_FIT_SITE_LEN - 5); p += RUI_FIT_SITE_LEN - 5;

		// jmp [rip+0] -> site end
		const uint64_t nBack = reinterpret_cast<uint64_t>(pSite + RUI_FIT_SITE_LEN);
		*p++ = 0xFF; *p++ = 0x25; *p++ = 0x00; *p++ = 0x00; *p++ = 0x00; *p++ = 0x00;
		memcpy(p, &nBack, sizeof(nBack));

		DWORD dwOld = 0;
		if (!VirtualProtect(pAlloc, 0x1000, PAGE_EXECUTE_READ, &dwOld))
		{
			Warning(eDLL_T::RTECH, "[UI-STRETCH] cave protect failed (%lu)\n", GetLastError());
			VirtualFree(pAlloc, 0, MEM_RELEASE);
			return;
		}
		FlushInstructionCache(GetCurrentProcess(), pAlloc, 0x1000);

		s_pCave = pAlloc;
		s_pflFitScaleX = pScale;
	}

	std::vector<uint8_t> vJmp = { 0xFF, 0x25, 0x00, 0x00, 0x00, 0x00 };
	const uint64_t nCave = reinterpret_cast<uint64_t>(s_pCave);
	vJmp.insert(vJmp.end(), reinterpret_cast<const uint8_t*>(&nCave), reinterpret_cast<const uint8_t*>(&nCave) + sizeof(nCave));
	CMemory(pSite).Patch(vJmp);

	RuiStretch_MarkDirty();
	DevMsg(eDLL_T::RTECH, "[UI-STRETCH] contain-fit routed through %p\n", s_pCave);
}
