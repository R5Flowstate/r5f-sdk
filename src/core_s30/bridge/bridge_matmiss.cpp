//=============================================================================//
//
// Purpose: logs every material name the client looks up and does not have.
//
// The material system resolves "<name>" + shader type to an asset. A name with
// no asset silently returns the per-type error material, so a particle or model
// that names a material the client's paks lack just draws the error texture.
//
//=============================================================================//
#include <windows.h>
#include <cstdint>
#include "thirdparty/detours/include/detours.h"
#include "bridge_matmiss.h"
#include "s30_log.h"
#include "s30_pattern.h"

static const char* const s_pszPatternFindMaterial =
	"40 55 57 41 56 48 81 EC 30 04 00 00 48 8D 6C 24 20 48 89 9D 30 04 00 00 48 8B FA 48 89 B5 40 04 00 00 45 0F B6 F0 48 85 D2 0F 84 ?? ?? ?? ?? 80 3A 00 0F 84";
static const ptrdiff_t EMPTY_NAME_JZ = 0x29;      // jz -> "return error material" tail
static const ptrdiff_t EMPTY_NAME_JZ_NEXT = 0x2F;
static const size_t kShaderTypes = 11;
static const size_t kMaxLogged = 256;

static const char* const s_pszShaderTypes[kShaderTypes] =
{
	"rgdu", "rgdp", "rgdc", "sknu", "sknp", "sknc", "wldu", "wldc", "ptcu", "ptcs", "rgbs",
};

typedef void* (*FindMaterial_t)(void* pMaterialSystem, const char* pszName, uint8_t nShaderType, void* pUnknown, char bComplain);

static FindMaterial_t v_FindMaterial = nullptr;
static void*** s_pppErrorMaterials = nullptr;     // -> array of per-type error materials
static SRWLOCK s_lock = SRWLOCK_INIT;
static uint64_t s_logged[kMaxLogged];
static size_t s_nLogged = 0;

static uint64_t MatMiss_Key(const char* pszName, uint8_t nShaderType)
{
	uint64_t h = 0xCBF29CE484222325ull ^ nShaderType;
	for (const char* p = pszName; *p; ++p)
	{
		char c = *p;
		if (c >= 'A' && c <= 'Z')
			c += 'a' - 'A';
		else if (c == '\\')
			c = '/';
		h = (h ^ static_cast<uint8_t>(c)) * 0x100000001B3ull;
	}
	return h;
}

// True the first time a (name, type) pair is seen, until the table is full.
static bool MatMiss_FirstSeen(uint64_t key, bool* pbFull)
{
	bool bFirst = false;
	AcquireSRWLockExclusive(&s_lock);
	size_t i = 0;
	while (i < s_nLogged && s_logged[i] != key)
		++i;
	if (i == s_nLogged && s_nLogged < kMaxLogged)
	{
		s_logged[s_nLogged++] = key;
		bFirst = true;
		*pbFull = s_nLogged == kMaxLogged;
	}
	ReleaseSRWLockExclusive(&s_lock);
	return bFirst;
}

static void* h_FindMaterial(void* pMaterialSystem, const char* pszName, uint8_t nShaderType, void* pUnknown, char bComplain)
{
	void* const pMaterial = v_FindMaterial(pMaterialSystem, pszName, nShaderType, pUnknown, bComplain);

	if (!pszName || !*pszName || nShaderType >= kShaderTypes)
		return pMaterial;
	void** const ppErrorMaterials = *s_pppErrorMaterials;
	if (!ppErrorMaterials || pMaterial != ppErrorMaterials[nShaderType])
		return pMaterial;

	bool bFull = false;
	if (MatMiss_FirstSeen(MatMiss_Key(pszName, nShaderType), &bFull))
	{
		S30Log("[MATL-MISS] '%.160s' type %s has no material, bound to error\n", pszName, s_pszShaderTypes[nShaderType]);
		if (bFull)
			S30Log("[MATL-MISS] %zu distinct misses, further misses not logged\n", kMaxLogged);
	}
	return pMaterial;
}

bool S30MatMiss_Install(void)
{
	int nMatches = 0;
	uint8_t* const pFunc = S30Pattern_FindUnique(s_pszPatternFindMaterial, &nMatches);
	if (!pFunc)
	{
		S30Log("[MATL-MISS] material lookup unresolved (%d matches) -- missing materials not reported\n", nMatches);
		return false;
	}

	// The empty-name branch lands on "mov rax, [error materials]; mov rax, [rax+type*8]".
	uint8_t* const pTail = pFunc + EMPTY_NAME_JZ_NEXT + *reinterpret_cast<const int32_t*>(pFunc + EMPTY_NAME_JZ + 2);
	if (pTail[0] != 0x48 || pTail[1] != 0x8B || pTail[2] != 0x05)
	{
		S30Log("[MATL-MISS] error material table not at the empty-name tail -- missing materials not reported\n");
		return false;
	}
	s_pppErrorMaterials = reinterpret_cast<void***>(pTail + 7 + *reinterpret_cast<const int32_t*>(pTail + 3));

	v_FindMaterial = reinterpret_cast<FindMaterial_t>(pFunc);
	DetourTransactionBegin();
	DetourUpdateThread(GetCurrentThread());
	DetourAttach(&reinterpret_cast<PVOID&>(v_FindMaterial), h_FindMaterial);
	const LONG nError = DetourTransactionCommit();
	S30Log("[MATL-MISS] material lookup 0x%llX %s\n",
		static_cast<unsigned long long>(S30Pattern_Rva(pFunc)), nError == NO_ERROR ? "hooked" : "FAILED");
	return nError == NO_ERROR;
}
