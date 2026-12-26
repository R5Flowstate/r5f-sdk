#pragma once

// Mod compile constants: validation and the per-file source rewrite shared by the
// dedi and the S30 client. Names become literals in place: the dedi compiler takes
// one const per line, so declarations would move every line number after them.

#include <stddef.h>
#include <string>
#include <vector>

struct ModConstValue_t
{
	std::string name;
	bool value;
};

inline bool ModConsts_NameShapeOk(const char* s, size_t n)
{
	if (!s || n < 3 || n > 64)
		return false;
	if (s[0] < 'A' || s[0] > 'Z')
		return false;
	for (size_t i = 1; i < n; ++i)
	{
		const char c = s[i];
		if (!((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_'))
			return false;
	}
	return true;
}

inline bool ModConsts_NameReserved(const char* s, size_t n)
{
	static const char* const kReserved[] =
	{
		"SERVER", "CLIENT", "UI", "SP", "MP", "DEV", "DEVELOPER", "LISTEN_SERVER", "FLOWSTATE_MOD_ID",
	};
	for (const char* r : kReserved)
	{
		size_t m = 0;
		while (r[m])
			++m;
		if (n == m && !memcmp(s, r, m))
			return true;
	}
	if (n >= 5 && !memcmp(s + n - 5, "_PROG", 5))
		return true;
	if (n >= 4 && !memcmp(s, "MAP_", 4))
		return true;
	if (n >= 9 && !memcmp(s, "GAMEMODE_", 9))
		return true;
	return false;
}

inline bool ModConsts_NameOk(const char* s, size_t n)
{
	return ModConsts_NameShapeOk(s, n) && !ModConsts_NameReserved(s, n);
}

inline bool ModConsts_HasPluginPrefix(const char* s, size_t n)
{
	if (!s || n < 7)
		return false;
	static const char kPlugin[] = "plugin:";
	for (size_t i = 0; i < 7; ++i)
	{
		char a = s[i];
		if (a >= 'A' && a <= 'Z')
			a = static_cast<char>(a - 'A' + 'a');
		if (a != kPlugin[i])
			return false;
	}
	return true;
}

inline bool ModConsts_TargetOk(const char* s, size_t n)
{
	if (!s || n < 1 || n > 128)
		return false;
	for (size_t i = 0; i < n; ++i)
	{
		const unsigned char c = static_cast<unsigned char>(s[i]);
		if (c < 0x21 || c > 0x7e)
			return false;
		if (c == '"' || c == '\'' || c == '\\' || c == '/')
			return false;
	}
	if (ModConsts_HasPluginPrefix(s, n))
	{
		if (n <= 7)
			return false;
		for (size_t i = 7; i < n; ++i)
		{
			const char c = s[i];
			if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9')
				|| c == '.' || c == '_' || c == '-'))
				return false;
		}
		return true;
	}
	for (size_t i = 0; i < n; ++i)
	{
		const char c = s[i];
		if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9')
			|| c == '.' || c == '_' || c == '-'))
			return false;
	}
	return true;
}

inline bool ModConsts_IsPluginTarget(const std::string& target, std::string& outId)
{
	outId.clear();
	if (!ModConsts_HasPluginPrefix(target.c_str(), target.size()) || target.size() <= 7)
		return false;
	outId = target.substr(7);
	return !outId.empty();
}

// Returns the end of the comment or string that starts at i, or i.
inline size_t ModConsts_SkipLiteral(const std::string& text, size_t i)
{
	const size_t n = text.size();
	const char c = text[i];
	const char next = i + 1 < n ? text[i + 1] : '\0';
	if (c == '/' && next == '/')
	{
		const size_t e = text.find('\n', i);
		return e == std::string::npos ? n : e;
	}
	if (c == '/' && next == '*')
	{
		const size_t e = text.find("*/", i + 2);
		return e == std::string::npos ? n : e + 2;
	}
	if (c == '@' && next == '"')
	{
		for (i += 2; i < n; ++i)
		{
			if (text[i] != '"')
				continue;
			if (i + 1 < n && text[i + 1] == '"')
				++i;
			else
				return i + 1;
		}
		return n;
	}
	if (c == '"' || c == '\'')
	{
		for (++i; i < n && text[i] != c; ++i)
		{
			if (text[i] == '\\')
				++i;
		}
		return i < n ? i + 1 : n;
	}
	return i;
}

inline bool ModConsts_IsWordChar(const char c)
{
	return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_';
}

inline void ModConsts_EscapeId(const std::string& id, std::string& out)
{
	for (const char c : id)
	{
		if (c == '"' || c == '\\')
			out += '\\';
		if (static_cast<unsigned char>(c) >= 0x20 && static_cast<unsigned char>(c) <= 0x7e)
			out += c;
	}
}

// bools are the manifest constants with their resolved values. bModId also replaces
// FLOWSTATE_MOD_ID. False when the text names none of them; out is then untouched.
inline bool ModConsts_Rewrite(const std::string& text, const std::vector<ModConstValue_t>& bools,
	const std::string& modId, bool bModId, std::string& out)
{
	std::string result;
	size_t nCopied = 0;
	for (size_t i = 0; i < text.size();)
	{
		const size_t nSkip = ModConsts_SkipLiteral(text, i);
		if (nSkip != i)
		{
			i = nSkip;
			continue;
		}
		if (!ModConsts_IsWordChar(text[i]))
		{
			++i;
			continue;
		}
		const size_t nStart = i;
		while (i < text.size() && ModConsts_IsWordChar(text[i]))
			++i;
		// A member of the same name is not the constant.
		if (nStart && text[nStart - 1] == '.')
			continue;
		std::string literal;
		if (bModId && !text.compare(nStart, i - nStart, "FLOWSTATE_MOD_ID"))
		{
			literal = "\"";
			ModConsts_EscapeId(modId, literal);
			literal += '"';
		}
		else
		{
			for (const ModConstValue_t& b : bools)
			{
				if (!text.compare(nStart, i - nStart, b.name))
				{
					literal = b.value ? "true" : "false";
					break;
				}
			}
			if (literal.empty())
				continue;
		}
		result.append(text, nCopied, nStart - nCopied);
		result += literal;
		nCopied = i;
	}
	if (!nCopied)
		return false;
	result.append(text, nCopied, std::string::npos);
	out.swap(result);
	return true;
}
