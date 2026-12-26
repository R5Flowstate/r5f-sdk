#if defined(CLIENT_DLL)
#ifndef RTECH_RUI_STRETCH_H
#define RTECH_RUI_STRETCH_H

struct IDXGISwapChain;

// Contain-fit site inside the RUI instance state update: the two mulss that
// scale fullRes by the instance's rcpActualRes (+0x10 / +0x14).
inline uint8_t* g_pRuiContainFitSite = nullptr;

// Client VM native RuiSetResolution( var uiInst, float resX, float resY ). It only
// decodes a RUI handle from the stack, so it is also registered in the UI VM.
inline void* v_Rui_SetResolution = nullptr;

class CSquirrelVM;

void RuiStretch_MarkDirty(void);
void RuiStretch_OnPresent(IDXGISwapChain* const pSwapChain);
float RuiStretch_GetFitScale(void);
void RuiStretch_RegisterUIFunctions(CSquirrelVM* s);
void RuiStretch_RegisterClientFunctions(CSquirrelVM* s);

///////////////////////////////////////////////////////////////////////////////
class VRuiStretch : public IDetour
{
	virtual void GetAdr(void) const
	{
		LogVarAdr("UI_UpdateInstanceState::ContainFit", g_pRuiContainFitSite);
		LogFunAdr("Rui_SetResolution", v_Rui_SetResolution);
	}
	virtual void GetFun(void) const;
	virtual void GetVar(void) const { }
	virtual void GetCon(void) const { }
	virtual void Detour(const bool bAttach) const;
};
///////////////////////////////////////////////////////////////////////////////

#endif // RTECH_RUI_STRETCH_H
#endif // CLIENT_DLL
