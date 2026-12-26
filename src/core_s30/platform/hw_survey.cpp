//=============================================================================//
//
// Purpose: skip the PIN hardware survey on the S30 client.
//
// The survey only feeds EA telemetry. It runs synchronous WMI queries
// (Win32_OperatingSystem, Win32_VideoController) with an infinite enumerator
// timeout on the main thread during boot, so a stuck WMI provider hangs the
// client before any pak loads. Its results are only formatted into telemetry
// strings, which stay empty. -sdk_allow_hw_survey runs the stock body.
//
//=============================================================================//
#include <windows.h>
#include <cstring>
#include "thirdparty/detours/include/detours.h"
#include "s30_log.h"
#include "s30_pattern.h"
#include "hw_survey.h"

typedef void (*HwSurvey_t)(void);

// CoInitializeEx(0, 0) / js fail at the entry of the survey.
static const char* const s_pszPatternHwSurvey =
	"40 55 48 8D 6C 24 A9 48 81 EC 00 01 00 00 33 C9 FF 15 ?? ?? ?? ?? 85 C0 0F 88";
static HwSurvey_t v_HwSurvey = nullptr;

static void h_HwSurvey(void)
{
	static volatile LONG s_nSkipped = 0;
	if (InterlockedIncrement(&s_nSkipped) == 1)
		S30Log("[HW-SURVEY] PIN hardware survey skipped (-sdk_allow_hw_survey runs it)\n");
}

bool S30HwSurvey_Install(void)
{
	if (strstr(GetCommandLineA(), "-sdk_allow_hw_survey"))
	{
		S30Log("[HW-SURVEY] -sdk_allow_hw_survey: stock survey runs\n");
		return true;
	}
	int nMatches = 0;
	v_HwSurvey = reinterpret_cast<HwSurvey_t>(S30Pattern_FindUnique(s_pszPatternHwSurvey, &nMatches));
	if (!v_HwSurvey)
	{
		S30Log("[HW-SURVEY] survey unresolved (matches=%d) -- stock survey runs\n", nMatches);
		return false;
	}
	const uintptr_t nRva = S30Pattern_Rva(reinterpret_cast<void*>(v_HwSurvey));
	DetourTransactionBegin();
	DetourUpdateThread(GetCurrentThread());
	DetourAttach(&reinterpret_cast<PVOID&>(v_HwSurvey), h_HwSurvey);
	const LONG nError = DetourTransactionCommit();
	S30Log("[HW-SURVEY] survey @ 0x%llX %s (commit %ld)\n", static_cast<unsigned long long>(nRva),
		nError == NO_ERROR ? "skipped" : "FAILED", nError);
	return nError == NO_ERROR;
}
