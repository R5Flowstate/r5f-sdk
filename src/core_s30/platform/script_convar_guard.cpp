//=============================================================================//
//
// Purpose: keep secret convars away from script on the S30 client.
//
// Get/SetConVar* let any client or UI script, mods included, read the connect
// password and match tokens or point matchmaking elsewhere. Secrets read back
// empty; convar_policy_s30 decides which writes are refused.
// DevTextBufferDumpToFile writes to any path the script names; it only gets a
// bare text file name under a fixed prefix.
//
// The natives are typed functions (argument 1 is the convar name). Each is
// found from its registration: lea rdx, "<Name>" and, 0x40 bytes later,
// lea rdx, <implementation>.
//
//=============================================================================//
#include <windows.h>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include "thirdparty/detours/include/detours.h"
#include "s30_image.h"
#include "s30_log.h"
#include "s30_pattern.h"
#include "script_convar_guard.h"
#include "convar_policy.h"

static bool Guard_IsSecret(const char* pszName)
{
	return S30ConVarPolicy_IsSecret(pszName);
}

static bool Guard_IsWriteLocked(const char* pszName)
{
	return !S30ConVarPolicy_ScriptMayWrite(pszName);
}

static void Guard_Refuse(const char* pszWhat, const char* pszName)
{
	static volatile LONG s_nRefusals = 0;
	if (InterlockedIncrement(&s_nRefusals) <= 64)
		S30Log("[SCRIPT-CVAR] refused %s '%s' from script\n", pszWhat, pszName ? pszName : "(null)");
}

static int64_t (*v_SetConVarString)(const char*, const char*) = nullptr;
static int64_t (*v_SetConVarInt)(const char*, int) = nullptr;
static int64_t (*v_SetConVarFloat)(const char*, float) = nullptr;
static int64_t (*v_SetConVarBool)(const char*, bool) = nullptr;
static int64_t (*v_SetConVarColor)(const char*, const float*) = nullptr;
static int64_t (*v_SetConVarToDefault)(const char*) = nullptr;
static const char* (*v_GetConVarString)(const char*) = nullptr;
static int (*v_GetConVarInt)(const char*) = nullptr;
static float (*v_GetConVarFloat)(const char*) = nullptr;
static bool (*v_GetConVarBool)(const char*) = nullptr;
static bool (*v_DevTextBufferDumpToFile)(const char*) = nullptr;

static int64_t h_SetConVarString(const char* pszName, const char* pszValue)
{
	if (Guard_IsWriteLocked(pszName))
	{
		Guard_Refuse("SetConVarString", pszName);
		return 0;
	}
	// Archived values are written back into cfg files verbatim inside quotes.
	if (pszValue && strpbrk(pszValue, "\"\r\n"))
	{
		Guard_Refuse("SetConVarString (quote or line break in value)", pszName);
		return 0;
	}
	return v_SetConVarString(pszName, pszValue);
}

static int64_t h_SetConVarInt(const char* pszName, int nValue)
{
	if (Guard_IsWriteLocked(pszName))
	{
		Guard_Refuse("SetConVarInt", pszName);
		return 0;
	}
	return v_SetConVarInt(pszName, nValue);
}

static int64_t h_SetConVarFloat(const char* pszName, float flValue)
{
	if (Guard_IsWriteLocked(pszName))
	{
		Guard_Refuse("SetConVarFloat", pszName);
		return 0;
	}
	return v_SetConVarFloat(pszName, flValue);
}

static int64_t h_SetConVarBool(const char* pszName, bool bValue)
{
	if (Guard_IsWriteLocked(pszName))
	{
		Guard_Refuse("SetConVarBool", pszName);
		return 0;
	}
	return v_SetConVarBool(pszName, bValue);
}

static int64_t h_SetConVarColor(const char* pszName, const float* pColor)
{
	if (Guard_IsWriteLocked(pszName))
	{
		Guard_Refuse("SetConVarColor", pszName);
		return 0;
	}
	return v_SetConVarColor(pszName, pColor);
}

static int64_t h_SetConVarToDefault(const char* pszName)
{
	if (Guard_IsWriteLocked(pszName))
	{
		Guard_Refuse("SetConVarToDefault", pszName);
		return 0;
	}
	return v_SetConVarToDefault(pszName);
}

static const char* h_GetConVarString(const char* pszName)
{
	if (Guard_IsSecret(pszName))
	{
		Guard_Refuse("GetConVarString", pszName);
		return "";
	}
	return v_GetConVarString(pszName);
}

// The numeric readers parse the same string, so a digit-only secret would leak through them.
static int h_GetConVarInt(const char* pszName)
{
	if (Guard_IsSecret(pszName))
	{
		Guard_Refuse("GetConVarInt", pszName);
		return 0;
	}
	return v_GetConVarInt(pszName);
}

static float h_GetConVarFloat(const char* pszName)
{
	if (Guard_IsSecret(pszName))
	{
		Guard_Refuse("GetConVarFloat", pszName);
		return 0.0f;
	}
	return v_GetConVarFloat(pszName);
}

static bool h_GetConVarBool(const char* pszName)
{
	if (Guard_IsSecret(pszName))
	{
		Guard_Refuse("GetConVarBool", pszName);
		return false;
	}
	return v_GetConVarBool(pszName);
}

static bool Dump_IsSafeName(const char* pszBase)
{
	const size_t nLen = strlen(pszBase);
	if (nLen == 0 || nLen > 64 || strstr(pszBase, ".."))
		return false;
	for (const char* p = pszBase; *p; ++p)
		if (!isalnum(static_cast<unsigned char>(*p)) && *p != '_' && *p != '-' && *p != '.')
			return false;
	const char* const pszExt = strrchr(pszBase, '.');
	return pszExt && (!_stricmp(pszExt, ".txt") || !_stricmp(pszExt, ".csv") || !_stricmp(pszExt, ".log") || !_stricmp(pszExt, ".json"));
}

static bool h_DevTextBufferDumpToFile(const char* pszPath)
{
	if (!pszPath)
		return false;
	const char* pszBase = pszPath;
	for (const char* p = pszPath; *p; ++p)
		if (*p == '/' || *p == '\\' || *p == ':')
			pszBase = p + 1;
	if (!Dump_IsSafeName(pszBase))
	{
		Guard_Refuse("DevTextBufferDumpToFile", pszPath);
		return false;
	}
	// The native opens the name in the GAME search path; the prefix keeps dumps from truncating game files.
	char szName[96];
	snprintf(szName, sizeof(szName), "scriptdump_%s", pszBase);
	return v_DevTextBufferDumpToFile(szName);
}

//-----------------------------------------------------------------------------
// Native resolution
//-----------------------------------------------------------------------------
static bool Guard_Section(const char* pszName, uint8_t*& pStart, size_t& nSize)
{
	const uintptr_t base = S30Image_Base();
	const auto* pNt = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + reinterpret_cast<const IMAGE_DOS_HEADER*>(base)->e_lfanew);
	const IMAGE_SECTION_HEADER* pSec = IMAGE_FIRST_SECTION(pNt);
	for (WORD i = 0; i < pNt->FileHeader.NumberOfSections; ++i, ++pSec)
	{
		if (strncmp(reinterpret_cast<const char*>(pSec->Name), pszName, 8) != 0)
			continue;
		pStart = reinterpret_cast<uint8_t*>(base + pSec->VirtualAddress);
		nSize = pSec->Misc.VirtualSize;
		return true;
	}
	return false;
}

// The implementation registered under pszNative, or null unless every step is unique.
static void* Guard_ResolveNative(const char* pszNative)
{
	uint8_t* pData = nullptr;
	uint8_t* pText = nullptr;
	size_t nData = 0, nText = 0;
	if (!Guard_Section(".rdata", pData, nData) || !Guard_Section(".text", pText, nText))
		return nullptr;

	const size_t nName = strlen(pszNative) + 1;
	uint8_t* pString = nullptr;
	for (size_t off = 1; off + nName <= nData; ++off)
	{
		if (pData[off - 1] == 0 && !memcmp(pData + off, pszNative, nName))
		{
			if (pString)
				return nullptr;
			pString = pData + off;
		}
	}
	if (!pString)
		return nullptr;

	uint8_t* pRef = nullptr;
	for (size_t off = 0; off + 7 <= nText; ++off)
	{
		if (pText[off] != 0x48 || pText[off + 1] != 0x8D || pText[off + 2] != 0x15)
			continue;
		int32_t nRel = 0;
		memcpy(&nRel, pText + off + 3, sizeof(nRel));
		if (pText + off + 7 + nRel != pString)
			continue;
		if (pRef)
			return nullptr;
		pRef = pText + off;
	}
	if (!pRef || pRef + 0x40 + 7 > pText + nText)
		return nullptr;
	const uint8_t* const pImplRef = pRef + 0x40;
	if (pImplRef[0] != 0x48 || pImplRef[1] != 0x8D || pImplRef[2] != 0x15)
		return nullptr;
	int32_t nRel = 0;
	memcpy(&nRel, pImplRef + 3, sizeof(nRel));
	uint8_t* const pImpl = const_cast<uint8_t*>(pImplRef) + 7 + nRel;
	return pImpl >= pText && pImpl < pText + nText ? pImpl : nullptr;
}

template <typename T>
static void Guard_Bind(const char* pszNative, T& pfnOriginal, int& nResolved, int& nMissed)
{
	pfnOriginal = reinterpret_cast<T>(Guard_ResolveNative(pszNative));
	if (pfnOriginal)
		++nResolved;
	else
	{
		++nMissed;
		S30Log("[SCRIPT-CVAR] native %s unresolved -- not guarded\n", pszNative);
	}
}

bool S30ScriptConVarGuard_Install(void)
{
	int nResolved = 0, nMissed = 0;
	Guard_Bind("SetConVarString", v_SetConVarString, nResolved, nMissed);
	Guard_Bind("SetConVarInt", v_SetConVarInt, nResolved, nMissed);
	Guard_Bind("SetConVarFloat", v_SetConVarFloat, nResolved, nMissed);
	Guard_Bind("SetConVarBool", v_SetConVarBool, nResolved, nMissed);
	Guard_Bind("SetConVarColor", v_SetConVarColor, nResolved, nMissed);
	Guard_Bind("SetConVarToDefault", v_SetConVarToDefault, nResolved, nMissed);
	Guard_Bind("GetConVarString", v_GetConVarString, nResolved, nMissed);
	Guard_Bind("GetConVarInt", v_GetConVarInt, nResolved, nMissed);
	Guard_Bind("GetConVarFloat", v_GetConVarFloat, nResolved, nMissed);
	Guard_Bind("GetConVarBool", v_GetConVarBool, nResolved, nMissed);
	Guard_Bind("DevTextBufferDumpToFile", v_DevTextBufferDumpToFile, nResolved, nMissed);

	DetourTransactionBegin();
	DetourUpdateThread(GetCurrentThread());
	if (v_SetConVarString) DetourAttach(&reinterpret_cast<PVOID&>(v_SetConVarString), h_SetConVarString);
	if (v_SetConVarInt) DetourAttach(&reinterpret_cast<PVOID&>(v_SetConVarInt), h_SetConVarInt);
	if (v_SetConVarFloat) DetourAttach(&reinterpret_cast<PVOID&>(v_SetConVarFloat), h_SetConVarFloat);
	if (v_SetConVarBool) DetourAttach(&reinterpret_cast<PVOID&>(v_SetConVarBool), h_SetConVarBool);
	if (v_SetConVarColor) DetourAttach(&reinterpret_cast<PVOID&>(v_SetConVarColor), h_SetConVarColor);
	if (v_SetConVarToDefault) DetourAttach(&reinterpret_cast<PVOID&>(v_SetConVarToDefault), h_SetConVarToDefault);
	if (v_GetConVarString) DetourAttach(&reinterpret_cast<PVOID&>(v_GetConVarString), h_GetConVarString);
	if (v_GetConVarInt) DetourAttach(&reinterpret_cast<PVOID&>(v_GetConVarInt), h_GetConVarInt);
	if (v_GetConVarFloat) DetourAttach(&reinterpret_cast<PVOID&>(v_GetConVarFloat), h_GetConVarFloat);
	if (v_GetConVarBool) DetourAttach(&reinterpret_cast<PVOID&>(v_GetConVarBool), h_GetConVarBool);
	if (v_DevTextBufferDumpToFile) DetourAttach(&reinterpret_cast<PVOID&>(v_DevTextBufferDumpToFile), h_DevTextBufferDumpToFile);
	const LONG nError = DetourTransactionCommit();
	const bool bGuarded = nError == NO_ERROR && nMissed == 0;
	(bGuarded ? S30LogFile : S30Log)("[SCRIPT-CVAR] %d script natives guarded, %d unresolved (commit %ld)\n", nResolved, nMissed, nError);
	return bGuarded;
}
