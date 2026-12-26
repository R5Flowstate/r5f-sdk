//=============================================================================//
//
// Purpose: an unsigned pak (no 0x20 header flag) asks a policy function whether
// signatures are required; it always answers yes. Making it answer no lets custom
// map and mod paks load; signed paks are still verified.
//
//=============================================================================//
#include <windows.h>
#include <cstdint>
#include <cstring>
#include "s30_log.h"
#include "s30_pattern.h"
#include "pak_unsigned.h"

// P_VS check: test byte [r8+6], 20h ; jnz ; call <policy> ; test al, al ; jz
static const char* const s_pszPatternVerifyStream = "41 F6 40 06 20 75 ?? E8 ?? ?? ?? ?? 84 C0 74 ??";
static const int kCallOffset = 7;
static const uint8_t kPolicyPrologue[] = { 0x40, 0x55, 0x48, 0x8D, 0xAC, 0x24 };

bool S30PakUnsigned_Install(void)
{
	int nMatches = 0;
	uint8_t* const pHit = S30Pattern_FindUnique(s_pszPatternVerifyStream, &nMatches);
	if (!pHit)
	{
		S30Log("[PAK-UNSIGNED] signature policy site unresolved (matches=%d) -- unsigned paks will not load\n", nMatches);
		return false;
	}

	int32_t nRel = 0;
	memcpy(&nRel, pHit + kCallOffset + 1, sizeof(nRel));
	uint8_t* const pPolicy = pHit + kCallOffset + 5 + nRel;
	if (memcmp(pPolicy, kPolicyPrologue, sizeof(kPolicyPrologue)) != 0)
	{
		S30Log("[PAK-UNSIGNED] policy function at +0x%llX has an unexpected prologue -- unsigned paks will not load\n",
			static_cast<unsigned long long>(S30Pattern_Rva(pPolicy)));
		return false;
	}

	static const uint8_t kReturnFalse[] = { 0x31, 0xC0, 0xC3 }; // xor eax, eax ; ret
	DWORD nOld = 0;
	if (!VirtualProtect(pPolicy, sizeof(kReturnFalse), PAGE_EXECUTE_READWRITE, &nOld))
	{
		S30Log("[PAK-UNSIGNED] VirtualProtect failed (%lu)\n", GetLastError());
		return false;
	}
	memcpy(pPolicy, kReturnFalse, sizeof(kReturnFalse));
	VirtualProtect(pPolicy, sizeof(kReturnFalse), nOld, &nOld);
	FlushInstructionCache(GetCurrentProcess(), pPolicy, sizeof(kReturnFalse));

	S30Log("[PAK-UNSIGNED] unsigned paks allowed (policy +0x%llX); signed paks are still verified\n",
		static_cast<unsigned long long>(S30Pattern_Rva(pPolicy)));
	return true;
}
