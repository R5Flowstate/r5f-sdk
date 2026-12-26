//=============================================================================//
//
// Purpose: particle editor preview -- swaps particle system definitions by name
// in the live dictionary and restores the originals.
//
// The effect asset link callback owns name -> definition binding: it takes the
// particle manager lock and points the dictionary entry for a name at a
// definition. Spawns resolve name -> index -> definition at spawn time, so a
// swapped entry is what the next spawn of that name plays. Live instances keep
// the definition they started with.
//
//=============================================================================//
#include <windows.h>
#include <cstdint>
#include <cstring>
#include <cstdio>
#include "fx_preview.h"
#include "bridge_fxbind.h"
#include "sdk_commands.h"
#include "s30_log.h"
#include "s30_pattern.h"

// Effect asset link callback (live, new, old).
static const char* const s_pszPatternEffectLink =
	"40 53 55 56 57 41 56 48 83 EC 20 48 8D 2D ?? ?? ?? ?? 49 8B D8 48 8B FA 4C 8B F1 4D 85 C0 74 ?? "
	"48 3B DA 0F 84 ?? ?? ?? ?? 49 8B 40 18 48 8D 0D ?? ?? ?? ?? C6 80 98 03 00 00 00 "
	"48 8B 05 ?? ?? ?? ?? 48 8B B0 00 01 00 00 FF 15";
static const ptrdiff_t LINK_LOCK_DISP = 0x30;      // lea rcx, [rip+disp32] -> particle manager SRW lock
static const ptrdiff_t LINK_LOCK_NEXT = 0x34;
static const ptrdiff_t LINK_MGR_DISP = 0x3E;       // mov rax, [rip+disp32] -> particle system manager
static const ptrdiff_t LINK_MGR_NEXT = 0x42;
static const ptrdiff_t LINK_SETENTRY_CALL = 0x6D;  // call dictionary SetEntry(dict, name, def)
static const ptrdiff_t MGR_DEFINITIONS = 0x100;

// Dictionary read of the definition at an index (0xFFFF -> null).
static const char* const s_pszPatternDefByIndex =
	"48 89 5C 24 08 48 89 74 24 10 57 48 83 EC 20 B8 FF FF 00 00 8B F2 48 8B F9 66 3B D0 74 ?? 8B 41";

static const unsigned short kInvalidEffect = 0xFFFF;
static const int kMaxSaved = 64;
static const size_t kMaxName = 128;

typedef void* (*DefByIndex_t)(void* pDict, unsigned short nIndex);
typedef int64_t (*SetEntry_t)(void* pDict, const char* pszName, void* pDef);

static DefByIndex_t v_DefByIndex = nullptr;
static SetEntry_t v_SetEntry = nullptr;
static PSRWLOCK s_pManagerLock = nullptr;
static void** s_ppManager = nullptr;

struct SavedEntry_t
{
	char szName[kMaxName];
	void* pOriginal;
};
static SavedEntry_t s_Saved[kMaxSaved];
static int s_nSaved = 0;

static void* FxPreview_Dictionary(void)
{
	if (!s_ppManager || !*s_ppManager)
		return nullptr;
	return *reinterpret_cast<void**>(reinterpret_cast<uint8_t*>(*s_ppManager) + MGR_DEFINITIONS);
}

static bool FxPreview_ValidName(const char* pszName)
{
	return pszName && *pszName && strnlen(pszName, kMaxName) < kMaxName;
}

static void* FxPreview_FindDef(const char* pszName, unsigned short* pIndex)
{
	const unsigned short nIndex = S30FxBind_FindEffectIndex(pszName);
	if (pIndex)
		*pIndex = nIndex;
	void* const pDict = FxPreview_Dictionary();
	if (!pDict || nIndex == kInvalidEffect)
		return nullptr;
	return v_DefByIndex(pDict, nIndex);
}

static void FxPreview_SetEntry(const char* pszName, void* pDef)
{
	AcquireSRWLockExclusive(s_pManagerLock);
	v_SetEntry(FxPreview_Dictionary(), pszName, pDef);
	ReleaseSRWLockExclusive(s_pManagerLock);
}

static SavedEntry_t* FxPreview_FindSaved(const char* pszName)
{
	for (int i = 0; i < s_nSaved; ++i)
	{
		if (!_stricmp(s_Saved[i].szName, pszName))
			return &s_Saved[i];
	}
	return nullptr;
}

static void Cmd_FxPetInfo(int nArgs, const char* const* ppszArgs)
{
	if (nArgs < 2 || !FxPreview_ValidName(ppszArgs[1]))
	{
		S30Log("[FX-PET] usage: fxpet_info <effect name>\n");
		return;
	}
	unsigned short nIndex = kInvalidEffect;
	void* const pDef = FxPreview_FindDef(ppszArgs[1], &nIndex);
	const SavedEntry_t* const pSaved = FxPreview_FindSaved(ppszArgs[1]);
	S30Log("[FX-PET] '%s' index %u def %p%s\n", ppszArgs[1], nIndex, pDef, pSaved ? " (aliased)" : "");
}

static void Cmd_FxPetAlias(int nArgs, const char* const* ppszArgs)
{
	if (nArgs < 3 || !FxPreview_ValidName(ppszArgs[1]) || !FxPreview_ValidName(ppszArgs[2]))
	{
		S30Log("[FX-PET] usage: fxpet_alias <effect name> <source effect name>\n");
		return;
	}
	const char* const pszName = ppszArgs[1];
	const char* const pszSource = ppszArgs[2];
	unsigned short nIndex = kInvalidEffect;
	void* const pCurrent = FxPreview_FindDef(pszName, &nIndex);
	void* const pSource = FxPreview_FindDef(pszSource, nullptr);
	if (!pCurrent || !pSource)
	{
		S30Log("[FX-PET] alias refused: '%s' %s, '%s' %s\n", pszName, pCurrent ? "found" : "not loaded",
			pszSource, pSource ? "found" : "not loaded");
		return;
	}
	if (!FxPreview_FindSaved(pszName))
	{
		if (s_nSaved >= kMaxSaved)
		{
			S30Log("[FX-PET] alias refused: %d effects already aliased, restore some first\n", kMaxSaved);
			return;
		}
		SavedEntry_t& saved = s_Saved[s_nSaved++];
		strncpy_s(saved.szName, pszName, _TRUNCATE);
		saved.pOriginal = pCurrent;
	}
	FxPreview_SetEntry(pszName, pSource);
	S30Log("[FX-PET] '%s' (index %u) now plays '%s' (def %p); restore with fxpet_restore %s\n",
		pszName, nIndex, pszSource, pSource, pszName);
}

static void FxPreview_Restore(int nSlot)
{
	SavedEntry_t& saved = s_Saved[nSlot];
	FxPreview_SetEntry(saved.szName, saved.pOriginal);
	S30Log("[FX-PET] '%s' restored (def %p)\n", saved.szName, saved.pOriginal);
	s_Saved[nSlot] = s_Saved[--s_nSaved];
}

static void Cmd_FxPetRestore(int nArgs, const char* const* ppszArgs)
{
	if (nArgs < 2 || !FxPreview_ValidName(ppszArgs[1]))
	{
		S30Log("[FX-PET] usage: fxpet_restore <effect name|all>\n");
		return;
	}
	if (!_stricmp(ppszArgs[1], "all"))
	{
		const int nCount = s_nSaved;
		while (s_nSaved > 0)
			FxPreview_Restore(s_nSaved - 1);
		S30Log("[FX-PET] restored %d effects\n", nCount);
		return;
	}
	for (int i = 0; i < s_nSaved; ++i)
	{
		if (!_stricmp(s_Saved[i].szName, ppszArgs[1]))
		{
			FxPreview_Restore(i);
			return;
		}
	}
	S30Log("[FX-PET] '%s' is not aliased\n", ppszArgs[1]);
}

bool S30FxPreview_Install(void)
{
	int nLink = 0, nDef = 0;
	uint8_t* const pLink = S30Pattern_FindUnique(s_pszPatternEffectLink, &nLink);
	uint8_t* const pDef = S30Pattern_FindUnique(s_pszPatternDefByIndex, &nDef);
	if (!pLink || !pDef || pLink[LINK_SETENTRY_CALL] != 0xE8)
	{
		S30Log("[FX-PET] unresolved (link %d matches, def-by-index %d matches) -- fxpet_* commands disabled\n", nLink, nDef);
		return false;
	}
	s_pManagerLock = reinterpret_cast<PSRWLOCK>(pLink + LINK_LOCK_NEXT + *reinterpret_cast<const int32_t*>(pLink + LINK_LOCK_DISP));
	s_ppManager = reinterpret_cast<void**>(pLink + LINK_MGR_NEXT + *reinterpret_cast<const int32_t*>(pLink + LINK_MGR_DISP));
	v_SetEntry = reinterpret_cast<SetEntry_t>(pLink + LINK_SETENTRY_CALL + 5 + *reinterpret_cast<const int32_t*>(pLink + LINK_SETENTRY_CALL + 1));
	v_DefByIndex = reinterpret_cast<DefByIndex_t>(pDef);

	S30Commands_Register("fxpet_alias", "fxpet_alias <effect> <source> -- spawns of <effect> play <source> until restored", Cmd_FxPetAlias);
	S30Commands_Register("fxpet_restore", "fxpet_restore <effect|all> -- undo fxpet_alias", Cmd_FxPetRestore);
	S30Commands_Register("fxpet_info", "fxpet_info <effect> -- dictionary index and definition of an effect", Cmd_FxPetInfo);
	S30Log("[FX-PET] link 0x%llX, def-by-index 0x%llX, set-entry 0x%llX ready\n",
		static_cast<unsigned long long>(S30Pattern_Rva(pLink)), static_cast<unsigned long long>(S30Pattern_Rva(pDef)),
		static_cast<unsigned long long>(S30Pattern_Rva(reinterpret_cast<uint8_t*>(v_SetEntry))));
	return true;
}
