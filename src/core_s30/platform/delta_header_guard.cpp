//=============================================================================//
//
// Purpose: CL_ParseDeltaHeader and CL_CopyNewEntity compare the entity index
//          with a signed branch (jl). A negative value passes the MAX_EDICTS
//          check, so the delta can carry an entity index the table does not
//          have. Flip the two branches that read a wire-derived index to
//          unsigned (jb). The check on entry to CL_ParseDeltaHeader stays signed:
//          the header base starts every packet at -1.
//
//=============================================================================//
#include <windows.h>
#include <cstdint>
#include <cstdlib>
#include "delta_header_guard.h"
#include "concommand.h"
#include "s30_image.h"
#include "s30_log.h"
#include "s30_pattern.h"

namespace
{
	struct DeltaBoundSite_t
	{
		const char* pszPattern;
		size_t nCondOffset;   // 7C (jl) in the pattern
		const char* pszWhat;
	};

	const DeltaBoundSite_t kSites[] =
	{
		{ "44 89 47 1C 41 81 F8 00 40 00 00 7C", 11,
			"CL_ParseDeltaHeader computed header base" },
		{ "81 79 18 00 40 00 00 4D 8B E1 4C 8B EA 41 C6 01 00 48 8B D9 7C", 20,
			"CL_CopyNewEntity new entity index" },
	};

	bool PatchSite(const DeltaBoundSite_t& site)
	{
		int nMatches = 0;
		uint8_t* const pSite = S30Pattern_FindUnique(site.pszPattern, &nMatches);
		if (!pSite)
		{
			S30Log("[DELTA-HDR] %s site unresolved (matches=%d) -- not patched\n",
				site.pszWhat, nMatches);
			return false;
		}

		uint8_t* const pCond = pSite + site.nCondOffset;
		if (*pCond != 0x7C)
		{
			S30Log("[DELTA-HDR] %s at r5apex+0x%llX is not jl (%02X) -- not patched\n",
				site.pszWhat, static_cast<unsigned long long>(S30Pattern_Rva(pSite)), *pCond);
			return false;
		}

		DWORD nOldProt = 0;
		if (!VirtualProtect(pCond, 1, PAGE_EXECUTE_READWRITE, &nOldProt))
		{
			S30Log("[DELTA-HDR] %s protect failed (%lu) -- not patched\n",
				site.pszWhat, GetLastError());
			return false;
		}
		*pCond = 0x72; // jl -> jb
		VirtualProtect(pCond, 1, nOldProt, &nOldProt);
		FlushInstructionCache(GetCurrentProcess(), pSite, site.nCondOffset + 1);

		S30Log("[DELTA-HDR] %s: signed jl -> unsigned jb at r5apex+0x%llX\n",
			site.pszWhat, static_cast<unsigned long long>(S30Pattern_Rva(pSite)));
		return true;
	}
}

bool S30DeltaHeaderGuard_Install(void)
{
	S30ConCommand_RegisterConVar("bridge_delta_header_bound", "1",
		"1 = bound the CL_ParseDeltaHeader and CL_CopyNewEntity entity index with an "
		"unsigned compare (default). 0 = leave the signed compare in place.");

	const char* const pszValue = S30ConCommand_GetString("bridge_delta_header_bound");
	if (pszValue && atoi(pszValue) == 0)
	{
		S30Log("[DELTA-HDR] bridge_delta_header_bound=0 -- signed entity bound left in place\n");
		return true;
	}

	int nPatched = 0;
	for (const DeltaBoundSite_t& site : kSites)
	{
		if (PatchSite(site))
			++nPatched;
	}

	const int nExpected = static_cast<int>(sizeof(kSites) / sizeof(kSites[0]));
	if (nPatched != nExpected)
		S30Log("[DELTA-HDR] %d/%d entity bound sites patched\n", nPatched, nExpected);
	return nPatched == nExpected;
}
