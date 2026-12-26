//=============================================================================//
//
// Purpose: map editor extra-pak natives on the S30 CLIENT VM. Loads another
// map's base pak (paks\Win64\<map>.rpak) so the editor can spawn its props.
//
// S21 also re-armed its stub model-precache sweep once such a pak landed. The
// S30 client has no such sweep: a model precached after the pak is resident
// resolves on its own, and the editor only spawns props once the status reads
// loaded.
//
//=============================================================================//
#include <cstdio>
#include <cstring>
#include <string>
#include "bridge_handshake.h"
#include "natives.h"
#include "pak_preload.h"
#include "s30_log.h"
#include "script_natives.h"

static const int kMaxExtraMapPaks = 3;

// [A-Za-z0-9_]{3,63}, an mp_rr_ level, never one of its client/loadscreen side paks.
static bool MapEdit_IsMapName(const std::string& name)
{
	if (name.size() < 7 || name.size() > 63 || _strnicmp(name.c_str(), "mp_rr_", 6) != 0)
		return false;
	for (const char c : name)
	{
		if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_'))
			return false;
	}
	static const char* const s_pszSideSuffixes[] = { "_client_perm", "_client_temp", "_loadscreen" };
	for (const char* pszSuffix : s_pszSideSuffixes)
	{
		const size_t n = strlen(pszSuffix);
		if (name.size() > n && !_stricmp(name.c_str() + name.size() - n, pszSuffix))
			return false;
	}
	return true;
}

static int64_t ClientScript_MapEdit_RequestMapPak(HSQUIRRELVM_S30 v)
{
	std::string map;
	if (!S30Sq_GetStringBounded(v, 1, map, 63) || !MapEdit_IsMapName(map))
	{
		S30Log("[MAPEDIT-PAK] MapEdit_RequestMapPak rejected: bad map name\n");
		return S30Sq_ReturnBool(v, false);
	}
	char szLevel[64] = {}, szMode[64] = {};
	S30Bridge_AcceptedLevel(szLevel, sizeof(szLevel), szMode, sizeof(szMode));
	if (szLevel[0] && !_stricmp(szLevel, map.c_str()))
	{
		S30Log("[MAPEDIT-PAK] MapEdit_RequestMapPak rejected: '%s' is the current level\n", map.c_str());
		return S30Sq_ReturnBool(v, false);
	}
	const std::string file = map + ".rpak";
	if (S30PakPreload_ExtraStatus(file.c_str()) >= 0)
	{
		S30Log("[MAPEDIT-PAK] MapEdit_RequestMapPak rejected: '%s' already requested\n", map.c_str());
		return S30Sq_ReturnBool(v, false);
	}
	if (S30PakPreload_ExtraActive() >= kMaxExtraMapPaks)
	{
		S30Log("[MAPEDIT-PAK] MapEdit_RequestMapPak rejected: '%s' over the cap of %d\n", map.c_str(), kMaxExtraMapPaks);
		return S30Sq_ReturnBool(v, false);
	}
	if (!S30PakPreload_RequestExtra(file.c_str()))
	{
		S30Log("[MAPEDIT-PAK] MapEdit_RequestMapPak rejected: '%s' not on disk or the pak loader is unresolved\n", file.c_str());
		return S30Sq_ReturnBool(v, false);
	}
	S30Log("[MAPEDIT-PAK] requested '%s'\n", file.c_str());
	return S30Sq_ReturnBool(v, true);
}

// 1 loaded, 0 loading, -1 failed or never requested.
static int64_t ClientScript_MapEdit_MapPakStatus(HSQUIRRELVM_S30 v)
{
	std::string map;
	if (!S30Sq_GetStringBounded(v, 1, map, 63) || !MapEdit_IsMapName(map))
		return S30Sq_ReturnInt(v, -1);
	return S30Sq_ReturnInt(v, S30PakPreload_ExtraStatus((map + ".rpak").c_str()));
}

static int64_t ClientScript_MapEdit_ActivePakCount(HSQUIRRELVM_S30 v)
{
	return S30Sq_ReturnInt(v, S30PakPreload_ExtraActive());
}

void S30MapEditPaks_Register(void)
{
	S30Natives_Add(S30_VM_CLIENT, "MapEdit_RequestMapPak", "bool", "string mapName", ClientScript_MapEdit_RequestMapPak);
	S30Natives_Add(S30_VM_CLIENT, "MapEdit_MapPakStatus", "int", "string mapName", ClientScript_MapEdit_MapPakStatus);
	S30Natives_Add(S30_VM_CLIENT, "MapEdit_ActivePakCount", "int", "", ClientScript_MapEdit_ActivePakCount);
}
