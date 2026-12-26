//=============================================================================//
//
// Purpose: persistence for item flavors added by mods.
//
// The pdef source is preprocessed into one normalized item per line, hashed, and
// sent to clients as is. After the stock source is built, every mod flavor gets a
// copy of each struct line that names a template flavor of the same root (the
// stock member of the root's enum with the most such lines), the id swapped, and a
// member of the enum. Copies go to the end of their struct and enum so stock items
// keep their order. The source is then hashed again.
//
// The manifest blesses stock versions only. When it lists the stock version, it
// blesses the extended one in its place, so mods cannot bless arbitrary sources.
//
// Reach: mod.vdf of enabled mods (paths and roots validated by the mod system),
// read once per pdef init on the main thread. Largest input: MOD_MAX_ITEMFLAVORS
// flavors per mod, bounded in total by the pdef item cap.
//
//=============================================================================//
#include "core/stdafx.h"
#include "tier0/dbg.h"
#include "tier0/memstd.h"
#include "thirdparty/detours/include/idetour.h"
#include "pluginsystem/modsystem.h"
#include "public/mod_itemflavor.h"
#include "persistence_ext.h"
#include "persistence_mod_flavors.h"

#include <cstdio>
#include <cstring>
#include <string>
#include <unordered_set>
#include <vector>

// The preprocessed source: a char vector owned by the engine allocator.
struct PDefSourceBuf_t
{
	char* pData;
	int64_t nAllocCount;
	int64_t nGrowSize; // negative: external memory
	int32_t nSize;
};

typedef void* (__fastcall* PDef_BuildSource_t)(PDefSourceBuf_t* pBuf, uint64_t* pVersion, char* pszFileName);
typedef uint64_t(__fastcall* PDef_HashSource_t)(PDefSourceBuf_t* pBuf, uint64_t* pVersion);
typedef bool(__fastcall* PDef_ParseVersion_t)(uint64_t* pVersion, const char* pszVersion);

static PDef_BuildSource_t v_PDef_BuildSource = nullptr;
static PDef_HashSource_t v_PDef_HashSource = nullptr;
static PDef_ParseVersion_t v_PDef_ParseVersion = nullptr;

static uint64_t s_nStockVersion = 0;
static uint64_t s_nModVersion = 0;
static size_t s_nModFlavors = 0;

static const size_t kMaxSourceBytes = 4 * 1024 * 1024;

static std::vector<std::string> PDefMod_SplitLines(const char* const pData, const size_t nSize)
{
	std::vector<std::string> lines;
	size_t nStart = 0;
	for (size_t i = 0; i < nSize; ++i)
	{
		if (pData[i] != '\n')
			continue;
		lines.emplace_back(pData + nStart, i - nStart);
		nStart = i + 1;
	}
	if (nStart < nSize)
		lines.emplace_back(pData + nStart, nSize - nStart);
	return lines;
}

static bool PDefMod_IsTokenChar(const char c)
{
	return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_';
}

// Whole-token occurrences only: SAID00000000012 must not match SAID000000000123.
static bool PDefMod_FindToken(const std::string& line, const std::string& token, size_t nFrom, size_t* pnAt)
{
	for (size_t at = line.find(token, nFrom); at != std::string::npos; at = line.find(token, at + 1))
	{
		const size_t nEnd = at + token.size();
		const bool bLeft = at == 0 || !PDefMod_IsTokenChar(line[at - 1]) || line[at - 1] == '_';
		const bool bRight = nEnd == line.size() || !PDefMod_IsTokenChar(line[nEnd]) || line[nEnd] == '_';
		if (bLeft && bRight)
		{
			*pnAt = at;
			return true;
		}
	}
	return false;
}

static std::string PDefMod_ReplaceToken(const std::string& line, const std::string& from, const std::string& to)
{
	std::string out = line;
	size_t at = 0;
	while (PDefMod_FindToken(out, from, at, &at))
	{
		out.replace(at, from.size(), to);
		at += to.size();
	}
	return out;
}

static bool PDefMod_StartsWith(const std::string& line, const char* const pszPrefix)
{
	return !line.compare(0, strlen(pszPrefix), pszPrefix);
}

static std::string PDefMod_Guid(const uint32_t nId)
{
	char sz[32];
	_snprintf_s(sz, sizeof(sz), _TRUNCATE, "SAID%011u", nId);
	return sz;
}

struct PDefModBlock_t
{
	size_t nStart; // the $..._START line
	size_t nEnd;   // the matching $..._END line
	bool bEnum;
	std::string name;
};

static std::vector<PDefModBlock_t> PDefMod_Blocks(const std::vector<std::string>& lines)
{
	std::vector<PDefModBlock_t> blocks;
	for (size_t i = 0; i < lines.size(); ++i)
	{
		const bool bEnum = PDefMod_StartsWith(lines[i], "$ENUM_START ");
		const bool bStruct = PDefMod_StartsWith(lines[i], "$STRUCT_START ");
		if (!bEnum && !bStruct)
			continue;
		const char* const pszEnd = bEnum ? "$ENUM_END" : "$STRUCT_END";
		size_t j = i + 1;
		while (j < lines.size() && !PDefMod_StartsWith(lines[j], pszEnd))
			++j;
		if (j == lines.size())
			break;
		blocks.push_back({ i, j, bEnum, lines[i].substr(lines[i].find(' ') + 1) });
		i = j;
	}
	return blocks;
}

// Returns the number of added items, or -1 when nothing could be added.
static int PDefMod_Splice(std::vector<std::string>& lines, const std::vector<ModItemFlavorEntry_t>& flavors,
	const size_t nItemBudget)
{
	const std::vector<PDefModBlock_t> blocks = PDefMod_Blocks(lines);

	std::unordered_set<std::string> takenGuids;
	for (const std::string& line : lines)
	{
		for (size_t at = line.find("SAID"); at != std::string::npos; at = line.find("SAID", at + 1))
		{
			if (at + 15 <= line.size())
				takenGuids.insert(line.substr(at, 15));
		}
	}

	// Inserts per block end line, emitted in order before that line.
	std::vector<std::vector<std::string>> inserts(lines.size());
	size_t nAddedItems = 0;
	s_nModFlavors = 0;

	for (const ModItemFlavorEntry_t& flavor : flavors)
	{
		const ModItemFlavorRoot_t* const pRoot = ModItemFlavor_FindRoot(flavor.root.c_str());
		const PDefModBlock_t* pEnum = nullptr;
		for (const PDefModBlock_t& block : blocks)
		{
			if (pRoot && block.bEnum && block.name == pRoot->pszEnum)
				pEnum = &block;
		}
		if (!pEnum)
		{
			Warning(eDLL_T::ENGINE, "[PDEF-MOD] '%s': the pdef has no enum for root '%s'; flavor has no persistence\n",
				flavor.path.c_str(), flavor.root.c_str());
			continue;
		}

		const std::string guid = PDefMod_Guid(flavor.id);
		if (takenGuids.count(guid))
		{
			Warning(eDLL_T::ENGINE, "[PDEF-MOD] '%s' (mod '%s'): id %s is already in the pdef; flavor has no persistence\n",
				flavor.path.c_str(), flavor.modId.c_str(), guid.c_str());
			continue;
		}

		// Template: the stock member of this enum that the most struct lines name.
		std::string templateGuid;
		std::vector<std::pair<size_t, size_t>> templateLines; // line index, owning block end
		for (size_t m = pEnum->nStart + 1; m < pEnum->nEnd; ++m)
		{
			const std::string& member = lines[m];
			if (!PDefMod_StartsWith(member, "SAID") || member.size() != 15)
				continue;
			std::vector<std::pair<size_t, size_t>> found;
			for (const PDefModBlock_t& block : blocks)
			{
				if (block.bEnum)
					continue;
				for (size_t l = block.nStart + 1; l < block.nEnd; ++l)
				{
					size_t at = 0;
					if (PDefMod_FindToken(lines[l], member, 0, &at))
						found.emplace_back(l, block.nEnd);
				}
			}
			if (found.size() > templateLines.size())
			{
				templateGuid = member;
				templateLines.swap(found);
			}
		}

		if (templateLines.empty() || nAddedItems + templateLines.size() > nItemBudget)
		{
			Warning(eDLL_T::ENGINE, "[PDEF-MOD] '%s' (mod '%s'): needs %zu pdef items, %zu left; flavor has no persistence\n",
				flavor.path.c_str(), flavor.modId.c_str(), templateLines.size(), nItemBudget - nAddedItems);
			continue;
		}

		inserts[pEnum->nEnd].push_back(guid);
		for (const std::pair<size_t, size_t>& tl : templateLines)
			inserts[tl.second].push_back(PDefMod_ReplaceToken(lines[tl.first], templateGuid, guid));

		takenGuids.insert(guid);
		nAddedItems += templateLines.size();
		++s_nModFlavors;
		Msg(eDLL_T::ENGINE, "[PDEF-MOD] '%s' (mod '%s') -> %s, %zu items cloned from %s\n",
			flavor.path.c_str(), flavor.modId.c_str(), guid.c_str(), templateLines.size(), templateGuid.c_str());
	}

	if (!s_nModFlavors)
		return -1;

	std::vector<std::string> out;
	out.reserve(lines.size() + nAddedItems + s_nModFlavors);
	for (size_t i = 0; i < lines.size(); ++i)
	{
		for (std::string& add : inserts[i])
			out.push_back(std::move(add));
		out.push_back(std::move(lines[i]));
	}
	lines.swap(out);
	return static_cast<int>(nAddedItems);
}

// Every non-directive line outside an enum is an item, top-level vars included.
static size_t PDefMod_CountItems(const std::vector<std::string>& lines)
{
	size_t nItems = 0;
	bool bInEnum = false;
	for (const std::string& line : lines)
	{
		if (PDefMod_StartsWith(line, "$ENUM_START "))
			bInEnum = true;
		else if (PDefMod_StartsWith(line, "$ENUM_END"))
			bInEnum = false;
		else if (!bInEnum && !line.empty() && line[0] != '$')
			++nItems;
	}
	return nItems;
}

static bool PDefMod_Store(PDefSourceBuf_t* const pBuf, const std::vector<std::string>& lines)
{
	std::string text;
	for (const std::string& line : lines)
	{
		text += line;
		text += '\n';
	}
	if (text.size() > kMaxSourceBytes)
		return false;

	char* const pNew = static_cast<char*>(MemAllocSingleton()->Alloc(text.size()));
	if (!pNew)
		return false;
	memcpy(pNew, text.data(), text.size());
	if (pBuf->pData)
		MemAllocSingleton()->Free(pBuf->pData);
	pBuf->pData = pNew;
	pBuf->nAllocCount = static_cast<int64_t>(text.size());
	pBuf->nSize = static_cast<int32_t>(text.size());
	return true;
}

static void* __fastcall Hook_PDef_BuildSource(PDefSourceBuf_t* const pBuf, uint64_t* const pVersion, char* const pszFileName)
{
	void* const pResult = v_PDef_BuildSource(pBuf, pVersion, pszFileName);

	s_nStockVersion = *pVersion;
	s_nModVersion = 0;

	std::vector<ModItemFlavorEntry_t> flavors;
	ModSystem_CollectItemFlavors(flavors);
	if (flavors.empty())
		return pResult;

	if (!pBuf->pData || pBuf->nSize <= 0 || pBuf->nGrowSize < 0 || !g_pSdkPdataDef)
	{
		Warning(eDLL_T::ENGINE, "[PDEF-MOD] %zu mod flavor(s) have no persistence: pdef source %s\n",
			flavors.size(), g_pSdkPdataDef ? "is not engine-owned" : "capacity expansion is off");
		return pResult;
	}

	std::vector<std::string> lines = PDefMod_SplitLines(pBuf->pData, static_cast<size_t>(pBuf->nSize));
	const size_t nItems = PDefMod_CountItems(lines);
	const size_t nBudget = nItems < kSdkPdefItemsCap ? kSdkPdefItemsCap - nItems : 0;

	const int nAdded = PDefMod_Splice(lines, flavors, nBudget);
	if (nAdded < 0)
		return pResult;

	if (!PDefMod_Store(pBuf, lines))
	{
		Warning(eDLL_T::ENGINE, "[PDEF-MOD] extended pdef source could not be stored; mod flavors have no persistence\n");
		return pResult;
	}

	v_PDef_HashSource(pBuf, pVersion);
	s_nModVersion = *pVersion;
	Msg(eDLL_T::ENGINE, "[PDEF-MOD] pdef DG-%016llX + %zu mod flavor(s), %d items (%zu of %u used) = DG-%016llX\n",
		static_cast<unsigned long long>(s_nStockVersion), s_nModFlavors, nAdded, nItems + nAdded, kSdkPdefItemsCap,
		static_cast<unsigned long long>(s_nModVersion));
	return pResult;
}

static bool __fastcall Hook_PDef_ParseVersion(uint64_t* const pVersion, const char* const pszVersion)
{
	const bool bResult = v_PDef_ParseVersion(pVersion, pszVersion);
	if (bResult && s_nModVersion && *pVersion == s_nStockVersion)
	{
		*pVersion = s_nModVersion;
		Msg(eDLL_T::ENGINE, "[PDEF-MOD] blessed '%s' covers the mod-extended DG-%016llX\n",
			pszVersion, static_cast<unsigned long long>(s_nModVersion));
	}
	return bResult;
}

void VPersistenceModFlavors::GetAdr(void) const
{
	LogFunAdr("PDef_BuildSource", v_PDef_BuildSource);
	LogFunAdr("PDef_HashSource", v_PDef_HashSource);
	LogFunAdr("PDef_ParseVersion", v_PDef_ParseVersion);
}

void VPersistenceModFlavors::GetFun(void) const
{
	Module_FindPattern(g_GameDll,
		"41 54 41 55 41 57 48 81 EC 50 01 00 00 4C 8B E9 4D 8B F8 48 8B 0D ?? ?? ?? ?? 4C 8B E2 48 83 C1 08")
		.GetPtr(v_PDef_BuildSource);
	// MD5 init constants follow the prologue.
	Module_FindPattern(g_GameDll,
		"48 89 5C 24 08 55 48 8B EC 48 81 EC 80 00 00 00 44 8B 41 18 48 8B DA 48 8B 11 33 C0 48 8D 4D A0 C7 45 A0 01 23 45 67")
		.GetPtr(v_PDef_HashSource);
	// The lea is the "INVALID-" prefix the parser tries first.
	Module_FindPattern(g_GameDll,
		"48 89 5C 24 08 57 48 83 EC 20 4C 8D 0D ?? ?? ?? ?? 4C 8B DA 4D 2B D9 48 8B DA 48 8B F9 41 BA 08 00 00 00")
		.GetPtr(v_PDef_ParseVersion);

	if (!v_PDef_BuildSource || !v_PDef_HashSource || !v_PDef_ParseVersion)
		Warning(eDLL_T::ENGINE, "[PDEF-MOD] pdef source hooks unresolved -- mod item flavors get no persistence\n");
}

void VPersistenceModFlavors::Detour(const bool bAttach) const
{
	if (!v_PDef_BuildSource || !v_PDef_HashSource || !v_PDef_ParseVersion)
		return;
	DetourSetup(&v_PDef_BuildSource, &Hook_PDef_BuildSource, bAttach);
	DetourSetup(&v_PDef_ParseVersion, &Hook_PDef_ParseVersion, bAttach);
}
