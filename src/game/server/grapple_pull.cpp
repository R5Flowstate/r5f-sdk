//=============================================================================//
//
// Purpose: grapple pull skips a hook whose anchor or owner entity is gone.
//
// The player movement pull for an attached grapple hook (mode 0) resolves the
// hook's owner and its anchor (move parent, else the attach handle) and
// dereferences both without a null test. A hook whose anchor was freed while
// it is still the player's move child reads address 0. The caller treats a
// false return as "no pull this tick".
//
//=============================================================================//
#include "core/stdafx.h"
#include "game/shared/sdk_entity_state.h"
#include "grapple_pull.h"

static constexpr ptrdiff_t HOOK_OFF_OWNER      = 0x3A0;  // m_hOwnerEntity
static constexpr ptrdiff_t HOOK_OFF_MOVEPARENT = 0x310;  // m_hMoveParent
static constexpr ptrdiff_t HOOK_OFF_ANCHOR     = 0x11F0; // attach target, -1 once detached

static uint8_t (__fastcall* v_GrapplePull)(void* pHook, void* pPlayer, void* pOther, uint8_t nMode,
	void* a5, void* a6, uint64_t a7, uint64_t a8, float a9) = nullptr;

static void* GrapplePull_Resolve(const void* pHook, const ptrdiff_t nOffset)
{
	const uint32_t nRaw = *reinterpret_cast<const uint32_t*>(static_cast<const uint8_t*>(pHook) + nOffset);
	if (nRaw == 0xFFFFFFFFu)
		return nullptr;
	return SDKEntityState_Resolve(SDKEntityHandle(nRaw), ESide::Server);
}

static uint8_t __fastcall Hook_GrapplePull(void* pHook, void* pPlayer, void* pOther, uint8_t nMode,
	void* a5, void* a6, uint64_t a7, uint64_t a8, float a9)
{
	if (nMode == 0 && pHook)
	{
		const bool bOwner = GrapplePull_Resolve(pHook, HOOK_OFF_OWNER) != nullptr;
		const bool bAnchor = GrapplePull_Resolve(pHook, HOOK_OFF_MOVEPARENT) != nullptr
			|| GrapplePull_Resolve(pHook, HOOK_OFF_ANCHOR) != nullptr;
		if (!bOwner || !bAnchor)
		{
			static int s_nLogs = 0;
			if (s_nLogs < 8)
			{
				++s_nLogs;
				Warning(eDLL_T::SERVER, "[GRAPPLE] pull skipped: %s gone\n", bOwner ? "anchor" : "owner");
			}
			return 0;
		}
	}
	return v_GrapplePull(pHook, pPlayer, pOther, nMode, a5, a6, a7, a8, a9);
}

void VGrapplePull::GetAdr(void) const
{
	LogFunAdr("GrapplePull", v_GrapplePull);
}

void VGrapplePull::GetFun(void) const
{
	// Prologue through the mode byte (r9b) copies.
	Module_FindPattern(g_GameDll,
		"40 55 57 41 54 41 55 41 57 48 8D 6C 24 E0 48 81 EC 20 01 00 00 "
		"4D 8B F8 48 8B FA 4C 8B E1 49 8B D7 48 8B CF 45 0F B6 C1 45 0F B6 E9")
		.GetPtr(v_GrapplePull);
}

void VGrapplePull::Detour(const bool bAttach) const
{
	if (!v_GrapplePull)
	{
		if (bAttach)
			Warning(eDLL_T::SERVER, "[GRAPPLE] pull pattern unresolved -- a freed grapple anchor still faults\n");
		return;
	}
	DetourSetup(&v_GrapplePull, &Hook_GrapplePull, bAttach);
}
