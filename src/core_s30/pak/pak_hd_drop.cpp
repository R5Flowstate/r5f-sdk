//=============================================================================//
//
// Purpose: run without the HD texture packs (.opt.starpak).
//
// The pak loader caches one decision per boot: whether optional streams are
// dropped. It computes it from "-emulate_streaming_install 1" the first time a
// pak loads. When the install has no core HD packs, both cache bytes are set
// before that, so every pak takes the engine's own drop path and keeps only its
// permanent and mandatory mips.
//
// -hd_textures 0 forces the drop, -hd_textures 1 forces the full path.
//
//=============================================================================//
#include <windows.h>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include "s30_log.h"
#include "s30_pattern.h"
#include "pak_hd_drop.h"

// mov [isDropping], al ; mov [hasChecked], 1 ; jmp ; movzx eax, [isDropping] ; test al, al ; jnz
static const char* const s_pszPatternDropCache =
	"88 05 ?? ?? ?? ?? C6 05 ?? ?? ?? ?? 01 EB ?? 0F B6 05 ?? ?? ?? ?? 84 C0 0F 85";

// Every pak's HD mips live in these two; without them nothing optional can stream.
static const char* const s_pszCorePacks[] = {
	"paks\\Win64\\pc_all.opt.starpak",
	"paks\\Win64\\pc_roots(01).opt.starpak",
};

static uint8_t* HdDrop_RipTarget(uint8_t* pInsn, int nDispOffset, int nInsnLen)
{
	int32_t nRel = 0;
	memcpy(&nRel, pInsn + nDispOffset, sizeof(nRel));
	return pInsn + nInsnLen + nRel;
}

// -1 = not given, else the parsed value.
static int HdDrop_CommandLineMode(void)
{
	const char* const pszCommandLine = GetCommandLineA();
	static const char kToken[] = "-hd_textures";
	const char* p = pszCommandLine ? strstr(pszCommandLine, kToken) : nullptr;
	if (!p)
		return -1;
	p += sizeof(kToken) - 1;
	if (*p != ' ' && *p != '\t')
		return -1;
	return atoi(p) != 0 ? 1 : 0;
}

static const char* HdDrop_FirstMissingCorePack(void)
{
	char root[MAX_PATH];
	const DWORD n = GetModuleFileNameA(nullptr, root, MAX_PATH);
	if (n == 0 || n >= MAX_PATH)
		return nullptr;
	char* const pSlash = strrchr(root, '\\');
	if (!pSlash)
		return nullptr;
	pSlash[1] = '\0';

	for (const char* const pszRel : s_pszCorePacks)
	{
		char full[MAX_PATH];
		if (_snprintf_s(full, sizeof(full), _TRUNCATE, "%s%s", root, pszRel) < 0)
			return pszRel;
		const DWORD nAttr = GetFileAttributesA(full);
		if (nAttr == INVALID_FILE_ATTRIBUTES || (nAttr & FILE_ATTRIBUTE_DIRECTORY))
			return pszRel;
	}
	return nullptr;
}

bool S30PakHdDrop_Install(void)
{
	const int nMode = HdDrop_CommandLineMode();
	const char* const pszMissing = nMode < 0 ? HdDrop_FirstMissingCorePack() : nullptr;
	const bool bDrop = nMode == 0 || (nMode < 0 && pszMissing);
	if (!bDrop)
	{
		S30Log("[PAK-HD] HD texture packs %s -- optional streams load\n", nMode == 1 ? "forced on" : "present");
		return true;
	}

	int nMatches = 0;
	uint8_t* const pHit = S30Pattern_FindUnique(s_pszPatternDropCache, &nMatches);
	if (!pHit)
	{
		S30Log("[PAK-HD] drop cache site unresolved (matches=%d) -- missing HD packs will fail to open\n", nMatches);
		return false;
	}

	uint8_t* const pIsDropping = HdDrop_RipTarget(pHit, 2, 6);
	uint8_t* const pHasChecked = HdDrop_RipTarget(pHit + 6, 2, 7);
	if (HdDrop_RipTarget(pHit + 15, 3, 7) != pIsDropping)
	{
		S30Log("[PAK-HD] drop cache site +0x%llX reads a different flag than it writes -- not patched\n",
			static_cast<unsigned long long>(S30Pattern_Rva(pHit)));
		return false;
	}

	*pIsDropping = 1;
	*pHasChecked = 1;
	if (nMode == 0)
		S30Log("[PAK-HD] HD texture packs off (-hd_textures 0) -- optional streams dropped (+0x%llX)\n",
			static_cast<unsigned long long>(S30Pattern_Rva(pIsDropping)));
	else
		S30Log("[PAK-HD] '%s' missing -- optional streams dropped, textures use mandatory mips (+0x%llX)\n",
			pszMissing, static_cast<unsigned long long>(S30Pattern_Rva(pIsDropping)));
	return true;
}
