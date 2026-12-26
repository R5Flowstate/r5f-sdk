//=============================================================================//
//
// Purpose: aisettings rows from enabled mods, appended after the stock rows.
//
// The settings loader reads scripts/aisettings/classes.txt and hands each
// imported file to a row callback that takes ownership of the KeyValues and
// names the row after its root key. Entities network their row as an index,
// so the client must append the same files in the same order; both log the
// row count and a hash of the row names so a mismatch is visible.
//
//=============================================================================//
#include "core/stdafx.h"
#include "tier0/memaddr.h"
#include "tier0/module.h"
#include "tier1/keyvalues.h"
#include "pluginsystem/modsystem.h"
#include "game/server/ai_settings_mods.h"

typedef void(__fastcall* PFN_SettingsRow)(KeyValues* pKV, char* pszPath);
typedef void(__fastcall* PFN_SettingsLoader)(const char* pszKind, const char* pszDir, __int64 a3, PFN_SettingsRow pfnRow, char bFreeKV);

static PFN_SettingsLoader v_SettingsLoader = nullptr;
static PFN_SettingsRow v_AISettingsRow = nullptr;

static constexpr ssize_t AISETTINGS_MAX_FILE_BYTES = 256 * 1024;

static int s_nRows = 0;
static uint32_t s_nNameHash = 0;

static void AISettingsMods_HashName(const char* const pszName)
{
	for (const char* p = pszName ? pszName : ""; *p; ++p)
		s_nNameHash = (s_nNameHash ^ static_cast<uint8_t>(tolower(static_cast<uint8_t>(*p)))) * 16777619u;
	s_nNameHash = (s_nNameHash ^ '\n') * 16777619u;
	++s_nRows;
}

static void __fastcall AISettingsMods_CountedRow(KeyValues* const pKV, char* const pszPath)
{
	AISettingsMods_HashName(pKV ? pKV->GetName() : "");
	v_AISettingsRow(pKV, pszPath);
}

static int AISettingsMods_Append(void)
{
	int nAdded = 0;
	const CUtlVector<CModSystem::ModInstance_t*>& mods = g_ModSystem.GetResolvedModList();

	FOR_EACH_VEC(mods, i)
	{
		const CModSystem::ModInstance_t* const pMod = mods[i];
		if (!pMod || !pMod->IsEnabled() || !pMod->aiSettingsFiles.Count())
			continue;

		if (pMod->realm != CModSystem::ModInstance_t::MOD_REALM_BOTH)
		{
			Warning(eDLL_T::SERVER, "[AI-SETTINGS] mod '%s' declares aisettings rows but is not realm \"both\"; rows skipped\n",
				pMod->id.String());
			continue;
		}

		FOR_EACH_VEC(pMod->aiSettingsFiles, j)
		{
			const char* const pszRow = pMod->aiSettingsFiles[j].String();

			char szPath[MAX_PATH];
			if (V_snprintf(szPath, sizeof(szPath), "%sscripts/aisettings/%s.txt", pMod->GetBasePath().String(), pszRow) >= static_cast<int>(sizeof(szPath)))
				continue;

			KeyValues* const pKV = ModSystem_LoadKeyValuesCapped(szPath, "GAME", pszRow, AISETTINGS_MAX_FILE_BYTES);
			if (!pKV)
			{
				Warning(eDLL_T::SERVER, "[AI-SETTINGS] mod '%s' row '%s': %s missing or unreadable; row skipped (client indices will differ)\n",
					pMod->id.String(), pszRow, szPath);
				continue;
			}

			if (V_stricmp(pKV->GetName(), pszRow))
			{
				Warning(eDLL_T::SERVER, "[AI-SETTINGS] mod '%s' row '%s': root key is '%s'; row skipped (client indices will differ)\n",
					pMod->id.String(), pszRow, pKV->GetName());
				pKV->DeleteThis();
				continue;
			}

			AISettingsMods_HashName(pszRow);
			v_AISettingsRow(pKV, szPath);
			++nAdded;
		}
	}

	return nAdded;
}

static void __fastcall Hook_SettingsLoader(const char* const pszKind, const char* const pszDir, const __int64 a3,
	const PFN_SettingsRow pfnRow, const char bFreeKV)
{
	if (pfnRow != v_AISettingsRow || bFreeKV || !pszDir || V_stricmp(pszDir, "scripts/aisettings"))
	{
		v_SettingsLoader(pszKind, pszDir, a3, pfnRow, bFreeKV);
		return;
	}

	s_nRows = 0;
	s_nNameHash = 2166136261u;

	v_SettingsLoader(pszKind, pszDir, a3, AISettingsMods_CountedRow, bFreeKV);
	const int nStock = s_nRows;
	const int nMods = AISettingsMods_Append();

	Msg(eDLL_T::SERVER, "[AI-SETTINGS] server rows %d (stock %d, mods %d), names %08x\n",
		s_nRows, nStock, nMods, s_nNameHash);
}

void VAISettingsMods::GetAdr(void) const
{
	LogFunAdr("SettingsLoader", v_SettingsLoader);
	LogFunAdr("AISettingsRow", v_AISettingsRow);
}

void VAISettingsMods::GetFun(void) const
{
	// Server aisettings init, tail: the last default write (+0x1E04 in the
	// 0x1E10-byte server row; the client twin's row is 0x1AC8), then
	// loader( "AI", "scripts/aisettings", _, row, false ).
	const CMemory site = Module_FindPattern(g_GameDll,
		"C7 81 04 1E 00 00 00 00 34 43 E8 ?? ?? ?? ?? 4C 8D 0D ?? ?? ?? ?? 44 88 6C 24 20 "
		"48 8D 15 ?? ?? ?? ?? 48 8D 0D ?? ?? ?? ?? E8");
	if (!site)
	{
		Warning(eDLL_T::SERVER, "[AI-SETTINGS] pattern unresolved -- mod aisettings rows are not loaded\n");
		return;
	}

	site.Offset(0x0F).ResolveRelativeAddress(3, 7).GetPtr(v_AISettingsRow);
	site.Offset(0x29).FollowNearCall().GetPtr(v_SettingsLoader);
}

void VAISettingsMods::Detour(const bool bAttach) const
{
	if (v_SettingsLoader && v_AISettingsRow)
		DetourSetup(&v_SettingsLoader, &Hook_SettingsLoader, bAttach);
}
