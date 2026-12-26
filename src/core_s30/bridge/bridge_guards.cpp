//=============================================================================//
//
// Purpose: guards for states the S3 dedi sends that S30's own servers never do.
//
// C_DynamicProp::OnDataChanged (S30.1 0x929D00): on DATA_UPDATE_CREATED it loads
// the entity's studio data (+0x1000) only when its model (vtable +0x60 on the
// renderable at +0x10) exists, then reads the studio data unconditionally:
//
//   0x929D59  cmp edi, 1 / jne 0x929DB4          ; created only
//   ...       studio data load when the model exists
//   0x929D80  mov rax, [rbx+1000h]               ; patched -> stub
//   0x929D87  mov rcx, [rax+8]                    ; faults on a model-less prop
//   0x929D8B  xor eax, eax                        ; stub resumes here
//   0x929DB4  epilogue                            ; stub exits here when null
//
// A dynamic prop the dedi networks with no model (model index -1) faulted there:
// the client crash on mp_rr_olympus_mu3_uh right after signon (minidump
// 20261026_204328, entity vtable 0x18AA998 = C_DynamicProp, m_nModelIndex -1).
// The stub takes the function's own early-out (the path of every non-created
// update) when the studio data is still null after the load attempt; the base
// OnDataChanged call before it is untouched.
//
//=============================================================================//
#include <windows.h>
#include <cstdint>
#include <cstring>
#include "thirdparty/detours/include/detours.h"
#include "bridge_guards.h"
#include "s30_image.h"
#include "s30_log.h"
#include "s30_pattern.h"

static const char* const s_pszPatternDynamicPropCreated =
	"83 FF 01 75 ?? 48 83 BB 00 10 00 00 00 75 18 48 8B 43 10 48 8D 4B 10 FF 50 60 48 85 C0 74 08 48 8B CB "
	"E8 ?? ?? ?? ?? 48 8B 83 00 10 00 00 48 8B 48 08";
static const int kPatchOffset = 0x27;      // mov rax, [rbx+1000h]
static const int kPatchLength = 11;        // + mov rcx, [rax+8]
static const int ENT_MODELINDEX = 0x60;

static void Guards_OnModellessProp(const uint8_t* pEntity)
{
	static volatile LONG s_nGuarded = 0;
	if (InterlockedIncrement(&s_nGuarded) > 10)
		return;
	__try
	{
		S30Log("[GUARD] C_DynamicProp %p created with no model (model index %d) -- model setup skipped\n", pEntity,
			*reinterpret_cast<const int*>(pEntity + ENT_MODELINDEX));
	}
	__except (EXCEPTION_EXECUTE_HANDLER)
	{
	}
}

static bool Guards_InstallDynamicProp(void)
{
	int nMatches = 0;
	uint8_t* const pCreated = S30Pattern_FindUnique(s_pszPatternDynamicPropCreated, &nMatches);
	if (!pCreated)
	{
		S30Log("[GUARD] C_DynamicProp::OnDataChanged unresolved (%d matches) -- model-less props crash the client\n", nMatches);
		return false;
	}
	const uintptr_t nBase = S30Image_Base();
	uint8_t* const pSite = pCreated + kPatchOffset;
	const uint8_t* const pResume = pSite + kPatchLength;
	const uint8_t* const pExit = pCreated + 5 + static_cast<int8_t>(pCreated[4]); // jne target
	uint8_t* const pStub = S30Image_AllocNear(0x1000, PAGE_EXECUTE_READWRITE);
	if (!pStub)
	{
		S30Log("[GUARD] no stub page near the image -- model-less props crash the client\n");
		return false;
	}
	// rbx = entity. Both exits only need rbx/rdi/rsp; rax is dead at the resume
	// (xor eax, eax) and rcx/rdx/r8-r11 are dead on the epilogue path. The frame
	// is 16-byte aligned with its own shadow space, so the log call needs no setup.
	uint8_t* p = pStub;
	const uint8_t prologue[] = {
		0x48, 0x8B, 0x83, 0x00, 0x10, 0x00, 0x00,   // mov rax, [rbx+1000h]
		0x48, 0x85, 0xC0,                           // test rax, rax
		0x74, 0x10,                                 // jz null
		0x48, 0x8B, 0x48, 0x08,                     // mov rcx, [rax+8]
	};
	memcpy(p, prologue, sizeof(prologue)); p += sizeof(prologue);
	*p++ = 0x48; *p++ = 0xB8;                                     // mov rax, imm64
	const uint64_t nResume = reinterpret_cast<uint64_t>(pResume);
	memcpy(p, &nResume, 8); p += 8;
	*p++ = 0xFF; *p++ = 0xE0;                                     // jmp rax
	// null:
	*p++ = 0x48; *p++ = 0x8B; *p++ = 0xCB;                        // mov rcx, rbx
	*p++ = 0x48; *p++ = 0xB8;                                     // mov rax, imm64
	const uint64_t nLog = reinterpret_cast<uint64_t>(&Guards_OnModellessProp);
	memcpy(p, &nLog, 8); p += 8;
	*p++ = 0xFF; *p++ = 0xD0;                                     // call rax
	*p++ = 0x48; *p++ = 0xB8;                                     // mov rax, imm64
	const uint64_t nExit = reinterpret_cast<uint64_t>(pExit);
	memcpy(p, &nExit, 8); p += 8;
	*p++ = 0xFF; *p++ = 0xE0;                                     // jmp rax
	FlushInstructionCache(GetCurrentProcess(), pStub, p - pStub);

	DWORD nOld = 0;
	if (!VirtualProtect(pSite, kPatchLength, PAGE_EXECUTE_READWRITE, &nOld))
		return false;
	pSite[0] = 0xE9;                                              // jmp rel32 stub
	const int32_t nRel = static_cast<int32_t>(reinterpret_cast<intptr_t>(pStub) - reinterpret_cast<intptr_t>(pSite + 5));
	memcpy(pSite + 1, &nRel, 4);
	memset(pSite + 5, 0xCC, kPatchLength - 5);
	VirtualProtect(pSite, kPatchLength, nOld, &nOld);
	FlushInstructionCache(GetCurrentProcess(), pSite, kPatchLength);
	S30Log("[GUARD] C_DynamicProp::OnDataChanged studio read 0x%llX -> null-checked stub %p\n",
		static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(pSite) - nBase), pStub);
	return true;
}

//-----------------------------------------------------------------------------
// Split packets: reassembly copies fragment `index` to index * splitSize in a
// 262176-byte buffer and never checks index against the fragment count, so a
// hostile server writes past the buffer (index 255 * 1188).
//-----------------------------------------------------------------------------
static const char* const s_pszPatternSplitParts = "48 89 5C 24 18 57 48 83 EC 20 83 7A 78 0C 48 8B FA";
static const int kSplitBuffer = 262176;
static const int kPacketData = 0x30; // netpacket_t: data pointer, size at +0x78
static const int kPacketSize = 0x78;

typedef char (*SplitParts_t)(int nSocket, uint8_t* pPacket);
static SplitParts_t v_SplitParts = nullptr;

static bool Guards_SplitFragmentOutOfRange(const uint8_t* p, int nSize)
{
	if (!p || nSize < 4 || *reinterpret_cast<const uint32_t*>(p) != 0xFFFFFFFEu)
		return false;
	if (nSize < 12)
		return true;
	const int nCount = p[8];
	const int nIndex = p[9];
	const int nSplitSize = *reinterpret_cast<const int16_t*>(p + 10);
	if (!nCount || nIndex >= nCount || static_cast<unsigned>(nSplitSize - 564) > 0x270u)
		return true;
	return static_cast<int64_t>(nIndex) * nSplitSize + (nSize - 12) > kSplitBuffer;
}

static char h_SplitParts(int nSocket, uint8_t* pPacket)
{
	if (pPacket)
	{
		const uint8_t* const pData = *reinterpret_cast<uint8_t* const*>(pPacket + kPacketData);
		if (Guards_SplitFragmentOutOfRange(pData, *reinterpret_cast<const int*>(pPacket + kPacketSize)))
		{
			static volatile LONG s_nDrops = 0;
			if (InterlockedIncrement(&s_nDrops) <= 16)
				S30Log("[GUARD] split fragment out of range dropped (index %d, split size %d)\n", pData[9],
					*reinterpret_cast<const int16_t*>(pData + 10));
			return 0;
		}
	}
	return v_SplitParts(nSocket, pPacket);
}

static bool Guards_InstallSplitClamp(void)
{
	int nMatches = 0;
	v_SplitParts = reinterpret_cast<SplitParts_t>(S30Pattern_FindUnique(s_pszPatternSplitParts, &nMatches));
	if (!v_SplitParts)
	{
		S30Log("[GUARD] split reassembly unresolved (%d matches) -- fragments unchecked\n", nMatches);
		return false;
	}
	const unsigned long long nRva = S30Pattern_Rva(reinterpret_cast<void*>(v_SplitParts));
	DetourTransactionBegin();
	DetourUpdateThread(GetCurrentThread());
	DetourAttach(&reinterpret_cast<PVOID&>(v_SplitParts), h_SplitParts);
	const LONG nError = DetourTransactionCommit();
	S30Log("[GUARD] split reassembly 0x%llX %s\n", nRva, nError == NO_ERROR ? "bounded" : "FAILED");
	return nError == NO_ERROR;
}

//-----------------------------------------------------------------------------
// CL_ParsePacketEntities: once the old frame is exhausted the old-entity cursor
// is 116384, and four `mov [r10+rax*4+table], r14d` still store with it into a
// 16384-entry table. Each store becomes a jump to a stub that skips it for an
// index past the table (flags preserved).
//-----------------------------------------------------------------------------
static const char* const s_pszPatternParseEnts = "48 8B C4 48 89 48 ?? 55 53 57";
static const uint8_t s_tableWrite[] = { 0x45, 0x89, 0xB4, 0x82 }; // + disp32
static const size_t kParseEntsScan = 0x9E0;

static uint8_t* Guards_InstallParseEnts(uint8_t* pStubs)
{
	int nMatches = 0;
	uint8_t* const pFunc = S30Pattern_FindUnique(s_pszPatternParseEnts, &nMatches);
	if (!pFunc)
	{
		S30Log("[GUARD] CL_ParsePacketEntities unresolved (%d matches) -- entity table writes unchecked\n", nMatches);
		return pStubs;
	}
	uint8_t* sites[4] = {};
	int nSites = 0;
	for (size_t i = 0; i + 8 <= kParseEntsScan; ++i)
	{
		if (memcmp(pFunc + i, s_tableWrite, sizeof(s_tableWrite)))
			continue;
		if (nSites == 4 || (nSites && memcmp(pFunc + i, sites[0], 8)))
		{
			S30Log("[GUARD] CL_ParsePacketEntities table writes do not match -- not patched\n");
			return pStubs;
		}
		sites[nSites++] = pFunc + i;
	}
	if (nSites != 4)
	{
		S30Log("[GUARD] CL_ParsePacketEntities has %d table writes (expected 4) -- not patched\n", nSites);
		return pStubs;
	}

	uint8_t* p = pStubs;
	for (uint8_t* const pSite : sites)
	{
		uint8_t* const pStub = p;
		const uint8_t* const pBack = pSite + 8;
		*p++ = 0x9C;                                               // pushfq
		*p++ = 0x48; *p++ = 0x3D; *p++ = 0x00; *p++ = 0x40; *p++ = 0x00; *p++ = 0x00; // cmp rax, 4000h
		*p++ = 0x73; *p++ = 0x0E;                                  // jae skip
		memcpy(p, pSite, 8); p += 8;                               // the store
		*p++ = 0x9D;                                               // popfq
		*p++ = 0xE9;
		int32_t nRel = static_cast<int32_t>(pBack - (p + 4)); memcpy(p, &nRel, 4); p += 4;
		*p++ = 0x9D;                                               // skip: popfq
		*p++ = 0xE9;
		nRel = static_cast<int32_t>(pBack - (p + 4)); memcpy(p, &nRel, 4); p += 4;

		uint8_t patch[8] = { 0xE9, 0, 0, 0, 0, 0x90, 0x90, 0x90 };
		nRel = static_cast<int32_t>(pStub - (pSite + 5));
		memcpy(patch + 1, &nRel, 4);
		DWORD nOld = 0;
		if (!VirtualProtect(pSite, 8, PAGE_EXECUTE_READWRITE, &nOld))
			return p;
		memcpy(pSite, patch, 8);
		VirtualProtect(pSite, 8, nOld, &nOld);
	}
	FlushInstructionCache(GetCurrentProcess(), pStubs, p - pStubs);
	FlushInstructionCache(GetCurrentProcess(), pFunc, kParseEntsScan);
	S30Log("[GUARD] CL_ParsePacketEntities 0x%llX: 4 entity table writes bounded\n",
		static_cast<unsigned long long>(S30Pattern_Rva(pFunc)));
	return p;
}

//-----------------------------------------------------------------------------
// Claimed sizes checked at the join after both reads: uncompressed [1, 16 MiB],
// compressed [8, 16 MiB] (8-byte blob header). Refusals enter the join in the failure exit's state.
//-----------------------------------------------------------------------------
static const char* const s_pszPatternStringTableSizes =
	"41 8D 4D 03 45 8B E5 41 BD FC FF FF FF 49 23 CD E8 ?? ?? ?? ?? "
	"8D 4D 03 4C 8B F0 49 23 CD E8 ?? ?? ?? ??";
static const int kStringTableBack = 7;
static const int kStringTableJoin = 0x309;
static const uint8_t s_stringTableBack[] = { 0x41, 0xBD, 0xFC, 0xFF, 0xFF, 0xFF };
static const uint8_t s_stringTableJoin[] = { 0x48, 0x8B, 0x84, 0x24, 0x20, 0x01, 0x00, 0x00 };

static void Guards_OnStringTableSizes(uint32_t nUncompressed, uint32_t nCompressed)
{
	static volatile LONG s_nRefused = 0;
	if (InterlockedIncrement(&s_nRefused) <= 16)
		S30Log("[GUARD] string table sizes refused (uncompressed %u, compressed %u)\n", nUncompressed, nCompressed);
}

static void Guards_WriteRel32(uint8_t* pJump, size_t nLength, const uint8_t* pTarget)
{
	const int32_t nRel = static_cast<int32_t>(pTarget - (pJump + nLength));
	memcpy(pJump + nLength - 4, &nRel, 4);
}

static uint8_t* Guards_InstallStringTableSizes(uint8_t* pStub)
{
	int nMatches = 0;
	uint8_t* const pSite = S30Pattern_FindUnique(s_pszPatternStringTableSizes, &nMatches);
	if (!pSite || memcmp(pSite + kStringTableBack, s_stringTableBack, sizeof(s_stringTableBack))
		|| memcmp(pSite + kStringTableJoin, s_stringTableJoin, sizeof(s_stringTableJoin)))
	{
		S30Log("[GUARD] string table size read unresolved (%d matches) -- string table sizes unchecked\n", nMatches);
		return pStub;
	}
	const uint8_t* const pBack = pSite + kStringTableBack;
	const uint8_t* const pJoin = pSite + kStringTableJoin;
	uint8_t* const pEntry = pStub;
	uint8_t* p = pStub;

	const uint8_t head[] = {
		0x41, 0x8D, 0x4D, 0x03,                     // lea ecx, [r13+3]
		0x45, 0x8B, 0xE5,                           // mov r12d, r13d
		0x9C, 0x50,                                 // pushfq; push rax
		0x41, 0x8D, 0x45, 0xFF,                     // lea eax, [r13-1]
		0x3D, 0x00, 0x00, 0x00, 0x01,               // cmp eax, 1000000h
	};
	memcpy(p, head, sizeof(head)); p += sizeof(head);
	uint8_t* const pJae = p; p += 6;                // jae refuse
	const uint8_t middle[] = {
		0x8D, 0x45, 0xF8,                           // lea eax, [rbp-8]
		0x3D, 0xF8, 0xFF, 0xFF, 0x00,               // cmp eax, 00FFFFF8h
	};
	memcpy(p, middle, sizeof(middle)); p += sizeof(middle);
	uint8_t* const pJa = p; p += 6;                 // ja refuse
	const uint8_t pass[] = { 0x58, 0x9D };          // pop rax; popfq
	memcpy(p, pass, sizeof(pass)); p += sizeof(pass);
	uint8_t* const pJmpBack = p; p += 5;            // jmp back
	uint8_t* const pRefuse = p;
	const uint8_t save[] = {
		0x51, 0x52, 0x41, 0x50, 0x41, 0x51, 0x41, 0x52, 0x41, 0x53, // push rcx, rdx, r8-r11
		0x41, 0x8B, 0xCD,                           // mov ecx, r13d
		0x8B, 0xD5,                                 // mov edx, ebp
		0x48, 0x83, 0xEC, 0x20,                     // sub rsp, 20h
		0x48, 0xB8,                                 // mov rax, imm64
	};
	memcpy(p, save, sizeof(save)); p += sizeof(save);
	const uint64_t nOnRefuse = reinterpret_cast<uint64_t>(&Guards_OnStringTableSizes);
	memcpy(p, &nOnRefuse, 8); p += 8;
	const uint8_t restore[] = {
		0xFF, 0xD0,                                 // call rax
		0x48, 0x83, 0xC4, 0x20,                     // add rsp, 20h
		0x41, 0x5B, 0x41, 0x5A, 0x41, 0x59, 0x41, 0x58, 0x5A, 0x59, // pop r11-r8, rdx, rcx
		0x58, 0x9D,                                 // pop rax; popfq
		0x0F, 0x28, 0xB4, 0x24, 0xD0, 0x00, 0x00, 0x00, // movaps xmm6, [rsp+0D0h]
		0x31, 0xDB,                                 // xor ebx, ebx
		0x4C, 0x8D, 0x77, 0x60,                     // lea r14, [rdi+60h]
		0x4C, 0x8D, 0x7F, 0x58,                     // lea r15, [rdi+58h]
	};
	memcpy(p, restore, sizeof(restore)); p += sizeof(restore);
	uint8_t* const pJmpJoin = p; p += 5;            // jmp join

	pJae[0] = 0x0F; pJae[1] = 0x83;
	Guards_WriteRel32(pJae, 6, pRefuse);
	pJa[0] = 0x0F; pJa[1] = 0x87;
	Guards_WriteRel32(pJa, 6, pRefuse);
	pJmpBack[0] = 0xE9;
	Guards_WriteRel32(pJmpBack, 5, pBack);
	pJmpJoin[0] = 0xE9;
	Guards_WriteRel32(pJmpJoin, 5, pJoin);
	FlushInstructionCache(GetCurrentProcess(), pEntry, static_cast<SIZE_T>(p - pEntry));

	DWORD nOld = 0;
	if (!VirtualProtect(pSite, 7, PAGE_EXECUTE_READWRITE, &nOld))
	{
		S30Log("[GUARD] string table size read not patched -- string table sizes unchecked\n");
		return p;
	}
	pSite[0] = 0xE9;
	Guards_WriteRel32(pSite, 5, pEntry);
	pSite[5] = 0x90;
	pSite[6] = 0x90;
	VirtualProtect(pSite, 7, nOld, &nOld);
	FlushInstructionCache(GetCurrentProcess(), pSite, 7);
	S30Log("[GUARD] string table sizes 0x%llX bounded\n", static_cast<unsigned long long>(S30Pattern_Rva(pSite)));
	return p;
}

bool S30Guards_Install(void)
{
	uint8_t* const pStubs = S30Image_AllocNear(0x1000, PAGE_EXECUTE_READWRITE);
	if (pStubs)
		Guards_InstallStringTableSizes(Guards_InstallParseEnts(pStubs));
	else
		S30Log("[GUARD] no stub page near the image -- entity table writes and string table sizes unchecked\n");
	Guards_InstallSplitClamp();
	return Guards_InstallDynamicProp();
}
