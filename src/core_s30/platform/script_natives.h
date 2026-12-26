#ifndef CORE_S30_SCRIPT_NATIVES_H
#define CORE_S30_SCRIPT_NATIVES_H
//=============================================================================//
//
// Purpose: SDK script natives on the S30 CLIENT and UI VMs.
//
// A native is int64_t fn(HSQUIRRELVM v). It returns through one of the
// S30Sq_Return* helpers (or S30Sq_Error); arguments are 1-based and already
// type-checked against the registered signature by the VM.
//
//=============================================================================//
#include <cstdint>
#include <string>
#include <vector>

typedef void* HSQUIRRELVM_S30;
typedef int64_t (*S30NativeFn_t)(HSQUIRRELVM_S30 v);

enum S30ScriptVM_e
{
	S30_VM_CLIENT = 1 << 1,
	S30_VM_UI = 1 << 2,
};

// Queue a native for every VM in nVMs (S30_VM_* bits). Call before the VMs start.
void S30Natives_Add(int nVMs, const char* pszName, const char* pszReturn, const char* pszParams, S30NativeFn_t pfnNative);
bool S30Natives_Install(void);
// HSQUIRRELVM of the CLIENT (1) or UI (2) VM as last registered; the caller checks it is live.
void* S30Natives_VMHandle(int nCtx);

// Arguments after the implicit this.
int S30Sq_ArgCount(HSQUIRRELVM_S30 v);
int S30Sq_GetInt(HSQUIRRELVM_S30 v, int nArg);
float S30Sq_GetFloat(HSQUIRRELVM_S30 v, int nArg);
bool S30Sq_GetBool(HSQUIRRELVM_S30 v, int nArg);
// Null for a non-string argument. The text lives as long as the argument.
const char* S30Sq_GetString(HSQUIRRELVM_S30 v, int nArg);

int64_t S30Sq_ReturnVoid(HSQUIRRELVM_S30 v);
int64_t S30Sq_ReturnInt(HSQUIRRELVM_S30 v, int nValue);
int64_t S30Sq_ReturnFloat(HSQUIRRELVM_S30 v, float flValue);
int64_t S30Sq_ReturnBool(HSQUIRRELVM_S30 v, bool bValue);
// Raw tagged stack value at a 1-based argument, and a raw return. A raw return
// pushes the value as given: the caller owns the reference it passes.
uint64_t S30Sq_RawArg(HSQUIRRELVM_S30 v, int nArg);
int64_t S30Sq_ReturnRaw(HSQUIRRELVM_S30 v, uint64_t nValue);
int64_t S30Sq_ReturnString(HSQUIRRELVM_S30 v, const char* pszValue);
// Raises a script error on the calling VM.
int64_t S30Sq_Error(HSQUIRRELVM_S30 v, const char* pszFormat, ...);

// A string argument of at most nMax bytes; false when absent, not a string or longer.
bool S30Sq_GetStringBounded(HSQUIRRELVM_S30 v, int nArg, std::string& out, size_t nMax);
// An array< string > argument: false when it is not an array, holds more than
// nMaxCount items, or any item is not a string of at most nMaxLen bytes.
bool S30Sq_GetStringArray(HSQUIRRELVM_S30 v, int nArg, std::vector<std::string>& out, size_t nMaxCount, size_t nMaxLen);
// Returns a new array< string > holding items (at most kS30MaxReturnItems).
int64_t S30Sq_ReturnStringArray(HSQUIRRELVM_S30 v, const std::vector<std::string>& items);
// array< float >, the same way (elements are tagged floats).
int64_t S30Sq_ReturnFloatArray(HSQUIRRELVM_S30 v, const std::vector<float>& items);
static const size_t kS30MaxReturnItems = 4096;

// Logs the first call of a native that has no S30 backing yet, with the reason.
void S30Natives_Stub(volatile long* pnLogged, const char* pszName, const char* pszReason);
#define S30_NATIVE_STUB(name, reason) \
	do { static volatile long s_nStubLogged = 0; S30Natives_Stub(&s_nStubLogged, name, reason); } while (0)

#endif // CORE_S30_SCRIPT_NATIVES_H
