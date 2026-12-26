#ifndef CORE_S30_PATTERN_H
#define CORE_S30_PATTERN_H
//=============================================================================//
//
// Purpose: byte-signature search over the host image's .text for client_s30.
//
// Stricter than the S21 CMemory search on purpose: a signature counts only when
// it matches exactly once. A second match means the signature no longer pins
// the function, and the caller gets null instead of the first hit.
//
//=============================================================================//
#include <windows.h>
#include <cstdint>
#include <cstring>
#include "s30_image.h"

// Parses "48 8B ?? 05" into bytes + mask. Returns the byte count, 0 on error.
inline size_t S30Pattern_Parse(const char* pszPattern, uint8_t* pBytes, bool* pMask, size_t nMax)
{
	size_t n = 0;
	for (const char* p = pszPattern; *p;)
	{
		if (*p == ' ')
		{
			++p;
			continue;
		}
		if (n >= nMax)
			return 0;
		if (*p == '?')
		{
			pMask[n] = false;
			pBytes[n++] = 0;
			while (*p == '?')
				++p;
			continue;
		}
		char sz[3] = { p[0], p[1], 0 };
		pBytes[n] = static_cast<uint8_t>(strtoul(sz, nullptr, 16));
		pMask[n++] = true;
		p += 2;
	}
	return n;
}

// Boot timing: how many whole-.text scans ran.
inline volatile LONG g_nS30PatternScans = 0;

struct S30PatternText_t
{
	uint8_t* pStart;
	size_t nSize;
	size_t nHistogram[256]; // byte frequency, picks each signature's rarest fixed byte as the memchr anchor
};

inline BOOL CALLBACK S30Pattern_InitText(PINIT_ONCE, PVOID pParam, PVOID*)
{
	S30PatternText_t* const pText = static_cast<S30PatternText_t*>(pParam);
	const uintptr_t base = S30Image_Base();
	const auto* pNt = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + reinterpret_cast<const IMAGE_DOS_HEADER*>(base)->e_lfanew);
	const IMAGE_SECTION_HEADER* pSec = IMAGE_FIRST_SECTION(pNt);
	for (WORD i = 0; i < pNt->FileHeader.NumberOfSections; ++i, ++pSec)
	{
		if (memcmp(pSec->Name, ".text", 5) != 0)
			continue;
		pText->pStart = reinterpret_cast<uint8_t*>(base + pSec->VirtualAddress);
		pText->nSize = pSec->Misc.VirtualSize;
		for (size_t n = 0; n < pText->nSize; ++n)
			++pText->nHistogram[pText->pStart[n]];
		break;
	}
	return TRUE;
}

inline const S30PatternText_t& S30Pattern_Text(void)
{
	static S30PatternText_t s_text = {};
	static INIT_ONCE s_once = INIT_ONCE_STATIC_INIT;
	InitOnceExecuteOnce(&s_once, S30Pattern_InitText, &s_text, nullptr);
	return s_text;
}

// Visits matches in .text in address order until pfnVisit returns false. Returns the number visited.
template <typename Visit_t>
inline int S30Pattern_Scan(const char* pszPattern, Visit_t&& pfnVisit)
{
	uint8_t bytes[256];
	bool mask[256];
	const size_t nLen = S30Pattern_Parse(pszPattern, bytes, mask, sizeof(bytes));
	const S30PatternText_t& text = S30Pattern_Text();
	if (!nLen || !text.pStart || nLen > text.nSize)
		return 0;
	InterlockedIncrement(&g_nS30PatternScans);

	size_t nAnchor = nLen;
	for (size_t i = 0; i < nLen; ++i)
		if (mask[i] && (nAnchor == nLen || text.nHistogram[bytes[i]] < text.nHistogram[bytes[nAnchor]]))
			nAnchor = i;

	int nFound = 0;
	if (nAnchor == nLen)
	{
		// All wildcards: every offset matches.
		for (size_t off = 0; off + nLen <= text.nSize; ++off)
		{
			++nFound;
			if (!pfnVisit(text.pStart + off))
				break;
		}
		return nFound;
	}

	const uint8_t* p = text.pStart + nAnchor;
	const uint8_t* const pLast = text.pStart + text.nSize - nLen + nAnchor;
	while (p <= pLast)
	{
		const uint8_t* const pHit = static_cast<const uint8_t*>(memchr(p, bytes[nAnchor], static_cast<size_t>(pLast - p) + 1));
		if (!pHit)
			break;
		const uint8_t* const pCandidate = pHit - nAnchor;
		size_t k = 0;
		while (k < nLen && (!mask[k] || pCandidate[k] == bytes[k]))
			++k;
		if (k == nLen)
		{
			++nFound;
			if (!pfnVisit(const_cast<uint8_t*>(pCandidate)))
				break;
		}
		p = pHit + 1;
	}
	return nFound;
}

// The single match of a signature in the host .text, or null (none, or more than one).
inline uint8_t* S30Pattern_FindUnique(const char* pszPattern, int* pnMatches = nullptr)
{
	uint8_t* pFound = nullptr;
	const int nMatches = S30Pattern_Scan(pszPattern, [&](uint8_t* pHit)
	{
		if (!pFound)
			pFound = pHit;
		return pFound == pHit;
	});
	if (pnMatches)
		*pnMatches = nMatches;
	return nMatches == 1 ? pFound : nullptr;
}

// Every match of a signature in the host .text (up to nMax); returns the count found.
inline int S30Pattern_FindAll(const char* pszPattern, uint8_t** ppOut, int nMax)
{
	if (nMax <= 0)
		return 0;
	int nFound = 0;
	S30Pattern_Scan(pszPattern, [&](uint8_t* pHit)
	{
		ppOut[nFound++] = pHit;
		return nFound < nMax;
	});
	return nFound;
}

inline uintptr_t S30Pattern_Rva(const void* pAddress)
{
	return reinterpret_cast<uintptr_t>(pAddress) - S30Image_Base();
}

#endif // CORE_S30_PATTERN_H
