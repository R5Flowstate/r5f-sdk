//===========================================================================//
//
// Purpose: Implementation of the CModule class.
//
//===========================================================================//
#include "tier0/memaddr.h"
#include "tier0/sigcache.h"

//-----------------------------------------------------------------------------
// Purpose: constructor
// Input: *szModuleName - 
//-----------------------------------------------------------------------------
CModule::CModule(const char* szModuleName)
{
	InitFromName(szModuleName);
}

//-----------------------------------------------------------------------------
// Purpose: constructor
// Input: *nModuleBase - 
//-----------------------------------------------------------------------------
CModule::CModule(const QWORD nModuleBase)
{
	InitFromBase(nModuleBase);
}

//-----------------------------------------------------------------------------
// Purpose: initializes class from module name
// Input: *szModuleName - 
//-----------------------------------------------------------------------------
void CModule::InitFromName(const char* szModuleName)
{
	m_pModuleBase = reinterpret_cast<QWORD>(GetModuleHandleA(szModuleName));

	if (!m_pModuleBase)
	{
		Assert(0);
		return;
	}

	m_nModuleSize = GetNTHeaders()->OptionalHeader.SizeOfImage;
	m_ModuleName = szModuleName;

	LoadSections();
}

//-----------------------------------------------------------------------------
// Purpose: initializes class from module base
// Input: *nModuleBase - 
//-----------------------------------------------------------------------------
void CModule::InitFromBase(const QWORD nModuleBase)
{
	m_pModuleBase = nModuleBase;

	if (!m_pModuleBase)
	{
		Assert(0);
		return;
	}

	m_nModuleSize = GetNTHeaders()->OptionalHeader.SizeOfImage;
	LoadSections();

	CHAR szModuleName[MAX_FILEPATH];
	DWORD m = GetModuleFileNameA(reinterpret_cast<HMODULE>(nModuleBase),
		szModuleName, sizeof(szModuleName));

	if ((m - 1) > (sizeof(szModuleName) - 2)) // Too small for buffer.
	{
		snprintf(szModuleName, sizeof(szModuleName),
			"module@%p", (void*)nModuleBase);
		m_ModuleName = szModuleName;
	}
	else
	{
		m_ModuleName = strrchr(szModuleName, '\\') + 1;
	}
}

//-----------------------------------------------------------------------------
// Purpose: initializes the default executable segments
//-----------------------------------------------------------------------------
void CModule::LoadSections()
{
	const IMAGE_NT_HEADERS64* pNTHeaders = GetNTHeaders();
	const IMAGE_SECTION_HEADER* hSection = IMAGE_FIRST_SECTION(pNTHeaders);

	for (WORD i = 0; i < pNTHeaders->FileHeader.NumberOfSections; i++)
	{
		// Capture each section.
		const IMAGE_SECTION_HEADER& hCurrentSection = hSection[i];
		m_ModuleSections.emplace(reinterpret_cast<const char*>(hCurrentSection.Name),
			ModuleSections_t(static_cast<QWORD>
			(m_pModuleBase + hCurrentSection.VirtualAddress), hCurrentSection.SizeOfRawData));
	}
}

//-----------------------------------------------------------------------------
// Purpose: copies .text once so later scans see the bytes as they were before
//          any detour or patch was applied
//-----------------------------------------------------------------------------
void CModule::CapturePristineCode(void)
{
	if (m_pPristineText)
		return;

	const ModuleSections_t* const pText = FindSectionByName(".text");
	if (!pText || !pText->IsSectionValid())
		return;

	// The SIMD scan loads 16 bytes past the last candidate; pad so it never
	// reads off the end of the heap block.
	constexpr size_t nPad = 64;
	uint8_t* const pCopy = new (std::nothrow) uint8_t[pText->m_nSectionSize + nPad];
	if (!pCopy)
		return;

	memcpy(pCopy, reinterpret_cast<const void*>(pText->m_pSectionBase), pText->m_nSectionSize);
	memset(pCopy + pText->m_nSectionSize, 0, nPad);

	m_nPristineTextBase = pText->m_pSectionBase;
	m_nPristineTextSize = pText->m_nSectionSize;
	m_pPristineText = pCopy;
}

//-----------------------------------------------------------------------------
// Purpose: returns the snapshot bytes for a live range, or nullptr when the
//          range is not fully inside the captured .text
//-----------------------------------------------------------------------------
const uint8_t* CModule::GetPristineView(const QWORD nAddress, const size_t nLen) const
{
	if (!m_pPristineText || nAddress < m_nPristineTextBase)
		return nullptr;

	const QWORD nOffset = nAddress - m_nPristineTextBase;
	if (nOffset > m_nPristineTextSize || nLen > m_nPristineTextSize - nOffset)
		return nullptr;

	return m_pPristineText + nOffset;
}

//-----------------------------------------------------------------------------
// Purpose: find array of bytes in process memory using SIMD instructions
// Input: *pPattern - 
// *szMask - 
// nPatternLen - 
// *moduleSection - 
// nOccurrence - 
// Output: CMemory
//-----------------------------------------------------------------------------
CMemory CModule::FindPatternSIMD(const uint8_t* pPattern, const char* pMask, const size_t nPatternLen,
								 const ModuleSections_t* moduleSection, const size_t nOccurrence) const
{
	const ModuleSections_t& executableCode = GetSectionByName(".text");

	if (!executableCode.IsSectionValid())
		return nullptr;

	const bool bSectionValid = moduleSection ? moduleSection->IsSectionValid() : false;

	const QWORD nBase = bSectionValid ?
		moduleSection->m_pSectionBase : executableCode.m_pSectionBase;
	const QWORD nSize = bSectionValid ?
		moduleSection->m_nSectionSize : executableCode.m_nSectionSize;

	const uint8_t* const pPristine = GetPristineView(nBase, nSize);
	if (pPristine)
	{
		const CMemory hit = ScanSIMD(pPristine, nSize, pPattern, pMask, nPatternLen, nOccurrence);
		if (hit)
			return CMemory(nBase + (hit.GetPtr() - reinterpret_cast<uintptr_t>(pPristine)));
	}

	// Live bytes: sections without a snapshot, and patterns that match SDK-patched code.
	return ScanSIMD(reinterpret_cast<const uint8_t*>(nBase), nSize, pPattern, pMask, nPatternLen, nOccurrence);
}

//-----------------------------------------------------------------------------
// Purpose: SIMD pattern scan over [pData, pData + nSize); returns an address
//          inside that range
//-----------------------------------------------------------------------------
CMemory CModule::ScanSIMD(const uint8_t* pData, const size_t nSize, const uint8_t* pPattern,
	const char* pMask, const size_t nPatternLen, const size_t nOccurrence) const
{
	if (nSize < nPatternLen)
		return nullptr;

	const uint8_t* pEnd = pData + nSize - nPatternLen;

	size_t nOccurrenceCount = 0;
	int nMasks[128]; // 128*16 = enough masks for 2048 bytes.
	const int iNumMasks = static_cast<int>(ceil(static_cast<float>(nPatternLen) / 16.f));

	memset(nMasks, '\0', iNumMasks * sizeof(int));
	for (intptr_t i = 0; i < iNumMasks; ++i)
	{
		const size_t chunkLen = Min(nPatternLen - i * 16, 16llu);

		for (intptr_t j = chunkLen - 1; j >= 0; --j)
		{
			if (pMask[i * 16 + j] == 'x')
			{
				_bittestandset(reinterpret_cast<LONG*>(&nMasks[i]), static_cast<LONG>(j));
			}
		}
	}
	const __m128i xmm1 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(pPattern));
	__m128i xmm2, xmm3, msks;
	for (; pData != pEnd; _mm_prefetch(reinterpret_cast<const char*>(++pData + 64), _MM_HINT_NTA))
	{
		if (pPattern[0] == pData[0])
		{
			xmm2 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(pData));
			msks = _mm_cmpeq_epi8(xmm1, xmm2);
			if ((_mm_movemask_epi8(msks) & nMasks[0]) == nMasks[0])
			{
				for (uintptr_t i = 1; i < static_cast<uintptr_t>(iNumMasks); ++i)
				{
					xmm2 = _mm_loadu_si128(reinterpret_cast<const __m128i*>((pData + i * 16)));
					xmm3 = _mm_loadu_si128(reinterpret_cast<const __m128i*>((pPattern + i * 16)));
					msks = _mm_cmpeq_epi8(xmm2, xmm3);
					if ((_mm_movemask_epi8(msks) & nMasks[i]) == nMasks[i])
					{
						if ((i + 1) == iNumMasks)
						{
							if (nOccurrenceCount == nOccurrence)
							{
								return static_cast<CMemory>(const_cast<uint8_t*>(pData));
							}
							nOccurrenceCount++;
						}
					}
					else
					{
						goto cont;
					}
				}
				if (nOccurrenceCount == nOccurrence)
				{
					return static_cast<CMemory>((&*(const_cast<uint8_t*>(pData))));
				}
				nOccurrenceCount++;
			}
		}cont:;
	}
	return nullptr;
}

static bool Module_BytesMatch(const uint8_t* pMem, const uint8_t* pPattern, const char* pMask, size_t nLen)
{
	for (size_t i = 0; i < nLen; ++i)
	{
		if (pMask[i] == 'x' && pMem[i] != pPattern[i])
			return false;
	}
	return true;
}

bool CModule::CacheSpanOk(uint64_t nRVA, size_t nNeed) const
{
	if (!m_pModuleBase || nNeed == 0 || nRVA >= m_nModuleSize)
		return false;

	const QWORD nAbs = m_pModuleBase + static_cast<QWORD>(nRVA);
	for (ModuleSectionsMap_t::const_iterator it = m_ModuleSections.begin(); it != m_ModuleSections.end(); ++it)
	{
		const ModuleSections_t& sec = it->second;
		if (!sec.IsSectionValid() || nAbs < sec.m_pSectionBase)
			continue;

		const QWORD nOff = nAbs - sec.m_pSectionBase;
		if (nOff >= sec.m_nSectionSize)
			continue;
		if (nNeed > sec.m_nSectionSize - static_cast<size_t>(nOff))
			continue;
		return true;
	}
	return false;
}

bool CModule::CachePatternHitOk(uint64_t nRVA, const uint8_t* pPattern, const char* pMask, size_t nLen) const
{
	if (!pPattern || !pMask || !CacheSpanOk(nRVA, nLen))
		return false;

	const QWORD nAbs = m_pModuleBase + static_cast<QWORD>(nRVA);
	if (const uint8_t* const pPristine = GetPristineView(nAbs, nLen))
	{
		if (Module_BytesMatch(pPristine, pPattern, pMask, nLen))
			return true;
	}
	return Module_BytesMatch(reinterpret_cast<const uint8_t*>(nAbs), pPattern, pMask, nLen);
}

bool CModule::CacheStringHitOk(uint64_t nRVA, const char* pBytes, size_t nLen) const
{
	if (!pBytes || nLen == 0 || !CacheSpanOk(nRVA, nLen))
		return false;

	const ModuleSections_t* const pRdata = FindSectionByName(".rdata");
	if (!pRdata || !pRdata->IsSectionValid())
		return false;

	const QWORD nAbs = m_pModuleBase + static_cast<QWORD>(nRVA);
	if (nAbs < pRdata->m_pSectionBase)
		return false;

	const QWORD nOff = nAbs - pRdata->m_pSectionBase;
	if (nOff >= pRdata->m_nSectionSize || nLen > pRdata->m_nSectionSize - static_cast<size_t>(nOff))
		return false;

	return memcmp(reinterpret_cast<const void*>(nAbs), pBytes, nLen) == 0;
}

bool CModule::CacheStringXrefHitOk(uint64_t nRVA, const char* szString, bool bNullTerminator) const
{
	if (!szString || !CacheSpanOk(nRVA, 6))
		return false;

	const size_t nLen = strlen(szString);
	const size_t nCheck = nLen + (bNullTerminator ? 1u : 0u);
	if (nCheck == 0)
		return false;

	const ModuleSections_t* const pText = FindSectionByName(".text");
	if (!pText || !pText->IsSectionValid())
		return false;

	const QWORD nAbs = m_pModuleBase + static_cast<QWORD>(nRVA);
	if (nAbs < pText->m_pSectionBase)
		return false;

	const QWORD nOff = nAbs - pText->m_pSectionBase;
	if (nOff >= pText->m_nSectionSize || 6 > pText->m_nSectionSize - static_cast<size_t>(nOff))
		return false;

	const uint8_t* const pViews[2] =
	{
		GetPristineView(nAbs, 6),
		reinterpret_cast<const uint8_t*>(nAbs)
	};

	for (int i = 0; i < 2; ++i)
	{
		const uint8_t* const p = pViews[i];
		if (!p || (i == 1 && p == pViews[0]))
			continue;
		if (p[0] != LEA)
			continue;

		int32_t nRel32 = 0;
		memcpy(&nRel32, p + 2, sizeof(nRel32));
		const int64_t nRel = nRel32;
		const uint64_t nNext = nAbs + 6;
		uint64_t nTarget = 0;
		if (nRel >= 0)
		{
			if (static_cast<uint64_t>(nRel) > ~nNext)
				continue;
			nTarget = nNext + static_cast<uint64_t>(nRel);
		}
		else
		{
			const uint64_t nBack = static_cast<uint64_t>(-nRel);
			if (nBack > nNext)
				continue;
			nTarget = nNext - nBack;
		}

		if (nTarget < m_pModuleBase)
			continue;
		if (CacheStringHitOk(nTarget - m_pModuleBase, szString, nCheck))
			return true;
	}
	return false;
}

bool CModule::CacheVtableHitOk(uint64_t nRVA, const char* szTableName) const
{
	if (!szTableName || !szTableName[0] || !CacheSpanOk(nRVA, sizeof(QWORD)))
		return false;

	const ModuleSections_t* const pRdata = FindSectionByName(".rdata");
	const ModuleSections_t* const pText = FindSectionByName(".text");
	if (!pRdata || !pRdata->IsSectionValid() || !pText || !pText->IsSectionValid())
		return false;

	const QWORD nAbs = m_pModuleBase + static_cast<QWORD>(nRVA);
	if (nAbs < pRdata->m_pSectionBase + sizeof(QWORD))
		return false;

	const QWORD nOff = nAbs - pRdata->m_pSectionBase;
	if (nOff >= pRdata->m_nSectionSize || sizeof(QWORD) > pRdata->m_nSectionSize - static_cast<size_t>(nOff))
		return false;

	const QWORD nSlot = *reinterpret_cast<const QWORD*>(nAbs);
	if (nSlot < pText->m_pSectionBase)
		return false;
	if ((nSlot - pText->m_pSectionBase) >= pText->m_nSectionSize)
		return false;

	const QWORD nCol = *reinterpret_cast<const QWORD*>(nAbs - sizeof(QWORD));
	if (nCol < pRdata->m_pSectionBase)
		return false;
	const QWORD nColOff = nCol - pRdata->m_pSectionBase;
	if (nColOff >= pRdata->m_nSectionSize || 0x10 > pRdata->m_nSectionSize - static_cast<size_t>(nColOff))
		return false;
	if (*reinterpret_cast<const int32_t*>(nCol) != 1)
		return false;

	int32_t nTdRva = 0;
	memcpy(&nTdRva, reinterpret_cast<const uint8_t*>(nCol) + 0xC, sizeof(nTdRva));
	if (nTdRva <= 0)
		return false;

	const uint64_t nNameRva = static_cast<uint64_t>(nTdRva) + 0x10;
	const size_t nNameLen = strlen(szTableName);
	if (!CacheSpanOk(nNameRva, nNameLen))
		return false;

	const QWORD nName = m_pModuleBase + static_cast<QWORD>(nNameRva);
	return memcmp(reinterpret_cast<const void*>(nName), szTableName, nNameLen) == 0;
}

//-----------------------------------------------------------------------------
// Purpose: find a string pattern in process memory using SIMD instructions
// Input: *szPattern - 
// *moduleSection - 
// Output: CMemory
//-----------------------------------------------------------------------------
CMemory CModule::FindPatternSIMD_Impl(const uint8_t* szPattern, const char* szMask,
	const size_t patternLen, const ModuleSections_t* moduleSection) const
{
	uint64_t nRVA;
	if (g_SigCache.FindEntry(szPattern, patternLen, nRVA) && CachePatternHitOk(nRVA, szPattern, szMask, patternLen))
	{
		return CMemory(nRVA + GetModuleBase());
	}

	const CMemory memory = FindPatternSIMD(szPattern, szMask, patternLen, moduleSection);
	g_SigCache.AddEntry(szPattern, patternLen, GetRVA(memory.GetPtr()));

	return memory;
}

//-----------------------------------------------------------------------------
// Purpose: find address of reference to string constant in executable memory
// Input: *szString - 
// bNullTerminator - 
// Output: CMemory
//-----------------------------------------------------------------------------
CMemory CModule::FindString(const char* szString, const ptrdiff_t nOccurrence,
	bool bNullTerminator) const
{
	const ModuleSections_t& executableCode = GetSectionByName(".text");

	if (!executableCode.IsSectionValid())
		return nullptr;

	uint64_t nRVA;
	string svPackedString = szString + std::to_string(nOccurrence);

	if (g_SigCache.FindEntry(svPackedString.c_str(), svPackedString.length(), nRVA)
		&& CacheStringXrefHitOk(nRVA, szString, bNullTerminator))
	{
		return CMemory(nRVA + GetModuleBase());
	}

	// Get Address for the string in the.rdata section.
	const CMemory stringAddress = FindStringReadOnly(szString, bNullTerminator);

	if (!stringAddress)
		return nullptr;

	// Get the start of the.text section.
	uint8_t* pTextStart = reinterpret_cast<uint8_t*>(executableCode.m_pSectionBase);
	uint8_t* pLatestOccurrence = nullptr;
	ptrdiff_t dOccurrencesFound = 0;
	CMemory resultAddress;

	for (size_t i = 0ull; i < executableCode.m_nSectionSize - 0x5; i++)
	{
		byte byte = pTextStart[i];
		if (byte == LEA)
		{
			// Skip next 2 opcodes, those being the instruction and the register.
			const CMemory skipOpCode = CMemory(reinterpret_cast<
				QWORD>(&pTextStart[i])).OffsetSelf(0x2);

			// Get 4-byte long string relative Address
			const int32_t relativeAddress = skipOpCode.GetValue<int32_t>();
			// Get location of next instruction.
			const QWORD nextInstruction = skipOpCode.Offset(0x4).GetPtr();
			// Get potential string location.
			const CMemory potentialLocation = CMemory(nextInstruction + relativeAddress);

			if (potentialLocation == stringAddress)
			{
				dOccurrencesFound++;
				if (nOccurrence == dOccurrencesFound)
				{
					resultAddress = CMemory(&pTextStart[i]);
					g_SigCache.AddEntry(svPackedString.c_str(), svPackedString.length(), GetRVA(resultAddress.GetPtr()));

					return resultAddress;
				}

				pLatestOccurrence = &pTextStart[i]; // Stash latest occurrence.
			}
		}
	}

	resultAddress = CMemory(pLatestOccurrence);
	g_SigCache.AddEntry(svPackedString.c_str(), svPackedString.length(), GetRVA(resultAddress.GetPtr()));

	return resultAddress;
}

//-----------------------------------------------------------------------------
// Purpose: find address of input string constant in read only memory
// Input: *szString - 
// bNullTerminator - 
// Output: CMemory
//-----------------------------------------------------------------------------
CMemory CModule::FindStringReadOnly(const char* szString, bool bNullTerminator) const
{
	const ModuleSections_t& readOnlyData = GetSectionByName(".rdata");

	if (!readOnlyData.IsSectionValid())
		return nullptr;

	const size_t stringLength = strlen(szString);

	uint64_t nRVA;
	if (g_SigCache.FindEntry(szString, stringLength, nRVA)
		&& CacheStringHitOk(nRVA, szString, stringLength + (bNullTerminator ? 1u : 0u)))
	{
		return CMemory(nRVA + GetModuleBase());
	}

	// Convert our string to a byte array.
	const vector<uint8_t> vBytes = StringToBytes(szString, bNullTerminator);
	const pair<size_t, const uint8_t*> bytesInfo = std::make_pair<size_t, const uint8_t*>(vBytes.size(), vBytes.data()); // Get the size and data of our bytes.

	// Get start of.rdata section.
	const uint8_t* pBase = reinterpret_cast<uint8_t*>(readOnlyData.m_pSectionBase);

	for (size_t i = 0ull; i < readOnlyData.m_nSectionSize - bytesInfo.first; i++)
	{
		bool bFound = true;

		// If either the current byte equals to the byte in
		// our pattern or our current byte in the pattern is
		// a wildcard our if clause will be false.
		for (size_t j = 0ull; j < bytesInfo.first; j++)
		{
			if (pBase[i + j] != bytesInfo.second[j] && bytesInfo.second[j] != -1)
			{
				bFound = false;
				break;
			}
		}

		if (bFound)
		{
			CMemory result = CMemory(&pBase[i]);
			g_SigCache.AddEntry(szString, stringLength, GetRVA(result.GetPtr()));

			return result;
		}
	}

	return nullptr;
}

//-----------------------------------------------------------------------------
// Purpose: find 'free' page in r/w/x sections
// Input: nSize - 
// Output: CMemory
//-----------------------------------------------------------------------------
CMemory CModule::FindFreeDataPage(const size_t nSize) const
{
	auto checkDataSection = [](const void* address, const std::size_t size)
	{
		MEMORY_BASIC_INFORMATION membInfo = { 0 };

		VirtualQuery(address, &membInfo, sizeof(membInfo));

		if (membInfo.AllocationBase && membInfo.BaseAddress &&
			membInfo.State == MEM_COMMIT &&
			!(membInfo.Protect & PAGE_GUARD) &&
			membInfo.Protect != PAGE_NOACCESS)
		{
			if ((membInfo.Protect &
				(PAGE_EXECUTE_READWRITE | PAGE_READWRITE)) &&
				membInfo.RegionSize >= size)
			{
				return ((membInfo.Protect &
					(PAGE_EXECUTE_READWRITE | PAGE_READWRITE))
					&& membInfo.RegionSize >= size) ? true : false;
			}
		}
		return false;
	};

	// This is very unstable, this doesn't check
	// for the actual 'page' sizes. Also can be
	// optimized to search per 'section'.
	const QWORD endOfModule = m_pModuleBase
		+ GetModuleSize() - sizeof(QWORD);

	for (QWORD currAddr = endOfModule;
		m_pModuleBase < currAddr; currAddr -= sizeof(QWORD))
	{
		if (*reinterpret_cast<QWORD*>(currAddr) == 0 &&
			checkDataSection(reinterpret_cast<void*>(currAddr), nSize))
		{
			bool bIsGoodPage = true;
			uint32_t nPageCount = 0;

			for (; nPageCount < nSize && bIsGoodPage;
				nPageCount += sizeof(QWORD))
			{
				const QWORD pageData =*reinterpret_cast<
					QWORD*>(currAddr + nPageCount);

				if (pageData != 0)
					bIsGoodPage = false;
			}

			if (bIsGoodPage && nPageCount >= nSize)
				return currAddr;
		}
	}

	return nullptr;
}

//-----------------------------------------------------------------------------
// Purpose: get address of a virtual method table by rtti type descriptor name.
// Input: *szTableName - 
// nRefIndex - 
// Output: address of virtual method table, null if not found.
//-----------------------------------------------------------------------------
CMemory CModule::GetVirtualMethodTable(const char* szTableName, const size_t nRefIndex)
{
	// Packed together as we can have multiple VFTable
	// searches, but with different ref indices.
	uint64_t nRVA;
	string svPackedTableName = szTableName + std::to_string(nRefIndex);

	if (g_SigCache.FindEntry(svPackedTableName.c_str(), svPackedTableName.length(), nRVA)
		&& CacheVtableHitOk(nRVA, szTableName))
	{
		return CMemory(nRVA + GetModuleBase());
	}

	const ModuleSections_t& readOnlyData = GetSectionByName(".rdata");
	const ModuleSections_t& dataSection = GetSectionByName(".data");

	const auto tableNameInfo = StringToMaskedBytes(szTableName, false);
	CMemory rttiTypeDescriptor = FindPatternSIMD(tableNameInfo.first.data(),
		tableNameInfo.second.c_str(), tableNameInfo.second.length(), &dataSection).OffsetSelf(-0x10);

	if (!rttiTypeDescriptor)
		return nullptr;

	QWORD scanStart = readOnlyData.m_pSectionBase;
	const QWORD scanEnd = (readOnlyData.m_pSectionBase + readOnlyData.m_nSectionSize) - 0x4;

	// The RTTI gets referenced by a 4-Byte RVA
	// address, we need to scan for that address.
	const QWORD rttiTDRva = rttiTypeDescriptor.GetPtr() - m_pModuleBase;
	ModuleSections_t moduleSection;

	while (scanStart < scanEnd)
	{
		moduleSection = { scanStart, readOnlyData.m_nSectionSize };

		CMemory reference = FindPatternSIMD(reinterpret_cast<rsig_t>(
			&rttiTDRva), "xxxx", sizeof("xxxx")-1, &moduleSection, nRefIndex);

		if (!reference)
			break;
		
		CMemory referenceOffset = reference.Offset(-0xC);

		// Check if we got a RTTI Object Locator for this
		// reference by checking if -0xC is 1, which is the
		// 'signature' field which is always 1 on x64.
		if (referenceOffset.GetValue<int32_t>() != 1)
		{
			// Set location to current reference + 0x4 so we
			// avoid pushing it back again into the vector.
			scanStart = reference.Offset(0x4).GetPtr();
			continue;
		}

		moduleSection = {readOnlyData.m_pSectionBase, readOnlyData.m_nSectionSize };

		CMemory vfTable = FindPatternSIMD(reinterpret_cast<rsig_t>(
			&referenceOffset), "xxxxxxxx", sizeof("xxxxxxxx")-1, &moduleSection).OffsetSelf(0x8);

		g_SigCache.AddEntry(svPackedTableName.c_str(), svPackedTableName.length(), GetRVA(vfTable.GetPtr()));
		return vfTable;
	}

	return CMemory();
}

//-----------------------------------------------------------------------------
// Purpose: unlink module from peb
// Disclaimer: This does not bypass GetMappedFileName. That function calls
// NtQueryVirtualMemory which does a syscall to ntoskrnl for getting info
// on a section.
//-----------------------------------------------------------------------------
void CModule::UnlinkFromPEB() const
{
#define UNLINK_FROM_PEB(entry)    \
	(entry).Flink->Blink = (entry).Blink; \
	(entry).Blink->Flink = (entry).Flink;

	// https://en.wikipedia.org/wiki/Win32_Thread_Information_Block
	const PEB64* processEnvBlock = reinterpret_cast<PEB64*>(__readgsqword(0x60));
	const LIST_ENTRY* inLoadOrderList = &processEnvBlock->Ldr->InLoadOrderModuleList;

	for (LIST_ENTRY* entry = inLoadOrderList->Flink; entry != inLoadOrderList; entry = entry->Flink)
	{
		const PLDR_DATA_TABLE_ENTRY pldrEntry = reinterpret_cast<PLDR_DATA_TABLE_ENTRY>(entry->Flink);
		const QWORD baseAddr = reinterpret_cast<QWORD>(pldrEntry->DllBase);

		if (baseAddr != m_pModuleBase)
			continue;

		UNLINK_FROM_PEB(pldrEntry->InInitializationOrderLinks);
		UNLINK_FROM_PEB(pldrEntry->InMemoryOrderLinks);
		UNLINK_FROM_PEB(pldrEntry->InLoadOrderLinks);
		break;
	}
#undef UNLINK_FROM_PEB
}
