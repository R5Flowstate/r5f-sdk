//=============================================================================//
//
// Purpose: the CLIENT and UI scripts from platform/scripts/vscripts on disk.
//
// S30.1 compiles each script from "scripts/vscripts/<name><.client|.ui|.server>"
// (0xF591E0) and reads the lists from "scripts/vscripts/scripts.rson<suffix>"
// (0xC0A687). Scripts go through the filesystem's ReadFile (vtable +0x78, 0x4AA9D0:
// this, path, path id, buffer); a list goes through the rson loader 0x4B4770, which
// looks the full path's GUID up in the paks and, when no pak has it, opens the path
// minus its VM suffix from disk and parses it as text. ReadFile serves a path from the loaded paks
// first (script_client.rpak / script_ui.rpak, which the client cannot start
// without) and only then from disk, so a loose copy under the same name is never
// read, and past the paks ReadFile refuses any ".nut"/".gnut" path outright
// (patched out here). Here a script path is handed to ReadFile as the path of the
// file on disk, which no pak serves: the platform folder first, then an enabled
// mod's scripts/vscripts. A list path becomes scripts_s30.rson (the folder also
// holds the dedi's scripts.rson) with each enabled mod's list spliced in; its GUID
// is in no pak, so the loader parses the file and resolves the conditions per VM
// (0xC09D10). A script no folder has still comes from the pak.
// Off with -s30_rpakscripts, or when the folder has no scripts.rson.
//
//=============================================================================//
#include <windows.h>
#include <cstdint>
#include <cstring>
#include <string>
#include <unordered_map>
#include "thirdparty/detours/include/detours.h"
#include "scripts_disk.h"
#include "mods.h"
#include "devmode.h"
#include "s30_log.h"
#include "s30_pattern.h"
#include "mods_scriptwraps.h"
#include "weaponkv_disk.h"
#include "res_disk.h"
#include "pluginsystem/pluginhost.h"
#include "pluginsystem/mod_script_consts.h"

static const char* const s_pszPatternReadFile =
	"48 89 6C 24 20 56 57 41 57 48 81 EC 40 01 00 00 49 8B F0 48 8B FA 4C 8B F9 48 8B D6 48 8B CF 4D 8B C1 49 8B E9 E8";
// ReadFile 0x4AAAE0: lea rdx, ".nut" / strstr / test / jne refuse; the same for ".gnut".
static const char* const s_pszPatternScriptRefusal =
	"48 8D 15 ?? ?? ?? ?? 48 8B CF E8 ?? ?? ?? ?? 48 85 C0 0F 85 ?? ?? ?? ?? 48 8D 15 ?? ?? ?? ?? 48 8B CF E8 ?? ?? ?? ?? 48 85 C0 0F 85";
static const int kRefusalNutJne = 0x12;
static const int kRefusalGnutJne = 0x2A;
static const int kRefusalSize = 0x30;
// rson loader 0x4B4770: push rbx/rsi/rdi/r12, sub rsp 148h, mov rsi, rcx, the path hash pick.
static const char* const s_pszPatternLoadRson =
	"40 53 56 57 41 54 48 81 EC 48 01 00 00 48 8B F1 48 8D 05 ?? ?? ?? ?? F6 C2 03 48 8D 0D ?? ?? ?? ?? 4C 8B E2";
static const char* const s_pszVmSuffixes[] = { ".client", ".ui", ".server" };

typedef bool (*ReadFile_t)(void* pThis, const char* pszPath, const char* pszPathId, void* pBuffer);
static ReadFile_t v_ReadFile = nullptr;
// (out, path, ...): true when the rson was found and parsed.
typedef bool (*LoadRson_t)(void* pOut, const char* pszPath, void* a3, void* a4, void* a5, void* a6);
static LoadRson_t v_LoadRson = nullptr;
static std::string s_root; // <game>/platform/scripts/vscripts/ (backslashes, trailing one)
static bool s_bScripts = false;

static bool ScriptsDisk_IsList(const char* pszPath)
{
	static const char kList[] = "scripts/vscripts/scripts.rson";
	const size_t nList = sizeof(kList) - 1;
	if (_strnicmp(pszPath, kList, nList) && _strnicmp(pszPath, "scripts\\vscripts\\scripts.rson", nList))
		return false;
	const char* const pszSuffix = pszPath + nList;
	if (!*pszSuffix)
		return true;
	for (const char* pszVm : s_pszVmSuffixes)
		if (!_stricmp(pszSuffix, pszVm))
			return true;
	return false;
}

// A folder shared with the dedi keeps the dedi's list in scripts.rson and the
// S30 CLIENT/UI list in scripts_s30.rson. The S30 rson loader drops a .client/.ui
// suffix from the path it is given, so the S30 list cannot use those names.
static std::string ScriptsDisk_ListFile(void)
{
	const std::string s30List = s_root + "scripts_s30.rson";
	if (GetFileAttributesA(s30List.c_str()) != INVALID_FILE_ATTRIBUTES)
		return s30List;
	return s_root + "scripts.rson";
}

// "scripts/vscripts/<rel><suffix>" -> the merged file on disk, or "".
static std::string ScriptsDisk_Map(const char* pszPath)
{
	if (ScriptsDisk_IsList(pszPath))
		return ScriptsDisk_ListFile();
	static const char kPrefix[] = "scripts/vscripts/";
	const size_t nPrefix = sizeof(kPrefix) - 1;
	if (_strnicmp(pszPath, kPrefix, nPrefix) && _strnicmp(pszPath, "scripts\\vscripts\\", nPrefix))
		return std::string();
	std::string rel(pszPath + nPrefix);
	for (char& c : rel)
		if (c == '/')
			c = '\\';
	for (const char* pszSuffix : s_pszVmSuffixes)
	{
		const size_t n = strlen(pszSuffix);
		if (rel.size() > n && !_stricmp(rel.c_str() + rel.size() - n, pszSuffix))
		{
			rel.resize(rel.size() - n);
			break;
		}
	}
	if (rel.empty() || rel[0] == '\\' || rel.find("..") != std::string::npos || rel.find(':') != std::string::npos)
		return std::string();
	std::string disk = s_root + rel;
	DWORD nAttributes = GetFileAttributesA(disk.c_str());
	if (nAttributes != INVALID_FILE_ATTRIBUTES && !(nAttributes & FILE_ATTRIBUTE_DIRECTORY))
		return disk;
	// The base wins; a mod serves only scripts the base lacks (its own, namespaced).
	for (const S30Mod_t* pMod : S30Mods_Resolved())
	{
		if (!pMod->enabled)
			continue;
		disk = S30Mods_InstallRoot() + pMod->basePath + "scripts\\vscripts\\" + rel;
		for (char& c : disk)
			if (c == '/')
				c = '\\';
		nAttributes = GetFileAttributesA(disk.c_str());
		if (nAttributes != INVALID_FILE_ATTRIBUTES && !(nAttributes & FILE_ATTRIBUTE_DIRECTORY))
			return disk;
	}
	return std::string();
}

//-----------------------------------------------------------------------------
// Mod compile lists, spliced into the S30 list
//-----------------------------------------------------------------------------
static const size_t kSpliceCap = 4 * 1024 * 1024;
static const size_t kScriptNameCap = 128;
static const int kMaxScriptFiles = 1024;
static SRWLOCK s_listLock = SRWLOCK_INIT;
static std::string s_splicedList;
static unsigned s_nListEpoch = ~0u;
static LONG s_nListReload = -1;
static volatile LONG s_nTempSeq = 0;

static bool ScriptsDisk_ReadText(const std::string& path, std::string& out, size_t nCap)
{
	out.clear();
	HANDLE h = CreateFileA(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
	if (h == INVALID_HANDLE_VALUE)
		return false;
	LARGE_INTEGER size;
	if (!GetFileSizeEx(h, &size) || size.QuadPart < 0 || static_cast<unsigned long long>(size.QuadPart) > nCap)
	{
		CloseHandle(h);
		return false;
	}
	out.resize(static_cast<size_t>(size.QuadPart));
	DWORD nRead = 0;
	const BOOL bOk = out.empty() || ReadFile(h, &out[0], static_cast<DWORD>(out.size()), &nRead, nullptr);
	CloseHandle(h);
	if (!bOk || nRead != out.size())
		return false;
	if (out.size() >= 3 && !memcmp(out.data(), "\xEF\xBB\xBF", 3))
		out.erase(0, 3);
	while (!out.empty() && out.back() == '\0')
		out.pop_back();
	return true;
}

// A mod's list checked as text: When uses only the known context names and
// operators, and every script is a short safe relative path.
static bool ScriptsDisk_ModListIsSafe(const std::string& text)
{
	static const char* const kNames[] = { "SERVER", "CLIENT", "UI", "SP", "MP", "DEV" };
	const char* p = text.c_str();
	const char* const end = p + text.size();
	int nScripts = 0;
	while (p < end)
	{
		if (p + 1 < end && p[0] == '/' && p[1] == '/')
		{
			while (p < end && *p != '\n')
				++p;
			continue;
		}
		if (end - p >= 4 && !_strnicmp(p, "When", 4))
		{
			p += 4;
			while (p < end && *p != '"' && *p != '\n')
				++p;
			if (p >= end || *p != '"')
				return false;
			const char* const e = ++p;
			while (p < end && *p != '"' && *p != '\n')
				++p;
			if (p >= end || *p != '"' || p - e > 256)
				return false;
			for (const char* q = e; q < p;)
			{
				if (isalpha(static_cast<unsigned char>(*q)) || *q == '_')
				{
					const char* const w = q;
					while (q < p && (isalnum(static_cast<unsigned char>(*q)) || *q == '_'))
						++q;
					bool bKnown = false;
					for (const char* n : kNames)
						bKnown |= strlen(n) == static_cast<size_t>(q - w) && !strncmp(n, w, q - w);
					if (!bKnown)
						return false;
					continue;
				}
				if (!strchr(" \t!&|()", *q))
					return false;
				++q;
			}
			++p;
			continue;
		}
		if (end - p >= 7 && !_strnicmp(p, "Scripts", 7))
		{
			p += 7;
			while (p < end && *p != '[')
				++p;
			if (p >= end)
				return false;
			++p;
			for (;;)
			{
				while (p < end && (isspace(static_cast<unsigned char>(*p)) || *p == ','))
					++p;
				if (p >= end)
					return false;
				if (*p == ']')
				{
					++p;
					break;
				}
				if (p + 1 < end && p[0] == '/' && p[1] == '/')
				{
					while (p < end && *p != '\n')
						++p;
					continue;
				}
				const char* const s = p;
				while (p < end && !isspace(static_cast<unsigned char>(*p)) && *p != ',' && *p != ']')
					++p;
				const std::string name(s, p);
				if (name.empty() || name.size() > kScriptNameCap || ++nScripts > kMaxScriptFiles
					|| !S30Mods_IsSafeRelativePath(name.c_str()) || name.find_first_of("\"{}[]") != std::string::npos)
					return false;
			}
			continue;
		}
		++p;
	}
	return true;
}

// The S30 list is one braced object; mod lists are the brace-less S21 form.
static std::string ScriptsDisk_StripBraces(const std::string& text)
{
	const size_t nFirst = text.find_first_not_of(" \t\r\n");
	const size_t nLast = text.find_last_not_of(" \t\r\n");
	if (nFirst == std::string::npos || text[nFirst] != '{' || text[nLast] != '}')
		return text;
	return text.substr(nFirst + 1, nLast - nFirst - 1);
}

static std::string ScriptsDisk_BuildModList(void)
{
	std::string base;
	if (!ScriptsDisk_ReadText(ScriptsDisk_ListFile(), base, kSpliceCap))
		return std::string();
	std::string mods;
	int nSpliced = 0;
	for (const S30Mod_t* pMod : S30Mods_Resolved())
	{
		if (!pMod->enabled)
			continue;
		if (!pMod->hasScripts)
			continue;
		std::string text;
		if (!ScriptsDisk_ReadText(S30Mods_InstallRoot() + pMod->basePath + "scripts\\vscripts\\scripts.rson", text, kSpliceCap))
		{
			S30Log("[MOD-SCRIPT] '%s' compile list unreadable or over 4 MiB -- its scripts are skipped\n", pMod->id.c_str());
			continue;
		}
		if (text.find_first_not_of(" \t\r\n") == std::string::npos)
			continue;
		if (!ScriptsDisk_ModListIsSafe(text))
		{
			S30Log("[MOD-SCRIPT] '%s' compile list failed When/path checks -- its scripts are skipped\n", pMod->id.c_str());
			continue;
		}
		if (base.size() + mods.size() + text.size() + 2 > kSpliceCap)
		{
			S30Log("[MOD-SCRIPT] '%s' would take the compile list past 4 MiB -- its scripts are skipped\n", pMod->id.c_str());
			continue;
		}
		mods += "\n" + ScriptsDisk_StripBraces(text) + "\n";
		++nSpliced;
		S30Log("[MOD-SCRIPT] spliced '%s' (%zu bytes)\n", pMod->id.c_str(), text.size());
	}
	if (!nSpliced)
		return std::string();
	const size_t nClose = base.find_last_not_of(" \t\r\n");
	if (nClose != std::string::npos && base[nClose] == '}')
		base.insert(nClose, mods);
	else
		base += mods;

	char szTemp[MAX_PATH];
	const DWORD nDir = GetTempPathA(MAX_PATH, szTemp);
	if (!nDir || nDir >= MAX_PATH - 64)
		return std::string();
	const std::string path = std::string(szTemp) + "sdk_mod_rson_" + std::to_string(GetCurrentProcessId()) + "_"
		+ std::to_string(InterlockedIncrement(&s_nTempSeq)) + ".rson";
	HANDLE h = CreateFileA(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_TEMPORARY, nullptr);
	if (h == INVALID_HANDLE_VALUE)
		return std::string();
	DWORD nWritten = 0;
	const BOOL bOk = WriteFile(h, base.data(), static_cast<DWORD>(base.size()), &nWritten, nullptr);
	CloseHandle(h);
	if (!bOk || nWritten != base.size())
	{
		DeleteFileA(path.c_str());
		return std::string();
	}
	return path;
}

// Built again whenever the session mask changes which mods are on: a VM compiled for a
// server must not list scripts of a mod that is off for it.
static std::string ScriptsDisk_ListForLoad(void)
{
	AcquireSRWLockExclusive(&s_listLock);
	const unsigned nEpoch = S30Mods_SessionEpoch();
	const LONG nReload = InterlockedCompareExchange(&s_nListReload, 0, 0);
	if (s_nListEpoch != nEpoch || s_nListReload != nReload)
	{
		s_splicedList = ScriptsDisk_BuildModList();
		s_nListEpoch = nEpoch;
		s_nListReload = nReload;
	}
	const std::string spliced = s_splicedList;
	ReleaseSRWLockExclusive(&s_listLock);
	return spliced.empty() ? ScriptsDisk_ListFile() : spliced;
}

//-----------------------------------------------------------------------------
// DEVELOPER: shared scripts gate dev code on #if DEVELOPER, which the dedi
// defines and the S30 compiler does not (it only knows DEV). A script that
// names it is served from a copy that declares it first:
// [BOM][untyped][const bool DEVELOPER = x][body without its untyped line],
// so line numbers match the file whenever it had an untyped line.
//-----------------------------------------------------------------------------
static SRWLOCK s_preludeLock = SRWLOCK_INIT;
static std::unordered_map<std::string, std::string> s_preludeCopies; // disk -> copy ("" = not needed)

void S30ScriptsDisk_DevReload(void)
{
	if (!S30Mods_DevMode())
		return;
	InterlockedIncrement(&s_nListReload);
	InterlockedIncrement(&s_nTempSeq);
	AcquireSRWLockExclusive(&s_listLock);
	s_splicedList.clear();
	s_nListEpoch = ~0u;
	ReleaseSRWLockExclusive(&s_listLock);
	AcquireSRWLockExclusive(&s_preludeLock);
	s_preludeCopies.clear();
	ReleaseSRWLockExclusive(&s_preludeLock);
	S30Mods_DevReload();
	S30ModWraps_DevReload();
	S30WeaponKv_DevReload();
	S30Log("[MODDEV] script list splice and cached mod sources dropped\n");
}

static bool ScriptsDisk_LineIsUntyped(const char* p, size_t n)
{
	while (n && (*p == ' ' || *p == '\t'))
		++p, --n;
	while (n && (p[n - 1] == ' ' || p[n - 1] == '\t' || p[n - 1] == '\r'))
		--n;
	return n == 7 && !memcmp(p, "untyped", 7);
}

static bool ScriptsDisk_ConstValue(const std::string& target)
{
	std::string pluginId;
	if (ModConsts_IsPluginTarget(target, pluginId))
		return PluginHost_IsLoaded(pluginId.c_str());
	const S30Mod_t* pMod = S30Mods_FindMod(target.c_str());
	return pMod && pMod->enabled;
}

static std::string ScriptsDisk_BuildPreludeCopy(const std::string& disk, int nVmBit)
{
	std::string text;
	if (!ScriptsDisk_ReadText(disk, text, kSpliceCap))
		return std::string();
	// Mod script wraps rewrite the source first; they keep line numbers.
	const std::string name0 = disk.size() > s_root.size() && !disk.compare(0, s_root.size(), s_root) ? disk.substr(s_root.size()) : disk;
	std::string wrapped;
	const bool bWrapped = nVmBit && S30ModWraps_Any(nVmBit) && S30ModWraps_Rewrite(nVmBit, text, name0.c_str(), wrapped);
	if (bWrapped)
		text.swap(wrapped);

	bool bConsts = false;
	char szId[128];
	if (S30Mods_ModIdForPath(name0.c_str(), szId, sizeof(szId)))
	{
		if (const S30Mod_t* const pMod = S30Mods_FindMod(szId))
		{
			std::vector<ModConstValue_t> consts;
			for (const S30ModConst_t& c : pMod->constants)
				consts.push_back({ c.name, ScriptsDisk_ConstValue(c.target) });
			std::string rewritten;
			bConsts = ModConsts_Rewrite(text, consts, szId, true, rewritten);
			if (bConsts)
				text.swap(rewritten);
		}
	}
	const bool bPrelude = text.find("DEVELOPER") != std::string::npos && text.find("const bool DEVELOPER") == std::string::npos;
	if (!bPrelude && !bWrapped && !bConsts)
		return std::string();

	const size_t nBom = text.compare(0, 3, "\xEF\xBB\xBF") == 0 ? 3 : 0;
	std::string body;
	body.reserve(text.size() + 48);
	bool bUntyped = false;
	for (size_t i = nBom; i < text.size();)
	{
		size_t nEnd = text.find('\n', i);
		const size_t nNext = nEnd == std::string::npos ? text.size() : nEnd + 1;
		if (nEnd == std::string::npos)
			nEnd = text.size();
		if (ScriptsDisk_LineIsUntyped(text.data() + i, nEnd - i))
			bUntyped = true;
		else
			body.append(text, i, nNext - i);
		i = nNext;
	}
	std::string out = text.substr(0, nBom);
	if (bUntyped)
		out += "untyped\n";
	if (bPrelude)
		out += S30DevMode_IsEnabled() ? "const bool DEVELOPER = true\n" : "const bool DEVELOPER = false\n";
	out += body;

	char szTemp[MAX_PATH];
	const DWORD nTemp = GetTempPathA(sizeof(szTemp), szTemp);
	if (!nTemp || nTemp >= sizeof(szTemp))
		return std::string();
	std::string dir = std::string(szTemp) + "sdk_scripts_" + std::to_string(GetCurrentProcessId());
	CreateDirectoryA(dir.c_str(), nullptr);
	std::string name = name0;
	for (char& c : name)
		if (c == '\\' || c == '/' || c == ':')
			c = '_';
	// A prefix, not a suffix: the filesystem drops a trailing .client/.ui before opening a path.
	if (nVmBit)
		name.insert(0, nVmBit == S30_MODWRAP_UI ? "ui__" : "client__");
	name.insert(0, std::to_string(InterlockedIncrement(&s_nTempSeq)) + "__");
	const std::string copy = dir + "\\" + name;
	const HANDLE h = CreateFileA(copy.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_TEMPORARY, nullptr);
	if (h == INVALID_HANDLE_VALUE)
		return std::string();
	DWORD nWritten = 0;
	const BOOL bOk = WriteFile(h, out.data(), static_cast<DWORD>(out.size()), &nWritten, nullptr);
	CloseHandle(h);
	if (!bOk || nWritten != out.size())
		return std::string();
	return copy;
}

// The file the engine should read for a disk script: its rewritten copy (DEVELOPER
// prelude, mod wraps for this VM), or itself.
static std::string ScriptsDisk_WithPrelude(const std::string& disk, int nVmBit)
{
	const int nVmKey = nVmBit;
	if (nVmBit && !S30ModWraps_Any(nVmBit))
		nVmBit = 0;
	const std::string key = disk + "|" + std::to_string(nVmKey) + "|" + std::to_string(S30Mods_SessionEpoch())
		+ "|" + std::to_string(PluginHost_Generation());
	AcquireSRWLockShared(&s_preludeLock);
	const auto it = s_preludeCopies.find(key);
	if (it != s_preludeCopies.end())
	{
		const std::string copy = it->second;
		ReleaseSRWLockShared(&s_preludeLock);
		return copy.empty() ? disk : copy;
	}
	ReleaseSRWLockShared(&s_preludeLock);

	const std::string copy = ScriptsDisk_BuildPreludeCopy(disk, nVmBit);
	AcquireSRWLockExclusive(&s_preludeLock);
	s_preludeCopies.emplace(key, copy);
	ReleaseSRWLockExclusive(&s_preludeLock);
	if (!copy.empty())
		S30LogFile("[SCRIPTS] %s served rewritten via %s\n", disk.c_str(), copy.c_str());
	return copy.empty() ? disk : copy;
}

// The path forms tried for a disk file; the first that reads is kept.
enum PathForm_t { FORM_ABSOLUTE_FORWARD, FORM_ABSOLUTE, FORM_GAME_RELATIVE, FORM_COUNT };
static const char* const s_pszFormNames[FORM_COUNT] = { "absolute, forward slashes", "absolute", "relative to the game folder" };
static volatile LONG s_nForm = -1;

static std::string ScriptsDisk_Form(const std::string& disk, int nForm)
{
	std::string path = disk;
	if (nForm == FORM_GAME_RELATIVE)
		path = disk.substr(s_root.size() - strlen("platform\\scripts\\vscripts\\"));
	if (nForm != FORM_ABSOLUTE)
		for (char& c : path)
			if (c == '\\')
				c = '/';
	return path;
}

static int ScriptsDisk_VmBit(const char* pszPath)
{
	const size_t nLen = strlen(pszPath);
	if (nLen > 3 && !_stricmp(pszPath + nLen - 3, ".ui"))
		return S30_MODWRAP_UI;
	if (nLen > 7 && !_stricmp(pszPath + nLen - 7, ".client"))
		return S30_MODWRAP_CLIENT;
	return 0;
}

static bool h_ReadFile(void* pThis, const char* pszPath, const char* pszPathId, void* pBuffer)
{
	if (pszPath)
	{
		std::string disk = s_bScripts ? ScriptsDisk_Map(pszPath) : std::string();
		if (!disk.empty() && !ScriptsDisk_IsList(pszPath))
			disk = ScriptsDisk_WithPrelude(disk, ScriptsDisk_VmBit(pszPath));
		if (disk.empty())
		{
			const std::string loose = S30ResDisk_Map(pszPath);
			if (!loose.empty() && v_ReadFile(pThis, loose.c_str(), pszPathId, pBuffer))
				return true;
		}
		if (!disk.empty())
		{
			const LONG nKnown = s_nForm;
			for (int nForm = nKnown >= 0 ? nKnown : 0; nForm < (nKnown >= 0 ? nKnown + 1 : FORM_COUNT); ++nForm)
			{
				const std::string path = ScriptsDisk_Form(disk, nForm);
				if (!v_ReadFile(pThis, path.c_str(), pszPathId, pBuffer))
					continue;
				if (nKnown < 0)
				{
					InterlockedExchange(&s_nForm, nForm);
					S30Log("[SCRIPTS] the filesystem reads disk scripts by %s path (%s)\n", s_pszFormNames[nForm], path.c_str());
				}
				return true;
			}
			static volatile LONG s_nFailed = 0;
			if (InterlockedIncrement(&s_nFailed) <= 8)
				S30Log("[SCRIPTS] %s: %s not readable -- from the pak\n", pszPath, disk.c_str());
		}
	}
	return v_ReadFile(pThis, pszPath, pszPathId, pBuffer);
}

// "scripts/levels/<map>.rson" -> platform/scripts/levels/<map>_s30.rson when that file exists.
// The paks carry a level list for maps they no longer ship (the arenas maps), and it wins over
// a loose list of the same name; a ported map opts in with an _s30 list naming its disk scripts.
static std::string s_levelsRoot; // <game>/platform/scripts/levels/
static std::string ScriptsDisk_LevelList(const char* pszPath)
{
	static const char kLevels[] = "scripts/levels/";
	const size_t nLevels = sizeof(kLevels) - 1;
	if (_strnicmp(pszPath, kLevels, nLevels) && _strnicmp(pszPath, "scripts\\levels\\", nLevels))
		return std::string();
	std::string name(pszPath + nLevels);
	for (const char* pszSuffix : s_pszVmSuffixes)
	{
		const size_t n = strlen(pszSuffix);
		if (name.size() > n && !_stricmp(name.c_str() + name.size() - n, pszSuffix))
		{
			name.resize(name.size() - n);
			break;
		}
	}
	static const char kExt[] = ".rson";
	const size_t nExt = sizeof(kExt) - 1;
	if (name.size() <= nExt || _stricmp(name.c_str() + name.size() - nExt, kExt))
		return std::string();
	name.resize(name.size() - nExt);
	if (name.find_first_of("/\\:") != std::string::npos || name.find("..") != std::string::npos)
		return std::string();
	const std::string disk = s_levelsRoot + name + "_s30.rson";
	const DWORD nAttributes = GetFileAttributesA(disk.c_str());
	if (nAttributes == INVALID_FILE_ATTRIBUTES || (nAttributes & FILE_ATTRIBUTE_DIRECTORY))
		return std::string();
	return disk;
}

static bool h_LoadRson(void* pOut, const char* pszPath, void* a3, void* a4, void* a5, void* a6)
{
	if (pszPath && !s_levelsRoot.empty())
	{
		const std::string level = ScriptsDisk_LevelList(pszPath);
		if (!level.empty())
		{
			const std::string path = ScriptsDisk_Form(level, FORM_ABSOLUTE_FORWARD);
			if (v_LoadRson(pOut, path.c_str(), a3, a4, a5, a6))
			{
				S30Log("[SCRIPTS] %s from %s\n", pszPath, path.c_str());
				return true;
			}
			S30Log("[SCRIPTS] %s: %s did not load -- from the pak\n", pszPath, path.c_str());
		}
	}
	if (pszPath && ScriptsDisk_IsList(pszPath))
	{
		const std::string path = ScriptsDisk_Form(ScriptsDisk_ListForLoad(), FORM_ABSOLUTE_FORWARD);
		if (v_LoadRson(pOut, path.c_str(), a3, a4, a5, a6))
		{
			S30Log("[SCRIPTS] %s from %s\n", pszPath, path.c_str());
			return true;
		}
		S30Log("[SCRIPTS] %s: %s did not load -- from the pak\n", pszPath, path.c_str());
	}
	return v_LoadRson(pOut, pszPath, a3, a4, a5, a6);
}

bool S30ScriptsDisk_Install(void)
{
	char szExe[MAX_PATH];
	const DWORD nLen = GetModuleFileNameA(nullptr, szExe, MAX_PATH);
	if (!nLen || nLen >= MAX_PATH)
		return false;
	*strrchr(szExe, '\\') = '\0';
	s_root = std::string(szExe) + "\\platform\\scripts\\vscripts\\";
	s_levelsRoot = std::string(szExe) + "\\platform\\scripts\\levels\\";
	s_bScripts = true;
	if (strstr(GetCommandLineA(), "-s30_rpakscripts"))
	{
		S30Log("[SCRIPTS] -s30_rpakscripts: scripts come from the paks\n");
		s_bScripts = false;
	}
	else if (GetFileAttributesA((s_root + "scripts.rson").c_str()) == INVALID_FILE_ATTRIBUTES)
	{
		S30Log("[SCRIPTS] no %sscripts.rson -- scripts come from the paks\n", s_root.c_str());
		s_bScripts = false;
	}
	int nMatches = 0;
	v_ReadFile = reinterpret_cast<ReadFile_t>(S30Pattern_FindUnique(s_pszPatternReadFile, &nMatches));
	v_LoadRson = reinterpret_cast<LoadRson_t>(S30Pattern_FindUnique(s_pszPatternLoadRson, &nMatches));
	uint8_t* const pRefusal = S30Pattern_FindUnique(s_pszPatternScriptRefusal, &nMatches);
	if (!v_ReadFile)
	{
		S30Log("[SCRIPTS] filesystem ReadFile unresolved -- scripts and loose files come from the paks\n");
		return false;
	}
	if (!s_bScripts || !v_LoadRson || !pRefusal)
	{
		if (s_bScripts)
			S30Log("[SCRIPTS] the rson loader or the script refusal unresolved -- scripts come from the paks\n");
		s_bScripts = false;
		DetourTransactionBegin();
		DetourUpdateThread(GetCurrentThread());
		DetourAttach(&reinterpret_cast<PVOID&>(v_ReadFile), h_ReadFile);
		const LONG nLooseError = DetourTransactionCommit();
		S30Log("[SCRIPTS] loose file overrides only %s\n", nLooseError == NO_ERROR ? "(armed)" : "-- hook FAILED");
		return false;
	}
	// Past the paks, ReadFile refuses any path containing ".nut" or ".gnut" (two
	// strstr checks, jne to "not read"): the stock build reads scripts from paks only.
	DWORD nOld = 0;
	if (!VirtualProtect(pRefusal, kRefusalSize, PAGE_EXECUTE_READWRITE, &nOld))
		return false;
	for (int nJne : { kRefusalNutJne, kRefusalGnutJne })
		memset(pRefusal + nJne, 0x90, 6);
	VirtualProtect(pRefusal, kRefusalSize, nOld, &nOld);
	FlushInstructionCache(GetCurrentProcess(), pRefusal, kRefusalSize);
	DetourTransactionBegin();
	DetourUpdateThread(GetCurrentThread());
	DetourAttach(&reinterpret_cast<PVOID&>(v_ReadFile), h_ReadFile);
	DetourAttach(&reinterpret_cast<PVOID&>(v_LoadRson), h_LoadRson);
	const LONG nError = DetourTransactionCommit();
	S30Log("[SCRIPTS] CLIENT/UI scripts from %s %s\n", s_root.c_str(), nError == NO_ERROR ? "(disk first)" : "-- hook FAILED");
	return nError == NO_ERROR;
}
