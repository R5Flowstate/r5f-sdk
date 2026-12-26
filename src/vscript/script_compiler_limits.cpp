//=============================================================================//
//
// Purpose: raises the dedicated script compiler's functionref type data
//          buffer. Every distinct functionref signature in a VM takes
//          6 + 2 * paramCount bytes of it for the VM's whole lifetime, and the
//          stock 64 KiB is a fatal engine error once the script set outgrows it.
//
//=============================================================================//

#include "core/stdafx.h"
#include "tier0/dbg.h"
#include "tier0/memaddr.h"
#include "tier0/module.h"
#include "script_compiler_limits.h"

#if !defined(CLIENT_DLL)

static constexpr uint32_t FUNCREF_BUF_STOCK = 0x10000;
static constexpr uint32_t FUNCREF_BUF_SIZE = 0x40000;

// Compiler ctor: mov edx, <size> / call MemAlloc / ... / mov [rdi+4218h] base,
// [rdi+4220h] cursor, add rax, <size> / mov [rdi+4228h] end.
static CMemory s_funcRefAlloc;
static constexpr ptrdiff_t FUNCREF_ALLOC_IMM = 0x1;
static constexpr ptrdiff_t FUNCREF_END_IMM = 0x2E;

static void ScriptCompilerLimits_SetSize(const uint32_t nSize)
{
	const uint8_t* const b = reinterpret_cast<const uint8_t*>(&nSize);
	const vector<uint8_t> imm = { b[0], b[1], b[2], b[3] };
	s_funcRefAlloc.Offset(FUNCREF_ALLOC_IMM).Patch(imm);
	s_funcRefAlloc.Offset(FUNCREF_END_IMM).Patch(imm);
}

void VScriptCompilerLimits::GetAdr(void) const
{
	LogFunAdr("ScriptCompiler_FuncRefAlloc", s_funcRefAlloc.RCast<void*>());
}

void VScriptCompilerLimits::GetFun(void) const
{
	s_funcRefAlloc = Module_FindPattern(g_GameDll,
		"BA 00 00 01 00 48 8B C8 41 FF 50 08 48 81 05 ?? ?? ?? ?? 00 00 01 00 "
		"48 8D 55 ?? 48 89 87 18 42 00 00 48 8B CF 48 89 87 20 42 00 00 "
		"48 05 00 00 01 00 48 89 87 28 42 00 00");

	if (!s_funcRefAlloc)
		Warning(eDLL_T::SERVER, "[SQ-LIMITS] functionref buffer pattern unresolved; "
			"compiler keeps the stock 64 KiB\n");
}

void VScriptCompilerLimits::Detour(const bool bAttach) const
{
	if (!s_funcRefAlloc)
		return;

	ScriptCompilerLimits_SetSize(bAttach ? FUNCREF_BUF_SIZE : FUNCREF_BUF_STOCK);
	if (bAttach)
		DevMsg(eDLL_T::SERVER, "[SQ-LIMITS] functionref type buffer %u KiB\n", FUNCREF_BUF_SIZE / 1024);
}

#endif // !CLIENT_DLL
