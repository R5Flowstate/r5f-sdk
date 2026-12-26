//=============================================================================//
//
// Purpose: datatable CSVs from platform/datatable and mod overrides, served over the asset lookup.
//
//=============================================================================//
#include <windows.h>
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <new>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include "thirdparty/detours/include/detours.h"
#include "datatable_disk.h"
#include "mods.h"
#include "s30_log.h"
#include "s30_pattern.h"
#include "sdk_commands.h"

static const size_t kMaxFileSize = 4 * 1024 * 1024;
static const int kMaxRows = 20000;
static const int kMaxColumns = 128;
static const int kMaxRowStride = 4096;
static const size_t kMaxTotalBlock = 16 * 1024 * 1024;
static const size_t kMaxDiskEntries = 256;
static const size_t kMaxLoadBytes = 128 * 1024 * 1024;
static const size_t kMaxPathLen = 260;
static const int kMaxAppendRows = 256;

enum DtColumnType_e : int
{
	DTCOL_BOOL = 0,
	DTCOL_INT = 1,
	DTCOL_FLOAT = 2,
	DTCOL_VECTOR = 3,
	DTCOL_STRING = 4,
	DTCOL_ASSET = 5,
	DTCOL_ASSET_NOPRECACHE = 6,
};

struct DtColumn_t
{
	const char* name;
	int type;
	int byteOffset;
};
static_assert(sizeof(DtColumn_t) == 16, "column layout");

struct DtHeader_t
{
	int columnCount;
	int rowCount;
	DtColumn_t* columns;
	char* rows;
	uint64_t crc;
	int rowSize;
	int pad;
};
static_assert(sizeof(DtHeader_t) == 40, "header layout");

struct DtBlock_t
{
	DtHeader_t header; // first: the engine gets this pointer
	char* memBlock;
	size_t nBytes;
	std::string assetPath;
	std::string origin;
};

// FindAsset(guid, out pak id or null) -> asset header.
static const char* const s_pszPatternFindAsset =
	"48 89 5C 24 08 48 89 74 24 10 48 89 7C 24 18 4C 89 64 24 20 41 55 41 56 41 57 48 83 EC 20 65 48 8B 04 25 58 00 00 00 4C 8D 2D";
// The localizer's token lookup picks the engine name hash: lea rax, aligned / lea rdx, unaligned.
static const char* const s_pszPatternHashPick =
	"48 89 5C 24 08 48 89 74 24 10 57 48 83 EC 20 48 8B F1 48 85 D2 0F 84 ?? ?? ?? ?? 80 3A 23 48 8D 4A 01 48 8D 05 ?? ?? ?? ?? 48 0F 45 CA 48 8D 15";
static const int kHashAlignedLea = 0x22;
static const int kHashUnalignedLea = 0x2D;

typedef void* (*FindAsset_t)(uint64_t guid, uint32_t* pPakId);
typedef uint64_t (*HashName_t)(const char* pszName);
static FindAsset_t v_FindAsset = nullptr;
static HashName_t v_HashAligned = nullptr;
static HashName_t v_HashUnaligned = nullptr;

// The map for the mods that are on. Swapped whole when that set changes; lookups read
// the pointer once.
static std::unordered_map<uint64_t, DtBlock_t*>* volatile s_pTables = nullptr;
static size_t s_nLiveBytes = 0;
static size_t s_nLiveBlocks = 0;
static volatile LONG s_nHits = 0;
static std::string s_platformRoot; // <game>/platform/datatable/ (backslashes)
static std::vector<S30DiskAssetResolve_t> s_resolvers;
static std::vector<S30DiskAssetResolve_t> s_preResolvers;

#define DT_LOG(...) S30Log(__VA_ARGS__)

uint64_t S30DatatableDisk_HashName(const char* pszName)
{
	if (!pszName || !v_HashAligned || !v_HashUnaligned)
		return 0;
	return (reinterpret_cast<uintptr_t>(pszName) & 3) == 0 ? v_HashAligned(pszName) : v_HashUnaligned(pszName);
}

void S30DatatableDisk_AddResolver(S30DiskAssetResolve_t pfnResolve)
{
	if (pfnResolve)
		s_resolvers.push_back(pfnResolve);
}

void S30DatatableDisk_AddPreResolver(S30DiskAssetResolve_t pfnResolve)
{
	if (pfnResolve)
		s_preResolvers.push_back(pfnResolve);
}

void* S30DatatableDisk_FindPacked(uint64_t guid)
{
	return v_FindAsset ? v_FindAsset(guid, nullptr) : nullptr;
}

//-----------------------------------------------------------------------------
// CSV parsing
//-----------------------------------------------------------------------------
static int Dt_TypeSize(int type)
{
	switch (type)
	{
	case DTCOL_BOOL: case DTCOL_INT: case DTCOL_FLOAT: return 4;
	case DTCOL_VECTOR: return 12;
	case DTCOL_STRING: case DTCOL_ASSET: case DTCOL_ASSET_NOPRECACHE: return 8;
	default: return 0;
	}
}

static int Dt_ParseType(const char* psz, bool bAllowNumeric = true)
{
	if (!psz)
		return -1;
	static const char* const s_names[] = { "bool", "int", "float", "vector", "string", "asset", "asset_noprecache" };
	for (int i = 0; i < 7; ++i)
		if (!_stricmp(psz, s_names[i]))
			return i;
	if (bAllowNumeric && strlen(psz) == 1 && psz[0] >= '0' && psz[0] <= '6')
		return psz[0] - '0';
	return -1;
}

static std::vector<std::string> Dt_SplitLine(const char* line)
{
	std::vector<std::string> tokens;
	std::string current;
	bool bQuoted = false;
	while (*line)
	{
		const char c = *line;
		if (c == '\r' || c == '\n')
		{
			++line;
			continue;
		}
		if (bQuoted)
		{
			if (c == '"')
			{
				if (line[1] == '"')
				{
					current += '"';
					line += 2;
					continue;
				}
				bQuoted = false;
			}
			else
				current += c;
			++line;
			continue;
		}
		if (c == '"')
			bQuoted = true;
		else if (c == ',')
		{
			tokens.push_back(current);
			current.clear();
		}
		else
			current += c;
		++line;
	}
	tokens.push_back(current);
	return tokens;
}

static bool Dt_ParseVector(const char* str, float* out)
{
	while (*str == '<' || *str == ' ' || *str == '\t')
		++str;
	return sscanf_s(str, "%f %f %f", &out[0], &out[1], &out[2]) == 3 || sscanf_s(str, "%f , %f , %f", &out[0], &out[1], &out[2]) == 3
		|| sscanf_s(str, "%f,%f,%f", &out[0], &out[1], &out[2]) == 3;
}

static void Dt_TrimQuotes(std::string& s)
{
	const size_t b = s.find_first_not_of(" \t\"");
	const size_t e = s.find_last_not_of(" \t\"");
	s = b == std::string::npos ? std::string() : s.substr(b, e - b + 1);
}

static std::string Dt_Trimmed(const std::string& s)
{
	const size_t b = s.find_first_not_of(" \t");
	if (b == std::string::npos)
		return std::string();
	return s.substr(b, s.find_last_not_of(" \t") - b + 1);
}

static bool Dt_IsTypeLine(const std::vector<std::string>& cells, int nColumns, bool bAllowNumeric)
{
	if (static_cast<int>(cells.size()) != nColumns)
		return false;
	for (const std::string& cell : cells)
	{
		std::string t = cell;
		Dt_TrimQuotes(t);
		if (Dt_ParseType(t.c_str(), bAllowNumeric) < 0)
			return false;
	}
	return true;
}

static bool Dt_IsSafeComponent(const char* name)
{
	if (!name || !name[0] || name[0] == '.' || strlen(name) >= kMaxPathLen)
		return false;
	return !strpbrk(name, "/\\:") && !strstr(name, "..");
}

// Non-empty lines, whole-line // and # comments dropped.
static bool Dt_ReadLines(const std::string& path, std::vector<std::string>& lines)
{
	const HANDLE h = CreateFileA(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
		FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
	if (h == INVALID_HANDLE_VALUE)
		return false;
	BY_HANDLE_FILE_INFORMATION info;
	const DWORD nSize = GetFileSize(h, nullptr);
	if (nSize == INVALID_FILE_SIZE || nSize == 0 || nSize > kMaxFileSize || !GetFileInformationByHandle(h, &info)
		|| (info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT))
	{
		CloseHandle(h);
		if (nSize != INVALID_FILE_SIZE && nSize > kMaxFileSize)
			DT_LOG("[DT-DISK] %s is over %zu bytes; skipped\n", path.c_str(), kMaxFileSize);
		return false;
	}
	std::string text(nSize, '\0');
	DWORD nRead = 0;
	const BOOL bOk = ReadFile(h, &text[0], nSize, &nRead, nullptr);
	CloseHandle(h);
	if (!bOk || nRead != nSize)
		return false;
	size_t nStart = 0;
	while (nStart <= text.size())
	{
		size_t nEnd = text.find('\n', nStart);
		if (nEnd == std::string::npos)
			nEnd = text.size();
		std::string line = text.substr(nStart, nEnd - nStart);
		if (!line.empty() && line.back() == '\r')
			line.pop_back();
		const size_t nFirst = line.find_first_not_of(" \t");
		const bool bComment = nFirst != std::string::npos && (line[nFirst] == '#' || !line.compare(nFirst, 2, "//"));
		if (!line.empty() && !bComment)
			lines.push_back(line);
		nStart = nEnd + 1;
	}
	return true;
}

static void Dt_FreeBlock(DtBlock_t* pBlock)
{
	if (!pBlock)
		return;
	s_nLiveBlocks -= s_nLiveBlocks ? 1 : 0;
	s_nLiveBytes -= (std::min)(s_nLiveBytes, pBlock->nBytes);
	delete[] pBlock->memBlock;
	delete pBlock;
}

static DtBlock_t* Dt_BuildBlock(std::vector<std::string> colNames, const std::vector<int>& colTypes,
	const std::vector<std::vector<std::string>>& rows, const std::string& assetPath, const std::string& source)
{
	const int nColumns = static_cast<int>(colNames.size());
	if (nColumns <= 0 || nColumns > kMaxColumns || colTypes.size() != colNames.size())
	{
		DT_LOG("[DT-DISK] %s: %d columns (1..%d)\n", source.c_str(), nColumns, kMaxColumns);
		return nullptr;
	}
	if (rows.size() > static_cast<size_t>(kMaxRows))
	{
		DT_LOG("[DT-DISK] %s: %zu rows (max %d)\n", source.c_str(), rows.size(), kMaxRows);
		return nullptr;
	}
	std::vector<int> offsets(static_cast<size_t>(nColumns));
	int nRowSize = 0;
	for (int i = 0; i < nColumns; ++i)
	{
		offsets[i] = nRowSize;
		const int nStride = Dt_TypeSize(colTypes[i]);
		if (nStride <= 0 || nRowSize > kMaxRowStride - nStride)
		{
			DT_LOG("[DT-DISK] %s: bad column '%s' or row wider than %d bytes\n", source.c_str(), colNames[i].c_str(), kMaxRowStride);
			return nullptr;
		}
		nRowSize += nStride;
	}
	const int nRows = static_cast<int>(rows.size());

	size_t nPool = 1;
	for (std::string& name : colNames)
	{
		Dt_TrimQuotes(name);
		nPool += name.size() + 1;
	}
	for (const std::vector<std::string>& cells : rows)
		for (int c = 0; c < nColumns && c < static_cast<int>(cells.size()); ++c)
			if (colTypes[c] >= DTCOL_STRING)
				nPool += Dt_Trimmed(cells[c]).size() + 1;

	const size_t nColumnBytes = static_cast<size_t>(nColumns) * sizeof(DtColumn_t);
	const size_t nRowBytes = static_cast<size_t>(nRows) * static_cast<size_t>(nRowSize);
	if (nRowBytes > kMaxTotalBlock || nPool > kMaxTotalBlock || nColumnBytes + nRowBytes + nPool > kMaxTotalBlock)
	{
		DT_LOG("[DT-DISK] %s: table over %zu bytes; skipped\n", source.c_str(), kMaxTotalBlock);
		return nullptr;
	}
	const size_t nTotal = nColumnBytes + nRowBytes + nPool;
	if (s_nLiveBlocks >= kMaxDiskEntries * 2 || s_nLiveBytes + nTotal > kMaxLoadBytes)
	{
		DT_LOG("[DT-DISK] load budget reached; %s skipped\n", source.c_str());
		return nullptr;
	}
	char* const pMem = new (std::nothrow) char[nTotal];
	DtBlock_t* const pBlock = pMem ? new (std::nothrow) DtBlock_t() : nullptr;
	if (!pMem || !pBlock)
	{
		delete[] pMem;
		DT_LOG("[DT-DISK] %s: allocation failed\n", source.c_str());
		return nullptr;
	}
	memset(pMem, 0, nTotal);
	DtColumn_t* const pColumns = reinterpret_cast<DtColumn_t*>(pMem);
	char* const pRows = pMem + nColumnBytes;
	char* pCursor = pMem + nColumnBytes + nRowBytes;
	const char* const pszEmpty = pCursor++;

	for (int i = 0; i < nColumns; ++i)
	{
		memcpy(pCursor, colNames[i].c_str(), colNames[i].size() + 1);
		pColumns[i].name = pCursor;
		pCursor += colNames[i].size() + 1;
		pColumns[i].type = colTypes[i];
		pColumns[i].byteOffset = offsets[i];
	}
	for (int r = 0; r < nRows; ++r)
	{
		const std::vector<std::string>& cells = rows[r];
		for (int c = 0; c < nColumns; ++c)
		{
			char* const pCell = pRows + static_cast<size_t>(r) * nRowSize + offsets[c];
			const bool bHas = c < static_cast<int>(cells.size());
			const std::string value = bHas ? Dt_Trimmed(cells[c]) : std::string();
			switch (colTypes[c])
			{
			case DTCOL_BOOL:
				*reinterpret_cast<int*>(pCell) = bHas && (!_stricmp(value.c_str(), "true") || value == "1") ? 1 : 0;
				break;
			case DTCOL_INT:
				*reinterpret_cast<int*>(pCell) = bHas ? atoi(value.c_str()) : 0;
				break;
			case DTCOL_FLOAT:
				*reinterpret_cast<float*>(pCell) = bHas ? static_cast<float>(atof(value.c_str())) : 0.f;
				break;
			case DTCOL_VECTOR:
			{
				float v[3] = { 0.f, 0.f, 0.f };
				if (bHas)
					Dt_ParseVector(value.c_str(), v);
				memcpy(pCell, v, sizeof(v));
				break;
			}
			default:
				if (value.empty())
					*reinterpret_cast<const char**>(pCell) = pszEmpty;
				else
				{
					memcpy(pCursor, value.c_str(), value.size() + 1);
					*reinterpret_cast<const char**>(pCell) = pCursor;
					pCursor += value.size() + 1;
				}
				break;
			}
		}
	}
	pBlock->header.columnCount = nColumns;
	pBlock->header.rowCount = nRows;
	pBlock->header.columns = pColumns;
	pBlock->header.rows = pRows;
	pBlock->header.rowSize = nRowSize;
	pBlock->memBlock = pMem;
	pBlock->nBytes = nTotal;
	pBlock->assetPath = assetPath;
	s_nLiveBytes += nTotal;
	++s_nLiveBlocks;
	return pBlock;
}

static DtBlock_t* Dt_ParseCSV(const std::string& csvPath, const std::string& assetPath)
{
	std::vector<std::string> lines;
	if (!Dt_ReadLines(csvPath, lines))
		return nullptr;
	if (lines.size() < 2)
	{
		DT_LOG("[DT-DISK] %s needs a header and a type line\n", csvPath.c_str());
		return nullptr;
	}
	std::vector<std::string> names = Dt_SplitLine(lines[0].c_str());
	const int nColumns = static_cast<int>(names.size());
	if (nColumns <= 0 || nColumns > kMaxColumns)
	{
		DT_LOG("[DT-DISK] %s: %d columns (1..%d)\n", csvPath.c_str(), nColumns, kMaxColumns);
		return nullptr;
	}
	// Types on line 2 or on the last line; named types win over digit codes.
	std::vector<std::string> typeCells;
	size_t nFirst = 0, nEnd = 0;
	for (int nPass = 0; nPass < 2 && typeCells.empty(); ++nPass)
	{
		const bool bNumeric = nPass == 1;
		std::vector<std::string> candidate = Dt_SplitLine(lines[1].c_str());
		if (Dt_IsTypeLine(candidate, nColumns, bNumeric))
		{
			typeCells.swap(candidate);
			nFirst = 2;
			nEnd = lines.size();
			break;
		}
		candidate = Dt_SplitLine(lines.back().c_str());
		if (Dt_IsTypeLine(candidate, nColumns, bNumeric))
		{
			typeCells.swap(candidate);
			nFirst = 1;
			nEnd = lines.size() - 1;
		}
	}
	if (typeCells.empty())
	{
		DT_LOG("[DT-DISK] %s has no type line\n", csvPath.c_str());
		return nullptr;
	}
	std::vector<int> types(static_cast<size_t>(nColumns));
	for (int i = 0; i < nColumns; ++i)
	{
		Dt_TrimQuotes(typeCells[i]);
		types[i] = Dt_ParseType(typeCells[i].c_str());
	}
	if (nEnd - nFirst > static_cast<size_t>(kMaxRows))
	{
		DT_LOG("[DT-DISK] %s: %zu rows (max %d)\n", csvPath.c_str(), nEnd - nFirst, kMaxRows);
		return nullptr;
	}
	std::vector<std::vector<std::string>> rows;
	rows.reserve(nEnd - nFirst);
	for (size_t l = nFirst; l < nEnd; ++l)
		rows.push_back(Dt_SplitLine(lines[l].c_str()));
	return Dt_BuildBlock(std::move(names), types, rows, assetPath, csvPath);
}

//-----------------------------------------------------------------------------
// Disk and mod sources
//-----------------------------------------------------------------------------
typedef std::unordered_map<uint64_t, DtBlock_t*> DtMap_t;

static int Dt_LoadFile(DtMap_t& next, const std::string& csvPath, const std::string& subdir, const char* pszFile, const std::string& origin)
{
	if (next.size() >= kMaxDiskEntries)
	{
		DT_LOG("[DT-DISK] more than %zu tables; %s skipped\n", kMaxDiskEntries, csvPath.c_str());
		return 0;
	}
	std::string stem = pszFile;
	const size_t nDot = stem.rfind('.');
	if (nDot != std::string::npos)
		stem.resize(nDot);
	if (!Dt_IsSafeComponent(pszFile) || !Dt_IsSafeComponent(stem.c_str()) || (!subdir.empty() && !Dt_IsSafeComponent(subdir.c_str())))
		return 0;
	const std::string assetPath = "datatable/" + (subdir.empty() ? std::string() : subdir + "/") + stem + ".rpak";
	if (assetPath.size() >= kMaxPathLen || csvPath.size() >= kMaxPathLen * 2)
		return 0;
	const uint64_t guid = S30DatatableDisk_HashName(assetPath.c_str());
	if (!guid)
		return 0;
	if (next.count(guid))
	{
		DT_LOG("[DT-DISK] %s names the same table as an earlier file; first wins\n", csvPath.c_str());
		return 0;
	}
	DtBlock_t* const pBlock = Dt_ParseCSV(csvPath, assetPath);
	if (!pBlock)
		return 0;
	pBlock->origin = origin;
	next[guid] = pBlock;
	return 1;
}

static int Dt_ScanDir(DtMap_t& next, const std::string& root, const std::string& subdir, const std::string& origin)
{
	const std::string dir = subdir.empty() ? root : root + subdir + "\\";
	WIN32_FIND_DATAA fd;
	const HANDLE hFind = FindFirstFileA((dir + "*.csv").c_str(), &fd);
	if (hFind == INVALID_HANDLE_VALUE)
		return 0;
	int nLoaded = 0;
	do
	{
		if (!(fd.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)))
			nLoaded += Dt_LoadFile(next, dir + fd.cFileName, subdir, fd.cFileName, origin);
	} while (FindNextFileA(hFind, &fd));
	FindClose(hFind);
	return nLoaded;
}

// CSVs at the top of a root and one level of subfolders.
static int Dt_ScanRoot(DtMap_t& next, const std::string& root, const std::string& origin)
{
	int nLoaded = Dt_ScanDir(next, root, std::string(), origin);
	WIN32_FIND_DATAA fd;
	const HANDLE hFind = FindFirstFileA((root + "*").c_str(), &fd);
	if (hFind == INVALID_HANDLE_VALUE)
		return nLoaded;
	do
	{
		if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) && !(fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)
			&& Dt_IsSafeComponent(fd.cFileName))
			nLoaded += Dt_ScanDir(next, root, fd.cFileName, origin);
	} while (FindNextFileA(hFind, &fd));
	FindClose(hFind);
	return nLoaded;
}

static bool Dt_ModOwns(const S30Mod_t& mod, const std::string& assetPath)
{
	if (_strnicmp(assetPath.c_str(), "datatable/", 10) || assetPath.size() < 16)
		return false;
	std::string stem = assetPath.substr(10, assetPath.size() - 15);
	for (char& c : stem)
		c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
	return std::find(mod.datatableOverrides.begin(), mod.datatableOverrides.end(), stem) != mod.datatableOverrides.end();
}

static int Dt_MergeMods(DtMap_t& next)
{
	DtMap_t merged;
	std::unordered_map<uint64_t, std::string> owner;
	std::unordered_map<uint64_t, std::string> conflicts;
	for (const S30Mod_t* pMod : S30Mods_Resolved())
	{
		if (!pMod->enabled)
			continue;
		if (pMod->datatableOverrides.empty())
			continue;
		std::string root = S30Mods_InstallRoot() + pMod->basePath + "datatable\\";
		for (char& c : root)
			if (c == '/')
				c = '\\';
		DtMap_t modNext;
		Dt_ScanRoot(modNext, root, pMod->id);
		for (auto& pair : modNext)
		{
			DtBlock_t* const pBlock = pair.second;
			if (!Dt_ModOwns(*pMod, pBlock->assetPath))
			{
				DT_LOG("[DT-DISK] mod '%s' does not declare '%s'; ignored\n", pMod->id.c_str(), pBlock->assetPath.c_str());
				Dt_FreeBlock(pBlock);
				continue;
			}
			if (next.count(pair.first))
			{
				DT_LOG("[DT-DISK] '%s' from mod '%s' is overridden by platform/datatable\n", pBlock->assetPath.c_str(), pMod->id.c_str());
				Dt_FreeBlock(pBlock);
				continue;
			}
			const auto seen = owner.find(pair.first);
			if (seen != owner.end())
			{
				conflicts.emplace(pair.first, seen->second + "' and '" + pMod->id);
				Dt_FreeBlock(pBlock);
				continue;
			}
			owner.emplace(pair.first, pMod->id);
			merged.emplace(pair.first, pBlock);
		}
	}
	for (const auto& conflict : conflicts)
	{
		const auto it = merged.find(conflict.first);
		if (it == merged.end())
			continue;
		DT_LOG("[DT-DISK] mods '%s' both replace '%s'; neither is applied\n", conflict.second.c_str(), it->second->assetPath.c_str());
		Dt_FreeBlock(it->second);
		merged.erase(it);
	}
	int nLoaded = 0;
	for (auto& pair : merged)
	{
		if (next.size() >= kMaxDiskEntries)
		{
			Dt_FreeBlock(pair.second);
			continue;
		}
		next.emplace(pair.first, pair.second);
		++nLoaded;
	}
	return nLoaded;
}

//-----------------------------------------------------------------------------
// DatatableAppends: datatable_append/<stem>.csv rows onto a platform table.
//-----------------------------------------------------------------------------
static std::string Dt_CellText(const DtHeader_t& h, int r, int c)
{
	const DtColumn_t& col = h.columns[c];
	const char* const pCell = h.rows + static_cast<size_t>(r) * h.rowSize + col.byteOffset;
	char buf[128];
	switch (col.type)
	{
	case DTCOL_BOOL: return *reinterpret_cast<const int*>(pCell) ? "1" : "0";
	case DTCOL_INT: snprintf(buf, sizeof(buf), "%d", *reinterpret_cast<const int*>(pCell)); return buf;
	case DTCOL_FLOAT: snprintf(buf, sizeof(buf), "%.9g", *reinterpret_cast<const float*>(pCell)); return buf;
	case DTCOL_VECTOR:
	{
		const float* const v = reinterpret_cast<const float*>(pCell);
		snprintf(buf, sizeof(buf), "<%.9g,%.9g,%.9g>", v[0], v[1], v[2]);
		return buf;
	}
	default:
	{
		const char* const psz = *reinterpret_cast<const char* const*>(pCell);
		return psz ? psz : "";
	}
	}
}

static bool Dt_IsModRowKey(const std::string& key)
{
	if (key.size() < 5 || key.size() > 63)
		return false;
	const size_t nSep = key.find("__");
	return nSep != std::string::npos && nSep != 0 && key.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789_") == std::string::npos;
}

struct DtAppend_t
{
	DtBlock_t* base = nullptr;
	std::vector<std::string> names;
	std::vector<int> types;
	std::vector<std::vector<std::string>> rows;
	int keyCol = -1;
	std::unordered_map<std::string, std::string> keyOwner;
	int appended = 0;
};

static bool Dt_InitAppend(DtAppend_t& w, DtBlock_t* pBase)
{
	const DtHeader_t& h = pBase->header;
	w.base = pBase;
	for (int c = 0; c < h.columnCount; ++c)
	{
		w.names.push_back(h.columns[c].name ? h.columns[c].name : "");
		w.types.push_back(h.columns[c].type);
		if (w.keyCol < 0 && h.columns[c].type == DTCOL_STRING)
			w.keyCol = c;
	}
	if (w.keyCol < 0)
		return false;
	for (int r = 0; r < h.rowCount; ++r)
	{
		std::vector<std::string> row(static_cast<size_t>(h.columnCount));
		for (int c = 0; c < h.columnCount; ++c)
			row[c] = Dt_CellText(h, r, c);
		std::string key = row[w.keyCol];
		for (char& ch : key)
			ch = static_cast<char>(tolower(static_cast<unsigned char>(ch)));
		w.keyOwner.emplace(key, std::string());
		w.rows.push_back(std::move(row));
	}
	return true;
}

static int Dt_AppendFile(DtAppend_t& w, const std::string& modId, const std::string& csvPath, const std::string& assetPath)
{
	std::vector<std::string> lines;
	if (!Dt_ReadLines(csvPath, lines) || lines.empty())
	{
		DT_LOG("[DT-DISK] mod '%s' appends to '%s' but %s is missing or empty\n", modId.c_str(), assetPath.c_str(), csvPath.c_str());
		return 0;
	}
	const std::vector<std::string> header = Dt_SplitLine(lines[0].c_str());
	const int nModCols = static_cast<int>(header.size());
	if (nModCols <= 0 || nModCols > kMaxColumns)
		return 0;
	std::vector<int> colMap(static_cast<size_t>(nModCols), -1);
	std::unordered_set<int> seen;
	bool bKey = false;
	for (int i = 0; i < nModCols; ++i)
	{
		const std::string name = Dt_Trimmed(header[i]);
		for (int c = 0; c < static_cast<int>(w.names.size()); ++c)
			if (!_stricmp(w.names[c].c_str(), name.c_str()))
			{
				colMap[i] = c;
				break;
			}
		if (colMap[i] < 0 || !seen.insert(colMap[i]).second)
		{
			DT_LOG("[DT-DISK] mod '%s' append %s: column '%s' unknown or repeated in %s\n", modId.c_str(), csvPath.c_str(), name.c_str(), assetPath.c_str());
			return 0;
		}
		bKey |= colMap[i] == w.keyCol;
	}
	if (!bKey)
	{
		DT_LOG("[DT-DISK] mod '%s' append %s: key column '%s' missing\n", modId.c_str(), csvPath.c_str(), w.names[w.keyCol].c_str());
		return 0;
	}
	size_t nFirst = 1, nLast = lines.size();
	for (int nPass = 0; nPass < 2 && nLast > nFirst; ++nPass)
	{
		const size_t idx = nPass == 0 ? nFirst : nLast - 1;
		std::vector<std::string> cells = Dt_SplitLine(lines[idx].c_str());
		if (!Dt_IsTypeLine(cells, nModCols, false))
			continue;
		for (int i = 0; i < nModCols; ++i)
		{
			Dt_TrimQuotes(cells[i]);
			if (Dt_ParseType(cells[i].c_str(), false) != w.types[colMap[i]])
			{
				DT_LOG("[DT-DISK] mod '%s' append %s: column '%s' type differs from %s\n", modId.c_str(), csvPath.c_str(), w.names[colMap[i]].c_str(), assetPath.c_str());
				return 0;
			}
		}
		if (nPass == 0)
			++nFirst;
		else
			--nLast;
	}
	int nTaken = 0;
	for (size_t l = nFirst; l < nLast; ++l)
	{
		const std::vector<std::string> cells = Dt_SplitLine(lines[l].c_str());
		if (static_cast<int>(cells.size()) != nModCols)
			continue;
		std::vector<std::string> row(w.names.size());
		for (int i = 0; i < nModCols; ++i)
			row[colMap[i]] = cells[i];
		const std::string key = Dt_Trimmed(row[w.keyCol]);
		if (!Dt_IsModRowKey(key))
		{
			DT_LOG("[DT-DISK] mod '%s' append %s: key '%s' must be <namespace>__<name> (a-z 0-9 _); row refused\n", modId.c_str(), csvPath.c_str(), key.c_str());
			continue;
		}
		if (w.keyOwner.count(key))
		{
			DT_LOG("[DT-DISK] mod '%s' append %s: key '%s' already in %s; row refused\n", modId.c_str(), csvPath.c_str(), key.c_str(), assetPath.c_str());
			continue;
		}
		if (nTaken >= kMaxAppendRows || w.rows.size() >= static_cast<size_t>(kMaxRows))
			break;
		w.keyOwner.emplace(key, modId);
		w.rows.push_back(std::move(row));
		++nTaken;
	}
	return nTaken;
}

static int Dt_ApplyAppends(DtMap_t& next)
{
	struct Pending_t { std::string modId, stem, csvPath; };
	std::vector<Pending_t> pending;
	for (const S30Mod_t* pMod : S30Mods_Resolved())
	{
		if (!pMod->enabled)
			continue;
		if (pMod->datatableAppends.empty())
			continue;
		if (!pMod->realmBoth)
		{
			DT_LOG("[DT-DISK] mod '%s' appends table rows but is not realm \"both\"; appends ignored\n", pMod->id.c_str());
			continue;
		}
		for (const std::string& stem : pMod->datatableAppends)
		{
			std::string csv = S30Mods_InstallRoot() + pMod->basePath + "datatable_append\\" + stem + ".csv";
			for (char& c : csv)
				if (c == '/')
					c = '\\';
			pending.push_back({ pMod->id, stem, csv });
		}
	}
	// Id order, so the client and the dedi build the same row order.
	std::stable_sort(pending.begin(), pending.end(), [](const Pending_t& a, const Pending_t& b) { return _stricmp(a.modId.c_str(), b.modId.c_str()) < 0; });

	std::unordered_map<uint64_t, DtAppend_t> work;
	std::vector<uint64_t> order;
	for (const Pending_t& p : pending)
	{
		const std::string assetPath = "datatable/" + p.stem + ".rpak";
		const uint64_t guid = S30DatatableDisk_HashName(assetPath.c_str());
		auto it = work.find(guid);
		if (it == work.end())
		{
			const auto base = next.find(guid);
			if (base == next.end())
			{
				DT_LOG("[DT-DISK] mod '%s' appends to '%s', which has no table under platform/datatable; ignored\n", p.modId.c_str(), assetPath.c_str());
				continue;
			}
			DtAppend_t w;
			if (!Dt_InitAppend(w, base->second))
			{
				DT_LOG("[DT-DISK] '%s' has no string key column; mod appends ignored\n", assetPath.c_str());
				continue;
			}
			it = work.emplace(guid, std::move(w)).first;
			order.push_back(guid);
		}
		const int nTaken = Dt_AppendFile(it->second, p.modId, p.csvPath, assetPath);
		it->second.appended += nTaken;
		DT_LOG("[DT-DISK] append %s <- mod '%s': %d row(s)\n", assetPath.c_str(), p.modId.c_str(), nTaken);
	}
	int nTables = 0;
	for (const uint64_t guid : order)
	{
		DtAppend_t& w = work[guid];
		if (!w.appended)
			continue;
		DtBlock_t* const pMerged = Dt_BuildBlock(w.names, w.types, w.rows, w.base->assetPath, w.base->assetPath);
		if (!pMerged)
			continue;
		pMerged->origin = w.base->origin + " + mods";
		next[guid] = pMerged;
		Dt_FreeBlock(w.base);
		++nTables;
	}
	return nTables;
}

//-----------------------------------------------------------------------------
// Mod tables and mod rows depend on which mods are on. Each set of enabled mods
// gets its own map, built on first use and kept for the run: a script VM holds
// pointers into the map it read its tables from.
//-----------------------------------------------------------------------------
static SRWLOCK s_setsLock = SRWLOCK_INIT;
static std::unordered_map<std::string, DtMap_t*> s_sets;

static std::string Dt_ModSetKey(void)
{
	std::string key;
	for (const S30Mod_t* pMod : S30Mods_Resolved())
		if (pMod->enabled)
			key += pMod->id + ",";
	return key;
}

static DtMap_t* Dt_BuildMap(void)
{
	// The load budget counts one map.
	s_nLiveBytes = 0;
	s_nLiveBlocks = 0;
	DtMap_t* const pNext = new DtMap_t();
	const int nPlatform = Dt_ScanRoot(*pNext, s_platformRoot, "platform");
	const int nMods = Dt_MergeMods(*pNext);
	const int nAppended = Dt_ApplyAppends(*pNext);
	S30LogFile("[DT-DISK] %d table(s) from platform\\datatable, %d from mods, %d with mod rows (%zu bytes)\n", nPlatform, nMods, nAppended, s_nLiveBytes);
	return pNext;
}

void S30DatatableDisk_OnModSetChanged(void)
{
	if (!s_pTables || s_platformRoot.empty())
		return;
	const std::string key = Dt_ModSetKey();
	AcquireSRWLockExclusive(&s_setsLock);
	auto it = s_sets.find(key);
	if (it == s_sets.end())
		it = s_sets.emplace(key, Dt_BuildMap()).first;
	s_pTables = it->second;
	ReleaseSRWLockExclusive(&s_setsLock);
}

//-----------------------------------------------------------------------------
// Asset lookup
//-----------------------------------------------------------------------------
static void* h_FindAsset(uint64_t guid, uint32_t* pPakId)
{
	const DtMap_t* const pTables = s_pTables;
	const auto it = pTables->find(guid);
	if (it == pTables->end())
	{
		for (const S30DiskAssetResolve_t pfnResolve : s_preResolvers)
		{
			if (void* const served = pfnResolve(guid))
			{
				if (pPakId)
					*pPakId = 0xFFFFFFFFu;
				return served;
			}
		}
		if (void* const packed = v_FindAsset(guid, pPakId))
			return packed;
		for (const S30DiskAssetResolve_t pfnResolve : s_resolvers)
		{
			if (void* const served = pfnResolve(guid))
			{
				if (pPakId)
					*pPakId = 0xFFFFFFFFu;
				return served;
			}
		}
		return nullptr;
	}
	if (pPakId)
		*pPakId = 0xFFFFFFFFu;
	if (InterlockedIncrement(&s_nHits) <= 64)
		S30LogFile("[DT-DISK] %s served from %s\n", it->second->assetPath.c_str(), it->second->origin.c_str());
	return &it->second->header;
}

static void Cmd_DatatableList(int, const char* const*)
{
	if (!s_pTables)
	{
		S30Log("[DT-DISK] off\n");
		return;
	}
	for (const auto& pair : *s_pTables)
		S30Log("[DT-DISK] %s rows=%d cols=%d from %s\n", pair.second->assetPath.c_str(), pair.second->header.rowCount,
			pair.second->header.columnCount, pair.second->origin.c_str());
	S30Log("[DT-DISK] %zu table(s), %zu bytes\n", s_pTables->size(), s_nLiveBytes);
}

bool S30DatatableDisk_Install(void)
{
	S30Commands_Register("datatable_disk_list", "datatable_disk_list -- disk datatables served over the paks", Cmd_DatatableList);
	int nMatches = 0;
	const uint8_t* const pPick = S30Pattern_FindUnique(s_pszPatternHashPick, &nMatches);
	if (pPick)
	{
		int32_t nA = 0, nU = 0;
		memcpy(&nA, pPick + kHashAlignedLea + 3, sizeof(nA));
		memcpy(&nU, pPick + kHashUnalignedLea + 3, sizeof(nU));
		v_HashAligned = reinterpret_cast<HashName_t>(const_cast<uint8_t*>(pPick) + kHashAlignedLea + 7 + nA);
		v_HashUnaligned = reinterpret_cast<HashName_t>(const_cast<uint8_t*>(pPick) + kHashUnalignedLea + 7 + nU);
	}
	v_FindAsset = reinterpret_cast<FindAsset_t>(S30Pattern_FindUnique(s_pszPatternFindAsset, &nMatches));
	if (!v_FindAsset || !v_HashAligned)
	{
		S30Log("[DT-DISK] asset lookup or name hash unresolved -- disk assets come from the paks\n");
		return false;
	}
	DtMap_t* pNext = nullptr;
	if (strstr(GetCommandLineA(), "-s30_nodatatables"))
	{
		S30Log("[DT-DISK] -s30_nodatatables: datatables come from the paks\n");
		pNext = new DtMap_t();
	}
	else
	{
		s_platformRoot = S30Mods_InstallRoot() + "platform\\datatable\\";
		pNext = Dt_BuildMap();
		s_sets.emplace(Dt_ModSetKey(), pNext);
	}
	s_pTables = pNext;
	if (s_pTables->empty() && s_resolvers.empty() && s_preResolvers.empty())
		return true;
	DetourTransactionBegin();
	DetourUpdateThread(GetCurrentThread());
	DetourAttach(&reinterpret_cast<PVOID&>(v_FindAsset), h_FindAsset);
	const LONG nError = DetourTransactionCommit();
	(nError == NO_ERROR ? S30LogFile : S30Log)("[DT-DISK] disk datatables over the paks %s\n", nError == NO_ERROR ? "armed" : "-- hook FAILED");
	return nError == NO_ERROR;
}
