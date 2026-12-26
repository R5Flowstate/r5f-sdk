//=============================================================================//
//
// Purpose: settings (stgs) overrides from JSON under platform/settings and
// mods/<id>/settings, served through the asset lookup on the S30 client.
//
//=============================================================================//
#include <windows.h>
#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include "thirdparty/detours/include/detours.h"
#include "rapidjson/document.h"
#include "datatable_disk.h"
#include "mods.h"
#include "s30_log.h"
#include "s30_pattern.h"
#include "sdk_commands.h"
#include "settings_disk.h"

namespace
{
constexpr size_t   kMaxJsonBytes      = 1u << 20;
constexpr int      kMaxFilesPerScope  = 256;
constexpr int      kMaxFilesTotal     = 4096;
constexpr int      kMaxDirDepth       = 8;
constexpr size_t   kMaxFieldsPerAsset = 1024;
constexpr size_t   kMaxFieldNameLen   = 256;
constexpr uint32_t kMaxUidRetry       = 64;
constexpr int      kMaxBuildAttempts  = 64;
constexpr uint32_t kMaxDataBytes      = 16u << 20;
constexpr uint32_t kMaxLayoutTable    = 4096;
constexpr uint32_t kMaxLayoutName     = 256;
constexpr uint32_t kMaxStringBytes    = 4096;
constexpr uint32_t kMaxArrayCount     = 4096;
constexpr uint32_t kMaxChildLayouts   = 64;
constexpr int      kMaxLayoutDepth    = 2;
constexpr uint32_t kMaxPoolBytes      = 256u << 10;
// Header fields used here were measured on the S30 client. The block is larger than
// the last measured field so a read past it still lands in owned memory.
constexpr size_t   kHeaderAllocBytes  = 0x80;

constexpr char kPatternSettingsForUid[] =
	"4C 8B DC 48 83 EC 78 49 8D 43 A8 89 4C 24 48 49 8D 53 10 49 89 43 10 E8";

enum SettingsDataType_t : uint16_t
{
	SDT_BOOL          = 0,
	SDT_INT           = 1,
	SDT_FLOAT         = 2,
	SDT_FLOAT2        = 3,
	SDT_FLOAT3        = 4,
	SDT_STRING        = 5,
	SDT_ASSET         = 6,
	SDT_ASSET2        = 7,
	SDT_ARRAY_FIXED   = 8,
	SDT_ARRAY_DYNAMIC = 9,
};

// Name hash: h = h * magicHashMul + c + magicHashAdd per character, probe h ^ (h >> 4).
struct FieldSlot_t
{
	uint16_t dataType;   // 0x00
	uint16_t nameOffset; // 0x02 index into Layout_t::strings, 0 = empty slot
	uint32_t offset;     // 0x04 low 24 bits = byte offset into the data block
};
static_assert(sizeof(FieldSlot_t) == 8, "field slot layout");

struct Layout_t
{
	const char* name;           // 0x00
	FieldSlot_t* fields;        // 0x08
	void*        docs;          // 0x10
	uint32_t     tableSize;     // 0x18 power of two
	uint32_t     fieldCount;    // 0x1C
	uint32_t     assetType;     // 0x20
	uint32_t     magicHashMul;  // 0x24
	uint32_t     magicHashAdd;  // 0x28
	uint32_t     arraySize;     // 0x2C
	uint32_t     dataSize;      // 0x30
	uint32_t     pad;           // 0x34
	char*        strings;       // 0x38 name pool
	Layout_t*    children;      // 0x40 array sub-layouts
};
static_assert(sizeof(Layout_t) == 0x48, "layout header layout");

struct Header_t
{
	Layout_t*    layout;        // 0x00
	char*        data;          // 0x08
	const char*  name;          // 0x10
	char*        strings;       // 0x18
	void**       assetRefs;     // 0x20
	uint32_t     uniqueId;      // 0x28
	uint32_t     pad;           // 0x2C
	void*        mods;          // 0x30
	void*        modOps;        // 0x38
	uint32_t     dataSize;      // 0x40
	uint32_t     spModOpCount;  // 0x44
	uint32_t     modCount;      // 0x48
	uint32_t     modOpCount;    // 0x4C
};
static_assert(sizeof(Header_t) == 0x50, "settings header layout");

struct DonorView_t
{
	const Layout_t* layout = nullptr;
	const char*     data = nullptr;
	const char*     strings = nullptr;
	uint32_t        dataSize = 0;
	uint32_t        uniqueId = 0;
	char            layoutName[kMaxLayoutName] = {};
};

struct FieldValue_t
{
	enum Kind_t : uint8_t { NONE, BOOL, NUMBER, STRING };
	Kind_t      kind = NONE;
	bool        b = false;
	int64_t     i = 0;
	double      d = 0.0;
	std::string s;
};

struct FieldWrite_t
{
	std::string name;
	std::string jsonType;
	FieldValue_t value;
	// a JSON array: one entry per element; a struct element lists its members, a plain
	// element ({"val": x} or a bare value) is one write with an empty name
	bool isArray = false;
	std::vector<std::vector<FieldWrite_t>> elements;
};

struct Pending_t
{
	std::string assetName;
	std::string donorName;
	std::string layoutAsset;
	std::vector<FieldWrite_t> fields;
	uint32_t preferredUid = 0;
	bool     hasPreferredUid = false;
	uint64_t guid = 0;
	uint32_t uniqueId = 0;
	int      attempts = 0;
	bool     built = false;
	bool     isOverride = false;
	bool     overrideOn = false;
	unsigned overrideVersion = 0;
	bool     giveUpWarned = false;
	bool     failWarned = false;
	bool     layoutWarned = false;
	bool     uidPackedWarned = false;
	Header_t* header = nullptr;
};

struct ScanState_t
{
	std::string root;
	std::string modId;
	bool isMod = false;
	const std::unordered_set<std::string>* pSkipFiles = nullptr;
	std::unordered_map<uint64_t, std::string> modOwner;
	std::unordered_set<uint64_t> modConflicts;
	std::unordered_map<uint64_t, Pending_t> pending;
	std::unordered_map<uint32_t, std::string> uidUsed;
	int  filesInScope = 0;
	int  filesTotal = 0;
	int  failed = 0;
	bool fileCapWarned = false;
	bool depthCapWarned = false;
};

typedef void* (*SettingsForUid_t)(uint32_t uniqueId);
SettingsForUid_t v_SettingsForUid = nullptr;

// Built once by EnsureParsed; the key sets are read-only afterwards.
std::unordered_map<uint64_t, Pending_t> s_pending;
std::unordered_set<uint64_t>            s_guidIndex;
std::unordered_map<uint32_t, uint64_t>  s_uidToGuid;
std::unordered_map<uint64_t, Pending_t> s_overrides;
std::mutex s_buildMutex;
std::once_flag s_parseOnce;

uint32_t Crc32(const char* pData, size_t nBytes)
{
	uint32_t crc = 0xFFFFFFFFu;
	for (size_t i = 0; i < nBytes; ++i)
	{
		crc ^= static_cast<uint8_t>(pData[i]);
		for (int k = 0; k < 8; ++k)
			crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1u)));
	}
	return ~crc;
}

bool IsSafeComponent(const char* pszName)
{
	if (!pszName || pszName[0] == '\0' || pszName[0] == '.' || strlen(pszName) >= MAX_PATH)
		return false;
	return !strpbrk(pszName, "/\\:") && !strstr(pszName, "..");
}

char* DupString(const char* pszSrc, size_t nBytes)
{
	char* const pDst = static_cast<char*>(malloc(nBytes + 1));
	if (!pDst)
		return nullptr;
	memcpy(pDst, pszSrc, nBytes);
	pDst[nBytes] = '\0';
	return pDst;
}

// Field lookup as the engine does it: same hash, same probe sequence. Engine chars are signed.
const FieldSlot_t* FindField(const Layout_t* layout, const char* pszName)
{
	if (!layout || !pszName || !layout->fields || !layout->strings || layout->tableSize == 0)
		return nullptr;

	uint32_t h = 0;
	for (const char* p = pszName; *p; ++p)
		h = h * layout->magicHashMul + static_cast<uint32_t>(static_cast<int32_t>(*p)) + layout->magicHashAdd;

	const uint32_t mask = layout->tableSize - 1u;
	const uint32_t probe = h ^ (h >> 4);
	for (uint32_t i = 0; i < layout->tableSize; ++i)
	{
		const FieldSlot_t* const slot = &layout->fields[(probe + i) & mask];
		if (slot->nameOffset == 0)
			return nullptr;
		if (strcmp(layout->strings + slot->nameOffset, pszName) == 0)
			return slot;
	}
	return nullptr;
}

bool IsPointerType(uint16_t dataType)
{
	return dataType == SDT_STRING || dataType == SDT_ASSET || dataType == SDT_ASSET2;
}

uint32_t ChildCount(const Layout_t* src)
{
	if (!src || !src->fields || src->tableSize == 0 || src->tableSize > kMaxLayoutTable)
		return 0;

	uint32_t maxSub = 0;
	bool any = false;
	for (uint32_t i = 0; i < src->tableSize; ++i)
	{
		const FieldSlot_t& f = src->fields[i];
		if (f.nameOffset == 0 || (f.dataType != SDT_ARRAY_FIXED && f.dataType != SDT_ARRAY_DYNAMIC))
			continue;
		const uint32_t sub = (f.offset >> 24) & 0x7Fu;
		if (sub >= kMaxChildLayouts)
			return 0xFFFFFFFFu;
		any = true;
		maxSub = (std::max)(maxSub, sub);
	}
	return any ? maxSub + 1u : 0u;
}

// Every SEH wrapper below holds only plain data: C++ objects cannot live in a __try.
bool DupBounded(const char* pszSrc, uint32_t cap, char** pOut)
{
	*pOut = nullptr;
	if (!pszSrc)
		return true;
	__try
	{
		uint32_t n = 0;
		while (n < cap && pszSrc[n] != '\0')
			++n;
		if (n == cap)
			return false;
		char* const pDst = DupString(pszSrc, n);
		if (!pDst)
			return false;
		*pOut = pDst;
		return true;
	}
	__except (EXCEPTION_EXECUTE_HANDLER)
	{
		return false;
	}
}

bool CopyNamePool(const FieldSlot_t* fields, uint32_t tableSize, const char* srcStrings, char** pOut)
{
	*pOut = nullptr;
	uint32_t need = 0;
	for (uint32_t i = 0; i < tableSize; ++i)
	{
		const uint16_t nameOff = fields[i].nameOffset;
		if (!nameOff)
			continue;
		if (!srcStrings)
			return false;
		uint32_t n = 0;
		const char* const s = srcStrings + nameOff;
		while (n < kMaxLayoutName && s[n] != '\0')
			++n;
		if (n == kMaxLayoutName)
			return false;
		need = (std::max)(need, static_cast<uint32_t>(nameOff) + n + 1u);
	}
	if (need == 0)
		return true;
	if (need > kMaxPoolBytes)
		return false;
	char* const pDst = static_cast<char*>(malloc(need));
	if (!pDst)
		return false;
	memcpy(pDst, srcStrings, need);
	*pOut = pDst;
	return true;
}

bool CloneLayoutTree(const Layout_t* src, Layout_t* dst, int depth, const char** pWhy)
{
	if (depth > kMaxLayoutDepth)
	{
		*pWhy = "layout nesting too deep";
		return false;
	}

	memset(dst, 0, sizeof(*dst));
	if (depth > 0 && !src->name && !src->fields && src->tableSize == 0 && src->dataSize == 0)
		return true;

	dst->tableSize    = src->tableSize;
	dst->fieldCount   = src->fieldCount;
	dst->assetType    = src->assetType;
	dst->magicHashMul = src->magicHashMul;
	dst->magicHashAdd = src->magicHashAdd;
	dst->arraySize    = src->arraySize;
	dst->dataSize     = src->dataSize;

	if (depth == 0 && src->assetType == 0xFFFFFFFFu)
	{
		*pWhy = "root asset type unset";
		return false;
	}
	if (src->tableSize > kMaxLayoutTable || (src->tableSize != 0 && (src->tableSize & (src->tableSize - 1u)) != 0))
	{
		*pWhy = "field table size not a power of two in range";
		return false;
	}
	if (src->fieldCount > src->tableSize)
	{
		*pWhy = "field count above table size";
		return false;
	}

	if (src->tableSize > 0)
	{
		if (!src->fields)
		{
			*pWhy = "field table missing";
			return false;
		}
		const size_t bytes = static_cast<size_t>(src->tableSize) * sizeof(FieldSlot_t);
		FieldSlot_t* const fields = static_cast<FieldSlot_t*>(malloc(bytes));
		if (!fields)
		{
			*pWhy = "out of memory";
			return false;
		}
		dst->fields = fields;
		memcpy(fields, src->fields, bytes);
		if (!CopyNamePool(fields, src->tableSize, src->strings, &dst->strings))
		{
			*pWhy = "field name pool unreadable";
			return false;
		}
	}

	if (src->name || depth == 0)
	{
		char* name = nullptr;
		if (!src->name || !DupBounded(src->name, kMaxLayoutName, &name) || !name || !name[0])
		{
			free(name);
			*pWhy = "layout name unreadable";
			return false;
		}
		dst->name = name;
	}

	if (!src->children)
		return true;
	const uint32_t nChild = ChildCount(src);
	if (nChild == 0xFFFFFFFFu)
	{
		*pWhy = "sub-layout index out of range";
		return false;
	}
	if (nChild == 0)
		return true;
	if (depth >= kMaxLayoutDepth)
	{
		*pWhy = "layout nesting too deep";
		return false;
	}

	Layout_t* const kids = static_cast<Layout_t*>(calloc(nChild, sizeof(Layout_t)));
	if (!kids)
	{
		*pWhy = "out of memory";
		return false;
	}
	dst->children = kids;
	for (uint32_t i = 0; i < nChild; ++i)
	{
		if (!CloneLayoutTree(&src->children[i], &kids[i], depth + 1, pWhy))
			return false;
	}
	return true;
}

void FreeLayout(Layout_t* layout)
{
	if (!layout)
		return;
	if (layout->children)
	{
		const uint32_t nChild = ChildCount(layout);
		if (nChild != 0xFFFFFFFFu)
		{
			for (uint32_t i = 0; i < nChild; ++i)
				FreeLayout(&layout->children[i]);
		}
		free(layout->children);
		layout->children = nullptr;
	}
	free(const_cast<char*>(layout->name));
	layout->name = nullptr;
	free(layout->fields);
	layout->fields = nullptr;
	free(layout->strings);
	layout->strings = nullptr;
}

bool CloneLayoutSafe(const Layout_t* src, Layout_t** pOut, const char** pWhy)
{
	Layout_t* volatile root = nullptr;
	__try
	{
		Layout_t* const created = static_cast<Layout_t*>(calloc(1, sizeof(Layout_t)));
		if (!created)
		{
			*pWhy = "out of memory";
			return false;
		}
		root = created;
		if (!CloneLayoutTree(src, created, 0, pWhy))
		{
			FreeLayout(created);
			free(created);
			root = nullptr;
			return false;
		}
		*pOut = created;
		return true;
	}
	__except (EXCEPTION_EXECUTE_HANDLER)
	{
		*pWhy = "layout memory faulted";
		Layout_t* const doomed = root;
		if (doomed)
		{
			FreeLayout(doomed);
			free(doomed);
		}
		return false;
	}
}

bool ReadDonorSafe(const void* pRaw, DonorView_t& out)
{
	__try
	{
		const Header_t* const donor = static_cast<const Header_t*>(pRaw);
		const Layout_t* const layout = donor->layout;
		if (!layout || !donor->data || donor->dataSize == 0 || donor->dataSize > kMaxDataBytes)
			return false;
		if (layout->assetType == 0xFFFFFFFFu || layout->tableSize == 0 || layout->tableSize > kMaxLayoutTable
			|| (layout->tableSize & (layout->tableSize - 1u)) != 0 || layout->fieldCount > layout->tableSize)
			return false;
		if (!layout->fields || !layout->strings || !layout->name)
			return false;
		(void)layout->fields[0].dataType;
		(void)layout->strings[0];

		uint32_t n = 0;
		while (n + 1u < kMaxLayoutName && layout->name[n] != '\0')
		{
			out.layoutName[n] = layout->name[n];
			++n;
		}
		out.layoutName[n] = '\0';
		if (n == 0 || layout->name[n] != '\0')
			return false;
		// Ties the donor header's data size to the layout's; a mismatch means the offsets are unproven.
		if (layout->dataSize != donor->dataSize)
			return false;

		out.layout = layout;
		out.data = donor->data;
		out.strings = donor->strings;
		out.dataSize = donor->dataSize;
		out.uniqueId = donor->uniqueId;
		return true;
	}
	__except (EXCEPTION_EXECUTE_HANDLER)
	{
		return false;
	}
}

bool ReadHeaderNameSafe(const void* pRaw, char* pOut, size_t nOut)
{
	if (!pRaw || !pOut || nOut < 2)
		return false;
	__try
	{
		const Header_t* const hdr = static_cast<const Header_t*>(pRaw);
		const char* const pName = hdr->name;
		if (!pName)
			return false;
		for (size_t i = 0; i + 1 < nOut; ++i)
		{
			pOut[i] = pName[i];
			if (!pName[i])
				return true;
		}
		return false;
	}
	__except (EXCEPTION_EXECUTE_HANDLER)
	{
		return false;
	}
}

bool CopyDataSafe(char* pDst, const char* pSrc, uint32_t nBytes)
{
	__try
	{
		memcpy(pDst, pSrc, nBytes);
		return true;
	}
	__except (EXCEPTION_EXECUTE_HANDLER)
	{
		return false;
	}
}

char* CopyHeaderStringsSafe(const char* pool, const char* donor, uint32_t dataSize, const Layout_t* layout)
{
	if (!pool || !donor || !layout || !layout->fields || layout->tableSize == 0 || layout->tableSize > kMaxLayoutTable)
		return nullptr;

	char* volatile owned = nullptr;
	__try
	{
		uint32_t need = 1;
		const uintptr_t base = reinterpret_cast<uintptr_t>(pool);
		for (uint32_t i = 0; i < layout->tableSize; ++i)
		{
			const FieldSlot_t& f = layout->fields[i];
			if (f.nameOffset == 0 || !IsPointerType(f.dataType))
				continue;
			const uint32_t off = f.offset & 0x00FFFFFFu;
			if (off > dataSize || sizeof(char*) > dataSize - off)
				continue;
			const char* const p = *reinterpret_cast<const char* const*>(donor + off);
			if (!p)
				continue;
			const uintptr_t addr = reinterpret_cast<uintptr_t>(p);
			if (addr < base || addr - base >= kMaxPoolBytes)
				continue;
			uint32_t n = 0;
			while (n < kMaxStringBytes && p[n] != '\0')
				++n;
			if (n == kMaxStringBytes)
				continue;
			const uint32_t end = static_cast<uint32_t>(addr - base) + n + 1u;
			if (end > need && end <= kMaxPoolBytes)
				need = end;
		}

		char* const pDst = static_cast<char*>(malloc(need));
		if (!pDst)
			return nullptr;
		owned = pDst;
		memcpy(pDst, pool, need);
		pDst[need - 1] = '\0';
		owned = nullptr;
		return pDst;
	}
	__except (EXCEPTION_EXECUTE_HANDLER)
	{
		free(owned);
		return nullptr;
	}
}

// Gives the clone its own copies of every string and asset pointer, including the ones
// inside dynamic array elements. The data block is a copy, so the pointers still name donor memory.
bool OwnPointers(char* data, uint32_t dataSize, const Layout_t* layout, int depth)
{
	if (depth > kMaxLayoutDepth)
		return false;
	if (!layout->fields || layout->tableSize == 0)
		return true;
	if (layout->tableSize > kMaxLayoutTable)
		return false;

	for (uint32_t i = 0; i < layout->tableSize; ++i)
	{
		const FieldSlot_t& f = layout->fields[i];
		if (f.nameOffset == 0)
			continue;
		const uint32_t off = f.offset & 0x00FFFFFFu;

		if (IsPointerType(f.dataType))
		{
			if (off > dataSize || sizeof(char*) > dataSize - off)
				return false;
			char** const slot = reinterpret_cast<char**>(data + off);
			if (!*slot)
				continue;
			char* owned = nullptr;
			if (!DupBounded(*slot, kMaxStringBytes, &owned))
				return false;
			*slot = owned;
			continue;
		}

		if (f.dataType != SDT_ARRAY_DYNAMIC || !layout->children)
			continue;
		const uint32_t sub = (f.offset >> 24) & 0x7Fu;
		const uint32_t nChild = ChildCount(layout);
		if (nChild == 0xFFFFFFFFu || sub >= nChild)
			continue;
		if (off > dataSize || 8u > dataSize - off)
			continue;

		const uint32_t count = *reinterpret_cast<const uint32_t*>(data + off);
		const uint32_t elemOff = *reinterpret_cast<const uint32_t*>(data + off + 4);
		if (count > kMaxArrayCount)
			continue;
		const Layout_t* const child = &layout->children[sub];
		const uint32_t elemSize = child->dataSize;
		if (count > 0 && (elemSize < 8u || elemSize > dataSize))
			continue;
		if (elemOff > dataSize || static_cast<uint64_t>(elemOff) + static_cast<uint64_t>(count) * elemSize > dataSize)
			continue;

		for (uint32_t e = 0; e < count; ++e)
		{
			if (!OwnPointers(data + elemOff + e * elemSize, elemSize, child, depth + 1))
				return false;
		}
	}
	return true;
}

// Failure path only: frees pointers that OwnPointers replaced. A pointer still equal to the
// donor's was never copied and belongs to the donor.
void FreeOwnedPointers(char* data, const char* donor, uint32_t dataSize, const Layout_t* layout, int depth)
{
	if (depth > kMaxLayoutDepth || !layout->fields || layout->tableSize == 0 || layout->tableSize > kMaxLayoutTable)
		return;

	for (uint32_t i = 0; i < layout->tableSize; ++i)
	{
		const FieldSlot_t& f = layout->fields[i];
		if (f.nameOffset == 0)
			continue;
		const uint32_t off = f.offset & 0x00FFFFFFu;
		if (off > dataSize || sizeof(char*) > dataSize - off)
			continue;

		if (IsPointerType(f.dataType))
		{
			char** const slot = reinterpret_cast<char**>(data + off);
			const char* const orig = *reinterpret_cast<const char* const*>(donor + off);
			if (*slot && *slot != orig)
				free(*slot);
			*slot = nullptr;
			continue;
		}

		if (f.dataType != SDT_ARRAY_DYNAMIC || !layout->children)
			continue;
		const uint32_t sub = (f.offset >> 24) & 0x7Fu;
		const uint32_t nChild = ChildCount(layout);
		if (nChild == 0xFFFFFFFFu || sub >= nChild || 8u > dataSize - off)
			continue;
		const uint32_t count = *reinterpret_cast<const uint32_t*>(data + off);
		const uint32_t elemOff = *reinterpret_cast<const uint32_t*>(data + off + 4);
		const Layout_t* const child = &layout->children[sub];
		const uint32_t elemSize = child->dataSize;
		if (count > kMaxArrayCount || elemOff > dataSize || elemSize > dataSize
			|| static_cast<uint64_t>(elemOff) + static_cast<uint64_t>(count) * elemSize > dataSize)
			continue;
		for (uint32_t e = 0; e < count; ++e)
			FreeOwnedPointers(data + elemOff + e * elemSize, donor + elemOff + e * elemSize, elemSize, child, depth + 1);
	}
}

void CaptureValue(const rapidjson::Value& v, FieldValue_t& out)
{
	if (v.IsBool())
	{
		out.kind = FieldValue_t::BOOL;
		out.b = v.GetBool();
	}
	else if (v.IsNumber())
	{
		out.kind = FieldValue_t::NUMBER;
		out.d = v.GetDouble();
		if (v.IsInt64())
			out.i = v.GetInt64();
		else if (v.IsUint64())
			out.i = static_cast<int64_t>(v.GetUint64());
		else
			out.i = (out.d >= -9.0e18 && out.d <= 9.0e18) ? static_cast<int64_t>(out.d) : 0;
	}
	else if (v.IsString())
	{
		out.kind = FieldValue_t::STRING;
		out.s.assign(v.GetString(), v.GetStringLength());
	}
}

const char* JsonTypeName(const rapidjson::Value& v);

void CaptureElements(const rapidjson::Value& arr, FieldWrite_t& fw)
{
	fw.isArray = true;
	for (rapidjson::SizeType e = 0; e < arr.Size() && e < kMaxArrayCount; ++e)
	{
		const rapidjson::Value& el = arr[e];
		std::vector<FieldWrite_t> members;
		if (el.IsObject())
		{
			for (auto m = el.MemberBegin(); m != el.MemberEnd() && members.size() < kMaxFieldsPerAsset; ++m)
			{
				if (!m->name.IsString() || m->name.GetStringLength() > kMaxFieldNameLen || m->value.IsArray() || m->value.IsObject())
					continue;
				FieldWrite_t mw;
				mw.name.assign(m->name.GetString(), m->name.GetStringLength());
				mw.jsonType = JsonTypeName(m->value);
				CaptureValue(m->value, mw.value);
				members.push_back(std::move(mw));
			}
		}
		else if (!el.IsArray())
		{
			FieldWrite_t mw;
			mw.jsonType = JsonTypeName(el);
			CaptureValue(el, mw.value);
			members.push_back(std::move(mw));
		}
		fw.elements.push_back(std::move(members));
	}
}

const char* JsonTypeName(const rapidjson::Value& v)
{
	if (v.IsNull())   return "null";
	if (v.IsBool())   return "bool";
	if (v.IsNumber()) return "number";
	if (v.IsString()) return "string";
	if (v.IsObject()) return "object";
	return "array";
}

// The slot a write names; an unnamed or "val" write into a one-field element takes that field.
const FieldSlot_t* FindWriteSlot(const Layout_t* layout, const std::string& name)
{
	const FieldSlot_t* const slot = FindField(layout, name.c_str());
	if (slot || (!name.empty() && name != "val") || !layout || layout->fieldCount != 1 || !layout->fields)
		return slot;
	for (uint32_t i = 0; i < layout->tableSize && i < kMaxLayoutTable; ++i)
	{
		if (layout->fields[i].nameOffset != 0)
			return &layout->fields[i];
	}
	return nullptr;
}

// "<x,y,z>" or "x y z"
bool ParseVector(const std::string& s, float* out, int n)
{
	std::string t;
	for (char c : s)
		t += (c == '<' || c == '>' || c == ',') ? ' ' : c;
	float v[3] = {};
	const int got = sscanf_s(t.c_str(), "%f %f %f", &v[0], &v[1], &v[2]);
	if (got != n)
		return false;
	for (int i = 0; i < n; ++i)
		out[i] = v[i];
	return true;
}

// bOwnsStrings: a string slot holds a pointer this module allocated (top-level fields after
// OwnPointers); inside a fixed array it still names donor memory and must not be freed.
bool WriteField(char* data, uint32_t dataSize, const Layout_t* layout, const FieldWrite_t& fw,
	const char* assetName, int& nWritten, int& nSkipped, int depth = 0, bool bOwnsStrings = true)
{
	const FieldSlot_t* const slot = FindWriteSlot(layout, fw.name);
	if (!slot)
	{
		S30Log("[SET-DISK] unknown field '%s' in '%s' -- skip\n", fw.name.c_str(), assetName);
		++nSkipped;
		return false;
	}

	const uint16_t type = slot->dataType;
	const uint32_t off = slot->offset & 0x00FFFFFFu;

	if (type == SDT_ARRAY_FIXED)
	{
		const uint32_t sub = (slot->offset >> 24) & 0x7Fu;
		const uint32_t nChild = ChildCount(layout);
		if (!fw.isArray || depth >= kMaxLayoutDepth || !layout->children || nChild == 0xFFFFFFFFu || sub >= nChild)
		{
			S30Log("[SET-DISK] array field '%s' in '%s' needs a JSON array -- skip\n", fw.name.c_str(), assetName);
			++nSkipped;
			return false;
		}
		const Layout_t* const child = &layout->children[sub];
		const uint32_t count = child->arraySize;
		const uint32_t elemSize = child->dataSize;
		if (count == 0 || count > kMaxArrayCount || elemSize == 0 || off > dataSize
			|| static_cast<uint64_t>(count) * elemSize > dataSize - off)
		{
			S30Log("[SET-DISK] array field '%s' in '%s' does not fit (count=%u elem=%u off=%u dataSize=%u) -- skip\n",
				fw.name.c_str(), assetName, count, elemSize, off, dataSize);
			++nSkipped;
			return false;
		}
		if (fw.elements.size() != count)
			S30Log("[SET-DISK] array '%s' in '%s': %zu JSON elements for %u slots\n", fw.name.c_str(), assetName, fw.elements.size(), count);
		const size_t n = fw.elements.size() < count ? fw.elements.size() : count;
		for (size_t e = 0; e < n; ++e)
		{
			for (const FieldWrite_t& mw : fw.elements[e])
				WriteField(data + off + e * elemSize, elemSize, child, mw, assetName, nWritten, nSkipped, depth + 1, false);
		}
		return true;
	}

	uint32_t nBytes = 0;
	switch (type)
	{
	case SDT_BOOL:                       nBytes = 1; break;
	case SDT_INT:
	case SDT_FLOAT:                      nBytes = 4; break;
	case SDT_FLOAT2:                     nBytes = 8; break;
	case SDT_FLOAT3:                     nBytes = 12; break;
	case SDT_STRING:
	case SDT_ASSET:
	case SDT_ASSET2:                     nBytes = sizeof(char*); break;
	default:                             break;
	}
	if (nBytes == 0)
	{
		S30Log("[SET-DISK] unsupported dataType %u for field '%s' in '%s' -- skip\n",
			static_cast<unsigned>(type), fw.name.c_str(), assetName);
		++nSkipped;
		return false;
	}
	if (off > dataSize || nBytes > dataSize - off)
	{
		S30Log("[SET-DISK] field '%s' in '%s' lies past the data block (off=%u size=%u dataSize=%u) -- skip\n",
			fw.name.c_str(), assetName, off, nBytes, dataSize);
		++nSkipped;
		return false;
	}

	char* const dst = data + off;
	const FieldValue_t& v = fw.value;
	switch (type)
	{
	case SDT_BOOL:
	{
		if (v.kind != FieldValue_t::BOOL && v.kind != FieldValue_t::NUMBER)
			break;
		const bool b = v.kind == FieldValue_t::BOOL ? v.b : v.d != 0.0;
		*reinterpret_cast<uint8_t*>(dst) = b ? 1 : 0;
		++nWritten;
		return true;
	}
	case SDT_INT:
	{
		if (v.kind != FieldValue_t::NUMBER)
			break;
		*reinterpret_cast<int32_t*>(dst) = static_cast<int32_t>(v.i);
		++nWritten;
		return true;
	}
	case SDT_FLOAT:
	{
		if (v.kind != FieldValue_t::NUMBER)
			break;
		*reinterpret_cast<float*>(dst) = static_cast<float>(v.d);
		++nWritten;
		return true;
	}
	case SDT_FLOAT2:
	case SDT_FLOAT3:
	{
		float vec[3];
		if (v.kind != FieldValue_t::STRING || !ParseVector(v.s, vec, type == SDT_FLOAT2 ? 2 : 3))
			break;
		memcpy(dst, vec, nBytes);
		++nWritten;
		return true;
	}
	case SDT_STRING:
	case SDT_ASSET:
	case SDT_ASSET2:
	{
		if (v.kind != FieldValue_t::STRING || v.s.size() > kMaxStringBytes)
			break;
		char* const dup = DupString(v.s.data(), v.s.size());
		if (!dup)
			break;
		char** const ptr = reinterpret_cast<char**>(dst);
		if (bOwnsStrings)
			free(*ptr);
		*ptr = dup;
		++nWritten;
		return true;
	}
	default:
		break;
	}

	S30Log("[SET-DISK] field '%s' in '%s' expects a different JSON type, got %s -- skip\n",
		fw.name.c_str(), assetName, fw.jsonType.c_str());
	++nSkipped;
	return false;
}

bool ParseJsonFile(const std::string& path, const std::string& assetName, Pending_t& out)
{
	const HANDLE hFile = CreateFileA(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
		OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
	if (hFile == INVALID_HANDLE_VALUE)
	{
		S30Log("[SET-DISK] cannot open '%s'\n", path.c_str());
		return false;
	}

	const DWORD nSize = GetFileSize(hFile, nullptr);
	if (nSize == INVALID_FILE_SIZE || nSize == 0 || static_cast<size_t>(nSize) > kMaxJsonBytes)
	{
		CloseHandle(hFile);
		S30Log("[SET-DISK] bad size for '%s' (%u)\n", path.c_str(), static_cast<unsigned>(nSize));
		return false;
	}

	std::string text(nSize, '\0');
	DWORD nRead = 0;
	const BOOL bOk = ReadFile(hFile, &text[0], nSize, &nRead, nullptr);
	CloseHandle(hFile);
	if (!bOk || nRead != nSize)
	{
		S30Log("[SET-DISK] read failed for '%s'\n", path.c_str());
		return false;
	}

	rapidjson::Document doc;
	doc.Parse(text.c_str());
	if (doc.HasParseError() || !doc.IsObject())
	{
		S30Log("[SET-DISK] JSON parse failed for '%s'\n", path.c_str());
		return false;
	}

	if (!doc.HasMember("_donor") || !doc["_donor"].IsString())
	{
		S30Log("[SET-DISK] missing required '_donor' in '%s' -- skip\n", path.c_str());
		return false;
	}
	const rapidjson::Value& donorValue = doc["_donor"];
	if (donorValue.GetStringLength() == 0 || donorValue.GetStringLength() > 256)
	{
		S30Log("[SET-DISK] '_donor' length out of range in '%s' -- skip\n", path.c_str());
		return false;
	}
	out.donorName.assign(donorValue.GetString(), donorValue.GetStringLength());

	if (!doc.HasMember("settings") || !doc["settings"].IsObject())
	{
		S30Log("[SET-DISK] missing required 'settings' object in '%s' -- skip\n", path.c_str());
		return false;
	}

	out.assetName = assetName;
	if (doc.HasMember("layoutAsset") && doc["layoutAsset"].IsString() && doc["layoutAsset"].GetStringLength() <= 256)
		out.layoutAsset.assign(doc["layoutAsset"].GetString(), doc["layoutAsset"].GetStringLength());

	if (doc.HasMember("uniqueId"))
	{
		const rapidjson::Value& uid = doc["uniqueId"];
		if (uid.IsUint())
		{
			out.preferredUid = uid.GetUint();
			out.hasPreferredUid = true;
		}
		else if (uid.IsInt() && uid.GetInt() >= 0)
		{
			out.preferredUid = static_cast<uint32_t>(uid.GetInt());
			out.hasPreferredUid = true;
		}
	}

	const rapidjson::Value& settings = doc["settings"];
	size_t nFields = 0;
	for (auto it = settings.MemberBegin(); it != settings.MemberEnd(); ++it)
	{
		if (nFields >= kMaxFieldsPerAsset)
		{
			S30Log("[SET-DISK] field cap %zu hit for '%s' -- remaining ignored\n", kMaxFieldsPerAsset, assetName.c_str());
			break;
		}
		++nFields;
		if (!it->name.IsString() || it->name.GetStringLength() > kMaxFieldNameLen)
			continue;

		FieldWrite_t fw;
		fw.name.assign(it->name.GetString(), it->name.GetStringLength());
		fw.jsonType = JsonTypeName(it->value);
		CaptureValue(it->value, fw.value);
		if (it->value.IsArray())
			CaptureElements(it->value, fw);
		out.fields.push_back(std::move(fw));
	}
	return true;
}

uint32_t AllocUniqueId(const Pending_t& entry, const std::unordered_map<uint32_t, std::string>& used)
{
	uint32_t candidate = entry.hasPreferredUid
		? (entry.preferredUid & 0x7FFFFFFFu)
		: (0x40000000u | (Crc32(entry.assetName.data(), entry.assetName.size()) & 0x3FFFFFFFu));
	if (candidate == 0)
		candidate = 1;

	for (uint32_t attempt = 0; attempt < kMaxUidRetry; ++attempt)
	{
		const auto it = used.find(candidate);
		if (it == used.end())
			return candidate;
		S30Log("[SET-DISK] uniqueId %u collision between '%s' and '%s' (disk) -- trying the next\n",
			candidate, entry.assetName.c_str(), it->second.c_str());
		candidate = (candidate + 1u) & 0x7FFFFFFFu;
		if (candidate == 0)
			candidate = 1;
	}
	S30Log("[SET-DISK] uniqueId retries exhausted for '%s' -- skip\n", entry.assetName.c_str());
	return 0;
}

bool TryBuild(Pending_t& entry)
{
	const uint64_t donorGuid = S30DatatableDisk_HashName(entry.donorName.c_str());
	void* const pDonorRaw = donorGuid ? S30DatatableDisk_FindPacked(donorGuid) : nullptr;
	if (!pDonorRaw)
		return false;

	DonorView_t donor;
	if (!ReadDonorSafe(pDonorRaw, donor))
	{
		if (entry.isOverride)
		{
			if (!entry.failWarned)
			{
				S30Log("[SET-DISK] override '%s' donor '%s' is not usable -- stock stays\n",
					entry.assetName.c_str(), entry.donorName.c_str());
				entry.failWarned = true;
				S30Mods_MarkOverrideRefused("settings", entry.assetName.c_str(), "donor asset not usable");
			}
		}
		else if (entry.attempts <= 1)
			S30Log("[SET-DISK] donor '%s' for '%s' is not usable -- skip\n", entry.donorName.c_str(), entry.assetName.c_str());
		return false;
	}

	if (!entry.layoutWarned && !entry.layoutAsset.empty() && donor.layoutName[0]
		&& _stricmp(entry.layoutAsset.c_str(), donor.layoutName) != 0)
	{
		S30Log("[SET-DISK] layoutAsset mismatch for '%s': json='%s' donor='%s' -- using the donor layout\n",
			entry.assetName.c_str(), entry.layoutAsset.c_str(), donor.layoutName);
	}
	entry.layoutWarned = true;

	if (!entry.isOverride && v_SettingsForUid && v_SettingsForUid(entry.uniqueId))
	{
		if (!entry.uidPackedWarned)
			S30Log("[SET-DISK] uniqueId %u for '%s' collides with a packed asset -- skipping the override\n",
				entry.uniqueId, entry.assetName.c_str());
		entry.uidPackedWarned = true;
		return false;
	}

	char* const dataBlock = static_cast<char*>(malloc(donor.dataSize));
	if (!dataBlock)
		return false;
	if (!CopyDataSafe(dataBlock, donor.data, donor.dataSize))
	{
		free(dataBlock);
		return false;
	}

	Layout_t* layout = nullptr;
	const char* why = "";
	if (!CloneLayoutSafe(donor.layout, &layout, &why))
	{
		if (entry.isOverride)
		{
			if (!entry.failWarned)
			{
				S30Log("[SET-DISK] override '%s' donor layout could not be copied (%s) -- stock stays\n",
					entry.assetName.c_str(), why);
				entry.failWarned = true;
				S30Mods_MarkOverrideRefused("settings", entry.assetName.c_str(), "donor layout not usable");
			}
		}
		else
			S30Log("[SET-DISK] donor '%s' layout for '%s' could not be copied (%s) -- skip\n",
				entry.donorName.c_str(), entry.assetName.c_str(), why);
		free(dataBlock);
		return false;
	}

	if (!OwnPointers(dataBlock, donor.dataSize, layout, 0))
	{
		if (entry.isOverride)
		{
			if (!entry.failWarned)
			{
				S30Log("[SET-DISK] override '%s' donor string fields could not be copied -- stock stays\n",
					entry.assetName.c_str());
				entry.failWarned = true;
				S30Mods_MarkOverrideRefused("settings", entry.assetName.c_str(), "donor strings not usable");
			}
		}
		else
			S30Log("[SET-DISK] donor '%s' string fields for '%s' could not be copied -- skip\n",
				entry.donorName.c_str(), entry.assetName.c_str());
		FreeOwnedPointers(dataBlock, donor.data, donor.dataSize, layout, 0);
		FreeLayout(layout);
		free(layout);
		free(dataBlock);
		return false;
	}

	char* const strings = CopyHeaderStringsSafe(donor.strings, donor.data, donor.dataSize, layout);
	char* const nameDup = DupString(entry.assetName.data(), entry.assetName.size());
	Header_t* const hdr = static_cast<Header_t*>(calloc(1, kHeaderAllocBytes));
	if (!nameDup || !hdr)
	{
		FreeOwnedPointers(dataBlock, donor.data, donor.dataSize, layout, 0);
		FreeLayout(layout);
		free(layout);
		free(dataBlock);
		free(strings);
		free(nameDup);
		free(hdr);
		return false;
	}

	const uint32_t nUniqueId = entry.isOverride ? donor.uniqueId : entry.uniqueId;
	if (entry.isOverride)
		entry.uniqueId = nUniqueId;

	hdr->layout    = layout;
	hdr->data      = dataBlock;
	hdr->name      = nameDup;
	hdr->strings   = strings;
	hdr->uniqueId  = nUniqueId;
	hdr->dataSize  = donor.dataSize;

	int nWritten = 0;
	int nSkipped = 0;
	for (const FieldWrite_t& fw : entry.fields)
		WriteField(dataBlock, donor.dataSize, layout, fw, entry.assetName.c_str(), nWritten, nSkipped);

	S30Log("[SET-DISK] built '%s' donor='%s' layout='%s' uniqueId=%u written=%d skipped=%d (attempt %d)%s\n",
		entry.assetName.c_str(), entry.donorName.c_str(), donor.layoutName, entry.uniqueId,
		nWritten, nSkipped, entry.attempts, entry.isOverride ? " [override]" : "");

	entry.header = hdr;
	return true;
}

void EnsureParsed(void);

void* ResolveGuid(uint64_t guid)
{
	EnsureParsed();
	if (s_guidIndex.find(guid) == s_guidIndex.end())
		return nullptr;

	std::lock_guard<std::mutex> lk(s_buildMutex);
	const auto it = s_pending.find(guid);
	if (it == s_pending.end())
		return nullptr;

	Pending_t& entry = it->second;
	if (entry.built)
		return entry.header;
	if (entry.attempts >= kMaxBuildAttempts)
	{
		if (!entry.giveUpWarned)
		{
			S30Log("[SET-DISK] donor '%s' for '%s' never became available after %d attempt(s) -- giving up\n",
				entry.donorName.c_str(), entry.assetName.c_str(), entry.attempts);
			entry.giveUpWarned = true;
		}
		return nullptr;
	}

	++entry.attempts;
	if (!TryBuild(entry))
		return nullptr;
	entry.built = true;
	return entry.header;
}

void* ResolveOverrideGuid(uint64_t guid)
{
	EnsureParsed();
	if (s_overrides.find(guid) == s_overrides.end())
		return nullptr;

	std::lock_guard<std::mutex> lk(s_buildMutex);
	const auto it = s_overrides.find(guid);
	if (it == s_overrides.end())
		return nullptr;

	Pending_t& entry = it->second;
	// A server without the mod turns it off for the session, and the stock asset must come back.
	const unsigned nVersion = S30Mods_OverrideTableVersion();
	if (entry.overrideVersion != nVersion)
	{
		ModOverrideValue_t value;
		entry.overrideOn = S30Mods_ResolveOverrideEx("settings", entry.assetName.c_str(), value);
		entry.overrideVersion = nVersion;
	}
	if (!entry.overrideOn)
		return nullptr;
	if (entry.built)
		return entry.header;
	if (!S30DatatableDisk_FindPacked(guid))
		return nullptr;
	if (entry.attempts >= kMaxBuildAttempts)
	{
		if (!entry.giveUpWarned)
		{
			S30Log("[SET-DISK] override '%s' could not be built after %d attempt(s) -- stock stays\n",
				entry.assetName.c_str(), entry.attempts);
			entry.giveUpWarned = true;
			S30Mods_MarkOverrideRefused("settings", entry.assetName.c_str(), "could not be built");
		}
		return nullptr;
	}

	++entry.attempts;
	if (!TryBuild(entry))
		return nullptr;
	entry.built = true;
	return entry.header;
}

bool ScanDir(ScanState_t& st, const std::string& relDir, int depth);

std::string NormalizeLowerPath(const std::string& path)
{
	std::string out = path;
	for (char& c : out)
	{
		if (c == '\\')
			c = '/';
		c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
	}
	return out;
}

bool TryLoadFile(ScanState_t& st, const std::string& relWithJson)
{
	if (st.pSkipFiles && st.pSkipFiles->find(NormalizeLowerPath(st.root + relWithJson)) != st.pSkipFiles->end())
		return false;
	if (st.filesInScope >= kMaxFilesPerScope || st.filesTotal >= kMaxFilesTotal)
	{
		if (!st.fileCapWarned)
		{
			S30Log("[SET-DISK] file cap reached for '%s' -- further files ignored\n", st.root.c_str());
			st.fileCapWarned = true;
		}
		return false;
	}
	++st.filesInScope;
	++st.filesTotal;

	std::string relNoExt = relWithJson.substr(0, relWithJson.size() - 5);
	std::string assetName = "settings/" + relNoExt + ".rpak";
	for (char& c : assetName)
	{
		if (c == '\\')
			c = '/';
		else
			c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
	}

	const uint64_t guid = S30DatatableDisk_HashName(assetName.c_str());
	if (!guid)
	{
		++st.failed;
		return false;
	}

	if (st.pending.find(guid) != st.pending.end())
	{
		const auto owner = st.modOwner.find(guid);
		if (st.isMod && owner != st.modOwner.end() && owner->second != st.modId)
		{
			S30Log("[SET-DISK] mods '%s' and '%s' both define '%s'; neither is applied\n",
				owner->second.c_str(), st.modId.c_str(), assetName.c_str());
			st.modConflicts.insert(guid);
		}
		else
		{
			S30Log("[SET-DISK] duplicate '%s' -- first wins\n", assetName.c_str());
		}
		++st.failed;
		return false;
	}

	Pending_t entry;
	entry.guid = guid;
	if (!ParseJsonFile(st.root + relWithJson, assetName, entry))
	{
		++st.failed;
		return false;
	}

	entry.uniqueId = AllocUniqueId(entry, st.uidUsed);
	if (entry.uniqueId == 0)
	{
		++st.failed;
		return false;
	}
	st.uidUsed.emplace(entry.uniqueId, assetName);
	if (st.isMod)
		st.modOwner.emplace(guid, st.modId);
	st.pending.emplace(guid, std::move(entry));
	return true;
}

bool ScanDir(ScanState_t& st, const std::string& relDir, int depth)
{
	if (depth > kMaxDirDepth)
	{
		if (!st.depthCapWarned)
		{
			S30Log("[SET-DISK] max recursion depth %d exceeded -- further dirs ignored\n", kMaxDirDepth);
			st.depthCapWarned = true;
		}
		return false;
	}

	const std::string search = st.root + (relDir.empty() ? std::string() : relDir + "\\") + "*";
	WIN32_FIND_DATAA fd;
	const HANDLE hFind = FindFirstFileA(search.c_str(), &fd);
	if (hFind == INVALID_HANDLE_VALUE)
		return false;

	do
	{
		if (strcmp(fd.cFileName, ".") == 0 || strcmp(fd.cFileName, "..") == 0)
			continue;
		if (!IsSafeComponent(fd.cFileName))
		{
			S30Log("[SET-DISK] rejected path component '%s' under '%s'\n", fd.cFileName, relDir.c_str());
			continue;
		}
		if (fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)
		{
			S30Log("[SET-DISK] reparse point '%s' under '%s' refused\n", fd.cFileName, relDir.c_str());
			continue;
		}

		const std::string childRel = relDir.empty() ? std::string(fd.cFileName) : relDir + "\\" + fd.cFileName;
		if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
		{
			ScanDir(st, childRel, depth + 1);
			continue;
		}

		const size_t n = strlen(fd.cFileName);
		if (n > 5 && _stricmp(fd.cFileName + n - 5, ".json") == 0)
			TryLoadFile(st, childRel);
	} while (FindNextFileA(hFind, &fd));

	FindClose(hFind);
	return true;
}

void ParseAll(void)
{
	ScanState_t st;
	st.root = S30Mods_InstallRoot() + "platform\\settings\\";
	ScanDir(st, std::string(), 0);

	std::unordered_map<uint64_t, Pending_t> overrides;
	std::unordered_set<std::string> skipSources;
	{
		std::vector<ModOverrideEntry_t> list;
		S30Mods_CollectOverrides("settings", list, true);
		for (const ModOverrideEntry_t& ov : list)
		{
			const uint64_t guid = S30DatatableDisk_HashName(ov.key.c_str());
			if (!guid)
				continue;
			if (st.pending.find(guid) != st.pending.end())
			{
				S30Mods_MarkOverrideRefused("settings", ov.key.c_str(), "platform/settings wins");
				continue;
			}
			if (overrides.find(guid) != overrides.end())
				continue;
			std::string sourceRel;
			if (!ModOverrides_SettingsSourceRel(ov.value.c_str(), sourceRel))
				continue;
			std::string abs = S30Mods_InstallRoot() + ov.basePath + sourceRel;
			for (char& c : abs)
			{
				if (c == '/')
					c = '\\';
			}
			skipSources.insert(NormalizeLowerPath(abs));

			Pending_t entry;
			entry.guid = guid;
			entry.isOverride = true;
			if (!ParseJsonFile(abs, ov.key, entry))
			{
				++st.failed;
				S30Log("[SET-DISK] override '%s' source could not be read -- stock stays\n", ov.key.c_str());
				S30Mods_MarkOverrideRefused("settings", ov.key.c_str(), "source JSON unreadable");
				continue;
			}
			entry.assetName = ov.key;
			entry.donorName = ov.key;
			entry.hasPreferredUid = false;
			entry.preferredUid = 0;
			entry.uniqueId = 0;
			entry.isOverride = true;
			overrides.emplace(guid, std::move(entry));
		}
	}

	for (const S30Mod_t* const pMod : S30Mods_Resolved())
	{
		if (!pMod->enabled)
			continue;
		std::string root = S30Mods_InstallRoot() + pMod->basePath + "settings\\";
		for (char& c : root)
		{
			if (c == '/')
				c = '\\';
		}
		st.root = root;
		st.modId = pMod->id;
		st.isMod = true;
		st.pSkipFiles = &skipSources;
		st.filesInScope = 0;
		st.fileCapWarned = false;
		ScanDir(st, std::string(), 0);
	}

	for (const uint64_t guid : st.modConflicts)
		st.pending.erase(guid);

	s_pending = std::move(st.pending);
	s_overrides = std::move(overrides);
	s_guidIndex.clear();
	s_uidToGuid.clear();
	for (const auto& kv : s_pending)
	{
		s_guidIndex.insert(kv.first);
		s_uidToGuid.emplace(kv.second.uniqueId, kv.first);
	}
	S30Log("[SET-DISK] %zu settings asset(s) and %zu override(s) from %d file(s), %d failed\n",
		s_pending.size(), s_overrides.size(), st.filesTotal, st.failed);
}

void EnsureParsed(void)
{
	std::call_once(s_parseOnce, ParseAll);
}

void* h_SettingsForUid(uint32_t uniqueId)
{
	void* const native = v_SettingsForUid(uniqueId);
	EnsureParsed();
	if (native)
	{
		if (s_overrides.empty())
			return native;
		char szName[256];
		if (ReadHeaderNameSafe(native, szName, sizeof(szName)))
		{
			const uint64_t guid = S30DatatableDisk_HashName(szName);
			if (guid && s_overrides.find(guid) != s_overrides.end())
			{
				if (void* const served = ResolveOverrideGuid(guid))
					return served;
			}
		}
		return native;
	}
	const auto it = s_uidToGuid.find(uniqueId);
	return it == s_uidToGuid.end() ? nullptr : ResolveGuid(it->second);
}

void Cmd_SettingsList(int, const char* const*)
{
	EnsureParsed();
	std::lock_guard<std::mutex> lk(s_buildMutex);
	for (const auto& kv : s_pending)
	{
		S30Log("[SET-DISK] %s uid=%u donor=%s %s attempts=%d\n", kv.second.assetName.c_str(),
			kv.second.uniqueId, kv.second.donorName.c_str(), kv.second.built ? "built" : "pending",
			kv.second.attempts);
	}
	for (const auto& kv : s_overrides)
	{
		S30Log("[SET-DISK] %s override uid=%u donor=%s %s attempts=%d\n", kv.second.assetName.c_str(),
			kv.second.uniqueId, kv.second.donorName.c_str(), kv.second.built ? "built" : "pending",
			kv.second.attempts);
	}
	S30Log("[SET-DISK] %zu asset(s), %zu override(s)\n", s_pending.size(), s_overrides.size());
}
} // namespace

bool S30SettingsDisk_Install(void)
{
	S30Commands_Register("settings_disk_list", "settings_disk_list -- disk settings overrides", Cmd_SettingsList);
	if (strstr(GetCommandLineA(), "-s30_nosettings"))
	{
		S30Log("[SET-DISK] -s30_nosettings: settings come from the paks\n");
		return false;
	}

	int nMatches = 0;
	v_SettingsForUid = reinterpret_cast<SettingsForUid_t>(S30Pattern_FindUnique(kPatternSettingsForUid, &nMatches));
	if (!v_SettingsForUid)
	{
		S30Log("[SET-DISK] uniqueId lookup unresolved (%d match(es)) -- settings come from the paks\n", nMatches);
		return false;
	}

	S30DatatableDisk_AddPreResolver(ResolveOverrideGuid);
	S30DatatableDisk_AddResolver(ResolveGuid);

	DetourTransactionBegin();
	DetourUpdateThread(GetCurrentThread());
	DetourAttach(&reinterpret_cast<PVOID&>(v_SettingsForUid), h_SettingsForUid);
	const LONG nError = DetourTransactionCommit();
	S30Log("[SET-DISK] disk settings over the paks %s\n", nError == NO_ERROR ? "armed" : "-- hook FAILED");
	return nError == NO_ERROR;
}
