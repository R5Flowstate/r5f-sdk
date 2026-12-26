//=============================================================================//
//
// Purpose: m_classModsActive in the S30 wire shape.
//
// The dedi keeps the active class mods in one Int64; S30 receives an Array of two
// Int64 words. The native Int64 stays where it is as the array's element
// template and a DPT_Array prop is inserted right after it, shaped like the
// player's own m_passives pair. Word 0 is the dedi mask, word 1 is always 0
// (the dedi has no class mod index past 63).
//
//=============================================================================//
#include "core/stdafx.h"
#include "game/shared/dt_extend.h"
#include "class_mods_wire.h"

static constexpr const char* CLASS_MODS_NAME = "m_classModsActive";
static constexpr const char* PASSIVES_NAME = "m_passives";
static constexpr int CLASS_MODS_WORDS = 2;
static constexpr int CLASS_MODS_WORD_SIZE = 8;
static constexpr int SEND_TYPE_INT64 = 7;
static constexpr int SEND_TYPE_ARRAY = 5;

static void __fastcall ClassModsWire_WordProxy(void* /*pProp*/, void* /*pStruct*/,
	void* pData, void* pOut, int iElement, int /*objectID*/)
{
	if (!pOut)
		return;
	memset(pOut, 0, 24);
	if (iElement == 0 && pData)
		*static_cast<uint64_t*>(pOut) = *static_cast<const uint64_t*>(pData);
}

static uint8_t* ClassModsWire_FindTable(void** tables, int count, const char* pszName)
{
	for (int i = 0; tables && i < count; ++i)
	{
		uint8_t* const table = static_cast<uint8_t*>(tables[i]);
		const char* const pszTable = table ? *reinterpret_cast<const char**>(table + ST_NETTABLENAME) : nullptr;
		if (pszTable && strcmp(pszTable, pszName) == 0)
			return table;
	}
	return nullptr;
}

static int ClassModsWire_FindProp(const uint8_t* table, const char* pszName, int nType)
{
	const uint8_t* const props = *reinterpret_cast<const uint8_t* const*>(table + ST_PROPS);
	const int nProps = *reinterpret_cast<const int*>(table + ST_NPROPS);
	for (int i = 0; props && i < nProps && i < 4096; ++i)
	{
		const uint8_t* const p = props + static_cast<uint64_t>(i) * SP_SIZE;
		const char* const pszProp = *reinterpret_cast<const char* const*>(p + SP_VARNAME);
		if (*reinterpret_cast<const int*>(p + SP_TYPE) == nType && pszProp && strcmp(pszProp, pszName) == 0)
			return i;
	}
	return -1;
}

static bool ClassModsWire_InstallTable(uint8_t* table, const uint8_t* passivesTemplate, const uint8_t* passivesArray)
{
	const char* const pszTable = *reinterpret_cast<const char**>(table + ST_NETTABLENAME);
	if (ClassModsWire_FindProp(table, CLASS_MODS_NAME, SEND_TYPE_ARRAY) >= 0)
		return true;

	const int nIdx = ClassModsWire_FindProp(table, CLASS_MODS_NAME, SEND_TYPE_INT64);
	if (nIdx < 0)
	{
		Warning(eDLL_T::ENGINE, "[CLASSMODS-WIRE] %s has no Int64 %s -- left as is\n", pszTable, CLASS_MODS_NAME);
		return false;
	}

	const uint8_t* const oldProps = *reinterpret_cast<const uint8_t* const*>(table + ST_PROPS);
	const int nOld = *reinterpret_cast<const int*>(table + ST_NPROPS);
	uint8_t* const newProps = static_cast<uint8_t*>(calloc(static_cast<size_t>(nOld) + 1, SP_SIZE));
	if (!newProps)
		return false;

	memcpy(newProps, oldProps, static_cast<size_t>(nIdx + 1) * SP_SIZE);
	memcpy(newProps + static_cast<uint64_t>(nIdx + 2) * SP_SIZE, oldProps + static_cast<uint64_t>(nIdx + 1) * SP_SIZE,
		static_cast<size_t>(nOld - nIdx - 1) * SP_SIZE);

	uint8_t* const tmpl = newProps + static_cast<uint64_t>(nIdx) * SP_SIZE;
	uint8_t* const arr = tmpl + SP_SIZE;
	const int nOffset = *reinterpret_cast<const int*>(tmpl + SP_OFFSET);

	*reinterpret_cast<int*>(tmpl + SP_FLAGS) = *reinterpret_cast<const int*>(passivesTemplate + SP_FLAGS);
	*reinterpret_cast<uintptr_t*>(tmpl + 0x60) = reinterpret_cast<uintptr_t>(&ClassModsWire_WordProxy);

	memcpy(arr, passivesArray, SP_SIZE);
	*reinterpret_cast<const char**>(arr + SP_VARNAME) = CLASS_MODS_NAME;
	*reinterpret_cast<int*>(arr + SP_OFFSET) = nOffset;
	*reinterpret_cast<int*>(arr + SP_NELEMENTS) = CLASS_MODS_WORDS;
	*reinterpret_cast<int*>(arr + SP_SIZEOFVAR) = CLASS_MODS_WORDS * CLASS_MODS_WORD_SIZE;
	*reinterpret_cast<uint8_t*>(arr + SP_PRIORITY) = *reinterpret_cast<const uint8_t*>(tmpl + SP_PRIORITY);
	*reinterpret_cast<uintptr_t*>(arr + SP_ARRAYPROP) = reinterpret_cast<uintptr_t>(tmpl);
	*reinterpret_cast<uintptr_t*>(arr + SP_PARENTTABLE) = reinterpret_cast<uintptr_t>(table);

	*reinterpret_cast<uint8_t**>(table + ST_PROPS) = newProps;
	*reinterpret_cast<int*>(table + ST_NPROPS) = nOld + 1;

	Msg(eDLL_T::ENGINE, "[CLASSMODS-WIRE] %s.%s: Int64 at 0x%X -> Array[%d] (template flags 0x%X)\n",
		pszTable, CLASS_MODS_NAME, nOffset, CLASS_MODS_WORDS, *reinterpret_cast<const int*>(tmpl + SP_FLAGS));
	return true;
}

void ClassModsWire_Install(void** tables, int count)
{
	uint8_t* const player = ClassModsWire_FindTable(tables, count, "DT_Player");
	const int nPassives = player ? ClassModsWire_FindProp(player, PASSIVES_NAME, SEND_TYPE_ARRAY) : -1;
	if (nPassives <= 0)
	{
		Warning(eDLL_T::ENGINE, "[CLASSMODS-WIRE] DT_Player.%s array not found -- class mods keep the Int64 shape\n", PASSIVES_NAME);
		return;
	}

	const uint8_t* const props = *reinterpret_cast<const uint8_t* const*>(player + ST_PROPS);
	uint8_t passivesArray[SP_SIZE];
	uint8_t passivesTemplate[SP_SIZE];
	memcpy(passivesArray, props + static_cast<uint64_t>(nPassives) * SP_SIZE, SP_SIZE);
	memcpy(passivesTemplate, props + static_cast<uint64_t>(nPassives - 1) * SP_SIZE, SP_SIZE);

	const char* const pszTmpl = *reinterpret_cast<const char* const*>(passivesTemplate + SP_VARNAME);
	if (!pszTmpl || strcmp(pszTmpl, PASSIVES_NAME) != 0
		|| *reinterpret_cast<const int*>(passivesArray + SP_ELEMSTRIDE) != CLASS_MODS_WORD_SIZE)
	{
		Warning(eDLL_T::ENGINE, "[CLASSMODS-WIRE] DT_Player.%s is not an Int64 [template, array] pair (stride %d) -- class mods keep the Int64 shape\n",
			PASSIVES_NAME, *reinterpret_cast<const int*>(passivesArray + SP_ELEMSTRIDE));
		return;
	}

	ClassModsWire_InstallTable(player, passivesTemplate, passivesArray);
	if (uint8_t* const decoy = ClassModsWire_FindTable(tables, count, "DT_PlayerDecoy"))
		ClassModsWire_InstallTable(decoy, passivesTemplate, passivesArray);
	else
		Warning(eDLL_T::ENGINE, "[CLASSMODS-WIRE] DT_PlayerDecoy not found -- decoy class mods keep the Int64 shape\n");
}
