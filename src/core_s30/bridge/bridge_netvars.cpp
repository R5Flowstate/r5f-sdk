//=============================================================================//
//
// Purpose: the S30 client's script netvars, renumbered to the dedi's slots by name.
//
// S30 RegisterNetworkedVariable (worker 0xB80210, this = the VM) records each var
// in a 350 x 0x30 hash table (0x85CCE40): {name hash +0, category +8, type +0xC,
// slot +0x10, second slot +0x14, min +0x18, max +0x1C, change callback +0x20},
// keyed by the hash of the name's string object (+0x18 of it; the characters at
// +0x24). Getters, change callbacks and RUI tracks read type and slot from the entry
// on every use, and a var's default sits in its category block (7 x 0x480 at
// 0x85D3300) at its slot: bools +0x28, ranges +0x66 (raw 10 bits), int32s +0x12C,
// float32s +0x234; slot capacities at +0. The per-level reset (0xA384B0) clears both.
//
// The dedi sends its arrays in its own slots and its table by name (S2C 'NVD1',
// sndc_s30_remap). Each registered var takes the dedi's slot of the same name: an int
// the two sides keep in different arrays (INT vs BIG_INT) takes the dedi's type too,
// since the int getter and int callbacks accept all three. A var the dedi lacks
// gets a slot above the dedi's, and its default is written back into the entity
// after each decode, ahead of the change callbacks (0xB81BE0).
//
//=============================================================================//
#include <windows.h>
#include <cstdint>
#include <cstring>
#include <string>
#include <unordered_map>
#include <vector>
#include "thirdparty/detours/include/detours.h"
#include "bridge_netvars.h"
#include "s30_log.h"
#include "s30_pattern.h"

static const char* const s_pszPatternRegister =
	"48 89 5C 24 08 48 89 6C 24 18 48 89 74 24 20 57 41 54 41 55 41 56 41 57 48 83 EC 50 8B 05 ?? ?? ?? ?? 4C 8B F9 "
	"0F 29 74 24 40 0F 29 7C 24 30 83 F8 01";
// movabs r10, <hash divisor> / lea r11, [table] in the worker's lookup.
static const char* const s_pszPatternTable = "49 BA 03 62 53 69 C8 B9 CF 2E 4C 8D 1D ?? ?? ?? ??";
// lea rdi, [rax+rax*8] / shl rdi, 7 / lea rax, [category blocks] / add rdi, rax
static const char* const s_pszPatternBlocks = "48 8D 3C C0 48 C1 E7 07 48 8D 05 ?? ?? ?? ?? 48 03 F8";
// SNDC entity data changed: category, then the change callbacks.
static const char* const s_pszPatternDataChanged =
	"40 55 57 48 83 EC 68 48 8B 01 48 8B F9 FF 90 40 08 00 00 8B 97 98 03 00 00 33 ED 4C 63 C0 83 FA FF";

static const int kCategories = 7;
static const int kArrays = 5;
static const int kTableEntries = 350;
static const int kEntrySize = 0x30;
static const int kBlockSize = 0x480;
static const int kVtGetCategory = 0x840;
static const uint32_t kMagic = 0x3144564Eu; // 'NVD1'

// Default regions of a category block, per array; the entity array has none.
static const int kDefaultOffset[kArrays] = { 0x28, 0x66, 0x12C, 0x234, -1 };
static const int kDefaultSize[kArrays] = { 1, 2, 4, 4, 4 };
static const int kDefaultEnd[kArrays] = { 0x66, 0x12C, 0x234, 0x2FC, 0 };

static const int kS30TypeToArray[9] = { 0, 1, 1, 2, 1, 1, 3, 3, 4 };
static const int kDediTypeToArray[8] = { 0, 1, 1, 2, 1, 1, 3, 4 };
static const int kS30ToDediCategory[kCategories] = { 0, 5, 1, 2, 2, 3, 4 };
static const char* const kArrayNames[kArrays] = { "m_bools", "m_ranges", "m_int32s", "m_float32s", "m_entities" };

typedef int64_t (*Register_t)(uint8_t* pVM);
typedef int64_t (*DataChanged_t)(uint8_t* pEntity);
static Register_t v_Register = nullptr;
static DataChanged_t v_DataChanged = nullptr;
static uint8_t* s_pTable = nullptr;
static uint8_t* s_pBlocks = nullptr;
// Registration state: 1 open, 2 closed (the VM's init is done).
static const int* s_pRegState = nullptr;
static const int kRegClosed = 2;

static SRWLOCK s_lock = SRWLOCK_INIT;

// A var as the worker registered it, before any renumbering.
struct Registered_t
{
	std::string name;
	int nType;
	int nSlot;
	int nSlot2;
	uint32_t nDefault;  // raw, in the array of nType
};
static std::unordered_map<uint64_t, Registered_t> s_registered; // name hash -> var

struct DediVar_t
{
	int nCategory, nType, nSlot, nSlot2;
};
static std::unordered_map<std::string, DediVar_t> s_dedi; // name + '\n' + dedi category
static int s_nDediTop[6][kArrays]; // per dedi category and array: one past its highest slot
static uint32_t s_nDediId = 0;

// The table being received.
static std::vector<std::pair<std::string, DediVar_t>> s_incoming;
static std::vector<bool> s_received;
static uint32_t s_nIncomingId = 0;

// Vars the dedi does not send: their defaults go back into the entity after a decode.
struct Restamp_t
{
	int nArray;
	int nSlot;
	uint32_t nDefault;
};
static std::vector<Restamp_t> s_restamp[kCategories];

// Entity arrays per category, from the S30 RecvTables (element 0 offset, stride, count).
struct EntityArray_t
{
	int nOffset = -1;
	int nStride = 0;
	int nCount = 0;
};
static EntityArray_t s_entityArrays[kCategories][kArrays];
static bool s_bArraysConflict[kCategories];

static std::string NetVars_Key(const std::string& name, int nDediCategory)
{
	return name + '\n' + static_cast<char>('0' + nDediCategory);
}

//-----------------------------------------------------------------------------
// Renumbering
//-----------------------------------------------------------------------------
static uint8_t* NetVars_Block(int nCategory)
{
	return s_pBlocks + kBlockSize * nCategory;
}

static int NetVars_Capacity(int nCategory, int nArray)
{
	return *reinterpret_cast<const int*>(NetVars_Block(nCategory) + 4 * nArray);
}

static bool NetVars_DefaultAt(int nArray, int nSlot, int& nOffset)
{
	if (nArray < 0 || nArray >= kArrays || kDefaultOffset[nArray] < 0 || nSlot < 0)
		return false;
	nOffset = kDefaultOffset[nArray] + kDefaultSize[nArray] * nSlot;
	return nOffset + kDefaultSize[nArray] <= kDefaultEnd[nArray];
}

static uint32_t NetVars_ReadDefault(int nCategory, int nArray, int nSlot)
{
	int nOffset = 0;
	if (nArray == 4)
		return 0xFFFFFFFFu;
	if (!NetVars_DefaultAt(nArray, nSlot, nOffset))
		return 0;
	uint32_t v = 0;
	memcpy(&v, NetVars_Block(nCategory) + nOffset, kDefaultSize[nArray]);
	return v;
}

static void NetVars_WriteDefault(int nCategory, int nArray, int nSlot, uint32_t v)
{
	int nOffset = 0;
	if (NetVars_DefaultAt(nArray, nSlot, nOffset))
		memcpy(NetVars_Block(nCategory) + nOffset, &v, kDefaultSize[nArray]);
}

// A raw default carried from one int type to another: INT is a signed 10-bit range,
// UNSIGNED_INT a 10-bit range, BIG_INT an int32.
static uint32_t NetVars_ConvertInt(uint32_t nRaw, int nFrom, int nTo)
{
	int v = static_cast<int>(nRaw);
	if (nFrom == 1)
		v = (nRaw & 0x3FF) >= 0x200 ? static_cast<int>(nRaw & 0x3FF) - 0x400 : static_cast<int>(nRaw & 0x3FF);
	else if (nFrom == 2)
		v = static_cast<int>(nRaw & 0x3FF);
	if (nTo == 3)
		return static_cast<uint32_t>(v);
	if (nTo == 1)
		v = v < -512 ? -512 : v > 511 ? 511 : v;
	else
		v = v < 0 ? 0 : v > 1023 ? 1023 : v;
	return static_cast<uint32_t>(v) & 0x3FF;
}

// Every registered var's final slot to the log file, and any two vars that read one slot.
static void NetVars_LogSlotMapLocked(void)
{
	std::unordered_map<uint32_t, const std::string*> owners;
	int nShared = 0, nForeign = 0;
	auto key = [](int nCategory, int nArray, int nSlot)
	{
		return (static_cast<uint32_t>(nCategory) << 16) | (static_cast<uint32_t>(nArray) << 8) | (static_cast<uint32_t>(nSlot) & 0xFF);
	};
	std::unordered_map<uint32_t, std::string> dediOwner;
	for (const auto& d : s_dedi)
		if (d.second.nType >= 0 && d.second.nType < 8)
			dediOwner[key(d.second.nCategory, kDediTypeToArray[d.second.nType], d.second.nSlot)] = d.first.substr(0, d.first.find('\n'));
	auto claim = [&](const std::string& name, int nCategory, int nArray, int nSlot)
	{
		const auto ins = owners.emplace(key(nCategory, nArray, nSlot), &name);
		if (!ins.second)
		{
			++nShared;
			S30Log("[NETVARS] slot shared: '%s' and '%s' (category %d, %s[%d])\n", ins.first->second->c_str(), name.c_str(),
				nCategory, kArrayNames[nArray], nSlot);
		}
	};
	for (int i = 0; i < kTableEntries; ++i)
	{
		const uint8_t* const e = s_pTable + i * kEntrySize;
		const auto it = s_registered.find(*reinterpret_cast<const uint64_t*>(e));
		if (it == s_registered.end())
			continue;
		const int nCategory = *reinterpret_cast<const int*>(e + 8);
		const int nType = *reinterpret_cast<const int*>(e + 0xC);
		const int nSlot = *reinterpret_cast<const int*>(e + 0x10);
		const int nSlot2 = *reinterpret_cast<const int*>(e + 0x14);
		if (nCategory < 0 || nCategory >= kCategories || nType < 0 || nType > 8)
			continue;
		const int nArray = kS30TypeToArray[nType];
		const Registered_t& r = it->second;
		const auto own = dediOwner.find(key(kS30ToDediCategory[nCategory], nArray, nSlot));
		const char* const pszDedi = own == dediOwner.end() ? "-" : own->second.c_str();
		S30LogFile("[NETVARS-MAP] %s cat %d type %d->%d %s[%d] (worker %d) default 0x%X, dedi slot holds '%s'\n", r.name.c_str(), nCategory,
			r.nType, nType, kArrayNames[nArray], nSlot, r.nSlot, r.nDefault, pszDedi);
		if (own != dediOwner.end() && own->second != r.name)
		{
			++nForeign;
			S30Log("[NETVARS] '%s' (category %d) reads %s[%d], which the dedi uses for '%s'\n", r.name.c_str(), nCategory,
				kArrayNames[nArray], nSlot, pszDedi);
		}
		claim(r.name, nCategory, nArray, nSlot);
		if (nType == 5)
			claim(r.name, nCategory, 3, nSlot2);
	}
	if (nShared || nForeign)
		S30Log("[NETVARS] %d slot(s) read by more than one var, %d var(s) on a slot the dedi uses for another var\n", nShared, nForeign);
}

// Renumbers every registered var to the dedi's table. Caller holds the lock.
static void NetVars_ApplyLocked(bool bLog)
{
	if (!s_pTable || !s_pBlocks || s_dedi.empty())
		return;
	int nNext[kCategories][kArrays];
	for (int c = 0; c < kCategories; ++c)
		for (int a = 0; a < kArrays; ++a)
			nNext[c][a] = s_nDediTop[kS30ToDediCategory[c]][a];
	for (int c = 0; c < kCategories; ++c)
		s_restamp[c].clear();
	int nMapped = 0, nRetyped = 0, nClientOnly = 0, nUnplaced = 0, nUnnamed = 0;
	for (int i = 0; i < kTableEntries; ++i)
	{
		uint8_t* const e = s_pTable + i * kEntrySize;
		const uint64_t nHash = *reinterpret_cast<const uint64_t*>(e);
		if (!nHash)
			continue;
		const auto it = s_registered.find(nHash);
		if (it == s_registered.end())
		{
			++nUnnamed;
			continue;
		}
		const Registered_t& r = it->second;
		const int nCategory = *reinterpret_cast<const int*>(e + 8);
		if (nCategory < 0 || nCategory >= kCategories || r.nType < 0 || r.nType > 8)
			continue;
		const int nArray = kS30TypeToArray[r.nType];
		int nType = r.nType, nSlot = -1, nSlot2 = -1;
		const auto d = s_dedi.find(NetVars_Key(r.name, kS30ToDediCategory[nCategory]));
		if (d != s_dedi.end())
		{
			const DediVar_t& v = d->second;
			const bool bSameArray = kDediTypeToArray[v.nType] == nArray && (r.nType == 5) == (v.nType == 5);
			const bool bInts = r.nType >= 1 && r.nType <= 3 && v.nType >= 1 && v.nType <= 3;
			if (bSameArray || bInts)
			{
				nType = bSameArray ? r.nType : v.nType;
				nSlot = v.nSlot;
				nSlot2 = r.nType == 5 ? v.nSlot2 : 0;
				if (nSlot >= NetVars_Capacity(nCategory, kS30TypeToArray[nType])
					|| (r.nType == 5 && nSlot2 >= NetVars_Capacity(nCategory, 3)))
					nSlot = -1;
				else if (bSameArray)
					++nMapped;
				else
					++nRetyped;
			}
		}
		const int nNewArray = kS30TypeToArray[nType];
		if (nSlot < 0)
		{
			// Not sent by the dedi: a free slot above the dedi's, holding its default.
			nType = r.nType;
			nSlot = nNext[nCategory][nArray]++;
			nSlot2 = r.nType == 5 ? nNext[nCategory][3]++ : 0;
			if (nSlot >= NetVars_Capacity(nCategory, nArray) || (r.nType == 5 && nSlot2 >= NetVars_Capacity(nCategory, 3)))
			{
				// No room: it keeps the worker's slot and reads whatever the dedi sends there.
				++nUnplaced;
				if (bLog)
					S30Log("[NETVARS] %s (category %d): no free %s slot above the dedi's -- reads another var\n", r.name.c_str(),
						nCategory, kArrayNames[nArray]);
				nSlot = r.nSlot;
				nSlot2 = r.nSlot2;
			}
			else
			{
				++nClientOnly;
				s_restamp[nCategory].push_back({ nArray, nSlot, r.nDefault });
				if (r.nType == 5)
					s_restamp[nCategory].push_back({ 3, nSlot2, 0 });
			}
		}
		*reinterpret_cast<int*>(e + 0xC) = nType;
		*reinterpret_cast<int*>(e + 0x10) = nSlot;
		*reinterpret_cast<int*>(e + 0x14) = nSlot2;
		const uint32_t nDefault = nNewArray == nArray ? r.nDefault : NetVars_ConvertInt(r.nDefault, r.nType, nType);
		NetVars_WriteDefault(nCategory, nNewArray, nSlot, nDefault);
		if (r.nType == 5)
			NetVars_WriteDefault(nCategory, 3, nSlot2, 0);
	}
	if (bLog)
	{
		S30Log("[NETVARS] renumbered to the dedi's table: %d by name, %d retyped int, %d client-only, %d without a slot, %d unnamed\n",
			nMapped, nRetyped, nClientOnly, nUnplaced, nUnnamed);
		NetVars_LogSlotMapLocked();
	}
}

// The VM's first argument as a string object: [hash at +0x18, characters at +0x24].
static bool NetVars_ReadName(uint8_t* pVM, uint64_t& nHash, char* pszName, size_t nName)
{
	__try
	{
		const uint8_t* const pStack = *reinterpret_cast<uint8_t* const*>(pVM + 0x40);
		const uint64_t nObject = *reinterpret_cast<const uint64_t*>(pStack + 8);
		if ((nObject >> 0x3B) != 0xA) // string
			return false;
		const uint8_t* const pString = reinterpret_cast<const uint8_t*>((nObject & 0x1FFFFFFFFFFFull) * 8);
		nHash = *reinterpret_cast<const uint64_t*>(pString + 0x18);
		strncpy_s(pszName, nName, reinterpret_cast<const char*>(pString + 0x24), _TRUNCATE);
		return nHash != 0 && pszName[0];
	}
	__except (EXCEPTION_EXECUTE_HANDLER)
	{
		return false;
	}
}

static int64_t h_Register(uint8_t* pVM)
{
	uint64_t nHash = 0;
	char szName[128] = "";
	const bool bName = NetVars_ReadName(pVM, nHash, szName, sizeof(szName));
	const int64_t nResult = v_Register(pVM);
	if (!bName || nResult != 0 || !s_pTable || !s_pBlocks)
		return nResult;
	AcquireSRWLockExclusive(&s_lock);
	for (int i = 0; i < kTableEntries; ++i)
	{
		const uint8_t* const e = s_pTable + i * kEntrySize;
		if (*reinterpret_cast<const uint64_t*>(e) != nHash)
			continue;
		Registered_t r;
		r.name = szName;
		const int nCategory = *reinterpret_cast<const int*>(e + 8);
		r.nType = *reinterpret_cast<const int*>(e + 0xC);
		r.nSlot = *reinterpret_cast<const int*>(e + 0x10);
		r.nSlot2 = *reinterpret_cast<const int*>(e + 0x14);
		r.nDefault = nCategory >= 0 && nCategory < kCategories && r.nType >= 0 && r.nType <= 8
			? NetVars_ReadDefault(nCategory, kS30TypeToArray[r.nType], r.nSlot) : 0;
		s_registered[nHash] = std::move(r);
		// The worker just wrote its own default at its own slot, maybe over a renumbered var's.
		NetVars_ApplyLocked(false);
		break;
	}
	ReleaseSRWLockExclusive(&s_lock);
	return nResult;
}

//-----------------------------------------------------------------------------
// Defaults of the vars the dedi does not send
//-----------------------------------------------------------------------------
static volatile LONG s_nMapLoggedFor = 0;

static int64_t h_DataChanged(uint8_t* pEntity)
{
	// The final map exists once the VM's registration closes; log it once per dedi table.
	const LONG nId = static_cast<LONG>(s_nDediId);
	if (nId && s_nMapLoggedFor != nId && s_pRegState && *s_pRegState == kRegClosed
		&& InterlockedExchange(&s_nMapLoggedFor, nId) != nId)
	{
		AcquireSRWLockExclusive(&s_lock);
		NetVars_LogSlotMapLocked();
		ReleaseSRWLockExclusive(&s_lock);
	}

	const int nCategory = (*reinterpret_cast<int (**)(uint8_t*)>(*reinterpret_cast<uint8_t**>(pEntity) + kVtGetCategory))(pEntity);
	if (nCategory >= 0 && nCategory < kCategories && !s_bArraysConflict[nCategory])
	{
		AcquireSRWLockShared(&s_lock);
		for (const Restamp_t& r : s_restamp[nCategory])
		{
			const EntityArray_t& a = s_entityArrays[nCategory][r.nArray];
			if (a.nOffset < 0 || r.nSlot >= a.nCount)
				continue;
			memcpy(pEntity + a.nOffset + a.nStride * r.nSlot, &r.nDefault, kDefaultSize[r.nArray]);
		}
		ReleaseSRWLockShared(&s_lock);
	}
	return v_DataChanged(pEntity);
}

static const int RT_PROPS = 0x08;
static const int RT_NPROPS = 0x10;
static const int RT_NAME = 0x4C8;
static const int RP_TYPE = 0x00;
static const int RP_OFFSET = 0x04;
static const int RP_DATATABLE = 0x20;
static const int RP_NAME = 0x28;
static const int RP_ARRAY_ELEMENT = 0x38;
static const int RP_ELEMENT_STRIDE = 0x58;
static const int RP_ELEMENTS = 0x5C;

static int NetVars_TableCategory(const char* pszName)
{
	static const struct { const char* pszName; int nCategory; } s_tables[] =
	{
		{ "DT_ScriptNetData_SNDC_GLOBAL", 0 },
		{ "DT_ScriptNetDataGlobal", 0 },
		{ "DT_ScriptNetDataGlobalNonRewind", 1 },
		{ "DT_ScriptNetData_SNDC_GLOBAL_NON_REWIND", 1 },
		{ "DT_ScriptNetData_SNDC_PLAYER_GLOBAL", 2 },
		{ "DT_ScriptNetData_SNDC_PLAYER_EXCLUSIVE", 3 },
		{ "DT_ScriptNetData_SNDC_PLAYER_EXCLUSIVE_EXPANDED", 4 },
		{ "DT_ScriptNetData_SNDC_TITAN_SOUL", 5 },
		{ "DT_ScriptNetData_SNDC_DEATH_BOX", 6 },
	};
	for (const auto& t : s_tables)
		if (!strcmp(t.pszName, pszName))
			return t.nCategory;
	return -1;
}

static void NetVars_FindArrays(const uint8_t* pTable, int nBase, int nDepth, EntityArray_t (&found)[kArrays])
{
	if (!pTable || nDepth > 8)
		return;
	const uint8_t* const* const ppProps = *reinterpret_cast<const uint8_t* const* const*>(pTable + RT_PROPS);
	const int nProps = *reinterpret_cast<const int*>(pTable + RT_NPROPS);
	for (int i = 0; ppProps && i < nProps && i < 256; ++i)
	{
		const uint8_t* const rp = ppProps[i];
		if (!rp)
			continue;
		const int nType = *reinterpret_cast<const int*>(rp + RP_TYPE);
		if (nType == 10)
		{
			NetVars_FindArrays(*reinterpret_cast<const uint8_t* const*>(rp + RP_DATATABLE),
				nBase + *reinterpret_cast<const int*>(rp + RP_OFFSET), nDepth + 1, found);
			continue;
		}
		const char* const pszName = *reinterpret_cast<const char* const*>(rp + RP_NAME);
		const uint8_t* const pElement = *reinterpret_cast<const uint8_t* const*>(rp + RP_ARRAY_ELEMENT);
		if (nType != 5 || !pszName || !pElement)
			continue;
		for (int a = 0; a < kArrays; ++a)
		{
			if (strcmp(pszName, kArrayNames[a]))
				continue;
			found[a].nOffset = nBase + *reinterpret_cast<const int*>(pElement + RP_OFFSET);
			found[a].nStride = *reinterpret_cast<const int*>(rp + RP_ELEMENT_STRIDE);
			found[a].nCount = *reinterpret_cast<const int*>(rp + RP_ELEMENTS);
		}
	}
}

void S30NetVars_OnDecoder(const uint8_t* pRecvTable)
{
	const char* const pszName = pRecvTable ? *reinterpret_cast<const char* const*>(pRecvTable + RT_NAME) : nullptr;
	const int nCategory = pszName ? NetVars_TableCategory(pszName) : -1;
	if (nCategory < 0)
		return;
	EntityArray_t found[kArrays];
	NetVars_FindArrays(pRecvTable, 0, 0, found);
	AcquireSRWLockExclusive(&s_lock);
	for (int a = 0; a < kArrays; ++a)
	{
		EntityArray_t& known = s_entityArrays[nCategory][a];
		const EntityArray_t& f = found[a];
		if (f.nOffset < 0 || f.nStride != kDefaultSize[a] || f.nCount <= 0 || f.nCount > 128)
			continue;
		if (known.nOffset >= 0 && (known.nOffset != f.nOffset || known.nCount != f.nCount) && !s_bArraysConflict[nCategory])
		{
			s_bArraysConflict[nCategory] = true;
			S30Log("[NETVARS] %s.%s at +%d, another table of category %d has it at +%d -- its client-only defaults stay off\n",
				pszName, kArrayNames[a], f.nOffset, nCategory, known.nOffset);
		}
		known = f;
	}
	ReleaseSRWLockExclusive(&s_lock);
	S30LogFile("[NETVARS] %s (category %d): bools +%d ranges +%d int32s +%d float32s +%d entities +%d\n", pszName, nCategory,
		found[0].nOffset, found[1].nOffset, found[2].nOffset, found[3].nOffset, found[4].nOffset);
}

//-----------------------------------------------------------------------------
// The dedi's table
//-----------------------------------------------------------------------------
void S30NetVars_OnFrame(const uint8_t* pFrame, uint32_t nBytes)
{
	uint32_t nMagic = 0, nId = 0;
	uint16_t nTotal = 0, nFirst = 0;
	if (nBytes < 13)
		return;
	memcpy(&nMagic, pFrame, 4);
	if (nMagic != kMagic)
		return;
	memcpy(&nId, pFrame + 4, 4);
	memcpy(&nTotal, pFrame + 8, 2);
	memcpy(&nFirst, pFrame + 10, 2);
	const uint8_t nCount = pFrame[12];
	if (!nTotal || nTotal > 1024 || nFirst + nCount > nTotal)
		return;
	AcquireSRWLockExclusive(&s_lock);
	if (nId != s_nIncomingId || s_incoming.size() != nTotal)
	{
		s_incoming.assign(nTotal, {});
		s_received.assign(nTotal, false);
		s_nIncomingId = nId;
	}
	uint32_t off = 13;
	bool bOk = true;
	for (int i = 0; i < nCount && bOk; ++i)
	{
		if (off + 5 > nBytes)
		{
			bOk = false;
			break;
		}
		DediVar_t v;
		v.nCategory = pFrame[off];
		v.nType = pFrame[off + 1];
		v.nSlot = pFrame[off + 2];
		v.nSlot2 = pFrame[off + 3];
		const uint8_t nLen = pFrame[off + 4];
		off += 5;
		if (!nLen || off + nLen > nBytes || v.nCategory > 5 || v.nType > 7)
		{
			bOk = false;
			break;
		}
		s_incoming[nFirst + i] = { std::string(reinterpret_cast<const char*>(pFrame + off), nLen), v };
		s_received[nFirst + i] = true;
		off += nLen;
	}
	bool bComplete = bOk && nId != s_nDediId;
	for (size_t i = 0; bComplete && i < s_received.size(); ++i)
		bComplete = s_received[i];
	if (bComplete)
	{
		s_dedi.clear();
		memset(s_nDediTop, 0, sizeof(s_nDediTop));
		for (const auto& p : s_incoming)
		{
			const DediVar_t& v = p.second;
			s_dedi[NetVars_Key(p.first, v.nCategory)] = v;
			int& nTop = s_nDediTop[v.nCategory][kDediTypeToArray[v.nType]];
			nTop = v.nSlot + 1 > nTop ? v.nSlot + 1 : nTop;
			if (v.nType == 5)
				s_nDediTop[v.nCategory][3] = v.nSlot2 + 1 > s_nDediTop[v.nCategory][3] ? v.nSlot2 + 1 : s_nDediTop[v.nCategory][3];
		}
		s_nDediId = nId;
		S30Log("[NETVARS] dedi netvar table: %zu vars (client registration %s)\n", s_dedi.size(),
			s_pRegState && *s_pRegState == kRegClosed ? "closed" : "open");
		NetVars_ApplyLocked(true);
	}
	ReleaseSRWLockExclusive(&s_lock);
	if (!bOk)
		S30Log("[NETVARS] malformed dedi netvar table frame (%u bytes) -- ignored\n", nBytes);
}

void S30NetVars_Reset(void)
{
	AcquireSRWLockExclusive(&s_lock);
	s_dedi.clear();
	s_incoming.clear();
	s_received.clear();
	s_nIncomingId = 0;
	s_nDediId = 0;
	for (int c = 0; c < kCategories; ++c)
		s_restamp[c].clear();
	ReleaseSRWLockExclusive(&s_lock);
}

bool S30NetVars_Install(void)
{
	int nMatches = 0;
	uint8_t* const pTableRef = S30Pattern_FindUnique(s_pszPatternTable, &nMatches);
	uint8_t* const pBlocksRef = S30Pattern_FindUnique(s_pszPatternBlocks, &nMatches);
	v_Register = reinterpret_cast<Register_t>(S30Pattern_FindUnique(s_pszPatternRegister, &nMatches));
	v_DataChanged = reinterpret_cast<DataChanged_t>(S30Pattern_FindUnique(s_pszPatternDataChanged, &nMatches));
	if (!pTableRef || !pBlocksRef || !v_Register || !v_DataChanged)
	{
		S30Log("[NETVARS] registration worker, table, blocks or data-changed unresolved -- script netvars read the wrong slots\n");
		return false;
	}
	s_pTable = pTableRef + 17 + *reinterpret_cast<const int32_t*>(pTableRef + 13);
	s_pBlocks = pBlocksRef + 15 + *reinterpret_cast<const int32_t*>(pBlocksRef + 11);
	// mov eax, [state] at +28 of the worker
	const uint8_t* const pRegister = reinterpret_cast<const uint8_t*>(v_Register);
	s_pRegState = reinterpret_cast<const int*>(pRegister + 34 + *reinterpret_cast<const int32_t*>(pRegister + 30));
	DetourTransactionBegin();
	DetourUpdateThread(GetCurrentThread());
	DetourAttach(&reinterpret_cast<PVOID&>(v_Register), h_Register);
	DetourAttach(&reinterpret_cast<PVOID&>(v_DataChanged), h_DataChanged);
	const LONG nError = DetourTransactionCommit();
	S30Log("[NETVARS] RegisterNetworkedVariable worker and SNDC data-changed %s, table 0x%llX\n", nError == NO_ERROR ? "hooked" : "FAILED",
		static_cast<unsigned long long>(S30Pattern_Rva(s_pTable)));
	return nError == NO_ERROR;
}
