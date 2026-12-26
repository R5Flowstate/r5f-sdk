//=============================================================================//
// Purpose: Load weapon KeyValues from loose disk .txt files.
//=============================================================================//

#include "core/stdafx.h"
#include "weapon_kv_disk.h"
#include "common/global.h"
#include "tier0/dbg.h"
#include "tier1/cvar.h"
#include "tier1/strtools.h"
#include "filesystem/filesystem.h"
#include "pluginsystem/modsystem.h"

#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <cstdint>
#include <climits>
#include <string>
#include <mutex>
#include <unordered_map>

// MemAllocator_s ABI: the object's first qword is Alloc(self, size, align, flag).
typedef void* (__fastcall* RTechAlloc_fn)(void* self, size_t size, size_t align, int flag);

static ConVar weapon_kv_disk(
	"weapon_kv_disk", "1", FCVAR_RELEASE,
	"When 1, a loose scripts/weapons/<name>.txt under platform/ fully replaces "
	"the packed weapon KV: the .txt is parsed and a KVGroup is built from it, so "
	"you can modify/add/remove any entry. 0 = packed weapon data only. 1 = default.");

// Built disk groups, keyed by weapon name. Bounded (one per unique weapon); the
// group lives for the process (like the packed data). NULL is never cached, so a
// weapon with no disk file falls through to the pak on every parse.
static std::unordered_map<std::string, void*> s_diskGroups;
static std::mutex s_diskGroupsMtx;

// Per-build diagnostics (reset each BuildDiskWeaponGroup call).
static thread_local int s_tls_nUnsignedNegRecovered = 0;

// Exact rtech HashName -- aligned variant for 4-aligned strings, unaligned else
// (same result; matches the pak + parser KVKEY hashes). Returns the u32 keyHash.
static uint32_t KV_Hash(const char* name)
{
	if (!name)
		return 0;
	const bool aligned = (reinterpret_cast<uintptr_t>(name) & 3) == 0;
	return static_cast<uint32_t>(aligned ? v_KVHashAligned_S21(name)
										 : v_KVHashUnaligned_S21(name));
}

// A plain decimal number is [0-9] plus only + -. e E, with at least one digit.
static bool KV_IsPlainNumeric(const char* s)
{
	if (!s || !*s)
		return false;
	bool hasDigit = false;
	for (const char* p = s; *p; ++p)
	{
		const char c = *p;
		if (c >= '0' && c <= '9')
			hasDigit = true;
		else if (c != '+' && c != '-' && c != '.' && c != 'e' && c != 'E')
			return false;
	}
	return hasDigit;
}

// True when the string is an integer form (no decimal point / exponent). Leading
// +/- is allowed. Used to separate int recovery from the float path.
static bool KV_IsIntegerForm(const char* s)
{
	if (!s || !*s)
		return false;
	if (*s == '+' || *s == '-')
		++s;
	if (!*s)
		return false;
	for (const char* p = s; *p; ++p)
	{
		if (*p < '0' || *p > '9')
			return false;
	}
	return true;
}

// Dump-as-unsigned negatives: recover via signed reinterpret when the bit pattern fits int32.
static bool KV_TryParseInt32(const char* s, int* out)
{
	if (!s || !out || !KV_IsIntegerForm(s))
		return false;

	char* end = nullptr;
	if (s[0] == '-' || s[0] == '+')
	{
		const long long iv = strtoll(s, &end, 10);
		if (!end || *end != '\0' || iv < INT_MIN || iv > INT_MAX)
			return false;
		*out = static_cast<int>(iv);
		return true;
	}

	// Unsigned digit string. Prefer signed recovery of dump-as-u64 negatives
	// (high bit set, value fits int32 when reinterpreted as int64).
	const unsigned long long uv = strtoull(s, &end, 10);
	if (!end || *end != '\0')
		return false;

	const long long asSigned = static_cast<long long>(uv);
	if (asSigned >= INT_MIN && asSigned <= INT_MAX)
	{
		// Count only the dump-as-unsigned case (high bit set as int64).
		if (asSigned < 0)
			++s_tls_nUnsignedNegRecovered;
		*out = static_cast<int>(asSigned);
		return true;
	}
	return false;
}

// Deep-copy a C string via the rtech globalHeap (same allocator MergeOverrides
// uses). Returns nullptr on failure; caller should fall back to aliasing.
static const char* KV_DupString(void* gh, RTechAlloc_fn alloc, const char* s)
{
	if (!s || !gh || !alloc)
		return s;
	size_t n = 0;
	while (s[n])
		++n;
	++n; // NUL
	void* buf = alloc(gh, n, 1, 0);
	if (!buf)
		return s;
	std::memcpy(buf, s, n);
	return reinterpret_cast<const char*>(buf);
}

// 24B KVValue from a text value; numeric strings become INT/FLOAT.
static void KV_SetValueString(char* const v, const char* s, void* const gh, RTechAlloc_fn alloc)
{
	if (!s)
		s = "";

	// KVValue: dataType@0xC (0=INT,1=FLOAT,2=STRING), value@0x10 (8B union).
	if (KV_IsPlainNumeric(s))
	{
		int iv = 0;
		if (KV_TryParseInt32(s, &iv))
		{
			*reinterpret_cast<long long*>(v + 0x10) = static_cast<long long>(iv);
			*reinterpret_cast<uint32_t*>(v + 0x0C) = 0;   // INT
			return;
		}
		char* end = nullptr;
		const double fv = strtod(s, &end);
		if (end && *end == '\0')
		{
			*reinterpret_cast<uint32_t*>(v + 0x14) = 0;
			*reinterpret_cast<float*>(v + 0x10) = static_cast<float>(fv);
			*reinterpret_cast<uint32_t*>(v + 0x0C) = 1;   // FLOAT
			return;
		}
	}
	// Vectors ("0 13 -0.15"), paths, enum names, multipliers ("*0.85"), etc.
	// Deep-copy into the rtech heap so the value outlives the parse tree.
	*reinterpret_cast<const char**>(v + 0x10) = KV_DupString(gh, alloc, s);
	*reinterpret_cast<uint32_t*>(v + 0x0C) = 2;            // STRING
}

static void KV_SetValueFromSdk(char* const v, KeyValues* const node, void* const gh, RTechAlloc_fn alloc)
{
	switch (node->GetDataType())
	{
	case TYPE_STRING:
		KV_SetValueString(v, node->GetString(), gh, alloc);
		break;
	case TYPE_INT:
	case TYPE_PTR:
		*reinterpret_cast<long long*>(v + 0x10) = static_cast<long long>(node->GetInt(nullptr, 0));
		*reinterpret_cast<uint32_t*>(v + 0x0C) = 0;            // INT
		break;
	case TYPE_FLOAT:
		*reinterpret_cast<uint32_t*>(v + 0x14) = 0;
		*reinterpret_cast<float*>(v + 0x10) = node->GetFloat(nullptr, 0.0f);
		*reinterpret_cast<uint32_t*>(v + 0x0C) = 1;            // FLOAT
		break;
	default:   // wstring/uint64/other -- absent in weapon KV; safe INT 0.
		*reinterpret_cast<long long*>(v + 0x10) = 0;
		*reinterpret_cast<uint32_t*>(v + 0x0C) = 0;
		break;
	}
}

// Recursively build KVGroup `outGroup` from the children of SDK KeyValues `kvNode`.
// outGroup must be a zeroed 48B block; its keyName/keyHash are set by the caller.
static void KV_BuildGroup(KeyValues* const kvNode, void* const outGroup, void* const gh,
	RTechAlloc_fn alloc, const int depth, int& nV, int& nG)
{
	char* const g = reinterpret_cast<char*>(outGroup);
	if (depth > 64)
		return;

	uint16_t valueCount = 0, groupCount = 0;
	int guard = 0;
	for (KeyValues* c = kvNode->GetFirstSubKey(); c && ++guard < 8192; c = c->GetNextKey())
	{
		if (c->GetDataType() == TYPE_NONE)
			++groupCount;
		else
			++valueCount;
	}
	nV = valueCount; nG = groupCount;

	char* values = valueCount ? reinterpret_cast<char*>(alloc(gh, 24ull * valueCount, 8, 0)) : nullptr;
	char* groups = groupCount ? reinterpret_cast<char*>(alloc(gh, 48ull * groupCount, 8, 0)) : nullptr;

	*reinterpret_cast<uint16_t*>(g + 0x0C) = valueCount;
	*reinterpret_cast<uint16_t*>(g + 0x0E) = groupCount;
	*reinterpret_cast<void**>(g + 0x10) = values;
	*reinterpret_cast<void**>(g + 0x18) = groups;
	*reinterpret_cast<void**>(g + 0x20) = nullptr;   // valueOrder (null -> linear lookup)
	*reinterpret_cast<void**>(g + 0x28) = nullptr;   // groupOrder

	uint16_t vi = 0, gi = 0;
	guard = 0;
	for (KeyValues* c = kvNode->GetFirstSubKey(); c && ++guard < 8192; c = c->GetNextKey())
	{
		// Node names come from the KeyValues symbol pool; the parsed tree is kept
		// for the process lifetime, so no copy is needed.
		const char* const name = c->GetName();
		const uint32_t h = KV_Hash(name);
		if (c->GetDataType() == TYPE_NONE)   // subgroup
		{
			if (!groups || gi >= groupCount)
				continue;
			char* sg = groups + static_cast<size_t>(gi++) * 48;
			std::memset(sg, 0, 48);
			*reinterpret_cast<const char**>(sg + 0x00) = name;
			*reinterpret_cast<uint32_t*>(sg + 0x08) = h;
			int sv = 0, sgc = 0;
			KV_BuildGroup(c, sg, gh, alloc, depth + 1, sv, sgc);
		}
		else           // value
		{
			if (!values || vi >= valueCount)
				continue;
			char* v = values + static_cast<size_t>(vi++) * 24;
			std::memset(v, 0, 24);
			*reinterpret_cast<const char**>(v + 0x00) = name;
			*reinterpret_cast<uint32_t*>(v + 0x08) = h;
			KV_SetValueFromSdk(v, c, gh, alloc);
		}
	}
}

//-----------------------------------------------------------------------------
// Parse platform/scripts/weapons/<name>.txt; NULL falls back to packed.
//-----------------------------------------------------------------------------
// A weapon name is path-shaped, so gate it before it reaches a file open.
static bool WeaponKV_NameIsSafe(const char* weaponName)
{
	if (!weaponName || !weaponName[0])
		return false;

	if (V_strlen(weaponName) > 64)
		return false;

	if (V_strstr(weaponName, "..")
		|| strchr(weaponName, '/')
		|| strchr(weaponName, '\\'))
	{
		return false;
	}

	return true;
}

// True when the weapon file name carries the mod's namespace ("<ns>__...").
static bool WeaponKV_OwnedByMod(const char* weaponName, const CModSystem::ModInstance_t* const mod)
{
	if (!weaponName || !mod)
		return false;

	const char* const pszNs = mod->nameSpace.String();
	const size_t nNs = static_cast<size_t>(mod->nameSpace.Length());
	if (!nNs)
		return false;

	return V_strlen(weaponName) > nNs + 2
		&& _strnicmp(weaponName, pszNs, nNs) == 0
		&& weaponName[nNs] == '_' && weaponName[nNs + 1] == '_';
}

// True when the mod declares the weapon in its mod.vdf "Weapons" block.
static bool WeaponKV_DeclaredByMod(const char* weaponName, const CModSystem::ModInstance_t* const mod)
{
	if (!weaponName || !mod)
		return false;

	FOR_EACH_VEC(mod->weapons, i)
	{
		if (!V_stricmp(mod->weapons[i].String(), weaponName))
			return true;
	}
	return false;
}

static constexpr ssize_t kWeaponKVDiskMaxBytes = 4 * 1024 * 1024;

static bool WeaponKV_ReadWholeFile(const char* const pszPath, const char* const pszPathID, std::string& out)
{
	if (!pszPath || !pszPath[0] || !FileSystem())
		return false;

	const FileHandle_t hFile = FileSystem()->Open(pszPath, "rb", pszPathID);
	if (!hFile)
		return false;

	const ssize_t nSize = FileSystem()->Size(hFile);
	bool bOk = false;
	if (nSize > 0 && nSize <= kWeaponKVDiskMaxBytes)
	{
		out.resize(static_cast<size_t>(nSize));
		const ssize_t nRead = FileSystem()->Read(&out[0], nSize, hFile);
		bOk = nRead == nSize;
	}
	FileSystem()->Close(hFile);
	return bOk;
}

static bool WeaponKV_ReadModFile(const char* const pszModRel, std::string& out,
	char* const pszUsed, const size_t nUsed)
{
	if (pszUsed && nUsed)
		pszUsed[0] = '\0';

	if (WeaponKV_ReadWholeFile(pszModRel, "GAME", out))
	{
		if (pszUsed && nUsed)
			V_strncpy(pszUsed, pszModRel, nUsed);
		return true;
	}

	char exeDir[MAX_PATH] = {};
	if (!GetModuleFileNameA(NULL, exeDir, sizeof(exeDir)))
		return false;
	char* pSlash = strrchr(exeDir, '\\');
	if (!pSlash)
		pSlash = strrchr(exeDir, '/');
	if (!pSlash)
		return false;
	*pSlash = '\0';

	char abs[MAX_PATH * 2] = {};
	if (_snprintf_s(abs, sizeof(abs), _TRUNCATE, "%s\\%s", exeDir, pszModRel) <= 0)
		return false;
	for (char* q = abs; *q; ++q)
	{
		if (*q == '/')
			*q = '\\';
	}

	if (WeaponKV_ReadWholeFile(abs, nullptr, out))
	{
		if (pszUsed && nUsed)
			V_strncpy(pszUsed, abs, nUsed);
		return true;
	}
	return false;
}

// Enabled mods serve only files they own; the base install always wins.
// A declared (non-namespaced) name must also be absent from the packed data and
// claimed by exactly one enabled mod, so a mod can never replace a stock weapon.
static bool LoadModWeaponText(const char* const weaponName, std::string& outText)
{
	if (!WeaponKV_NameIsSafe(weaponName) || !ModSystem()->IsEnabled())
		return false;

	char rel[MAX_PATH];
	V_snprintf(rel, sizeof(rel), "scripts/weapons/%s.txt", weaponName);

	bool bLoaded = false;
	ModSystem()->LockModList();

	int nDeclaring = 0;
	FOR_EACH_VEC(ModSystem()->GetResolvedModList(), i)
	{
		const CModSystem::ModInstance_t* const mod = ModSystem()->GetResolvedModList()[i];
		if (mod && mod->IsEnabled() && WeaponKV_DeclaredByMod(weaponName, mod))
			++nDeclaring;
	}

	bool bDeclaredUsable = nDeclaring == 1;
	if (nDeclaring > 1)
	{
		Warning(eDLL_T::FS, "[WEAP-DISK] weapon '%s' is declared by %d enabled mods -- none of them serve it\n",
			weaponName, nDeclaring);
	}
	else if (nDeclaring == 1 && v_ReadKVWeaponFile_S21 && v_ReadKVWeaponFile_S21(weaponName))
	{
		Warning(eDLL_T::FS, "[WEAP-DISK] weapon '%s' exists in the packed data -- a mod may not replace it\n",
			weaponName);
		bDeclaredUsable = false;
	}

	FOR_EACH_VEC(ModSystem()->GetResolvedModList(), i)
	{
		const CModSystem::ModInstance_t* const mod = ModSystem()->GetResolvedModList()[i];
		if (!mod || !mod->IsEnabled())
			continue;
		if (!WeaponKV_OwnedByMod(weaponName, mod)
			&& !(bDeclaredUsable && WeaponKV_DeclaredByMod(weaponName, mod)))
			continue;

		const CUtlString modRel = mod->GetBasePath() + rel;
		char used[MAX_PATH * 2] = {};
		if (WeaponKV_ReadModFile(modRel.String(), outText, used, sizeof(used)))
		{
			Msg(eDLL_T::FS, "[WEAP-DISK] loaded '%s' from mod '%s' ('%s')\n",
				weaponName, mod->id.String(), used);
			bLoaded = true;
			break;
		}
	}

	ModSystem()->UnlockModList();
	return bLoaded;
}

static void* BuildDiskWeaponGroup(const char* weaponName)
{
	void* const globalHeap = g_ppRTechGlobalHeap_S21 ? *g_ppRTechGlobalHeap_S21 : nullptr;
	if (!globalHeap || !g_pKVSymbolTable_S21 || !v_KVHashAligned_S21 || !v_KVHashUnaligned_S21)
		return nullptr;

	if (!WeaponKV_NameIsSafe(weaponName))
	{
		Warning(eDLL_T::FS, "[WEAP-DISK] refused unsafe weapon name\n");
		return nullptr;
	}

	std::string text;
	char rel[260];
	std::snprintf(rel, sizeof(rel), "scripts/weapons/%s.txt", weaponName);
	const bool bLoaded = WeaponKV_ReadWholeFile(rel, "GAME", text);
	if (!bLoaded)
	{
		if (!LoadModWeaponText(weaponName, text))
			return nullptr;
	}

	ModSystem_ApplyWeaponPatches(weaponName, text);

	// The tree is kept for the process lifetime; group names alias its symbol strings.
	KeyValues* const rootKV = new KeyValues("WeaponData");
	if (!rootKV->LoadFromBuffer(weaponName, text.c_str(), nullptr, nullptr))
	{
		Warning(eDLL_T::FS, "[WEAP-DISK] '%s' failed to parse; packed data stays\n", weaponName);
		return nullptr;
	}

	RTechAlloc_fn alloc = *reinterpret_cast<RTechAlloc_fn*>(globalHeap);
	void* group = alloc(globalHeap, 48, 8, 0);
	if (!group)
		return nullptr;
	std::memset(group, 0, 48);

	// Root group name = the file's outer block name (cosmetic; the caller reads
	// the group's children, not its own name).
	const char* const rootName = rootKV->GetName();
	*reinterpret_cast<const char**>(reinterpret_cast<char*>(group) + 0x00) = rootName;
	*reinterpret_cast<uint32_t*>(reinterpret_cast<char*>(group) + 0x08) = KV_Hash(rootName);

	s_tls_nUnsignedNegRecovered = 0;
	int nV = 0, nG = 0;
	KV_BuildGroup(rootKV, group, globalHeap, alloc, 0, nV, nG);
	(void)nV;
	(void)nG;

	return group;
}

void WeaponKVDisk_DropCache(void)
{
	std::lock_guard<std::mutex> lk(s_diskGroupsMtx);
	s_diskGroups.clear();
}

//-----------------------------------------------------------------------------
static void* __fastcall Hook_ReadKVWeaponFile_S21(const char* weaponName)
{
	if (!weaponName || !v_ReadKVWeaponFile_S21 || !weapon_kv_disk.GetBool()
		|| !v_KV_LoadFromFile_S21 || !g_ppRTechGlobalHeap_S21
		|| !g_pKVSymbolTable_S21 || !v_KVHashAligned_S21 || !v_KVHashUnaligned_S21)
	{
		return v_ReadKVWeaponFile_S21 ? v_ReadKVWeaponFile_S21(weaponName) : nullptr;
	}

	// Already built this weapon from disk?
	{
		std::lock_guard<std::mutex> lk(s_diskGroupsMtx);
		auto it = s_diskGroups.find(weaponName);
		if (it != s_diskGroups.end())
			return it->second;
	}

	// Build outside the lock; a concurrent double-build discards the loser.
	void* diskGroup = BuildDiskWeaponGroup(weaponName);
	if (!diskGroup)
		return v_ReadKVWeaponFile_S21(weaponName);   // no disk file / parse fail -> packed

	std::lock_guard<std::mutex> lk(s_diskGroupsMtx);
	auto res = s_diskGroups.emplace(weaponName, diskGroup);
	return res.second ? diskGroup : res.first->second;   // keep the race winner
}

//-----------------------------------------------------------------------------
void VWeaponKVDiskS21::GetFun(void) const
{
	// ReadKVWeaponFile.
	Module_FindPattern(g_GameDll,
		"40 55 53 56 57 41 56 48 8D AC 24 ?? ?? ?? ?? 48 81 EC ?? ?? ?? ?? 48 8B D9")
		.GetPtr(v_ReadKVWeaponFile_S21);

	// KeyValues::LoadFromFile_Internal.
	Module_FindPattern(g_GameDll,
		"48 89 5C 24 ?? 48 89 74 24 ?? 48 89 7C 24 ?? 55 41 54 41 55 41 56 41 57 "
		"48 8D 6C 24 ?? 48 81 EC ?? ?? ?? ?? 48 8B 05 ?? ?? ?? ?? 4D 8B F0")
		.GetPtr(v_KV_LoadFromFile_S21);

	// rtech HashName aligned / unaligned.
	Module_FindPattern(g_GameDll,
		"48 89 5C 24 ?? 48 89 6C 24 ?? 48 89 74 24 ?? 48 89 7C 24 ?? 41 56 45 33 C9")
		.GetPtr(v_KVHashAligned_S21);
	Module_FindPattern(g_GameDll,
		"48 89 5C 24 ?? 48 89 6C 24 ?? 48 89 74 24 ?? 48 89 7C 24 ?? 41 56 45 33 DB")
		.GetPtr(v_KVHashUnaligned_S21);

	if (!v_ReadKVWeaponFile_S21)
		Warning(eDLL_T::FS, "[WEAP-DISK] ReadKVWeaponFile pattern unresolved -- disk weapon override disabled\n");
	if (!v_KV_LoadFromFile_S21)
		Warning(eDLL_T::FS, "[WEAP-DISK] KeyValues::LoadFromFile pattern unresolved -- disk weapon override disabled\n");
	if (!v_KVHashAligned_S21 || !v_KVHashUnaligned_S21)
		Warning(eDLL_T::FS, "[WEAP-DISK] HashName pattern(s) unresolved -- disk weapon override disabled\n");
}

//-----------------------------------------------------------------------------
void VWeaponKVDiskS21::GetVar(void) const
{
	// rtech globalHeap slot from `mov rdx, cs:` inside ReadKVWeaponFile.
	g_ppRTechGlobalHeap_S21 = Module_FindPattern(g_GameDll,
		"48 8B 15 ?? ?? ?? ?? 48 8B 4F ?? E8")
		.ResolveRelativeAddressSelf(0x3, 0x7).RCast<void**>();

	// Symbol table: lea rcx inside ReadKVWeaponFile.
	g_pKVSymbolTable_S21 = Module_FindPattern(g_GameDll,
		"48 8D 0D ?? ?? ?? ?? 4C 89 A4 24 ?? ?? ?? ?? BA 40 00 00 00")
		.ResolveRelativeAddressSelf(0x3, 0x7).RCast<void*>();

	if (!g_ppRTechGlobalHeap_S21)
		Warning(eDLL_T::FS, "[WEAP-DISK] globalHeap slot unresolved -- disk weapon override disabled\n");
	if (!g_pKVSymbolTable_S21)
		Warning(eDLL_T::FS, "[WEAP-DISK] KV symbol-table unresolved -- disk weapon override disabled\n");
}

//-----------------------------------------------------------------------------
void VWeaponKVDiskS21::Detour(const bool bAttach) const
{
	DetourSetup(&v_ReadKVWeaponFile_S21, &Hook_ReadKVWeaponFile_S21, bAttach);
}
