#ifndef MOD_OVERRIDES_UTIL_H
#define MOD_OVERRIDES_UTIL_H
//=============================================================================//
//
// Purpose: Shared validation, weapon patch parsing and text patch application
// for the Overrides block and weapon_patches/ files (S21/S3 modsystem and the
// S30 client).
//
//=============================================================================//
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

struct ModOverridesWeaponPatch_t
{
	std::string weapon;
	std::string field;
	std::string op;
	double value = 0.0;
};

inline bool ModOverrides_IsOverrideKey(const char* const pszKey)
{
	if (!pszKey)
		return false;

	const size_t nLen = strlen(pszKey);
	if (nLen < 1 || nLen > 128 || pszKey[0] == '/' || strstr(pszKey, ".."))
		return false;

	for (const char* p = pszKey; *p; ++p)
	{
		const char c = *p;
		if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '.' || c == '/' || c == '-')
			continue;
		return false;
	}
	return true;
}

inline bool ModOverrides_IsOverrideValueSafe(const char* const pszValue)
{
	if (!pszValue || !pszValue[0])
		return false;

	const size_t nLen = strlen(pszValue);
	if (nLen > 256 || pszValue[0] == '/' || strstr(pszValue, ".."))
		return false;

	for (const char* p = pszValue; *p; ++p)
	{
		const unsigned char c = static_cast<unsigned char>(*p);
		if (c < 0x20 || c == '"' || c == '\\' || c == ':' || c == 0x7F)
			return false;
	}
	return true;
}

inline bool ModOverrides_ValueOwnedByNamespace(const char* const pszValue, const char* const pszNamespace)
{
	if (!pszValue || !pszNamespace || !pszNamespace[0])
		return false;

	const size_t nNs = strlen(pszNamespace);
	if (!strncmp(pszValue, pszNamespace, nNs) && pszValue[nNs] == '_' && pszValue[nNs + 1] == '_')
		return true;

	char szPrefix[80];
	if (_snprintf_s(szPrefix, sizeof(szPrefix), _TRUNCATE, "%s/", pszNamespace) <= 0)
		return false;
	return strstr(pszValue, szPrefix) != nullptr;
}

inline void ModOverrides_FormatNumber(const double v, char* const pszOut, const size_t nOut)
{
	const double value = (v == 0.0) ? 0.0 : v;
	if (std::isfinite(value) && value == std::floor(value) && std::fabs(value) < 9.0e15)
	{
		snprintf(pszOut, nOut, "%lld", static_cast<long long>(value));
		return;
	}
	snprintf(pszOut, nOut, "%.6g", value);
}

inline bool ModOverrides_IsWeaponClassName(const char* const pszName)
{
	if (!pszName)
		return false;

	const size_t nLen = strlen(pszName);
	if (nLen < 4 || nLen > 63)
		return false;

	if (nLen < 11 || strncmp(pszName, "mp_weapon_", 10) != 0)
	{
		const char* const pszSep = strstr(pszName, "__");
		if (!pszSep || pszSep == pszName || pszSep[2] == '\0')
			return false;
	}

	for (const char* p = pszName; *p; ++p)
	{
		const char c = *p;
		if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_')
			continue;
		return false;
	}
	return true;
}

enum ModOverrideState_e : int
{
	MOD_OVERRIDE_ACTIVE = 0,
	MOD_OVERRIDE_CONFLICT = 1,
	MOD_OVERRIDE_REFUSED = 2,
};

inline const char* ModOverrides_StateName(const int nState)
{
	if (nState == MOD_OVERRIDE_ACTIVE)
		return "active";
	if (nState == MOD_OVERRIDE_CONFLICT)
		return "conflict";
	return "refused";
}

struct ModOverrideEntry_t
{
	std::string section;
	std::string key;
	std::string value;
	std::string modId;
	std::string basePath;
	std::string reason;
	std::string note; // active, but the stock asset is in use for now
	int state = MOD_OVERRIDE_ACTIVE;
};

struct ModOverrideValue_t
{
	std::string value;
	std::string modId;
	std::string basePath;
};

inline std::string ModOverrides_LowerCopy(const char* const pszText)
{
	std::string out = pszText ? pszText : "";
	for (char& c : out)
		c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
	return out;
}

inline bool ModOverrides_EndsWith(const char* const pszText, const char* const pszSuffix)
{
	if (!pszText || !pszSuffix)
		return false;
	const size_t nText = strlen(pszText);
	const size_t nSuffix = strlen(pszSuffix);
	return nText >= nSuffix && memcmp(pszText + nText - nSuffix, pszSuffix, nSuffix) == 0;
}

// Key settings/<stock>.rpak, value settings/<namespace>/<name>.rpak or .json.
inline bool ModOverrides_ValidateSettingsEntry(const char* const pszKey, const char* const pszValue,
	const char* const pszNamespace, const char*& pszWhy)
{
	pszWhy = "";
	if (!pszKey || !pszValue || !pszNamespace || !pszNamespace[0])
	{
		pszWhy = "empty entry";
		return false;
	}
	const char kPrefix[] = "settings/";
	const size_t nKeyPrefix = sizeof(kPrefix) - 1;
	const char* const pszKeyBody = pszKey + nKeyPrefix;
	if (strncmp(pszKey, kPrefix, nKeyPrefix) != 0 || !ModOverrides_EndsWith(pszKey, ".rpak")
		|| strlen(pszKey) <= nKeyPrefix + 5 || strchr(pszKeyBody, '*'))
	{
		pszWhy = "settings key must be settings/<stock>.rpak";
		return false;
	}
	char szPrefix[80];
	if (_snprintf_s(szPrefix, sizeof(szPrefix), _TRUNCATE, "settings/%s/", pszNamespace) <= 0)
	{
		pszWhy = "invalid namespace";
		return false;
	}
	const size_t nPrefix = strlen(szPrefix);
	if (strncmp(pszValue, szPrefix, nPrefix) != 0 || strlen(pszValue) <= nPrefix + 5
		|| (!ModOverrides_EndsWith(pszValue, ".json") && !ModOverrides_EndsWith(pszValue, ".rpak")))
	{
		pszWhy = "settings value must be settings/<namespace>/<name>.rpak or .json";
		return false;
	}
	return true;
}

// settings/<ns>/<x>.rpak or .json -> settings/<ns>/<x>.json (the source file under the mod).
inline bool ModOverrides_SettingsSourceRel(const char* const pszValue, std::string& out)
{
	out.clear();
	if (!pszValue)
		return false;
	const size_t nLen = strlen(pszValue);
	if (nLen <= 5)
		return false;
	if (ModOverrides_EndsWith(pszValue, ".json"))
	{
		out.assign(pszValue, nLen);
		return true;
	}
	if (ModOverrides_EndsWith(pszValue, ".rpak"))
	{
		out.assign(pszValue, nLen - 5);
		out += ".json";
		return true;
	}
	return false;
}

// Both sides mdl/...rmdl, not a brush '*' name and never mdl/error.rmdl.
inline bool ModOverrides_ValidateModelEntry(const char* const pszKey, const char* const pszValue,
	const char* const pszNamespace, const char*& pszWhy)
{
	pszWhy = "";
	if (!pszKey || !pszValue || !pszNamespace || !pszNamespace[0])
	{
		pszWhy = "empty entry";
		return false;
	}
	if (strchr(pszKey, '*') || strchr(pszValue, '*'))
	{
		pszWhy = "brush model names are not allowed";
		return false;
	}
	if (!_stricmp(pszKey, "mdl/error.rmdl") || !_stricmp(pszValue, "mdl/error.rmdl"))
	{
		pszWhy = "mdl/error.rmdl is not allowed";
		return false;
	}
	const size_t nKey = strlen(pszKey);
	const size_t nValue = strlen(pszValue);
	if (strncmp(pszKey, "mdl/", 4) != 0 || nKey <= 9 || !ModOverrides_EndsWith(pszKey, ".rmdl"))
	{
		pszWhy = "model key must be mdl/<path>.rmdl";
		return false;
	}
	if (strncmp(pszValue, "mdl/", 4) != 0 || nValue <= 9 || !ModOverrides_EndsWith(pszValue, ".rmdl"))
	{
		pszWhy = "model value must be mdl/<path>.rmdl";
		return false;
	}
	if (!ModOverrides_ValueOwnedByNamespace(pszValue, pszNamespace))
	{
		pszWhy = "model target is not in the mod namespace";
		return false;
	}
	return true;
}

inline bool ModOverrides_ValidateSoundEntry(const char* const pszKey, const char* const pszValue,
	const char* const pszNamespace, const char*& pszWhy)
{
	pszWhy = "";
	if (!pszKey || !pszKey[0] || !pszValue || !pszValue[0] || !pszNamespace || !pszNamespace[0])
	{
		pszWhy = "empty entry";
		return false;
	}
	if (!ModOverrides_ValueOwnedByNamespace(pszValue, pszNamespace))
	{
		pszWhy = "sound target is not in the mod namespace";
		return false;
	}
	return true;
}

// The wire hash of a Miles event name: FNV-1a multiply-then-XOR, A-Z lowered, '.' -> '_'.
inline uint64_t ModOverrides_SoundEventHash(const char* const pszName)
{
	if (!pszName)
		return 0;
	uint64_t hash = 0xCBF29CE484222325ULL;
	static const uint64_t kPrime = 0x100000001B3ULL;
	for (const unsigned char* p = reinterpret_cast<const unsigned char*>(pszName); *p; ++p)
	{
		unsigned char c = *p;
		if (c >= 'A' && c <= 'Z')
			c = static_cast<unsigned char>(c + 32);
		else if (c == '.')
			c = '_';
		hash = c ^ (kPrime * hash);
	}
	return hash;
}

inline bool ModOverrides_IsWeaponPatchField(const char* const pszName)
{
	if (!pszName || !pszName[0])
		return false;

	const size_t nLen = strlen(pszName);
	if (nLen > 64)
		return false;

	const char c0 = pszName[0];
	if (!((c0 >= 'a' && c0 <= 'z') || (c0 >= 'A' && c0 <= 'Z') || c0 == '_'))
		return false;

	for (const char* p = pszName + 1; *p; ++p)
	{
		const char c = *p;
		if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_')
			continue;
		return false;
	}
	return true;
}

inline bool ModOverrides_ParsePatchNumber(const char* const pszNum, double& outValue)
{
	if (!pszNum)
		return false;

	const size_t nLen = strlen(pszNum);
	if (nLen < 1 || nLen > 12)
		return false;

	bool bDigit = false;
	bool bDot = false;
	for (size_t i = 0; i < nLen; ++i)
	{
		const char c = pszNum[i];
		if (c == '-' && i == 0)
			continue;
		if (c >= '0' && c <= '9')
		{
			bDigit = true;
			continue;
		}
		if (c == '.' && !bDot)
		{
			bDot = true;
			continue;
		}
		return false;
	}
	if (!bDigit)
		return false;

	char szBuf[16];
	memcpy(szBuf, pszNum, nLen);
	szBuf[nLen] = '\0';
	char* pEnd = nullptr;
	const double value = strtod(szBuf, &pEnd);
	if (pEnd != szBuf + nLen || !std::isfinite(value))
		return false;

	outValue = value;
	return true;
}

inline bool ModOverrides_ParsePatchValue(const char* const pszRaw, std::string& op, double& outValue)
{
	if (!pszRaw || !pszRaw[0])
		return false;

	const char* pszNum = pszRaw;
	const char* pszOp = "set";
	if (!strncmp(pszRaw, "set:", 4))
		pszNum = pszRaw + 4;
	else if (!strncmp(pszRaw, "add:", 4))
	{
		pszOp = "add";
		pszNum = pszRaw + 4;
	}
	else if (!strncmp(pszRaw, "mul:", 4))
	{
		pszOp = "mul";
		pszNum = pszRaw + 4;
	}

	if (!ModOverrides_ParsePatchNumber(pszNum, outValue))
		return false;

	op = pszOp;
	return true;
}

struct ModOverridesToken_t
{
	enum eKind : int
	{
		STR,
		WORD,
		LBRACE,
		RBRACE,
	} kind;
	size_t begin;
	size_t end;
	size_t innerBegin;
	size_t innerEnd;
};

inline bool ModOverrides_NextToken(const std::string& text, size_t& i, ModOverridesToken_t& tok)
{
	const size_t n = text.size();
	for (;;)
	{
		while (i < n)
		{
			const char c = text[i];
			if (c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\f' || c == '\v')
			{
				++i;
				continue;
			}
			if (c == '/' && i + 1 < n && text[i + 1] == '/')
			{
				i += 2;
				while (i < n && text[i] != '\n')
					++i;
				continue;
			}
			if (c == '/' && i + 1 < n && text[i + 1] == '*')
			{
				i += 2;
				while (i + 1 < n && !(text[i] == '*' && text[i + 1] == '/'))
					++i;
				i = (i + 1 < n) ? i + 2 : n;
				continue;
			}
			break;
		}
		break;
	}

	if (i >= n)
		return false;

	const char c = text[i];
	if (c == '{')
	{
		tok.kind = ModOverridesToken_t::LBRACE;
		tok.begin = tok.innerBegin = i;
		++i;
		tok.end = tok.innerEnd = i;
		return true;
	}
	if (c == '}')
	{
		tok.kind = ModOverridesToken_t::RBRACE;
		tok.begin = tok.innerBegin = i;
		++i;
		tok.end = tok.innerEnd = i;
		return true;
	}
	if (c == '"')
	{
		tok.kind = ModOverridesToken_t::STR;
		tok.begin = i++;
		tok.innerBegin = i;
		while (i < n)
		{
			if (text[i] == '\\' && i + 1 < n)
			{
				i += 2;
				continue;
			}
			if (text[i] == '"')
				break;
			++i;
		}
		tok.innerEnd = i;
		if (i < n)
			++i;
		tok.end = i;
		return true;
	}

	tok.kind = ModOverridesToken_t::WORD;
	tok.begin = tok.innerBegin = i;
	while (i < n)
	{
		const char d = text[i];
		if (d == ' ' || d == '\t' || d == '\r' || d == '\n' || d == '\f' || d == '\v'
			|| d == '"' || d == '{' || d == '}')
			break;
		if (d == '/' && i + 1 < n && (text[i + 1] == '/' || text[i + 1] == '*'))
			break;
		++i;
	}
	tok.end = tok.innerEnd = i;
	return true;
}

inline bool ModOverrides_TokenEquals(const std::string& text, const ModOverridesToken_t& tok,
	const char* const pszWanted)
{
	const size_t n = tok.innerEnd - tok.innerBegin;
	const size_t nWanted = strlen(pszWanted);
	if (n != nWanted)
		return false;
	if (n == 0)
		return true;
	return _strnicmp(text.data() + tok.innerBegin, pszWanted, n) == 0;
}

inline bool ModOverrides_TokenToString(const std::string& text, const ModOverridesToken_t& tok,
	std::string& out, const size_t nMaxLen)
{
	const size_t n = tok.innerEnd - tok.innerBegin;
	if (n > nMaxLen)
		return false;
	out.assign(text.data() + tok.innerBegin, n);
	return true;
}

inline bool ModOverrides_TokenToNumber(const std::string& text, const ModOverridesToken_t& tok, double& outValue)
{
	const size_t n = tok.innerEnd - tok.innerBegin;
	if (n == 0 || n >= 64)
		return false;

	char szBuf[64];
	memcpy(szBuf, text.data() + tok.innerBegin, n);
	szBuf[n] = '\0';

	char* pEnd = nullptr;
	const double value = strtod(szBuf, &pEnd);
	if (pEnd != szBuf + n || !std::isfinite(value))
		return false;

	outValue = value;
	return true;
}

inline bool ModOverrides_PatchWeaponField(std::string& text, const char* const pszField, const char* const pszOp,
	const double flPatch, double& outResult)
{
	size_t i = 0;
	int depth = 0;
	bool inWeaponData = false;
	ModOverridesToken_t tok;

	while (ModOverrides_NextToken(text, i, tok))
	{
		if (tok.kind == ModOverridesToken_t::LBRACE)
		{
			++depth;
			continue;
		}
		if (tok.kind == ModOverridesToken_t::RBRACE)
		{
			if (depth > 0)
				--depth;
			if (inWeaponData && depth < 1)
				inWeaponData = false;
			continue;
		}

		const size_t iAfterKey = i;
		ModOverridesToken_t val;
		if (!ModOverrides_NextToken(text, i, val))
			break;

		if (val.kind == ModOverridesToken_t::LBRACE)
		{
			++depth;
			if (!inWeaponData && depth == 1 && ModOverrides_TokenEquals(text, tok, "WeaponData"))
				inWeaponData = true;
			continue;
		}
		if (val.kind == ModOverridesToken_t::RBRACE)
		{
			i = iAfterKey;
			continue;
		}

		if (!inWeaponData || depth != 1 || !ModOverrides_TokenEquals(text, tok, pszField))
			continue;

		double current = 0.0;
		if (!ModOverrides_TokenToNumber(text, val, current))
			continue;

		double result;
		if (!_stricmp(pszOp, "add"))
			result = current + flPatch;
		else if (!_stricmp(pszOp, "mul"))
			result = current * flPatch;
		else
			result = flPatch;

		if (!std::isfinite(result))
			return false;

		char szResult[64];
		ModOverrides_FormatNumber(result, szResult, sizeof(szResult));

		const size_t nSpanBegin = val.kind == ModOverridesToken_t::STR ? val.innerBegin : val.begin;
		const size_t nSpanEnd = val.kind == ModOverridesToken_t::STR ? val.innerEnd : val.end;
		text.replace(nSpanBegin, nSpanEnd - nSpanBegin, szResult);
		outResult = result;
		return true;
	}

	return false;
}

inline bool ModOverrides_ParseWeaponPatchText(const std::string& text,
	std::vector<ModOverridesWeaponPatch_t>& outPatches, int& nWeapons, const char*& pszWhy)
{
	size_t i = 0;
	ModOverridesToken_t tok;

	if (!ModOverrides_NextToken(text, i, tok)
		|| (tok.kind != ModOverridesToken_t::STR && tok.kind != ModOverridesToken_t::WORD)
		|| !ModOverrides_TokenEquals(text, tok, "Weapons"))
	{
		pszWhy = "expected a Weapons block";
		return false;
	}

	if (!ModOverrides_NextToken(text, i, tok) || tok.kind != ModOverridesToken_t::LBRACE)
	{
		pszWhy = "expected '{' after Weapons";
		return false;
	}

	for (;;)
	{
		if (!ModOverrides_NextToken(text, i, tok))
		{
			pszWhy = "unexpected end of file";
			return false;
		}
		if (tok.kind == ModOverridesToken_t::RBRACE)
			break;
		if (tok.kind != ModOverridesToken_t::STR && tok.kind != ModOverridesToken_t::WORD)
		{
			pszWhy = "expected a weapon class";
			return false;
		}

		std::string weapon;
		if (!ModOverrides_TokenToString(text, tok, weapon, 64) || !ModOverrides_IsWeaponClassName(weapon.c_str()))
		{
			pszWhy = "invalid weapon class";
			return false;
		}

		if (++nWeapons > 32)
		{
			pszWhy = "too many weapons";
			return false;
		}

		if (!ModOverrides_NextToken(text, i, tok) || tok.kind != ModOverridesToken_t::LBRACE)
		{
			pszWhy = "expected '{' after weapon class";
			return false;
		}

		int nFields = 0;
		for (;;)
		{
			if (!ModOverrides_NextToken(text, i, tok))
			{
				pszWhy = "unexpected end of file in weapon block";
				return false;
			}
			if (tok.kind == ModOverridesToken_t::RBRACE)
				break;
			if (tok.kind != ModOverridesToken_t::STR && tok.kind != ModOverridesToken_t::WORD)
			{
				pszWhy = "expected a field name";
				return false;
			}

			std::string field;
			if (!ModOverrides_TokenToString(text, tok, field, 64) || !ModOverrides_IsWeaponPatchField(field.c_str()))
			{
				pszWhy = "invalid field name";
				return false;
			}

			if (!ModOverrides_NextToken(text, i, tok)
				|| (tok.kind != ModOverridesToken_t::STR && tok.kind != ModOverridesToken_t::WORD))
			{
				pszWhy = "expected a field value";
				return false;
			}

			std::string rawValue;
			if (!ModOverrides_TokenToString(text, tok, rawValue, 32))
			{
				pszWhy = "field value too long";
				return false;
			}

			ModOverridesWeaponPatch_t patch;
			patch.weapon = weapon;
			patch.field = field;
			if (!ModOverrides_ParsePatchValue(rawValue.c_str(), patch.op, patch.value))
			{
				pszWhy = "invalid field value";
				return false;
			}

			if (++nFields > 64)
			{
				pszWhy = "too many fields";
				return false;
			}

			outPatches.push_back(patch);
		}

		if (nFields == 0)
		{
			pszWhy = "weapon block has no fields";
			return false;
		}
	}

	if (ModOverrides_NextToken(text, i, tok))
	{
		pszWhy = "trailing tokens after Weapons block";
		return false;
	}
	return true;
}

#endif // MOD_OVERRIDES_UTIL_H
