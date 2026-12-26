//=============================================================================//
//
// Purpose: Clip a DPT_Array delta's wire element count to the RecvProp's length.
//
// The delta decoder reads an array property's element count straight off the
// wire and writes that many elements. The RecvProp's count is only used
// afterwards, to zero the remainder.
//
// The clamp sits in a cave in front of the array branch and cuts the wire count
// down to the RecvProp's length. The cursor is then left mid-element, so the
// frame hook drops the connection instead of trusting the rest of the stream.
//
//=============================================================================//
#include <windows.h>
#include <cstdint>
#include <cstring>
#include "array_clamp.h"
#include "s30_image.h"
#include "s30_log.h"
#include "s30_pattern.h"

// Set by the cave when it cuts a count.
static volatile unsigned char s_arrayCountClamped = 0;

bool S30ArrayClamp_TakeFlag(void)
{
	if (!s_arrayCountClamped)
		return false;
	s_arrayCountClamped = 0;
	return true;
}

bool S30ArrayClamp_Install(void)
{
	// mov eax,[rbp-30h] ; xor r8d,r8d ; test eax,eax ; jle <no array> ;
	// movsxd rcx,[r14+58h] -- the array branch's count load and stride load.
	uint8_t* const pSite = S30Pattern_FindUnique(
		"8B 45 D0 45 33 C0 85 C0 0F 8E ?? ?? ?? ?? 49 63 4E 58");

	if (!pSite)
	{
		S30Log("[ARR-CLAMP] array count site unresolved -- wire count reaches the "
			"record unchecked\n");
		return false;
	}

	static const uint8_t kSite[8] = { 0x8B, 0x45, 0xD0, 0x45, 0x33, 0xC0, 0x85, 0xC0 };
	if (memcmp(pSite, kSite, sizeof(kSite)) != 0)
	{
		S30Log("[ARR-CLAMP] site %p mismatch (%02X %02X %02X %02X) -- not patched\n",
			pSite, pSite[0], pSite[1], pSite[2], pSite[3]);
		return false;
	}

	const uintptr_t siteAddr = reinterpret_cast<uintptr_t>(pSite);
	const uintptr_t resumeAddr = siteAddr + sizeof(kSite);
	void* const cave = S30Image_AllocNear(64, PAGE_EXECUTE_READWRITE);
	if (!cave)
	{
		S30Log("[ARR-CLAMP] no cave near %p\n", pSite);
		return false;
	}

	uint8_t* const c = reinterpret_cast<uint8_t*>(cave);
	int pos = 0;

	// mov eax, [rbp-30h] -- wire element count
	static const uint8_t kLoadCount[] = { 0x8B, 0x45, 0xD0 };
	memcpy(c + pos, kLoadCount, sizeof(kLoadCount)); pos += sizeof(kLoadCount);

	// mov ecx, [r14+5Ch] -- RecvProp::m_nElements, owned by this client. The
	// SendProp's count arrives in the server's send table and bounds nothing.
	static const uint8_t kLoadDeclared[] = { 0x41, 0x8B, 0x4E, 0x5C };
	memcpy(c + pos, kLoadDeclared, sizeof(kLoadDeclared)); pos += sizeof(kLoadDeclared);

	// test ecx,ecx ; jle .zero -- a prop with no declared length is written with
	// zero elements; the wire count is not a bound for it.
	c[pos++] = 0x85; c[pos++] = 0xC9;
	const int nZeroJle = pos;
	c[pos++] = 0x7E; c[pos++] = 0x00; // rel8 patched below

	// cmp eax,ecx ; jle .native
	c[pos++] = 0x3B; c[pos++] = 0xC1;
	const int nNativeJle = pos;
	c[pos++] = 0x7E; c[pos++] = 0x00; // rel8 patched below

	// mov eax, ecx -- clip
	c[pos++] = 0x8B; c[pos++] = 0xC1;
	const int nFlagStore = pos;

	// mov rcx, &flag ; mov byte ptr [rcx], 1 -- the cave sits by the game image
	// and the flag in this module, too far apart for a rip-relative store.
	const uint64_t flagAddr = reinterpret_cast<uint64_t>(&s_arrayCountClamped);
	c[pos++] = 0x48; c[pos++] = 0xB9;
	memcpy(c + pos, &flagAddr, sizeof(flagAddr)); pos += sizeof(flagAddr);
	c[pos++] = 0xC6; c[pos++] = 0x01; c[pos++] = 0x01;

	// .native: xor r8d,r8d ; test eax,eax ; jmp <jle>
	const int nNative = pos;
	c[pos++] = 0x45; c[pos++] = 0x33; c[pos++] = 0xC0;
	c[pos++] = 0x85; c[pos++] = 0xC0;
	c[pos++] = 0xE9;
	int32_t backRel = static_cast<int32_t>(resumeAddr - (reinterpret_cast<uintptr_t>(c) + pos + 4));
	memcpy(c + pos, &backRel, 4); pos += 4;

	// .zero: xor eax,eax ; jmp .flagStore -- zero-length array prop
	const int nZero = pos;
	c[pos++] = 0x31; c[pos++] = 0xC0;
	c[pos++] = 0xEB;
	c[pos++] = static_cast<uint8_t>(nFlagStore - (pos + 1));

	c[nZeroJle + 1] = static_cast<uint8_t>(nZero - (nZeroJle + 2));
	c[nNativeJle + 1] = static_cast<uint8_t>(nNative - (nNativeJle + 2));

	DWORD oldProt = 0;
	VirtualProtect(cave, 64, PAGE_EXECUTE_READ, &oldProt);
	VirtualProtect(pSite, sizeof(kSite), PAGE_EXECUTE_READWRITE, &oldProt);
	pSite[0] = 0xE9;
	int32_t caveRel = static_cast<int32_t>(reinterpret_cast<uintptr_t>(cave) - (siteAddr + 5));
	memcpy(pSite + 1, &caveRel, 4);
	memset(pSite + 5, 0x90, 3);
	VirtualProtect(pSite, sizeof(kSite), oldProt, &oldProt);
	FlushInstructionCache(GetCurrentProcess(), pSite, sizeof(kSite));

	S30Log("[ARR-CLAMP] DPT_Array count clamp installed at r5apex+0x%llX (cave %p, %d bytes)\n",
		static_cast<unsigned long long>(S30Pattern_Rva(pSite)), cave, pos);
	return true;
}
