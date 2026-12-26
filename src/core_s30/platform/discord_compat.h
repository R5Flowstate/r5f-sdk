#ifndef CORE_S30_DISCORD_COMPAT_S30_H
#define CORE_S30_DISCORD_COMPAT_S30_H
//=============================================================================//
//
// Purpose: the few tier0/tier1 helpers the Discord IPC transport uses, for a
// product that links neither.
//
//=============================================================================//
#include <windows.h>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include "s30_log.h"

// Characters actually written (never past the buffer), so "pos += ..." chains stay in bounds.
inline int Discord_Snprintf(char* pszDest, size_t nSize, const char* pszFormat, ...)
{
	if (!pszDest || !nSize)
		return 0;
	va_list args;
	va_start(args, pszFormat);
	const int n = vsnprintf(pszDest, nSize, pszFormat, args);
	va_end(args);
	if (n < 0)
	{
		pszDest[0] = '\0';
		return 0;
	}
	return n >= static_cast<int>(nSize) ? static_cast<int>(nSize) - 1 : n;
}

inline void Discord_StrCopy(char* pszDest, const char* pszSrc, size_t nSize)
{
	if (!pszDest || !nSize)
		return;
	strncpy_s(pszDest, nSize, pszSrc ? pszSrc : "", _TRUNCATE);
}

inline double Discord_Now(void)
{
	return static_cast<double>(GetTickCount64()) / 1000.0;
}

#endif // CORE_S30_DISCORD_COMPAT_S30_H
