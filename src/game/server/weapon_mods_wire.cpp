//=============================================================================//
//
// Purpose: weapon and projectile mod bitfields in the S30 wire shape.
//
// The dedi keeps one Int32 per mask; S30 receives each as a DataTable of three
// Int32 words, one bit per Mods block of the weapon file, and re-bakes the
// weapon's mod values when the received words change. Each mask becomes a
// DataTable at offset 0 (children see the entity) whose three children read the
// original field and emit their word.
//
// A realtime mod command from the client names a mod by the same file position.
//
//=============================================================================//
#include "core/stdafx.h"
#include "game/shared/dt_extend.h"
#include "game/shared/sdk_entity_state.h"
#include "baseentity.h"
#include "script_error_guard.h"
#include "game/shared/vscript_gamedll_defs.h"
#include "vscript/languages/squirrel_re/vsquirrel.h"
#include "weapon_mods_ext.h"
#include "weapon_mods_wire.h"
#include "weapon_select_mirror.h"

static constexpr int WEAPON_NAME_OFFSET = 0x15B0; // m_weaponName[65]
static constexpr int WEAPON_INFO_OFFSET = 0x15A8;
static constexpr int WEAPON_NAME_INDEX_OFFSET = 0x1590; // m_weaponNameIndex
static constexpr int WEAPON_CLASS_ROWS = 512;
static constexpr int MOD_WORDS = WEAPON_MODS_FILE_WORDS;

static constexpr ptrdiff_t PLAYER_WEAPON_SLOTS_OFFSET = 0x1690; // m_inventory.weapons[], offhands follow the mains
static constexpr int DEDI_MAIN_SLOTS = 9;
static constexpr int DEDI_OFFHAND_SLOTS = 6;
static constexpr int S30_MAIN_SLOTS = 12;

static const char* const s_maskNames[] = {
	"m_modBitfieldFromPlayer",
	"m_modBitfieldInternal",
	"m_modBitfieldCurrent",
	"m_modBitfieldDisabled",
};
static constexpr int MASK_COUNT = sizeof(s_maskNames) / sizeof(s_maskNames[0]);

// Masks on entities that carry a weapon class row instead of a weapon name.
struct ClassMask_t
{
	const char* pszTable;
	const char* pszProp;
	int nClassIndexOffset; // m_weaponClassIndex
};
static const ClassMask_t s_classMasks[] = {
	{ "DT_Projectile", "m_modBitfield", 0x1200 },
	{ "DT_Projectile", "m_overrideMods", 0x1200 },
	{ "DT_TEProjectileTrail", "m_modBitfield", 0x34 },
};
static constexpr int CLASS_MASK_COUNT = sizeof(s_classMasks) / sizeof(s_classMasks[0]);

// Source proxy per mask (the prop's own value proxy before the retype; null reads the field).
static DTExtendProxyFn s_sourceProxy[MASK_COUNT + CLASS_MASK_COUNT];

// Filled as weapons encode: a projectile only has its class row, and its weapon was networked first.
static const void* s_infoByClass[WEAPON_CLASS_ROWS];
static bool s_bClassKnown[WEAPON_CLASS_ROWS];

void WeaponModsWire_LevelShutdown(void)
{
	memset(s_infoByClass, 0, sizeof(s_infoByClass));
	memset(s_bClassKnown, 0, sizeof(s_bClassKnown));
}

static void WeaponModsWire_WeaponWords(const uint8_t* pWeapon, uint32_t nMask, uint32_t out[MOD_WORDS])
{
	const void* const pInfo = *reinterpret_cast<const void* const*>(pWeapon + WEAPON_INFO_OFFSET);
	if (reinterpret_cast<const char*>(pWeapon + WEAPON_NAME_OFFSET)[0])
	{
		const int nRow = *reinterpret_cast<const int*>(pWeapon + WEAPON_NAME_INDEX_OFFSET);
		if (nRow >= 0 && nRow < WEAPON_CLASS_ROWS)
		{
			s_infoByClass[nRow] = pInfo;
			s_bClassKnown[nRow] = true;
		}
	}
	WeaponModsExt_FileBits(pInfo, nMask, out);
}

// The flatten copies each SendProp, so the mask and word are template arguments.
template <int MASK, int WORD>
static void __fastcall WeaponModsWire_WordProxy(void* pProp, void* pStruct,
	void* pData, void* pOut, int iElement, int objectID)
{
	if (!pOut)
		return;
	uint64_t* const pOut64 = static_cast<uint64_t*>(pOut);
	pOut64[0] = pOut64[1] = pOut64[2] = 0;
	if (!pStruct)
		return;

	uint64_t source[3] = {};
	if (s_sourceProxy[MASK])
		s_sourceProxy[MASK](pProp, pStruct, pData, source, iElement, objectID);
	else if (pData)
		source[0] = *static_cast<const uint32_t*>(pData);

	uint32_t words[MOD_WORDS];
	if (MASK < MASK_COUNT)
	{
		WeaponModsWire_WeaponWords(static_cast<const uint8_t*>(pStruct), static_cast<uint32_t>(source[0]), words);
	}
	else
	{
		// A mask is only readable with its weapon's info, so an unknown row sends none.
		const int nRow = *reinterpret_cast<const uint16_t*>(static_cast<const uint8_t*>(pStruct) + s_classMasks[MASK - MASK_COUNT].nClassIndexOffset);
		if (nRow < WEAPON_CLASS_ROWS && s_bClassKnown[nRow])
			WeaponModsExt_FileBits(s_infoByClass[nRow], static_cast<uint32_t>(source[0]), words);
		else
			words[0] = words[1] = words[2] = 0;
	}
	*static_cast<uint32_t*>(pOut) = words[WORD];
}

// The template's own table proxy sends its subtree only for smart ammo weapons.
static void* __fastcall WeaponModsWire_TableProxy(const void* pProp, const void* pStruct,
	const void* pData, void* pRecipients, int objectID)
{
	return const_cast<void*>(pData);
}

template <int MASK>
static constexpr DTExtendProxyFn s_wordProxies[MOD_WORDS] = {
	&WeaponModsWire_WordProxy<MASK, 0>,
	&WeaponModsWire_WordProxy<MASK, 1>,
	&WeaponModsWire_WordProxy<MASK, 2>,
};
static const DTExtendProxyFn* const s_maskWordProxies[MASK_COUNT + CLASS_MASK_COUNT] = {
	s_wordProxies<0>, s_wordProxies<1>, s_wordProxies<2>, s_wordProxies<3>,
	s_wordProxies<4>, s_wordProxies<5>, s_wordProxies<6>,
};

static uint8_t* WeaponModsWire_FindTable(void** tables, int count, const char* pszName)
{
	for (int i = 0; i < count; ++i)
	{
		const char* const tn = *reinterpret_cast<const char**>(reinterpret_cast<uintptr_t>(tables[i]) + ST_NETTABLENAME);
		if (tn && !strcmp(tn, pszName))
			return static_cast<uint8_t*>(tables[i]);
	}
	return nullptr;
}

// A collapsible DataTable prop whose proxy only forwards the struct (sent to everyone).
static const uint8_t* WeaponModsWire_FindDataTableTemplate(const uint8_t* pTable)
{
	const uint8_t* const props = *reinterpret_cast<const uint8_t* const*>(pTable + ST_PROPS);
	const int nProps = *reinterpret_cast<const int*>(pTable + ST_NPROPS);
	for (int j = 0; j < nProps; ++j)
	{
		const uint8_t* const prop = props + static_cast<uint64_t>(j) * SP_SIZE;
		const char* const name = *reinterpret_cast<const char* const*>(prop + SP_VARNAME);
		if (*reinterpret_cast<const int*>(prop + SP_TYPE) == static_cast<int>(SendPropType::DPT_DataTable)
			&& name && !strcmp(name, "m_smartAmmo"))
			return prop;
	}
	return nullptr;
}

static bool WeaponModsWire_Retype(int nMask, uint8_t* pProp, const uint8_t* pDataTableTemplate, const uint8_t* pTableTemplate)
{
	static const char* const kWordNames[MOD_WORDS] = { "[0000]", "[0001]", "[0002]" };

	// Null = the engine's plain int read of the field.
	const DTExtendProxyFn pfnSource = *reinterpret_cast<DTExtendProxyFn*>(pProp + 0x60);

	uint8_t* const pTable = static_cast<uint8_t*>(malloc(NR_SENDTABLE_SIZE));
	uint8_t* const pChildren = static_cast<uint8_t*>(malloc(MOD_WORDS * SP_SIZE));
	if (!pTable || !pChildren)
	{
		free(pTable);
		free(pChildren);
		return false;
	}
	memcpy(pTable, pTableTemplate, NR_SENDTABLE_SIZE);

	const char* const pszName = *reinterpret_cast<const char* const*>(pProp + SP_VARNAME);
	for (int w = 0; w < MOD_WORDS; ++w)
	{
		uint8_t* const pChild = pChildren + static_cast<uint64_t>(w) * SP_SIZE;
		memcpy(pChild, pProp, SP_SIZE);
		*reinterpret_cast<const char**>(pChild + SP_VARNAME) = kWordNames[w];
		*reinterpret_cast<int*>(pChild + SP_NBITS) = 32;
		*reinterpret_cast<int*>(pChild + SP_FLAGS) = 1; // UNSIGNED
		*reinterpret_cast<uintptr_t*>(pChild + SP_PARENTTABLE) = reinterpret_cast<uintptr_t>(pTable);
		*reinterpret_cast<uintptr_t*>(pChild + 0x60) = reinterpret_cast<uintptr_t>(s_maskWordProxies[nMask][w]);
	}
	s_sourceProxy[nMask] = pfnSource;

	*reinterpret_cast<uint8_t**>(pTable + ST_PROPS) = pChildren;
	*reinterpret_cast<int*>(pTable + ST_NPROPS) = MOD_WORDS;
	*reinterpret_cast<const char**>(pTable + ST_NETTABLENAME) = pszName;
	*reinterpret_cast<uintptr_t*>(pTable + 0x4C0) = 0;
	*reinterpret_cast<uintptr_t*>(pTable + 0x508) = 0;

	const uint8_t priority = *(pProp + SP_PRIORITY);
	memcpy(pProp, pDataTableTemplate, SP_SIZE);
	*reinterpret_cast<const char**>(pProp + SP_VARNAME) = pszName;
	*reinterpret_cast<int*>(pProp + SP_OFFSET) = 0;
	*reinterpret_cast<int*>(pProp + SP_NELEMENTS) = 1;
	*(pProp + SP_PRIORITY) = priority;
	*reinterpret_cast<uintptr_t*>(pProp + SP_CHILDTABLE) = reinterpret_cast<uintptr_t>(pTable);
	*reinterpret_cast<uintptr_t*>(pProp + SP_DATATABLEPROXY) = reinterpret_cast<uintptr_t>(&WeaponModsWire_TableProxy);
	return true;
}

// A realtime mod command stores index + 1 to add a mod and ~index to remove it.
static int WeaponModsWire_CmdIndex(int nCmd)
{
	return nCmd > 0 ? nCmd - 1 : ~nCmd;
}

// The script gate the engine applies to its own mod slots. A refusal or script error refuses the command.
static bool WeaponModsWire_ScriptAllowsModCmd(void* pPlayer, const uint8_t* pWeapon, int nMod, bool bAdd)
{
	const char* const pszMod = WeaponModsExt_ExtModName(*reinterpret_cast<const void* const*>(pWeapon + WEAPON_INFO_OFFSET), nMod);
	if (!pszMod || !g_pServerScript)
		return false;

	static const char kszCallback[] = "CodeCallback_WeaponModCommandCheckMods";
	const HSCRIPT hFunc = g_pServerScript->FindFunction(kszCallback, nullptr, nullptr);
	if (!hFunc)
		return true;
	const HSCRIPT hPlayer = reinterpret_cast<CBaseEntity*>(pPlayer)->GetScriptInstance();
	const HSCRIPT hWeapon = reinterpret_cast<CBaseEntity*>(const_cast<uint8_t*>(pWeapon))->GetScriptInstance();
	if (!hPlayer || !hWeapon)
		return false;

	ScriptVariant_t args[4];
	args[0] = hPlayer;
	args[1] = hWeapon;
	args[2] = pszMod;
	args[3] = bAdd;
	ScriptVariant_t ret;
	if (!ScriptErrorGuard_Execute(hFunc, args, 4, &ret, kszCallback))
		return false;
	return ret.m_type != FIELD_BOOLEAN || ret.m_bool;
}

static void(__fastcall* v_Player_RealtimeModCmd)(void* pPlayer, uint16_t nCmd) = nullptr;
static bool s_bRealtimeCmdsFromS30 = false;

// Low byte: the mod command. High byte: the weapon's slot, -1 for none. S30 has more main slots.
static void __fastcall Hook_Player_RealtimeModCmd(void* pPlayer, uint16_t nCmd)
{
	const int nS30Slot = static_cast<int8_t>(nCmd >> 8);
	const int nS30Cmd = static_cast<int8_t>(nCmd & 0xFF);
	static volatile LONG s_nDropLogged = 0;
	auto logDrop = [&](const char* pszWhy)
	{
		if (nS30Cmd != 0 && InterlockedIncrement(&s_nDropLogged) <= 32)
			Msg(eDLL_T::SERVER, "[MOD-CMD] cmd %d slot %d: %s\n", nS30Cmd, nS30Slot, pszWhy);
	};
	if (!s_bRealtimeCmdsFromS30 || !pPlayer || nS30Slot < 0 || nS30Cmd == 0)
	{
		logDrop("no slot -- engine default (active weapon)");
		v_Player_RealtimeModCmd(pPlayer, nCmd);
		return;
	}

	if (nS30Slot >= DEDI_MAIN_SLOTS && nS30Slot < S30_MAIN_SLOTS)
	{
		logDrop("S30-only main slot -- dropped");
		return;
	}
	const int nSlot = nS30Slot < DEDI_MAIN_SLOTS ? nS30Slot : nS30Slot - S30_MAIN_SLOTS + DEDI_MAIN_SLOTS;
	if (nSlot >= DEDI_MAIN_SLOTS + DEDI_OFFHAND_SLOTS)
	{
		logDrop("past the dedi offhand slots -- dropped");
		return;
	}

	const uint32_t nHandle = *reinterpret_cast<const uint32_t*>(
		static_cast<const uint8_t*>(pPlayer) + PLAYER_WEAPON_SLOTS_OFFSET + 4 * nSlot);
	if (nHandle == INVALID_EHANDLE_INDEX)
	{
		logDrop("empty dedi slot -- dropped");
		return;
	}
	const uint8_t* const pWeapon = static_cast<const uint8_t*>(SDKEntityState_Resolve(SDKEntityHandle(nHandle), ESide::Server));
	if (!pWeapon)
	{
		logDrop("slot weapon does not resolve -- dropped");
		return;
	}

	const int nMod = WeaponModsWire_CmdIndex(nS30Cmd);
	const bool bEngineSlot = nMod < WeaponModsExt_EngineSlots(*reinterpret_cast<const void* const*>(pWeapon + WEAPON_INFO_OFFSET));

	static volatile LONG s_nLogged = 0;
	if (InterlockedIncrement(&s_nLogged) <= 32)
	{
		Msg(eDLL_T::SERVER, "[MOD-CMD] %.32s %s: slot %d -> %d, mod %d%s\n",
			reinterpret_cast<const char*>(pWeapon + WEAPON_NAME_OFFSET), nS30Cmd > 0 ? "add" : "remove",
			nS30Slot, nSlot, nMod, bEngineSlot ? "" : " (past the engine slots, applied now)");
	}
	if (!bEngineSlot)
	{
		// The engine runs CodeCallback_WeaponModCommandCheckMods only for its own slots; scripts that swap
		// state on a toggle (Vantage canted sight) see this mod only through the callback.
		if (!WeaponModsWire_ScriptAllowsModCmd(pPlayer, pWeapon, nMod, nS30Cmd > 0))
			return;
		WeaponModsExt_SetFileMod(const_cast<uint8_t*>(pWeapon), nMod, nS30Cmd > 0);
		return;
	}

	// The client already applied the toggle; a weapon switch it causes must not be mirrored back.
	WeapSelMirror_SetSuppress(true);
	v_Player_RealtimeModCmd(pPlayer, static_cast<uint16_t>((nSlot << 8) | static_cast<uint8_t>(nS30Cmd)));
	WeapSelMirror_SetSuppress(false);
}

void WeaponModsWire_Install(void** tables, int count)
{
	uint8_t* const pWeaponTable = WeaponModsWire_FindTable(tables, count, "DT_WeaponX");
	if (!pWeaponTable)
	{
		Warning(eDLL_T::ENGINE, "[MODS-WIRE] DT_WeaponX not found -- mod masks stay Int\n");
		return;
	}
	const uint8_t* const pDataTableTemplate = WeaponModsWire_FindDataTableTemplate(pWeaponTable);
	const uint8_t* const pTableTemplate = pDataTableTemplate
		? *reinterpret_cast<const uint8_t* const*>(pDataTableTemplate + SP_CHILDTABLE) : nullptr;
	if (!pDataTableTemplate || !pTableTemplate)
	{
		Warning(eDLL_T::ENGINE, "[MODS-WIRE] no DataTable template in DT_WeaponX -- mod masks stay Int\n");
		return;
	}

	uint8_t* const props = *reinterpret_cast<uint8_t**>(pWeaponTable + ST_PROPS);
	const int nProps = *reinterpret_cast<const int*>(pWeaponTable + ST_NPROPS);
	int nDone = 0;
	for (int m = 0; m < MASK_COUNT; ++m)
	{
		uint8_t* pProp = nullptr;
		for (int j = 0; j < nProps && !pProp; ++j)
		{
			uint8_t* const prop = props + static_cast<uint64_t>(j) * SP_SIZE;
			const char* const name = *reinterpret_cast<const char* const*>(prop + SP_VARNAME);
			if (name && !strcmp(name, s_maskNames[m]))
				pProp = prop;
		}
		if (pProp && *reinterpret_cast<const int*>(pProp + SP_TYPE) == static_cast<int>(SendPropType::DPT_DataTable))
		{
			++nDone; // already retyped
			continue;
		}
		if (!pProp || *reinterpret_cast<const int*>(pProp + SP_TYPE) != static_cast<int>(SendPropType::DPT_Int))
		{
			Warning(eDLL_T::ENGINE, "[MODS-WIRE] %s: no Int prop in DT_WeaponX -- skipped\n", s_maskNames[m]);
			continue;
		}
		if (WeaponModsWire_Retype(m, pProp, pDataTableTemplate, pTableTemplate))
			++nDone;
		else
			Warning(eDLL_T::ENGINE, "[MODS-WIRE] %s: retype failed -- stays Int\n", s_maskNames[m]);
	}
	Warning(eDLL_T::ENGINE, "[MODS-WIRE] %d of %d mod masks sent as 3 x Int32\n", nDone, MASK_COUNT);

	int nClassDone = 0;
	for (int c = 0; c < CLASS_MASK_COUNT; ++c)
	{
		uint8_t* const pTable = WeaponModsWire_FindTable(tables, count, s_classMasks[c].pszTable);
		uint8_t* pProp = nullptr;
		uint8_t* const classProps = pTable ? *reinterpret_cast<uint8_t**>(pTable + ST_PROPS) : nullptr;
		const int nClassProps = pTable ? *reinterpret_cast<const int*>(pTable + ST_NPROPS) : 0;
		for (int j = 0; j < nClassProps && !pProp; ++j)
		{
			uint8_t* const prop = classProps + static_cast<uint64_t>(j) * SP_SIZE;
			const char* const name = *reinterpret_cast<const char* const*>(prop + SP_VARNAME);
			if (name && !strcmp(name, s_classMasks[c].pszProp))
				pProp = prop;
		}
		if (pProp && *reinterpret_cast<const int*>(pProp + SP_TYPE) == static_cast<int>(SendPropType::DPT_DataTable))
			++nClassDone;
		else if (pProp && *reinterpret_cast<const int*>(pProp + SP_TYPE) == static_cast<int>(SendPropType::DPT_Int)
			&& WeaponModsWire_Retype(MASK_COUNT + c, pProp, pDataTableTemplate, pTableTemplate))
			++nClassDone;
		else
			Warning(eDLL_T::ENGINE, "[MODS-WIRE] %s.%s not retyped -- the client drops it\n", s_classMasks[c].pszTable, s_classMasks[c].pszProp);
	}
	Warning(eDLL_T::ENGINE, "[MODS-WIRE] %d of %d projectile mod masks sent as 3 x Int32\n", nClassDone, CLASS_MASK_COUNT);

	s_bRealtimeCmdsFromS30 = true;
}

void VWeaponModsWire::GetFun(void) const
{
	Module_FindPattern(g_GameDll, "40 55 48 83 EC 40 0F B7 C2 48 8B E9 66 C1 E8 08 84 C0 0F 88")
		.GetPtr(v_Player_RealtimeModCmd);
}

void VWeaponModsWire::GetAdr(void) const
{
	LogFunAdr("Player_RealtimeModCmd", v_Player_RealtimeModCmd);
}

void VWeaponModsWire::Detour(const bool bAttach) const
{
	if (v_Player_RealtimeModCmd)
		DetourSetup(&v_Player_RealtimeModCmd, &Hook_Player_RealtimeModCmd, bAttach);
}
