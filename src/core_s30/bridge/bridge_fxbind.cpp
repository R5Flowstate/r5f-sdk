//=============================================================================//
//
// Purpose: logs every networked particle effect name the client cannot bind.
//
// The ParticleEffectNames string-changed callback looks each name up in the
// particle system manager and stores the handle at the string index. A name the
// client has no effect for silently binds the "error" effect, which draws
// nothing, so a server effect missing from the client's paks just never appears.
//
//=============================================================================//
#include <windows.h>
#include <cstdint>
#include "thirdparty/detours/include/detours.h"
#include "bridge_fxbind.h"
#include "s30_log.h"
#include "s30_pattern.h"

static const char* const s_pszPatternEffectNameChanged =
	"4D 85 C9 0F 84 ?? ?? ?? ?? 53 56 57 48 83 EC 20 41 80 39 00 49 8B D9 48 8B 3D ?? ?? ?? ?? 41 8B F0";
static const ptrdiff_t MGR_GLOBAL_DISP = 0x1A;    // mov rdi, [rip+disp32] -> particle system manager
static const ptrdiff_t MGR_GLOBAL_NEXT = 0x1E;
static const ptrdiff_t LOOKUP_CALL = 0x49;        // call to the name -> effect index lookup
static const ptrdiff_t MGR_DEFINITIONS = 0x100;   // definition dictionary passed to the lookup
static const uint16_t kInvalidEffect = 0xFFFF;
static const LONG kMaxLogged = 400;

typedef void (*EffectNameChanged_t)(void* pObject, void* pTable, int nStringIndex, const char* pszName);
typedef uint16_t (*EffectLookup_t)(void* pDefinitions, const char* pszName);

static EffectNameChanged_t v_EffectNameChanged = nullptr;
static EffectLookup_t v_EffectLookup = nullptr;
static void** s_ppManager = nullptr;
static volatile LONG s_nMisses = 0;

static void h_EffectNameChanged(void* pObject, void* pTable, int nStringIndex, const char* pszName)
{
	v_EffectNameChanged(pObject, pTable, nStringIndex, pszName);

	if (!pszName || !*pszName || !*s_ppManager)
		return;
	void* const pDefinitions = *reinterpret_cast<void**>(reinterpret_cast<uint8_t*>(*s_ppManager) + MGR_DEFINITIONS);
	if (!pDefinitions || v_EffectLookup(pDefinitions, pszName) != kInvalidEffect)
		return;

	const LONG nMiss = InterlockedIncrement(&s_nMisses);
	if (nMiss <= kMaxLogged)
		S30Log("[FX-BIND] #%ld index %d '%.96s' has no client effect, bound to error\n", nMiss, nStringIndex, pszName);
	else if (nMiss == kMaxLogged + 1)
		S30Log("[FX-BIND] more than %ld unbound effects, further misses not logged\n", kMaxLogged);
}

unsigned short S30FxBind_FindEffectIndex(const char* pszName)
{
	if (!pszName || !*pszName || !v_EffectLookup || !s_ppManager || !*s_ppManager)
		return kInvalidEffect;
	void* const pDefinitions = *reinterpret_cast<void**>(reinterpret_cast<uint8_t*>(*s_ppManager) + MGR_DEFINITIONS);
	return pDefinitions ? v_EffectLookup(pDefinitions, pszName) : kInvalidEffect;
}

bool S30FxBind_Install(void)
{
	int nMatches = 0;
	uint8_t* const pFunc = S30Pattern_FindUnique(s_pszPatternEffectNameChanged, &nMatches);
	if (!pFunc)
	{
		S30Log("[FX-BIND] ParticleEffectNames callback unresolved (%d matches) -- unbound effects not reported\n", nMatches);
		return false;
	}
	s_ppManager = reinterpret_cast<void**>(pFunc + MGR_GLOBAL_NEXT + *reinterpret_cast<const int32_t*>(pFunc + MGR_GLOBAL_DISP));
	v_EffectLookup = reinterpret_cast<EffectLookup_t>(pFunc + LOOKUP_CALL + 5 + *reinterpret_cast<const int32_t*>(pFunc + LOOKUP_CALL + 1));
	if (pFunc[LOOKUP_CALL] != 0xE8)
	{
		S30Log("[FX-BIND] lookup call not at +0x%llX -- unbound effects not reported\n", static_cast<unsigned long long>(LOOKUP_CALL));
		return false;
	}

	v_EffectNameChanged = reinterpret_cast<EffectNameChanged_t>(pFunc);
	DetourTransactionBegin();
	DetourUpdateThread(GetCurrentThread());
	DetourAttach(&reinterpret_cast<PVOID&>(v_EffectNameChanged), h_EffectNameChanged);
	const LONG nError = DetourTransactionCommit();
	S30Log("[FX-BIND] ParticleEffectNames callback 0x%llX %s\n",
		static_cast<unsigned long long>(S30Pattern_Rva(pFunc)), nError == NO_ERROR ? "hooked" : "FAILED");
	return nError == NO_ERROR;
}
