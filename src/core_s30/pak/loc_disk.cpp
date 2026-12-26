//=============================================================================//
//
// Purpose: SDK localization on top of the S30 language pak.
//
// The localizer's token lookup (FindIndex, vtable slot 18) checks its own
// runtime string table before any language asset, and AddString (slot 22) puts
// a token into that table, so a token added there wins over the pak. Tokens are
// added once, from inside the first lookup, where the localizer is known.
//
// Sources, last one wins: the named tokens of the base language file
// (platform/localization/localization_<language>.txt, english when the language
// has no file), then each enabled mod's LocalizationFiles in load order (a
// declared "..english.." file yields to its "..<language>.." sibling). A mod
// may define only "<namespace>__*" tokens and the ones it lists under
// LocalizationOverrides. Hex keys in the base file are ignored: retail strings
// belong to the S30 pak.
//
//=============================================================================//
#include <windows.h>
#include <cstdint>
#include <cstring>
#include <string>
#include <unordered_map>
#include <vector>
#include "thirdparty/detours/include/detours.h"
#include "loc_disk.h"
#include "mods.h"
#include "s30_log.h"
#include "s30_pattern.h"
#include "sdk_commands.h"
#include "spire.h"

static const size_t kMaxLocFileBytes = 32 * 1024 * 1024;
static const size_t kMaxModLocFileBytes = 4 * 1024 * 1024;
static const int kMaxPairsPerFile = 200000;
static const size_t kModEntryBudget = 50000;
static const size_t kAllModsEntryBudget = 200000;
static const size_t kMaxTokenLength = 127;
static const size_t kMaxValueBytes = 16384;
static const int kMaxDepth = 8;

// FindIndex: guard, then '#' skip, then the hash pick (aligned / unaligned).
static const char* const s_pszPatternFindIndex =
	"48 89 5C 24 08 48 89 74 24 10 57 48 83 EC 20 48 8B F1 48 85 D2 0F 84 ?? ?? ?? ?? 80 3A 23 48 8D 4A 01";
// AddString(this, token, wchar value): null token check, then the localizer locks.
static const char* const s_pszPatternAddString =
	"48 85 D2 0F 84 ?? ?? ?? ?? 55 41 56 41 57 48 83 EC 40 48 89 5C 24 60 4C 8B F9 48 89 74 24 70 B1 0E";
// DetectLanguage: cached flag check, then lea of the cached language name.
static const char* const s_pszPatternDetectLanguage =
	"40 53 48 81 EC 10 01 00 00 80 3D ?? ?? ?? ?? 00 74 10 48 8D 05 ?? ?? ?? ?? 48 81 C4 10 01 00 00 5B C3";
static const int kDetectFlagDisp = 0x0B;
static const int kDetectFlagNext = 0x10;
static const int kDetectNameDisp = 0x15;
static const int kDetectNameNext = 0x19;
static const int kVtableSlotAddString = 22;
// Runtime table entry count, raised by every AddString.
static const int kOffRuntimeCount = 0x2C;

typedef uint32_t (*FindIndex_t)(void* pThis, const char* pszToken);
typedef void (*AddString_t)(void* pThis, const char* pszToken, const wchar_t* pwszValue);
static FindIndex_t v_FindIndex = nullptr;
static AddString_t v_AddString = nullptr;
static const uint8_t* s_pLanguageReady = nullptr;
static const char* s_pszLanguage = nullptr;

struct LocToken_t
{
	std::string name;
	std::wstring value;
	std::string origin;
};

static SRWLOCK s_lock = SRWLOCK_INIT;
static volatile LONG s_nInstalling = 0;
static bool s_bAdded = false;
static int s_nAddedCount = 0;
static thread_local bool t_bInside = false;

//-----------------------------------------------------------------------------
// Parsing: one KeyValues file, either "<asset>" { "TOKEN" "text" ... } or the
// "lang" { "Language" "x" "Tokens" { ... } } form.
//-----------------------------------------------------------------------------
struct LocLexer_t
{
	const char* p;
	const char* end;

	void SkipNoise()
	{
		for (;;)
		{
			while (p < end && (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n'))
				++p;
			if (p + 1 < end && p[0] == '/' && p[1] == '/')
			{
				while (p < end && *p != '\n')
					++p;
				continue;
			}
			if (p + 1 < end && p[0] == '/' && p[1] == '*')
			{
				p += 2;
				while (p + 1 < end && !(p[0] == '*' && p[1] == '/'))
					++p;
				p = p + 1 < end ? p + 2 : end;
				continue;
			}
			if (p < end && *p == '#')
			{
				while (p < end && *p != '\n')
					++p;
				continue;
			}
			// Platform conditionals ("[$WIN32]") after a value apply to every platform here.
			if (p < end && *p == '[')
			{
				while (p < end && *p != ']' && *p != '\n')
					++p;
				if (p < end && *p == ']')
					++p;
				continue;
			}
			return;
		}
	}

	// 0 end/error, 1 string, 2 '{', 3 '}'
	int Next(std::string& tok)
	{
		SkipNoise();
		if (p >= end)
			return 0;
		if (*p == '{' || *p == '}')
			return *p++ == '{' ? 2 : 3;
		tok.clear();
		if (*p != '"')
		{
			while (p < end && !strchr(" \t\r\n{}\"", *p))
				tok.push_back(*p++);
			return 1;
		}
		++p;
		while (p < end && *p != '"')
		{
			if (tok.size() > kMaxValueBytes)
				return 0;
			if (*p != '\\' || p + 1 >= end)
			{
				tok.push_back(*p++);
				continue;
			}
			const char c = p[1];
			p += 2;
			switch (c)
			{
			case 'n': tok.push_back('\n'); break;
			case 'r': tok.push_back('\r'); break;
			case 't': tok.push_back('\t'); break;
			case 'x':
				if (end - p >= 2)
				{
					const char hex[3] = { p[0], p[1], 0 };
					tok.push_back(static_cast<char>(strtoul(hex, nullptr, 16)));
					p += 2;
				}
				break;
			default: tok.push_back(c); break;
			}
		}
		if (p >= end)
			return 0;
		++p;
		return 1;
	}
};

struct LocPair_t
{
	std::string key;
	std::string value;
};

// Pairs inside a "Tokens" block go to pTokens, direct children of a top-level block to pTop.
static bool Loc_Walk(LocLexer_t& lex, int nDepth, bool bInTokens, std::vector<LocPair_t>& tokens,
	std::vector<LocPair_t>& top, bool& bSawTokens, int& nPairs)
{
	if (nDepth > kMaxDepth)
		return false;
	std::string key, value;
	for (;;)
	{
		const int t = lex.Next(key);
		if (t == 3)
			return nDepth > 0;
		if (t != 1)
			return t == 0 && nDepth == 0;
		const int t2 = lex.Next(value);
		if (t2 == 2)
		{
			const bool bTokens = !_stricmp(key.c_str(), "Tokens");
			bSawTokens |= bTokens;
			if (!Loc_Walk(lex, nDepth + 1, bTokens, tokens, top, bSawTokens, nPairs))
				return false;
			continue;
		}
		if (t2 != 1)
			return false;
		if (++nPairs > kMaxPairsPerFile)
			return true;
		if (bInTokens)
			tokens.push_back({ key, value });
		else if (nDepth == 1)
			top.push_back({ key, value });
	}
}

static bool Loc_ParseText(const std::string& text, std::vector<LocPair_t>& pairs)
{
	pairs.clear();
	const size_t nStart = text.compare(0, 3, "\xEF\xBB\xBF") == 0 ? 3 : 0;
	LocLexer_t lex{ text.data() + nStart, text.data() + text.size() };
	std::vector<LocPair_t> tokens, top;
	bool bSawTokens = false;
	int nPairs = 0;
	if (!Loc_Walk(lex, 0, false, tokens, top, bSawTokens, nPairs))
		return false;
	pairs.swap(bSawTokens ? tokens : top);
	return true;
}

static bool Loc_IsHexHashKey(const std::string& key)
{
	if (key.size() < 10 || key.size() > 16)
		return false;
	return key.find_first_not_of("0123456789abcdefABCDEF") == std::string::npos;
}

static bool Loc_IsTokenName(const std::string& name)
{
	if (name.empty() || name.size() > kMaxTokenLength)
		return false;
	for (const char c : name)
		if (static_cast<unsigned char>(c) < 0x21 || c == '"' || c == '%')
			return false;
	return true;
}

static bool Loc_ReadFile(const std::string& path, std::string& out, size_t nCap)
{
	out.clear();
	const HANDLE h = CreateFileA(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
		FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
	if (h == INVALID_HANDLE_VALUE)
		return false;
	LARGE_INTEGER size;
	BY_HANDLE_FILE_INFORMATION info;
	if (!GetFileSizeEx(h, &size) || size.QuadPart <= 0 || static_cast<unsigned long long>(size.QuadPart) > nCap
		|| !GetFileInformationByHandle(h, &info) || (info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT))
	{
		CloseHandle(h);
		return false;
	}
	out.resize(static_cast<size_t>(size.QuadPart));
	DWORD nRead = 0;
	const BOOL bOk = ReadFile(h, &out[0], static_cast<DWORD>(out.size()), &nRead, nullptr);
	CloseHandle(h);
	if (!bOk || nRead != out.size())
	{
		out.clear();
		return false;
	}
	return true;
}

static std::wstring Loc_Widen(const std::string& utf8)
{
	if (utf8.empty())
		return std::wstring();
	const int n = MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), nullptr, 0);
	if (n <= 0)
		return std::wstring();
	std::wstring w(static_cast<size_t>(n), L'\0');
	MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), &w[0], n);
	return w;
}

static std::string Loc_Upper(std::string s)
{
	for (char& c : s)
		c = static_cast<char>(toupper(static_cast<unsigned char>(c)));
	return s;
}

//-----------------------------------------------------------------------------
// The token set, built on first use.
//-----------------------------------------------------------------------------
static void Loc_Put(std::vector<LocToken_t>& tokens, std::unordered_map<std::string, size_t>& index,
	const std::string& name, const std::string& value, const std::string& origin)
{
	LocToken_t token{ name, Loc_Widen(value), origin };
	const std::string key = Loc_Upper(name);
	const auto it = index.find(key);
	if (it != index.end())
		tokens[it->second] = std::move(token);
	else
	{
		index.emplace(key, tokens.size());
		tokens.push_back(std::move(token));
	}
}

static std::string Loc_Language(void)
{
	std::string lang = "english";
	if (s_pLanguageReady && *s_pLanguageReady && s_pszLanguage && s_pszLanguage[0])
	{
		std::string raw(s_pszLanguage, strnlen(s_pszLanguage, 63));
		if (raw.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ_") == std::string::npos)
		{
			for (char& c : raw)
				c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
			lang = raw;
		}
	}
	return lang;
}

static void Loc_LoadBase(std::vector<LocToken_t>& tokens, std::unordered_map<std::string, size_t>& index, const std::string& lang)
{
	const std::string dir = S30Mods_InstallRoot() + "platform\\localization\\";
	std::string path = dir + "localization_" + lang + ".txt";
	std::string text;
	if (!Loc_ReadFile(path, text, kMaxLocFileBytes))
	{
		path = dir + "localization_english.txt";
		if (lang == "english" || !Loc_ReadFile(path, text, kMaxLocFileBytes))
		{
			S30Log("[LOC-DISK] no localization_%s.txt or localization_english.txt under platform\\localization\n", lang.c_str());
			return;
		}
	}
	std::vector<LocPair_t> pairs;
	if (!Loc_ParseText(text, pairs))
	{
		S30Log("[LOC-DISK] %s is malformed; base tokens skipped\n", path.c_str());
		return;
	}
	int nNamed = 0, nHex = 0;
	for (const LocPair_t& pair : pairs)
	{
		if (Loc_IsHexHashKey(pair.key))
		{
			++nHex;
			continue;
		}
		const std::string name = pair.key[0] == '#' ? pair.key.substr(1) : pair.key;
		if (!Loc_IsTokenName(name))
			continue;
		Loc_Put(tokens, index, name, pair.value, "platform");
		++nNamed;
	}
	S30Log("[LOC-DISK] %s: %d named tokens (%d pak-hash keys left to the pak)\n", path.c_str() + S30Mods_InstallRoot().size(), nNamed, nHex);
}

// A mod declares its english file; "<x>_english.txt" next to it may have "<x>_<language>.txt" siblings.
static std::string Loc_LanguageSibling(const std::string& rel, const std::string& lang)
{
	if (lang == "english")
		return std::string();
	const size_t nName = rel.find_last_of("\\/") + 1;
	std::string lower = rel;
	for (char& c : lower)
		c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
	const size_t nAt = lower.rfind("english");
	if (nAt == std::string::npos || nAt < nName)
		return std::string();
	return rel.substr(0, nAt) + lang + rel.substr(nAt + 7);
}

static void Loc_LoadMods(std::vector<LocToken_t>& tokens, std::unordered_map<std::string, size_t>& index, const std::string& lang)
{
	size_t nAll = 0;
	for (const S30Mod_t* pMod : S30Mods_Resolved())
	{
		if (!pMod->enabled)
			continue;
		size_t nMod = 0;
		for (const std::string& declared : pMod->localizationFiles)
		{
			std::string text;
			std::string rel = Loc_LanguageSibling(declared, lang);
			if (rel.empty() || !Loc_ReadFile(S30Mods_InstallRoot() + rel, text, kMaxModLocFileBytes))
				rel = declared;
			if (rel == declared && !Loc_ReadFile(S30Mods_InstallRoot() + declared, text, kMaxModLocFileBytes))
			{
				S30Log("[MOD-LOC] '%s': %s unreadable, a link, or over 4 MiB\n", pMod->id.c_str(), rel.c_str());
				continue;
			}
			std::vector<LocPair_t> pairs;
			if (!Loc_ParseText(text, pairs))
			{
				S30Log("[MOD-LOC] '%s': %s is malformed\n", pMod->id.c_str(), rel.c_str());
				continue;
			}
			int nAccepted = 0, nRefused = 0, nDropped = 0;
			for (const LocPair_t& pair : pairs)
			{
				const std::string name = pair.key[0] == '#' ? pair.key.substr(1) : pair.key;
				if (!Loc_IsTokenName(name) || !S30Mods_MayDefineLocKey(*pMod, name.c_str()))
				{
					++nRefused;
					continue;
				}
				if (nMod >= kModEntryBudget || nAll >= kAllModsEntryBudget)
				{
					++nDropped;
					continue;
				}
				Loc_Put(tokens, index, name, pair.value, pMod->id);
				++nMod;
				++nAll;
				++nAccepted;
			}
			S30Log("[MOD-LOC] '%s': %s -> %d tokens (%d outside its namespace and overrides refused, %d over budget dropped)\n",
				pMod->id.c_str(), rel.c_str(), nAccepted, nRefused, nDropped);
		}
	}
}

static void Loc_AddAll(void* pLocalize)
{
	void** const pVtable = *static_cast<void***>(pLocalize);
	if (pVtable[kVtableSlotAddString] != reinterpret_cast<void*>(v_AddString))
	{
		static bool s_bWarned = false;
		if (!s_bWarned)
			S30Log("[LOC-DISK] lookup called on an object whose AddString is not the localizer's; no SDK tokens\n");
		s_bWarned = true;
		return;
	}
	std::vector<LocToken_t> tokens;
	std::unordered_map<std::string, size_t> index;
	const std::string lang = Loc_Language();
	Loc_LoadBase(tokens, index, lang);
	Loc_LoadMods(tokens, index, lang);

	int nAdded = 0;
	for (const LocToken_t& token : tokens)
	{
		v_AddString(pLocalize, token.name.c_str(), token.value.c_str());
		++nAdded;
	}
	s_nAddedCount = nAdded;
	s_bAdded = true;
	S30Log("[LOC-DISK] added %d SDK tokens for language '%s' over the language pak\n", nAdded, lang.c_str());
}

// Spire requests carry the UI language; it is re-read now and then, as lookups happen.
static SRWLOCK s_langLock = SRWLOCK_INIT;
static std::string s_spireLanguage;
static volatile LONG s_nLookups = 0;

static void Loc_SyncSpireLanguage(void)
{
	const std::string lang = Loc_Language();
	AcquireSRWLockExclusive(&s_langLock);
	const bool bChanged = lang != s_spireLanguage;
	if (bChanged)
		s_spireLanguage = lang;
	ReleaseSRWLockExclusive(&s_langLock);
	if (!bChanged)
		return;
	S30Spire_SetLanguage(lang.c_str());
	S30Log("[LOC-DISK] UI language '%s'\n", lang.c_str());
}

static uint32_t h_FindIndex(void* pThis, const char* pszToken)
{
	if ((InterlockedIncrement(&s_nLookups) & 1023) == 1)
		Loc_SyncSpireLanguage();
	if (!t_bInside && pThis)
	{
		const int nRuntime = *reinterpret_cast<const int*>(static_cast<const uint8_t*>(pThis) + kOffRuntimeCount);
		// Fewer runtime entries than were added means the localizer reset its table.
		const bool bNeed = !s_bAdded || nRuntime < s_nAddedCount;
		if (bNeed && InterlockedCompareExchange(&s_nInstalling, 1, 0) == 0)
		{
			t_bInside = true;
			AcquireSRWLockExclusive(&s_lock);
			if (!s_bAdded || nRuntime < s_nAddedCount)
			{
				if (s_bAdded)
					S30Log("[LOC-DISK] the localizer's runtime table was reset (%d entries); adding the SDK tokens again\n", nRuntime);
				Loc_AddAll(pThis);
			}
			ReleaseSRWLockExclusive(&s_lock);
			t_bInside = false;
			InterlockedExchange(&s_nInstalling, 0);
		}
	}
	return v_FindIndex(pThis, pszToken);
}

static void Cmd_LocStatus(int, const char* const*)
{
	S30Log("[LOC-DISK] %s; %d SDK tokens added, language '%s'\n", s_bAdded ? "active" : "not yet used", s_nAddedCount, Loc_Language().c_str());
}

bool S30LocDisk_Install(void)
{
	if (strstr(GetCommandLineA(), "-s30_noloc"))
	{
		S30Log("[LOC-DISK] -s30_noloc: language pak text only\n");
		return false;
	}
	int nFind = 0, nAdd = 0, nDetect = 0;
	v_FindIndex = reinterpret_cast<FindIndex_t>(S30Pattern_FindUnique(s_pszPatternFindIndex, &nFind));
	v_AddString = reinterpret_cast<AddString_t>(S30Pattern_FindUnique(s_pszPatternAddString, &nAdd));
	const uint8_t* const pDetect = S30Pattern_FindUnique(s_pszPatternDetectLanguage, &nDetect);
	if (!v_FindIndex || !v_AddString)
	{
		S30Log("[LOC-DISK] localizer FindIndex (%d) / AddString (%d) unresolved -- no SDK localization\n", nFind, nAdd);
		return false;
	}
	if (pDetect)
	{
		int32_t nFlag = 0, nName = 0;
		memcpy(&nFlag, pDetect + kDetectFlagDisp, sizeof(nFlag));
		memcpy(&nName, pDetect + kDetectNameDisp, sizeof(nName));
		s_pLanguageReady = pDetect + kDetectFlagNext + nFlag;
		s_pszLanguage = reinterpret_cast<const char*>(pDetect + kDetectNameNext + nName);
	}
	else
		S30Log("[LOC-DISK] DetectLanguage unresolved (%d) -- SDK tokens use english\n", nDetect);

	S30Commands_Register("loc_disk_status", "loc_disk_status -- SDK localization state", Cmd_LocStatus);
	DetourTransactionBegin();
	DetourUpdateThread(GetCurrentThread());
	DetourAttach(&reinterpret_cast<PVOID&>(v_FindIndex), h_FindIndex);
	const LONG nError = DetourTransactionCommit();
	S30Log("[LOC-DISK] SDK tokens over the language pak %s\n", nError == NO_ERROR ? "armed" : "-- hook FAILED");
	return nError == NO_ERROR;
}
