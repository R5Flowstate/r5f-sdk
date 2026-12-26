//=============================================================================//
//
// Purpose: RecvTable_Decode's delta prop loop bounds its index by the from-table
//          count, not by the destination table's prop count. The prop array read
//          at [decoder+0x18][index*8] can pass the table, and the prop it lands
//          on drives the per-prop apply. Bound the index at both loop heads by
//          the destination table's prop count. The merge walker that applies a
//          TempEntities event (and a new entity) over its baseline takes the
//          changed-prop index straight from the wire into the same array; it gets
//          the same bound and drops the rest of the message.
//
//=============================================================================//
#include <windows.h>
#include <cstdint>
#include <cstring>
#include <cstdlib>
#include <cstdio>
#include <initializer_list>
#include "merge_prop_guard.h"
#include "bridge_netchan.h"
#include "concommand.h"
#include "s30_image.h"
#include "s30_log.h"
#include "s30_pattern.h"

namespace
{
	// movsxd rsi, edi ; cmp rsi, r12 ; jg rel32 -- both prop loops in RecvTable_Decode.
	const char* const kLoopPattern = "48 63 F7 49 3B F4 0F 8F";

	bool PatchLoop(uint8_t* const pSite, const char* pszWhat)
	{
		// jg rel32 at +6; the cave returns to +6 with the cmp flags already set.
		int32_t nExitRel = 0;
		memcpy(&nExitRel, pSite + 8, 4);
		uint8_t* const pExit = pSite + 12 + nExitRel;

		uint8_t* const pCave = S30Image_AllocNear(0x1000, PAGE_EXECUTE_READWRITE);
		if (!pCave)
		{
			S30Log("[MERGE-BOUND] %s cave alloc failed -- not patched\n", pszWhat);
			return false;
		}

		uint8_t* p = pCave;
		// movsxd rsi, edi
		static const uint8_t kMovsxdRsiEdi[] = { 0x48, 0x63, 0xF7 };
		memcpy(p, kMovsxdRsiEdi, sizeof(kMovsxdRsiEdi)); p += sizeof(kMovsxdRsiEdi);
		// cmp rsi, rbx ; jge exit -- the function keeps the destination prop count in rbx.
		static const uint8_t kCmpRsiRbx[] = { 0x48, 0x39, 0xDE };
		memcpy(p, kCmpRsiRbx, sizeof(kCmpRsiRbx)); p += sizeof(kCmpRsiRbx);
		*p++ = 0x0F; *p++ = 0x8D;
		const int32_t nExitRelCave = static_cast<int32_t>(pExit - (p + 4));
		memcpy(p, &nExitRelCave, 4); p += 4;
		// cmp rsi, r12 ; jmp back to the jg
		static const uint8_t kCmpRsiR12[] = { 0x49, 0x3B, 0xF4 };
		memcpy(p, kCmpRsiR12, sizeof(kCmpRsiR12)); p += sizeof(kCmpRsiR12);
		*p++ = 0xE9;
		const int32_t nBackRel = static_cast<int32_t>((pSite + 6) - (p + 4));
		memcpy(p, &nBackRel, 4); p += 4;

		DWORD nOldCave = 0;
		VirtualProtect(pCave, 0x1000, PAGE_EXECUTE_READ, &nOldCave);

		DWORD nOldSite = 0;
		if (!VirtualProtect(pSite, 6, PAGE_EXECUTE_READWRITE, &nOldSite))
		{
			S30Log("[MERGE-BOUND] %s protect failed (%lu) -- not patched\n",
				pszWhat, GetLastError());
			return false;
		}
		pSite[0] = 0xE9;
		const int32_t nCaveRel = static_cast<int32_t>(pCave - (pSite + 5));
		memcpy(pSite + 1, &nCaveRel, 4);
		pSite[5] = 0x90;
		VirtualProtect(pSite, 6, nOldSite, &nOldSite);
		FlushInstructionCache(GetCurrentProcess(), pSite, 6);

		S30Log("[MERGE-BOUND] %s prop index bounded to the table count at r5apex+0x%llX (cave %p)\n",
			pszWhat, static_cast<unsigned long long>(S30Pattern_Rva(pSite)), pCave);
		return true;
	}

	// lea r12, prop decoders ; mov edi, eax ; cmp ebx, eax ; jge -- the merge walker's
	// head, where the next wire index lands in eax (rsi = decoder, r15 = wire reader).
	const char* const kWalkerPattern = "4C 8D 25 ?? ?? ?? ?? 8B F8 3B D8 7D ??";

	// Decoder: prop count +0x4098, owner RecvTable +0x40A0 (name +0x4C8).
	const int DECODER_PROP_COUNT = 0x4098;
	const int DECODER_OWNER = 0x40A0;
	const int RECVTABLE_NAME = 0x4C8;
	// Wire reader: overflow flag +0x08, cached bits +0x20, bits left +0x24, cursor +0x28, end +0x30.
	const int BF_OVERFLOW = 0x08;
	const int BF_CACHE = 0x20;
	const int BF_BITS_LEFT = 0x24;
	const int BF_CURSOR = 0x28;
	const int BF_END = 0x30;

	volatile LONG s_nWalkerBad = 0;

	void LogTempEntitiesBlob(void)
	{
		const uint8_t* pData = nullptr;
		int nBytes = 0;
		uint32_t nTick = 0;
		uint32_t nCount = 0;
		if (!S30Netchan_CurrentTempEntities(&pData, &nBytes, &nTick, &nCount))
		{
			S30LogFile("[MERGE-BOUND]   not inside a TempEntities message\n");
			return;
		}
		S30LogFile("[MERGE-BOUND]   TempEntities tick %u, %u entries, %d bytes (S30 form):\n", nTick, nCount, nBytes);
		const int nDump = nBytes < 4096 ? nBytes : 4096;
		for (int nRow = 0; nRow < nDump; nRow += 64)
		{
			char szLine[64 * 2 + 1];
			int nLen = 0;
			for (int i = nRow; i < nDump && i < nRow + 64; ++i)
				nLen += sprintf_s(szLine + nLen, sizeof(szLine) - nLen, "%02X", pData[i]);
			S30LogFile("[MERGE-BOUND]   %04X %s\n", nRow, szLine);
		}
	}

	// Called from the walker cave with an index past the decoder: end the event and leave
	// the reader overflowed, so every later read in this message returns zero and the
	// index walk ends at once.
	void __fastcall OnWalkerIndexPastTable(uint8_t* pDecoder, uint32_t nIndex, uint8_t* pReader)
	{
		pReader[BF_OVERFLOW] = 1;
		*reinterpret_cast<uint32_t*>(pReader + BF_CACHE) = 0;
		*reinterpret_cast<int32_t*>(pReader + BF_BITS_LEFT) = 1;
		*reinterpret_cast<uint8_t**>(pReader + BF_CURSOR) = *reinterpret_cast<uint8_t**>(pReader + BF_END);

		const LONG n = InterlockedIncrement(&s_nWalkerBad);
		if (n > 3 && (n & (n - 1)) != 0)
			return;
		const uint8_t* const pOwner = *reinterpret_cast<uint8_t* const*>(pDecoder + DECODER_OWNER);
		const char* const pszTable = pOwner ? *reinterpret_cast<const char* const*>(pOwner + RECVTABLE_NAME) : nullptr;
		S30Log("[MERGE-BOUND] merge walker: prop index %u past '%s' (%d props) -- rest of the message dropped (#%ld)\n",
			nIndex, pszTable ? pszTable : "?", *reinterpret_cast<const int*>(pDecoder + DECODER_PROP_COUNT), n);
		if (n <= 3)
			LogTempEntitiesBlob();
	}

	bool PatchWalker(uint8_t* const pLea)
	{
		// mov edi, eax ; cmp ebx, eax ; jge rel8 -- six bytes, all moved into the cave.
		uint8_t* const pSite = pLea + 7;
		uint8_t* const pFallThrough = pSite + 6;
		uint8_t* const pTaken = pFallThrough + static_cast<int8_t>(pSite[5]);

		uint8_t* const pCave = S30Image_AllocNear(0x1000, PAGE_EXECUTE_READWRITE);
		if (!pCave)
		{
			S30Log("[MERGE-BOUND] merge walker cave alloc failed -- not patched\n");
			return false;
		}

		uint8_t* p = pCave;
		auto Emit = [&](std::initializer_list<uint8_t> bytes)
		{
			for (const uint8_t b : bytes)
				*p++ = b;
		};

		Emit({ 0x8B, 0xF8 });                                  // mov edi, eax
		Emit({ 0x3D, 0xFF, 0xFF, 0x00, 0x00 });                // cmp eax, 0FFFFh
		Emit({ 0x74, 0x00 });                                  // je ok
		uint8_t* const pJeEnd = p;
		Emit({ 0x3B, 0x86 });                                  // cmp eax, [rsi+count]
		memcpy(p, &DECODER_PROP_COUNT, 4); p += 4;
		Emit({ 0x72, 0x00 });                                  // jb ok
		uint8_t* const pJbEnd = p;
		Emit({ 0x50, 0x51, 0x52, 0x41, 0x50, 0x41, 0x51, 0x41, 0x52, 0x41, 0x53 }); // push rax..r11 (body rsp is 16-aligned)
		Emit({ 0x48, 0x8B, 0xCE });                            // mov rcx, rsi
		Emit({ 0x8B, 0xD0 });                                  // mov edx, eax
		Emit({ 0x4D, 0x8B, 0xC7 });                            // mov r8, r15
		Emit({ 0x48, 0x83, 0xEC, 0x28 });                      // sub rsp, 28h
		Emit({ 0x48, 0xB8 });                                  // mov rax, imm64
		const uint64_t nHandler = reinterpret_cast<uint64_t>(&OnWalkerIndexPastTable);
		memcpy(p, &nHandler, 8); p += 8;
		Emit({ 0xFF, 0xD0 });                                  // call rax
		Emit({ 0x48, 0x83, 0xC4, 0x28 });                      // add rsp, 28h
		Emit({ 0x41, 0x5B, 0x41, 0x5A, 0x41, 0x59, 0x41, 0x58, 0x5A, 0x59, 0x58 }); // pop r11..rax
		Emit({ 0xBF, 0xFF, 0xFF, 0x00, 0x00 });                // mov edi, 0FFFFh (end of the new list)
		uint8_t* const pOk = p;
		Emit({ 0x3B, 0xDF });                                  // cmp ebx, edi
		Emit({ 0x0F, 0x8D });                                  // jge taken
		const int32_t nTakenRel = static_cast<int32_t>(pTaken - (p + 4));
		memcpy(p, &nTakenRel, 4); p += 4;
		*p++ = 0xE9;                                           // jmp fall-through
		const int32_t nBackRel = static_cast<int32_t>(pFallThrough - (p + 4));
		memcpy(p, &nBackRel, 4); p += 4;
		pJeEnd[-1] = static_cast<uint8_t>(pOk - pJeEnd);
		pJbEnd[-1] = static_cast<uint8_t>(pOk - pJbEnd);

		DWORD nOldCave = 0;
		VirtualProtect(pCave, 0x1000, PAGE_EXECUTE_READ, &nOldCave);

		DWORD nOldSite = 0;
		if (!VirtualProtect(pSite, 6, PAGE_EXECUTE_READWRITE, &nOldSite))
		{
			S30Log("[MERGE-BOUND] merge walker protect failed (%lu) -- not patched\n", GetLastError());
			return false;
		}
		uint8_t patch[6] = { 0xE9, 0, 0, 0, 0, 0x90 };
		const int32_t nCaveRel = static_cast<int32_t>(pCave - (pSite + 5));
		memcpy(patch + 1, &nCaveRel, 4);
		memcpy(pSite, patch, 6);
		VirtualProtect(pSite, 6, nOldSite, &nOldSite);
		FlushInstructionCache(GetCurrentProcess(), pSite, 6);

		S30Log("[MERGE-BOUND] merge walker prop index bounded to the table count at r5apex+0x%llX (cave %p)\n",
			static_cast<unsigned long long>(S30Pattern_Rva(pSite)), pCave);
		return true;
	}
}

bool S30MergePropGuard_Install(void)
{
	S30ConCommand_RegisterConVar("bridge_merge_prop_bound", "1",
		"1 = bound the RecvTable_Decode delta prop index by the destination table's "
		"prop count (default). 0 = leave the from-table bound.");

	const char* const pszValue = S30ConCommand_GetString("bridge_merge_prop_bound");
	if (pszValue && atoi(pszValue) == 0)
	{
		S30Log("[MERGE-BOUND] bridge_merge_prop_bound=0 -- prop index left unbounded\n");
		return true;
	}

	int nWalkerMatches = 0;
	uint8_t* const pWalker = S30Pattern_FindUnique(kWalkerPattern, &nWalkerMatches);
	const bool bWalker = pWalker && PatchWalker(pWalker);
	if (!pWalker)
		S30Log("[MERGE-BOUND] merge walker unresolved (matches=%d) -- not patched\n", nWalkerMatches);

	uint8_t* pSites[8] = {};
	const int nSites = S30Pattern_FindAll(kLoopPattern, pSites, 8);
	if (nSites <= 0)
	{
		S30Log("[MERGE-BOUND] RecvTable_Decode prop loop unresolved (matches=%d) -- not patched\n",
			nSites);
		return false;
	}
	if (nSites > 2)
	{
		S30Log("[MERGE-BOUND] %d prop loops found (expected 2) -- not patched\n", nSites);
		return false;
	}

	int nPatched = 0;
	for (int i = 0; i < nSites; ++i)
	{
		if (PatchLoop(pSites[i], i == 0 ? "RecvTable_Decode prop loop 1" : "RecvTable_Decode prop loop 2"))
			++nPatched;
	}
	return bWalker && nPatched == nSites;
}
