//=============================================================================//
//
// Purpose: enabled mods' playlist patches, merged into a copy of the local playlist patch.
//
//=============================================================================//
#include <windows.h>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>
#include "mods_playlists.h"
#include "mods.h"
#include "s30_log.h"

static const size_t kMaxPatchBytes = 8 * 1024 * 1024;
static const size_t kMaxModPatchBytes = 1024 * 1024;
static const size_t kNameMax = 31;
static const int kMaxDepth = 16;
static const int kMaxEntriesPerMod = 256;

struct PlNode_t
{
	std::string key;
	std::string value;
	std::vector<PlNode_t> children;
	bool bBlock = false;
	size_t nBegin = 0; // first char of the key token
	size_t nEnd = 0;   // one past the value token or the closing brace
	size_t nClose = 0; // the closing brace (blocks)
};

struct PlLexer_t
{
	const std::string& text;
	size_t p;

	void Skip()
	{
		for (;;)
		{
			while (p < text.size() && strchr(" \t\r\n", text[p]))
				++p;
			if (p + 1 < text.size() && text[p] == '/' && text[p + 1] == '/')
			{
				while (p < text.size() && text[p] != '\n')
					++p;
				continue;
			}
			return;
		}
	}

	// 0 end, 1 token, 2 '{', 3 '}', -1 error
	int Next(std::string& tok, size_t& nStart, size_t& nAfter)
	{
		Skip();
		nStart = p;
		if (p >= text.size())
			return 0;
		if (text[p] == '{' || text[p] == '}')
		{
			nAfter = p + 1;
			return text[p++] == '{' ? 2 : 3;
		}
		tok.clear();
		if (text[p] == '"')
		{
			++p;
			while (p < text.size() && text[p] != '"')
				tok.push_back(text[p++]);
			if (p >= text.size())
				return -1;
			nAfter = ++p;
			return 1;
		}
		while (p < text.size() && !strchr(" \t\r\n{}\"", text[p]))
			tok.push_back(text[p++]);
		nAfter = p;
		return 1;
	}
};

static bool Pl_ParseBlock(PlLexer_t& lex, PlNode_t& parent, int nDepth)
{
	if (nDepth > kMaxDepth)
		return false;
	for (;;)
	{
		PlNode_t node;
		size_t nStart = 0, nAfter = 0;
		const int t = lex.Next(node.key, nStart, nAfter);
		if (t == 3)
		{
			parent.nClose = nStart;
			parent.nEnd = nAfter;
			return nDepth > 0;
		}
		if (t == 0)
			return nDepth == 0;
		if (t != 1)
			return false;
		node.nBegin = nStart;
		const int t2 = lex.Next(node.value, nStart, nAfter);
		if (t2 == 2)
		{
			node.bBlock = true;
			node.value.clear();
			if (!Pl_ParseBlock(lex, node, nDepth + 1))
				return false;
		}
		else if (t2 == 1)
			node.nEnd = nAfter;
		else
			return false;
		parent.children.push_back(std::move(node));
	}
}

static bool Pl_Parse(const std::string& text, PlNode_t& root)
{
	PlLexer_t lex{ text, text.compare(0, 3, "\xEF\xBB\xBF") == 0 ? size_t(3) : size_t(0) };
	return Pl_ParseBlock(lex, root, 0);
}

static const PlNode_t* Pl_Find(const PlNode_t& node, const char* pszKey)
{
	for (const PlNode_t& child : node.children)
		if (!_stricmp(child.key.c_str(), pszKey))
			return &child;
	return nullptr;
}

static std::string Pl_ForMod(const PlNode_t& entry)
{
	if (const PlNode_t* pDirect = Pl_Find(entry, "for_mod"))
		if (!pDirect->bBlock && !pDirect->value.empty())
			return pDirect->value;
	if (const PlNode_t* pVars = Pl_Find(entry, "vars"))
		if (const PlNode_t* pFor = Pl_Find(*pVars, "for_mod"))
			if (!pFor->bBlock)
				return pFor->value;
	return std::string();
}

static bool Pl_ReadFile(const std::string& path, std::string& out, size_t nCap)
{
	out.clear();
	const HANDLE h = CreateFileA(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
		FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
	if (h == INVALID_HANDLE_VALUE)
		return false;
	LARGE_INTEGER size;
	BY_HANDLE_FILE_INFORMATION info;
	const bool bOk = GetFileSizeEx(h, &size) && size.QuadPart > 0 && static_cast<unsigned long long>(size.QuadPart) <= nCap
		&& GetFileInformationByHandle(h, &info) && !(info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT);
	DWORD nRead = 0;
	if (bOk)
	{
		out.resize(static_cast<size_t>(size.QuadPart));
		if (!ReadFile(h, &out[0], static_cast<DWORD>(out.size()), &nRead, nullptr) || nRead != out.size())
			out.clear();
	}
	CloseHandle(h);
	return !out.empty();
}

static std::string Pl_PatchName(void)
{
	std::string name = "playlists_r5_patch.txt";
	const char* const pszCmd = GetCommandLineA();
	if (const char* pArg = pszCmd ? strstr(pszCmd, "-playlistPatchFile") : nullptr)
	{
		pArg += strlen("-playlistPatchFile");
		while (*pArg == ' ' || *pArg == '"')
			++pArg;
		size_t n = 0;
		while (pArg[n] && pArg[n] != '"' && pArg[n] != ' ' && n < 63)
			++n;
		if (n)
			name.assign(pArg, n);
	}
	return name;
}

// One mod's accepted entries of one section, as raw text spans of its file.
static void Pl_CollectSection(const S30Mod_t& mod, const std::string& modText, const PlNode_t& modRoot,
	const PlNode_t* pBaseSection, const char* pszSection, std::vector<std::string>& accepted,
	std::vector<std::string>& takenNames)
{
	const PlNode_t* const pModSection = Pl_Find(modRoot, pszSection);
	if (!pModSection || !pModSection->bBlock)
		return;
	int nEntries = 0;
	for (const PlNode_t& entry : pModSection->children)
	{
		if (!entry.bBlock)
			continue;
		if (++nEntries > kMaxEntriesPerMod)
		{
			S30Log("[MOD-PLAYLIST] '%s': more than %d %s entries; rest skipped\n", mod.id.c_str(), kMaxEntriesPerMod, pszSection);
			break;
		}
		const char* const pszName = entry.key.c_str();
		if (entry.key.size() > kNameMax || entry.key.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_") != std::string::npos)
		{
			S30Log("[MOD-PLAYLIST] '%s': %s entry '%s' is not a name of at most %zu letters, digits or '_' -- skipping\n", mod.id.c_str(), pszSection, pszName, kNameMax);
			continue;
		}
		const std::string forMod = Pl_ForMod(entry);
		if (forMod != mod.id)
		{
			S30Log("[MOD-PLAYLIST] '%s': %s entry '%s' has for_mod '%s', must be '%s' -- skipping\n", mod.id.c_str(), pszSection, pszName,
				forMod.c_str(), mod.id.c_str());
			continue;
		}
		bool bTaken = false;
		if (pBaseSection)
			bTaken = Pl_Find(*pBaseSection, pszName) != nullptr;
		for (const std::string& name : takenNames)
			bTaken |= !_stricmp(name.c_str(), pszName);
		if (bTaken)
		{
			S30Log("[MOD-PLAYLIST] '%s': %s entry '%s' is already defined by the game or another mod -- skipping\n", mod.id.c_str(), pszSection, pszName);
			continue;
		}
		if (const PlNode_t* pVars = Pl_Find(entry, "vars"))
		{
			if (const PlNode_t* pTeams = Pl_Find(*pVars, "max_teams"))
			{
				const unsigned long nTeams = strtoul(pTeams->value.c_str(), nullptr, 10);
				if (pTeams->bBlock || nTeams < 1 || nTeams > 255)
				{
					S30Log("[MOD-PLAYLIST] '%s': '%s' max_teams '%s' out of range -- skipping\n", mod.id.c_str(), pszName, pTeams->value.c_str());
					continue;
				}
			}
		}
		accepted.push_back(modText.substr(entry.nBegin, entry.nEnd - entry.nBegin));
		takenNames.push_back(entry.key);
	}
}

static std::string Pl_BuildMerged(void)
{
	std::vector<const S30Mod_t*> contributors;
	for (const S30Mod_t* pMod : S30Mods_Resolved())
	{
		if (!pMod->enabled)
			continue;
		const std::string patch = S30Mods_InstallRoot() + pMod->basePath + "playlists_r5_patch.txt";
		if (GetFileAttributesA(patch.c_str()) != INVALID_FILE_ATTRIBUTES)
			contributors.push_back(pMod);
	}
	if (contributors.empty())
		return std::string();

	const std::string basePath = S30Mods_InstallRoot() + "platform\\" + Pl_PatchName();
	std::string base;
	PlNode_t baseRoot;
	if (!Pl_ReadFile(basePath, base, kMaxPatchBytes) || !Pl_Parse(base, baseRoot) || baseRoot.children.empty() || !baseRoot.children[0].bBlock)
	{
		S30Log("[MOD-PLAYLIST] %s missing or malformed; mod playlist patches not merged\n", basePath.c_str());
		return std::string();
	}
	const PlNode_t& baseTop = baseRoot.children[0];
	const PlNode_t* const pBasePlaylists = Pl_Find(baseTop, "Playlists");
	const PlNode_t* const pBaseGamemodes = Pl_Find(baseTop, "Gamemodes");

	std::vector<std::string> playlists, gamemodes, takenPlaylists, takenGamemodes;
	for (const S30Mod_t* pMod : contributors)
	{
		std::string text;
		PlNode_t root;
		if (!Pl_ReadFile(S30Mods_InstallRoot() + pMod->basePath + "playlists_r5_patch.txt", text, kMaxModPatchBytes)
			|| !Pl_Parse(text, root) || root.children.empty() || !root.children[0].bBlock)
		{
			S30Log("[MOD-PLAYLIST] '%s': playlists_r5_patch.txt unreadable, over 1 MiB or malformed -- skipped\n", pMod->id.c_str());
			continue;
		}
		const PlNode_t& top = root.children[0];
		for (const PlNode_t& section : top.children)
			if (_stricmp(section.key.c_str(), "Playlists") && _stricmp(section.key.c_str(), "Gamemodes"))
				S30Log("[MOD-PLAYLIST] '%s': patch section '%s' is not allowed -- dropped\n", pMod->id.c_str(), section.key.c_str());
		const size_t nBefore = playlists.size() + gamemodes.size();
		if (pBasePlaylists)
			Pl_CollectSection(*pMod, text, top, pBasePlaylists, "Playlists", playlists, takenPlaylists);
		if (pBaseGamemodes)
			Pl_CollectSection(*pMod, text, top, pBaseGamemodes, "Gamemodes", gamemodes, takenGamemodes);
		S30Log("[MOD-PLAYLIST] merged %zu entr(ies) from mod '%s'\n", playlists.size() + gamemodes.size() - nBefore, pMod->id.c_str());
	}
	if (playlists.empty() && gamemodes.empty())
		return std::string();

	// Splice from the end so earlier offsets stay valid.
	struct Insert_t { size_t pos; std::string text; };
	std::vector<Insert_t> inserts;
	auto joined = [](const std::vector<std::string>& entries)
	{
		std::string s = "\n";
		for (const std::string& e : entries)
			s += "\t\t" + e + "\n";
		return s;
	};
	if (!playlists.empty())
		inserts.push_back({ pBasePlaylists->nClose, joined(playlists) });
	if (!gamemodes.empty())
		inserts.push_back({ pBaseGamemodes->nClose, joined(gamemodes) });
	if (inserts.size() == 2 && inserts[0].pos < inserts[1].pos)
		std::swap(inserts[0], inserts[1]);
	for (const Insert_t& ins : inserts)
		base.insert(ins.pos, ins.text);

	char szTemp[MAX_PATH];
	const DWORD nDir = GetTempPathA(MAX_PATH, szTemp);
	if (!nDir || nDir >= MAX_PATH - 64)
		return std::string();
	std::string path;
	HANDLE h = INVALID_HANDLE_VALUE;
	for (unsigned long long nTry = 0; nTry < 8 && h == INVALID_HANDLE_VALUE; ++nTry)
	{
		path = std::string(szTemp) + "sdk_playlists_patch_" + std::to_string(GetCurrentProcessId()) + "_" + std::to_string(GetTickCount64() + nTry) + ".txt";
		h = CreateFileA(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_TEMPORARY, nullptr);
	}
	if (h == INVALID_HANDLE_VALUE)
		return std::string();
	DWORD nWritten = 0;
	const BOOL bOk = WriteFile(h, base.data(), static_cast<DWORD>(base.size()), &nWritten, nullptr);
	CloseHandle(h);
	if (!bOk || nWritten != base.size())
		return std::string();
	for (char& c : path)
		if (c == '\\')
			c = '/';
	S30Log("[MOD-PLAYLIST] %zu playlist(s) and %zu gamemode(s) from mods merged into the local patch\n", playlists.size(), gamemodes.size());
	return path;
}

const std::string& S30ModPlaylists_MergedPath(void)
{
	static INIT_ONCE s_once = INIT_ONCE_STATIC_INIT;
	static std::string s_path;
	InitOnceExecuteOnce(&s_once, [](PINIT_ONCE, PVOID, PVOID*) -> BOOL
	{
		s_path = Pl_BuildMerged();
		return TRUE;
	}, nullptr, nullptr);
	return s_path;
}

std::string S30ModPlaylists_Map(const char* pszPath)
{
	if (!pszPath)
		return std::string();
	static const std::string s_name = Pl_PatchName();
	const char* pszLeaf = pszPath;
	if (!_strnicmp(pszLeaf, "platform/", 9) || !_strnicmp(pszLeaf, "platform\\", 9))
		pszLeaf += 9;
	if (_stricmp(pszLeaf, s_name.c_str()))
		return std::string();
	return S30ModPlaylists_MergedPath();
}
