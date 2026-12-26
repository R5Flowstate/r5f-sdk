#ifndef SCRIPT_DEV_ERROR_H
#define SCRIPT_DEV_ERROR_H

#include <cctype>
#include <cstddef>
#include <cstring>

static inline bool ScriptDev_IsPathDelim(const char c)
{
	return c == '\0' || c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '"' || c == '\''
		|| c == '(' || c == ')' || c == '[' || c == ']' || c == ',' || c == ';' || c == '=' || c == ':';
}

static inline bool ScriptDev_ExtractErrorSite(const char* const pszText, char* const pszPath,
	const size_t nPathSize, unsigned long long& nLine)
{
	nLine = 0;
	if (pszPath && nPathSize)
		pszPath[0] = '\0';
	if (!pszText || !pszPath || !nPathSize)
		return false;

	const char* pFound = nullptr;
	size_t nFound = 0;
	for (const char* p = pszText; *p; ++p)
	{
		size_t nExt = 0;
		if (!_strnicmp(p, ".gnut", 5))
			nExt = 5;
		else if (!_strnicmp(p, ".nut", 4))
			nExt = 4;
		else
			continue;

		const unsigned char cNext = static_cast<unsigned char>(p[nExt]);
		if (isalnum(cNext) || cNext == '_' || cNext == '.')
			continue;

		const char* pStart = p;
		while (pStart > pszText && !ScriptDev_IsPathDelim(pStart[-1]))
			--pStart;

		pFound = pStart;
		nFound = static_cast<size_t>((p + nExt) - pStart);
		break;
	}
	if (!pFound || !nFound)
		return false;

	const size_t nCopy = nFound < nPathSize - 1 ? nFound : nPathSize - 1;
	memcpy(pszPath, pFound, nCopy);
	pszPath[nCopy] = '\0';

	const char* const pAfter = pFound + nFound;
	for (const char* q = pAfter; *q && (q - pAfter) < 96; ++q)
	{
		if (_strnicmp(q, "line", 4) != 0)
			continue;
		q += 4;
		while (*q == ' ' || *q == '\t' || *q == '=' || *q == '(' || *q == '[' || *q == ':')
			++q;
		if (*q < '0' || *q > '9')
			continue;
		unsigned long long n = 0;
		while (*q >= '0' && *q <= '9' && n < 100000000ULL)
			n = n * 10 + static_cast<unsigned long long>(*q++ - '0');
		nLine = n;
		break;
	}
	return true;
}

#endif // SCRIPT_DEV_ERROR_H
