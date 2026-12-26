//=============================================================================//
//
// Purpose: SDK script natives on the S30 CLIENT and UI VMs.
//
// S30.1 facts:
//   0xF59C10  CSquirrelVM::RegisterFunction(vm, binding, typed): the 0x58-byte
//             binding S21 uses (name +0, return +8, params +0x10, function +0x50);
//             typed registrations also set +0x1C = 1 and +0x2C = 35.
//   0xA3D540  registers the input natives on a starting CLIENT (0xA37420) or
//             UI (0xA84D40) VM, before its scripts compile. CSquirrelVM +0x30 is
//             the HSQUIRRELVM, +0x58 the context byte (1 CLIENT, 2 UI).
//   HSQUIRRELVM: +0x14 shared-state index, +0x40 frame base (argument n at
//             base[n]), +0x58 stack top, +0x60 stack. Values are 64-bit with the
//             type in bits 59..63: null 2, int 3, float 4, bool 5, string 10
//             (object at (value & 0x1FFFFFFFFFFF) << 3, text at +0x24);
//             types 9 and up are refcounted.
//   0xF65910  sq_pushstring(v, text, len); 0xF69F10 sq_throwerror(v, text);
//   0xF48650  releases a refcounted value.
//   0xF65E30  sq_newarray(v, size): pushes an array of size nulls (type 13).
//   0xF664F0  sq_arrayappend(v, idx): pops the top into the array at idx.
//   Array object: +0x28 values (64-bit tagged), +0x30 count.
//
//=============================================================================//
#include <windows.h>
#include <cstdint>
#include <cstring>
#include <cstdio>
#include <cstdarg>
#include "thirdparty/detours/include/detours.h"
#include "script_natives.h"
#include "natives.h"
#include "bridge_netchan.h"
#include "sdk_commands.h"
#include "mod_sync.h"
#include "s30_log.h"
#include "s30_pattern.h"
#include "mod_script_natives.h"

static const char* const s_pszPatternRegisterFunction = "48 83 EC 38 45 0F B6 C8 C6 44 24 20 00";
static const char* const s_pszPatternInputRegister =
	"48 89 5C 24 10 48 89 6C 24 18 56 57 41 54 41 56 41 57 48 83 EC 30 48 8B F9";
// The twin that follows it pushes type 11 (tag 0x58) instead of a string (0x50).
static const char* const s_pszPatternPushString =
	"48 89 5C 24 08 57 48 83 EC 20 48 8B D9 48 85 D2 74 ?? 0F B6 41 14 48 8D 0D ?? ?? ?? ?? 48 8B 04 C1 48 8B 88 40 40 00 00 E8 "
	"?? ?? ?? ?? 48 C1 E8 03 48 BA FF FF FF FF FF 1F 00 00 48 23 C2 48 B9 00 00 00 00 00 00 00 50";
static const char* const s_pszPatternThrowError =
	"40 53 48 83 EC 20 0F B6 41 14 48 8B D9 48 8D 0D ?? ?? ?? ?? 41 B8 FF FF FF FF";
static const char* const s_pszPatternRelease = "48 89 5C 24 18 48 89 6C 24 20 41 54 41 56 41 57";
// The trailing tag (0x68 << 56) is the array type; the table twin pushes another.
static const char* const s_pszPatternNewArray =
	"40 53 48 83 EC 20 0F B6 41 14 48 8B D9 48 8D 0D ?? ?? ?? ?? 48 8B 0C C1 E8 ?? ?? ?? ?? 48 C1 E8 03 "
	"48 B9 FF FF FF FF FF 1F 00 00 48 23 C1 48 B9 00 00 00 00 00 00 00 68";
// mov r8d, 13 is the array type check that tells it from the other two-operand pops.
static const char* const s_pszPatternArrayAppend =
	"40 53 48 83 EC 20 8B 41 58 48 8B D9 2B 41 3C 83 F8 02 7D ?? 48 8D 15 ?? ?? ?? ?? E8 ?? ?? ?? ?? "
	"B8 FF FF FF FF 48 83 C4 20 5B C3 41 B8 0D 00 00 00";

static const int VM_HSQ = 0x30;
static const int VM_CONTEXT = 0x58;
static const int SQ_BASE = 0x40;
static const int SQ_TOP = 0x58;
static const int SQ_STACKBASE = 0x3C; // frame base index; top - base is sq_gettop
static const int SQ_STACK = 0x60;

static const uint64_t SQ_TYPE_SHIFT = 59;
static const uint64_t SQ_OBJECT_MASK = 0x1FFFFFFFFFFFull;
static const uint64_t SQ_REFCOUNTED = 0x4800000000000000ull;
enum SqType_e : uint64_t
{
	SQT_NULL = 2,
	SQT_INT = 3,
	SQT_FLOAT = 4,
	SQT_BOOL = 5,
	SQT_STRING = 10,
	SQT_ARRAY = 13,
};
static const int SQ_ARRAY_VALUES = 0x28;
static const int SQ_ARRAY_COUNT = 0x30;

#pragma pack(push, 1)
struct ScriptBinding_s
{
	const char* m_pszName;        // +0x00
	const char* m_pszReturn;      // +0x08
	const char* m_pszParams;      // +0x10
	uint16_t m_nStyle;            // +0x18 old-style / varargs bytes
	uint8_t _pad1A[2];
	int m_nTyped;                 // +0x1C
	const char* m_pszParamMask;   // +0x20
	int m_nDefaultParams;         // +0x28
	int m_nReturnType;            // +0x2C
	void* m_pParams;              // +0x30
	int64_t m_nParamAlloc;        // +0x38
	int64_t m_nParamGrow;         // +0x40
	int m_nParamCount;            // +0x48
	int _pad4C;
	void* m_pfnNative;            // +0x50
};
#pragma pack(pop)
static_assert(sizeof(ScriptBinding_s) == 0x58, "S30 script binding is 0x58 bytes");

struct Native_s
{
	ScriptBinding_s m_binding;
	int m_nVMs;
};

static const int kMaxNatives = 512;
static Native_s s_natives[kMaxNatives];
static int s_nNatives = 0;

static int64_t (*v_RegisterFunction)(uint8_t* pVM, ScriptBinding_s* pBinding, bool bTyped) = nullptr;
static int64_t (*v_InputRegister)(uint8_t* pVM) = nullptr;
static void (*v_PushString)(HSQUIRRELVM_S30 v, const char* pszText, int nLen) = nullptr;
static int64_t (*v_ThrowError)(HSQUIRRELVM_S30 v, const char* pszText) = nullptr;
static void (*v_Release)(uint64_t* pValue) = nullptr;
static void (*v_NewArray)(HSQUIRRELVM_S30 v, int nSize) = nullptr;
static int64_t (*v_ArrayAppend)(HSQUIRRELVM_S30 v, int64_t nIndex) = nullptr;

void S30Natives_Add(const int nVMs, const char* const pszName, const char* const pszReturn, const char* const pszParams,
	const S30NativeFn_t pfnNative)
{
	if (s_nNatives >= kMaxNatives)
	{
		S30Log("[NATIVES] table full -- %s not registered\n", pszName);
		return;
	}
	Native_s& n = s_natives[s_nNatives++];
	memset(&n, 0, sizeof(n));
	n.m_nVMs = nVMs;
	n.m_binding.m_pszName = pszName;
	n.m_binding.m_pszReturn = pszReturn;
	n.m_binding.m_pszParams = pszParams;
	n.m_binding.m_nTyped = 1;
	n.m_binding.m_nReturnType = 35;
	n.m_binding.m_pfnNative = reinterpret_cast<void*>(pfnNative);
}

//-----------------------------------------------------------------------------
// Arguments and returns
//-----------------------------------------------------------------------------
static uint64_t Sq_Arg(HSQUIRRELVM_S30 v, const int nArg)
{
	const uint64_t* const pBase = *reinterpret_cast<uint64_t* const*>(static_cast<uint8_t*>(v) + SQ_BASE);
	return pBase[nArg];
}

int S30Sq_ArgCount(HSQUIRRELVM_S30 v)
{
	const uint8_t* const p = static_cast<const uint8_t*>(v);
	const int nTop = static_cast<int>(*reinterpret_cast<const uint32_t*>(p + SQ_TOP));
	const int nBase = *reinterpret_cast<const int*>(p + SQ_STACKBASE);
	return nTop - nBase - 1;
}

int S30Sq_GetInt(HSQUIRRELVM_S30 v, const int nArg)
{
	const uint64_t nValue = Sq_Arg(v, nArg);
	switch (nValue >> SQ_TYPE_SHIFT)
	{
	case SQT_INT:
		return static_cast<int32_t>(static_cast<uint32_t>(nValue));
	case SQT_FLOAT:
	{
		float flValue;
		const uint32_t nBits = static_cast<uint32_t>(nValue);
		memcpy(&flValue, &nBits, sizeof(flValue));
		return static_cast<int>(flValue);
	}
	default:
		return 0;
	}
}

float S30Sq_GetFloat(HSQUIRRELVM_S30 v, const int nArg)
{
	const uint64_t nValue = Sq_Arg(v, nArg);
	switch (nValue >> SQ_TYPE_SHIFT)
	{
	case SQT_FLOAT:
	{
		float flValue;
		const uint32_t nBits = static_cast<uint32_t>(nValue);
		memcpy(&flValue, &nBits, sizeof(flValue));
		return flValue;
	}
	case SQT_INT:
		return static_cast<float>(static_cast<int32_t>(static_cast<uint32_t>(nValue)));
	default:
		return 0.0f;
	}
}

bool S30Sq_GetBool(HSQUIRRELVM_S30 v, const int nArg)
{
	const uint64_t nValue = Sq_Arg(v, nArg);
	return (nValue >> SQ_TYPE_SHIFT) == SQT_BOOL && static_cast<uint32_t>(nValue) != 0;
}

const char* S30Sq_GetString(HSQUIRRELVM_S30 v, const int nArg)
{
	const uint64_t nValue = Sq_Arg(v, nArg);
	if ((nValue >> SQ_TYPE_SHIFT) != SQT_STRING)
		return nullptr;
	return reinterpret_cast<const char*>(((nValue & SQ_OBJECT_MASK) << 3) + 0x24);
}

static int64_t Sq_Push(HSQUIRRELVM_S30 v, const uint64_t nValue)
{
	uint8_t* const p = static_cast<uint8_t*>(v);
	uint32_t& nTop = *reinterpret_cast<uint32_t*>(p + SQ_TOP);
	uint64_t* const pStack = *reinterpret_cast<uint64_t**>(p + SQ_STACK);
	uint64_t nOld = pStack[nTop];
	pStack[nTop] = nValue;
	++nTop;
	if (nOld >= SQ_REFCOUNTED)
		v_Release(&nOld);
	return 1;
}

int64_t S30Sq_ReturnVoid(HSQUIRRELVM_S30 v)
{
	(void)v;
	return 0;
}

int64_t S30Sq_ReturnInt(HSQUIRRELVM_S30 v, const int nValue)
{
	return Sq_Push(v, (SQT_INT << SQ_TYPE_SHIFT) | static_cast<uint32_t>(nValue));
}

int64_t S30Sq_ReturnFloat(HSQUIRRELVM_S30 v, const float flValue)
{
	uint32_t nBits;
	memcpy(&nBits, &flValue, sizeof(nBits));
	return Sq_Push(v, (SQT_FLOAT << SQ_TYPE_SHIFT) | nBits);
}

uint64_t S30Sq_RawArg(HSQUIRRELVM_S30 v, const int nArg)
{
	return Sq_Arg(v, nArg);
}

int64_t S30Sq_ReturnRaw(HSQUIRRELVM_S30 v, const uint64_t nValue)
{
	return Sq_Push(v, nValue);
}

int64_t S30Sq_ReturnBool(HSQUIRRELVM_S30 v, const bool bValue)
{
	return Sq_Push(v, (SQT_BOOL << SQ_TYPE_SHIFT) | (bValue ? 1u : 0u));
}

int64_t S30Sq_ReturnString(HSQUIRRELVM_S30 v, const char* const pszValue)
{
	v_PushString(v, pszValue ? pszValue : "", -1);
	return 1;
}

int64_t S30Sq_Error(HSQUIRRELVM_S30 v, const char* const pszFormat, ...)
{
	char szText[512];
	va_list args;
	va_start(args, pszFormat);
	vsnprintf(szText, sizeof(szText), pszFormat, args);
	va_end(args);
	return v_ThrowError(v, szText);
}

bool S30Sq_GetStringBounded(HSQUIRRELVM_S30 v, const int nArg, std::string& out, const size_t nMax)
{
	out.clear();
	const char* const psz = S30Sq_GetString(v, nArg);
	if (!psz)
		return false;
	const size_t nLen = strnlen(psz, nMax + 1);
	if (nLen > nMax)
		return false;
	out.assign(psz, nLen);
	return true;
}

bool S30Sq_GetStringArray(HSQUIRRELVM_S30 v, const int nArg, std::vector<std::string>& out, const size_t nMaxCount,
	const size_t nMaxLen)
{
	out.clear();
	const uint64_t nValue = Sq_Arg(v, nArg);
	if ((nValue >> SQ_TYPE_SHIFT) != SQT_ARRAY)
		return false;
	const uint8_t* const pArray = reinterpret_cast<const uint8_t*>((nValue & SQ_OBJECT_MASK) << 3);
	const uint64_t* const pValues = *reinterpret_cast<const uint64_t* const*>(pArray + SQ_ARRAY_VALUES);
	const uint32_t nCount = *reinterpret_cast<const uint32_t*>(pArray + SQ_ARRAY_COUNT);
	if (nCount > nMaxCount || (nCount && !pValues))
		return false;
	out.reserve(nCount);
	for (uint32_t i = 0; i < nCount; ++i)
	{
		const uint64_t nItem = pValues[i];
		if ((nItem >> SQ_TYPE_SHIFT) != SQT_STRING)
			return false;
		const char* const psz = reinterpret_cast<const char*>(((nItem & SQ_OBJECT_MASK) << 3) + 0x24);
		const size_t nLen = strnlen(psz, nMaxLen + 1);
		if (nLen > nMaxLen)
			return false;
		out.emplace_back(psz, nLen);
	}
	return true;
}

int64_t S30Sq_ReturnStringArray(HSQUIRRELVM_S30 v, const std::vector<std::string>& items)
{
	v_NewArray(v, 0);
	size_t n = 0;
	for (const std::string& item : items)
	{
		if (++n > kS30MaxReturnItems)
			break;
		v_PushString(v, item.c_str(), static_cast<int>(item.size()));
		v_ArrayAppend(v, -2);
	}
	return 1;
}

// The same array calls as the string arrays; each element is a tagged float.
int64_t S30Sq_ReturnFloatArray(HSQUIRRELVM_S30 v, const std::vector<float>& items)
{
	v_NewArray(v, 0);
	size_t n = 0;
	for (const float fl : items)
	{
		if (++n > kS30MaxReturnItems)
			break;
		uint32_t nBits;
		memcpy(&nBits, &fl, sizeof(nBits));
		Sq_Push(v, (SQT_FLOAT << SQ_TYPE_SHIFT) | nBits);
		v_ArrayAppend(v, -2);
	}
	return 1;
}

void S30Natives_Stub(volatile long* const pnLogged, const char* const pszName, const char* const pszReason)
{
	if (!InterlockedExchange(pnLogged, 1))
		S30Log("[NATIVES] %s has no S30 backing yet (%s); returning the idle value\n", pszName, pszReason);
}

//-----------------------------------------------------------------------------
// Registration
//-----------------------------------------------------------------------------
static void* s_hsqByCtx[3] = { nullptr, nullptr, nullptr };

void* S30Natives_VMHandle(int nCtx)
{
	return nCtx == 1 || nCtx == 2 ? s_hsqByCtx[nCtx] : nullptr;
}

static int64_t h_InputRegister(uint8_t* const pVM)
{
	const uint8_t nContext = pVM[VM_CONTEXT];
	if (nContext == 1 || nContext == 2)
		s_hsqByCtx[nContext] = *reinterpret_cast<void* const*>(pVM + VM_HSQ);
	const char* const pszVM = nContext == 1 ? "CLIENT" : nContext == 2 ? "UI" : "SERVER";
	int nRegistered = 0;
	for (int i = 0; i < s_nNatives; ++i)
	{
		Native_s& n = s_natives[i];
		if (nContext > 2 || !(n.m_nVMs & (1 << nContext)))
			continue;
		v_RegisterFunction(pVM, &n.m_binding, true);
		++nRegistered;
	}
	S30Log("[NATIVES] %s VM %p: %d SDK natives registered\n", pszVM, static_cast<void*>(pVM), nRegistered);
	if (nContext == 1 || nContext == 2)
		ModScriptNatives_OnVmStart(nContext);
	if (nContext == 2)
		S30ModSync_OnUiVm();
	return v_InputRegister(pVM);
}

//-----------------------------------------------------------------------------
// Natives
//-----------------------------------------------------------------------------
// The connected server's tick rate in Hz (20 = original netcode).
static int64_t ClientScript_GetServerTickRate(HSQUIRRELVM_S30 v)
{
	const float flInterval = S30Netchan_TickInterval();
	const int nRate = flInterval > 0.0f ? static_cast<int>(1.0f / flInterval + 0.5f) : 20;
	static volatile LONG s_nLogged = 0;
	if (!InterlockedExchange(&s_nLogged, 1))
		S30Log("[NATIVES] GetServerTickRate -> %d\n", nRate);
	return S30Sq_ReturnInt(v, nRate);
}

static void Cmd_Natives(int nArgs, const char* const* ppArgs)
{
	(void)nArgs;
	(void)ppArgs;
	S30Log("%d SDK natives (%s):\n", s_nNatives, v_InputRegister ? "registration hooked" : "NOT hooked");
	for (int i = 0; i < s_nNatives; ++i)
	{
		const Native_s& n = s_natives[i];
		S30Log("  %s %s(%s)%s%s\n", n.m_binding.m_pszReturn, n.m_binding.m_pszName, n.m_binding.m_pszParams,
			(n.m_nVMs & S30_VM_CLIENT) ? " CLIENT" : "", (n.m_nVMs & S30_VM_UI) ? " UI" : "");
	}
}

bool S30Natives_Install(void)
{
	int nReg = 0, nInput = 0, nPush = 0, nThrow = 0, nRelease = 0;
	v_RegisterFunction = reinterpret_cast<decltype(v_RegisterFunction)>(S30Pattern_FindUnique(s_pszPatternRegisterFunction, &nReg));
	v_InputRegister = reinterpret_cast<decltype(v_InputRegister)>(S30Pattern_FindUnique(s_pszPatternInputRegister, &nInput));
	v_PushString = reinterpret_cast<decltype(v_PushString)>(S30Pattern_FindUnique(s_pszPatternPushString, &nPush));
	v_ThrowError = reinterpret_cast<decltype(v_ThrowError)>(S30Pattern_FindUnique(s_pszPatternThrowError, &nThrow));
	v_Release = reinterpret_cast<decltype(v_Release)>(S30Pattern_FindUnique(s_pszPatternRelease, &nRelease));
	int nNewArray = 0, nAppend = 0;
	v_NewArray = reinterpret_cast<decltype(v_NewArray)>(S30Pattern_FindUnique(s_pszPatternNewArray, &nNewArray));
	v_ArrayAppend = reinterpret_cast<decltype(v_ArrayAppend)>(S30Pattern_FindUnique(s_pszPatternArrayAppend, &nAppend));
	if (!v_RegisterFunction || !v_InputRegister || !v_PushString || !v_ThrowError || !v_Release || !v_NewArray || !v_ArrayAppend)
	{
		S30Log("[NATIVES] unresolved (matches: register %d input %d pushstring %d throwerror %d release %d newarray %d"
			" arrayappend %d) -- no SDK natives\n", nReg, nInput, nPush, nThrow, nRelease, nNewArray, nAppend);
		v_InputRegister = nullptr;
		return false;
	}

	S30Natives_Add(S30_VM_CLIENT, "GetServerTickRate", "int", "", ClientScript_GetServerTickRate);
	S30NativeFamilies_Register();
	S30Commands_Register("sdk_natives", "list the SDK script natives and the VMs they register on", Cmd_Natives);

	DetourTransactionBegin();
	DetourUpdateThread(GetCurrentThread());
	DetourAttach(&reinterpret_cast<PVOID&>(v_InputRegister), h_InputRegister);
	const LONG nError = DetourTransactionCommit();
	if (nError != NO_ERROR)
	{
		S30Log("[NATIVES] registration hook failed (%ld) -- no SDK natives\n", nError);
		v_InputRegister = nullptr;
		return false;
	}
	S30Log("[NATIVES] registration hooked, %d natives queued\n", s_nNatives);
	return true;
}
