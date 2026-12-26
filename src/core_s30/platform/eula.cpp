//=============================================================================//
//
// Purpose: EULA natives on the S30 UI VM. The text comes from the master
// server's notice endpoint on a worker; script polls until it lands.
//
//=============================================================================//
#include <windows.h>
#include <string>
#include "natives.h"
#include "s30_log.h"
#include "script_natives.h"
#include "spire.h"

static SRWLOCK s_lock = SRWLOCK_INIT;
static volatile LONG s_bInFlight = 0;
static bool s_bPending = false;     // under s_lock
static std::string s_pendingText;   // under s_lock
static int s_nPendingVersion = 0;   // under s_lock

// VM thread only.
static std::string s_text;
static int s_nVersion = 0;

static DWORD WINAPI Eula_Worker(LPVOID)
{
	S30Notice_t notice;
	std::string message;
	const bool bOk = S30Spire_GetNotice(notice, message);
	if (!bOk)
		S30Log("[EULA] fetch failed: %s\n", message.c_str());
	AcquireSRWLockExclusive(&s_lock);
	s_pendingText = bOk ? std::move(notice.contents) : std::string();
	s_nPendingVersion = bOk ? notice.version : 0;
	s_bPending = true;
	ReleaseSRWLockExclusive(&s_lock);
	return 0;
}

static void Eula_Drain(void)
{
	AcquireSRWLockExclusive(&s_lock);
	if (s_bPending)
	{
		s_text.swap(s_pendingText);
		s_pendingText.clear();
		s_nVersion = s_nPendingVersion;
		s_bPending = false;
		InterlockedExchange(&s_bInFlight, 0);
	}
	ReleaseSRWLockExclusive(&s_lock);
}

static int64_t UIScript_RequestEULAContents(HSQUIRRELVM_S30 v)
{
	Eula_Drain();
	if (InterlockedCompareExchange(&s_bInFlight, 1, 0) != 0)
		return S30Sq_ReturnVoid(v);
	const HANDLE hThread = CreateThread(nullptr, 0, Eula_Worker, nullptr, 0, nullptr);
	if (hThread)
		CloseHandle(hThread);
	else
		InterlockedExchange(&s_bInFlight, 0);
	return S30Sq_ReturnVoid(v);
}

// Empty until the fetch lands, and after a failure: the script keeps its own
// text rather than showing a blank agreement.
static int64_t UIScript_GetEULAContents(HSQUIRRELVM_S30 v)
{
	Eula_Drain();
	return S30Sq_ReturnString(v, s_text.c_str());
}

// 0 when the master server served no version; the script keeps its local one.
static int64_t UIScript_GetEULAVersion(HSQUIRRELVM_S30 v)
{
	Eula_Drain();
	return S30Sq_ReturnInt(v, s_nVersion);
}

void S30Eula_Register(void)
{
	S30Natives_Add(S30_VM_UI, "RequestEULAContents", "void", "", UIScript_RequestEULAContents);
	S30Natives_Add(S30_VM_UI, "GetEULAContents", "string", "", UIScript_GetEULAContents);
	S30Natives_Add(S30_VM_UI, "GetEULAVersion", "int", "", UIScript_GetEULAVersion);
}
