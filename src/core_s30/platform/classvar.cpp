//=============================================================================//
//
// Purpose: local player class-var reads for the S30 overlay (see the header).
//
// Every global comes out of the engine's `set` handler, which reads the same
// tables, player slot and block offsets this file needs. The overlay draws on
// the render thread while the game thread may rebuild the block, so every read
// of game memory is fault-guarded.
//
//=============================================================================//
#include <windows.h>
#include <cstdio>
#include <cstring>
#include "classvar.h"
#include "s30_log.h"
#include "s30_pattern.h"

static const char* const s_pszPatternSetHandler =
	"4C 8B DC 41 56 48 81 EC 70 02 00 00 8B 05 ?? ?? ?? ?? 4C 8B F1 83 F8 FF 0F 84";

// Table: +0x08 slots { u16 type; u16 nameOff; u32 offset }, +0x10 u16 slot index (stride 4), +0x1C count, +0x38 name pool.
static const ptrdiff_t s_nTabEntries = 0x08;
static const ptrdiff_t s_nTabIndex = 0x10;
static const ptrdiff_t s_nTabCount = 0x1C;
static const ptrdiff_t s_nTabPool = 0x38;
static const uint32_t s_nTabMax = 4096;
static const size_t s_nNameMax = 64;

static const size_t s_nPlayerArrayStride = 0x20;
static const ptrdiff_t s_nPlayerEntrySerial = 0x8;

static bool s_bResolved = false;
static bool s_bUsable = false;
static void** s_ppTablePrimary = nullptr;
static void** s_ppTableSecondary = nullptr;
static int32_t* s_pSecondaryBase = nullptr;
static int32_t* s_pSecondaryStride = nullptr;
static uint32_t* s_pLocalPlayerSlot = nullptr;
static uintptr_t s_nPlayerArray = 0;
static uint32_t s_nOffBlock = 0;
static uint32_t s_nOffBlockCount = 0;
static uint32_t s_nOffSelector = 0;

static bool ClassVar_OpcodeAt(const uint8_t* pSite, const char* pszOpcode)
{
	uint8_t bytes[8];
	bool mask[8];
	const size_t nLen = S30Pattern_Parse(pszOpcode, bytes, mask, sizeof(bytes));
	return nLen && memcmp(pSite, bytes, nLen) == 0;
}

static uintptr_t ClassVar_Rip(const uint8_t* pSite, int nDispOffset, int nInsnLen)
{
	return reinterpret_cast<uintptr_t>(pSite) + nInsnLen + *reinterpret_cast<const int32_t*>(pSite + nDispOffset);
}

bool S30ClassVar_Init(void)
{
	if (s_bResolved)
		return s_bUsable;
	s_bResolved = true;

	int nMatches = 0;
	const uint8_t* const pHandler = S30Pattern_FindUnique(s_pszPatternSetHandler, &nMatches);
	if (!pHandler)
	{
		S30Log("[CLASSVAR] set handler not found (%d matches) -- Movement Lab disabled\n", nMatches);
		return false;
	}

	if (!ClassVar_OpcodeAt(pHandler + 0x0C, "8B 05") || !ClassVar_OpcodeAt(pHandler + 0x21, "48 8D 05")
		|| !ClassVar_OpcodeAt(pHandler + 0x55, "41 83 BD") || !ClassVar_OpcodeAt(pHandler + 0x61, "49 8B BD")
		|| !ClassVar_OpcodeAt(pHandler + 0x71, "41 0F B6 95") || !ClassVar_OpcodeAt(pHandler + 0x7E, "0F AF 15")
		|| !ClassVar_OpcodeAt(pHandler + 0x85, "8B 0D") || !ClassVar_OpcodeAt(pHandler + 0xCE, "48 8B 15")
		|| !ClassVar_OpcodeAt(pHandler + 0xDD, "48 8B 3D"))
	{
		S30Log("[CLASSVAR] set handler at +0x%llX has an unexpected layout -- Movement Lab disabled\n",
			static_cast<unsigned long long>(S30Pattern_Rva(pHandler)));
		return false;
	}

	s_pLocalPlayerSlot = reinterpret_cast<uint32_t*>(ClassVar_Rip(pHandler + 0x0C, 2, 6));
	s_nPlayerArray = ClassVar_Rip(pHandler + 0x21, 3, 7);
	s_nOffBlockCount = *reinterpret_cast<const uint32_t*>(pHandler + 0x55 + 3);
	s_nOffBlock = *reinterpret_cast<const uint32_t*>(pHandler + 0x61 + 3);
	s_nOffSelector = *reinterpret_cast<const uint32_t*>(pHandler + 0x71 + 4);
	s_pSecondaryStride = reinterpret_cast<int32_t*>(ClassVar_Rip(pHandler + 0x7E, 3, 7));
	s_pSecondaryBase = reinterpret_cast<int32_t*>(ClassVar_Rip(pHandler + 0x85, 2, 6));
	s_ppTablePrimary = reinterpret_cast<void**>(ClassVar_Rip(pHandler + 0xCE, 3, 7));
	s_ppTableSecondary = reinterpret_cast<void**>(ClassVar_Rip(pHandler + 0xDD, 3, 7));
	s_bUsable = true;

	S30Log("[CLASSVAR] resolved via set handler +0x%llX (block +0x%X, count +0x%X, selector +0x%X)\n",
		static_cast<unsigned long long>(S30Pattern_Rva(pHandler)), s_nOffBlock, s_nOffBlockCount, s_nOffSelector);
	return true;
}

static uintptr_t ClassVar_LocalPlayer(void)
{
	const uint32_t nSlot = *s_pLocalPlayerSlot;
	if (nSlot == UINT32_MAX)
		return 0;
	const uintptr_t nEntry = s_nPlayerArray + static_cast<uint16_t>(nSlot) * s_nPlayerArrayStride;
	if (*reinterpret_cast<const uint32_t*>(nEntry + s_nPlayerEntrySerial) != (nSlot >> 16))
		return 0;
	return *reinterpret_cast<const uintptr_t*>(nEntry);
}

static int ClassVar_PoseIndexRaw(uintptr_t nPlayer)
{
	if (*reinterpret_cast<const int32_t*>(nPlayer + s_nOffBlockCount) > 0)
		return (*reinterpret_cast<const uint8_t*>(nPlayer + s_nOffSelector) >> 1) & 1;
	return 2;
}

// A negative base flags an indirection: its low 31 bits locate a dword in the block holding the displacement.
static uintptr_t ClassVar_SecondaryBase(uintptr_t nPlayer, uintptr_t nBlock)
{
	const uint32_t nStride = static_cast<uint32_t>(ClassVar_PoseIndexRaw(nPlayer)) * static_cast<uint32_t>(*s_pSecondaryStride);
	const int32_t nBase = *s_pSecondaryBase;
	if (nBase < 0)
		return nBlock + *reinterpret_cast<const uint32_t*>(nBlock + static_cast<uint32_t>(nBase & 0x7FFFFFFF) + 4) + nStride;
	return nBlock + static_cast<uint32_t>(nBase) + nStride;
}

static uintptr_t ClassVar_FieldAddressRaw(const S30ClassVarField_t& field)
{
	const uintptr_t nPlayer = ClassVar_LocalPlayer();
	if (!nPlayer)
		return 0;
	const uintptr_t nBlock = *reinterpret_cast<const uintptr_t*>(nPlayer + s_nOffBlock);
	if (!nBlock)
		return 0;
	const uintptr_t nBase = field.bSecondary ? ClassVar_SecondaryBase(nPlayer, nBlock) : nBlock;
	return nBase + (field.nOffset & 0xFFFFFF);
}

static int ClassVar_EnumTableRaw(void* pTable, bool bSecondary, S30ClassVarField_t* pOut, int nMax)
{
	if (!pTable || nMax <= 0)
		return 0;
	const uintptr_t nTable = reinterpret_cast<uintptr_t>(pTable);
	const uintptr_t nEntries = *reinterpret_cast<const uintptr_t*>(nTable + s_nTabEntries);
	const uintptr_t nIndex = *reinterpret_cast<const uintptr_t*>(nTable + s_nTabIndex);
	const uint32_t nCount = *reinterpret_cast<const uint32_t*>(nTable + s_nTabCount);
	const char* const pszPool = *reinterpret_cast<const char* const*>(nTable + s_nTabPool);
	if (!nEntries || !nIndex || !pszPool || !nCount || nCount > s_nTabMax)
		return 0;

	int nOut = 0;
	for (uint32_t i = 0; i < nCount && nOut < nMax; ++i)
	{
		const uint16_t nSlot = *reinterpret_cast<const uint16_t*>(nIndex + static_cast<uintptr_t>(i) * 4);
		const uintptr_t nRec = nEntries + static_cast<uintptr_t>(nSlot) * 8;
		const uint16_t nType = *reinterpret_cast<const uint16_t*>(nRec);
		const uint16_t nNameOff = *reinterpret_cast<const uint16_t*>(nRec + 2);
		const uint32_t nOff = *reinterpret_cast<const uint32_t*>(nRec + 4);
		if (nType > 7 || !nNameOff || (nOff >> 24))
			continue;
		const char* const pszName = pszPool + nNameOff;
		const size_t nLen = strnlen(pszName, s_nNameMax);
		if (!nLen || nLen >= s_nNameMax)
			continue;
		pOut[nOut].pszName = pszName;
		pOut[nOut].nType = nType;
		pOut[nOut].nOffset = nOff & 0xFFFFFF;
		pOut[nOut].bSecondary = bSecondary;
		++nOut;
	}
	return nOut;
}

static int ClassVar_EnumGuarded(S30ClassVarField_t* pOut, int nMax)
{
	__try
	{
		int nOut = ClassVar_EnumTableRaw(*s_ppTablePrimary, false, pOut, nMax);
		nOut += ClassVar_EnumTableRaw(*s_ppTableSecondary, true, pOut + nOut, nMax - nOut);
		return nOut;
	}
	__except (EXCEPTION_EXECUTE_HANDLER)
	{
		return 0;
	}
}

int S30ClassVar_EnumFields(S30ClassVarField_t* pOut, int nMax)
{
	if (!pOut || nMax <= 0 || !S30ClassVar_Init())
		return 0;
	const int nOut = ClassVar_EnumGuarded(pOut, nMax);
	if (!nOut)
		S30Log("[CLASSVAR] enum gave no fields (tables not built yet?)\n");
	return nOut;
}

uintptr_t S30ClassVar_LocalPlayer(void)
{
	return S30ClassVar_Init() ? ClassVar_LocalPlayer() : 0;
}

uintptr_t S30ClassVar_LocalBlock(void)
{
	if (!S30ClassVar_Init())
		return 0;
	__try
	{
		const uintptr_t nPlayer = ClassVar_LocalPlayer();
		return nPlayer ? *reinterpret_cast<const uintptr_t*>(nPlayer + s_nOffBlock) : 0;
	}
	__except (EXCEPTION_EXECUTE_HANDLER)
	{
		return 0;
	}
}

int S30ClassVar_LocalPoseIndex(void)
{
	if (!S30ClassVar_Init())
		return -1;
	__try
	{
		const uintptr_t nPlayer = ClassVar_LocalPlayer();
		return nPlayer ? ClassVar_PoseIndexRaw(nPlayer) : -1;
	}
	__except (EXCEPTION_EXECUTE_HANDLER)
	{
		return -1;
	}
}

// Copies up to 12 bytes of the field, or a string field's text.
static bool ClassVar_CopyField(const S30ClassVarField_t& field, uint8_t* pRaw, char* pszText, size_t nTextLen)
{
	__try
	{
		const uintptr_t nAddr = ClassVar_FieldAddressRaw(field);
		if (!nAddr)
			return false;
		if (field.nType >= 5)
		{
			const char* const pszValue = *reinterpret_cast<const char* const*>(nAddr);
			if (!pszValue)
				return false;
			strncpy_s(pszText, nTextLen, pszValue, _TRUNCATE);
			return true;
		}
		static const size_t s_nSizes[5] = { 1, 4, 4, 8, 12 };
		memcpy(pRaw, reinterpret_cast<const void*>(nAddr), s_nSizes[field.nType]);
		return true;
	}
	__except (EXCEPTION_EXECUTE_HANDLER)
	{
		return false;
	}
}

bool S30ClassVar_ReadNumber(const S30ClassVarField_t& field, float* pflOut)
{
	if (!S30ClassVar_Init() || field.nType >= 5)
		return false;
	uint8_t raw[12] = {};
	char szUnused[4];
	if (!ClassVar_CopyField(field, raw, szUnused, sizeof(szUnused)))
		return false;
	if (field.nType == 0)
		*pflOut = raw[0] ? 1.0f : 0.0f;
	else if (field.nType == 1)
		*pflOut = static_cast<float>(*reinterpret_cast<const int32_t*>(raw));
	else
		*pflOut = *reinterpret_cast<const float*>(raw);
	return true;
}

const char* S30ClassVar_FormatValue(const S30ClassVarField_t& field, char* pszBuf, size_t nBufLen)
{
	uint8_t raw[12] = {};
	char szText[192] = {};
	if (!S30ClassVar_Init() || !ClassVar_CopyField(field, raw, szText, sizeof(szText)))
	{
		snprintf(pszBuf, nBufLen, "<unavailable>");
		return pszBuf;
	}
	const float* const pFlt = reinterpret_cast<const float*>(raw);
	switch (field.nType)
	{
	case 0: snprintf(pszBuf, nBufLen, "%s", raw[0] ? "true" : "false"); break;
	case 1: snprintf(pszBuf, nBufLen, "%i", *reinterpret_cast<const int32_t*>(raw)); break;
	case 2: snprintf(pszBuf, nBufLen, "%g", pFlt[0]); break;
	case 3: snprintf(pszBuf, nBufLen, "%g %g", pFlt[0], pFlt[1]); break;
	case 4: snprintf(pszBuf, nBufLen, "%g %g %g", pFlt[0], pFlt[1], pFlt[2]); break;
	default: snprintf(pszBuf, nBufLen, "\"%s\"", szText); break;
	}
	return pszBuf;
}
