//=============================================================================//
//
// Purpose: a failed info_particle_system create in
//          StartParticleEffectOnEntityWithPos_ReturnEntity raises a script error
//          instead of dereferencing null.
//
// On a null create the native zeroes the entity register and falls into
// `cmp [rbx+0B28h]`. Its sibling StartParticleEffectOnEntity_ReturnEntity
// reports "Failed to allocate" and returns null on the same failure. The
// branch is redirected to a stub that does the same: report, then leave
// through this function's own `xor eax, eax` epilogue.
//
//=============================================================================//
#include "core/stdafx.h"
#include "particle_create.h"

static constexpr size_t    PATCH_LEN        = 16;   // test rax..mov rdx,rbx, up to the E8 spawn call
static constexpr ptrdiff_t EPILOGUE_FROM_SITE = -0x3C; // xor eax,eax / mov rbp,[rsp+60h] / ... / ret
static constexpr ptrdiff_t SAVE_RBX_FROM_SITE = -0x2C; // mov [rsp+50h], rbx

typedef void (*ScriptErrorFn_t)(const char* pszFormat, ...);
static ScriptErrorFn_t v_ScriptError = nullptr;
static const char*     s_pszAllocFail = nullptr;
static uint8_t*        s_pSite = nullptr;
static uint8_t*        s_pStub = nullptr;
static uint8_t         s_saved[PATCH_LEN];
static bool            s_bPatched = false;

static void ParticleCreate_Fail(void)
{
	static bool s_bAnnounced = false;
	if (!s_bAnnounced)
	{
		s_bAnnounced = true;
		Warning(eDLL_T::SERVER, "[FX] info_particle_system create returned null (edicts full?)\n");
	}
	v_ScriptError(s_pszAllocFail);
}

static void Stub_PutU64(uint8_t* p, const void* v)
{
	const uint64_t n = reinterpret_cast<uint64_t>(v);
	memcpy(p, &n, sizeof(n));
}

static uint8_t* ParticleCreate_EmitStub(void)
{
	uint8_t code[] = {
		0x48, 0x85, 0xC0,                         // 00 test rax, rax
		0x74, 0x1F,                               // 03 jz   fail (24)
		0x48, 0x8B, 0x58, 0x08,                   // 05 mov  rbx, [rax+8]
		0x48, 0x85, 0xDB,                         // 09 test rbx, rbx
		0x74, 0x11,                               // 0C jz   restore (1F)
		0x48, 0x8B, 0xD3,                         // 0E mov  rdx, rbx
		0xFF, 0x25, 0x00, 0x00, 0x00, 0x00,       // 11 jmp  [rip] -> spawn call
		0, 0, 0, 0, 0, 0, 0, 0,                   // 17
		0x48, 0x8B, 0x5C, 0x24, 0x50,             // 1F restore: mov rbx, [rsp+50h]
		0x48, 0xB8, 0, 0, 0, 0, 0, 0, 0, 0,       // 24 fail: mov rax, ParticleCreate_Fail
		0xFF, 0xD0,                               // 2E call rax
		0xFF, 0x25, 0x00, 0x00, 0x00, 0x00,       // 30 jmp  [rip] -> epilogue
		0, 0, 0, 0, 0, 0, 0, 0                    // 36
	};
	Stub_PutU64(code + 0x17, s_pSite + PATCH_LEN);
	Stub_PutU64(code + 0x26, reinterpret_cast<void*>(&ParticleCreate_Fail));
	Stub_PutU64(code + 0x36, s_pSite + EPILOGUE_FROM_SITE);

	uint8_t* const pStub = static_cast<uint8_t*>(VirtualAlloc(nullptr, sizeof(code), MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
	if (!pStub)
		return nullptr;
	memcpy(pStub, code, sizeof(code));
	DWORD oldProt = 0;
	if (!VirtualProtect(pStub, sizeof(code), PAGE_EXECUTE_READ, &oldProt))
	{
		VirtualFree(pStub, 0, MEM_RELEASE);
		return nullptr;
	}
	FlushInstructionCache(GetCurrentProcess(), pStub, sizeof(code));
	return pStub;
}

static void ParticleCreate_Write(const uint8_t* pBytes)
{
	DWORD oldProt = 0;
	VirtualProtect(s_pSite, PATCH_LEN, PAGE_EXECUTE_READWRITE, &oldProt);
	memcpy(s_pSite, pBytes, PATCH_LEN);
	VirtualProtect(s_pSite, PATCH_LEN, oldProt, &oldProt);
	FlushInstructionCache(GetCurrentProcess(), s_pSite, PATCH_LEN);
}

void VParticleCreateGuard::GetAdr(void) const
{
	LogVarAdr("ParticleWithPos_NullCreate", s_pSite);
	LogFunAdr("Script_ErrorPrintf", v_ScriptError);
}

void VParticleCreateGuard::GetFun(void) const
{
	// test rax,rax; jnz; xor ebx,ebx; jmp; mov rbx,[rax+8]; mov rdx,rbx; call; mov r15d,200h; cmp [rbx+0B28h],edi
	s_pSite = Module_FindPattern(g_GameDll,
		"48 85 C0 75 04 33 DB EB 0C 48 8B 58 08 48 8B D3 E8 ?? ?? ?? ?? 41 BF 00 02 00 00 39 BB 28 0B 00 00")
		.RCast<uint8_t*>();

	// StartParticleEffectOnEntity_ReturnEntity fail path: lea rcx, "Failed to allocate..."; call ScriptError.
	const CMemory fail = Module_FindPattern(g_GameDll,
		"4C 8B 7C 24 48 48 8B C3 EB 0E 48 8D 0D ?? ?? ?? ?? E8 ?? ?? ?? ?? 33 C0");
	if (fail)
	{
		s_pszAllocFail = fail.Offset(0xA).ResolveRelativeAddress(0x3, 0x7).RCast<const char*>();
		v_ScriptError = fail.Offset(0x11).FollowNearCall().RCast<ScriptErrorFn_t>();
	}
}

void VParticleCreateGuard::Detour(const bool bAttach) const
{
	if (!bAttach)
	{
		if (s_bPatched)
		{
			ParticleCreate_Write(s_saved);
			s_bPatched = false;
		}
		return;
	}

	if (s_bPatched)
		return;
	if (!s_pSite || !v_ScriptError || !s_pszAllocFail)
	{
		Warning(eDLL_T::SERVER, "[FX] particle null-create guard unresolved -- a full edict table still crashes the native\n");
		return;
	}

	static const uint8_t kEpilogue[] = { 0x33, 0xC0, 0x48, 0x8B, 0x6C, 0x24, 0x60 };
	static const uint8_t kSaveRbx[]  = { 0x48, 0x89, 0x5C, 0x24, 0x50 };
	if (memcmp(s_pSite + EPILOGUE_FROM_SITE, kEpilogue, sizeof(kEpilogue)) != 0
		|| memcmp(s_pSite + SAVE_RBX_FROM_SITE, kSaveRbx, sizeof(kSaveRbx)) != 0
		|| s_pSite[PATCH_LEN] != 0xE8)
	{
		Warning(eDLL_T::SERVER, "[FX] particle null-create frame mismatch -- not patched\n");
		return;
	}

	if (!s_pStub)
		s_pStub = ParticleCreate_EmitStub();
	if (!s_pStub)
	{
		Warning(eDLL_T::SERVER, "[FX] particle null-create stub alloc failed\n");
		return;
	}

	uint8_t jmp[PATCH_LEN] = { 0xFF, 0x25, 0x00, 0x00, 0x00, 0x00, 0, 0, 0, 0, 0, 0, 0, 0, 0x90, 0x90 };
	Stub_PutU64(jmp + 6, s_pStub);
	memcpy(s_saved, s_pSite, PATCH_LEN);
	ParticleCreate_Write(jmp);
	s_bPatched = true;
}
