//=============================================================================//
//
// Purpose: a join or a replay runs with the two-sided mods of its server. The
// server names its set during signon (a replay carries the same messages). When
// that changes which mods are on, the join is left once and made again, so the
// menu VM and the level VM are both compiled for that set; the process keeps
// running and the saved mod list is untouched.
//
//=============================================================================//
#include <windows.h>
#include <cstring>
#include <string>
#include <vector>
#include "mod_sync.h"
#include "mods.h"
#include "bridge_handshake.h"
#include "bridge_signon.h"
#include "concommand.h"
#include "console.h"
#include "datatable_disk.h"
#include "demo_play.h"
#include "s30_log.h"
#include "sdk_commands.h"
#include "scripts_disk.h"

static const int kParts = 4;
static const size_t kIdMax = 64;
static const size_t kSetMax = 1000;
// The engine rebuilds the menu VM when a join is left; if that never shows, rejoin anyway.
static const ULONGLONG kMenuWaitMs = 15000;
// A join left before its level loaded does not always make the engine rebuild the menu VM.
static const ULONGLONG kMenuAskMs = 2000;
static const ULONGLONG kRejoinGiveUpMs = 90000;
// One rejoin per target in this window: a set that keeps changing must not loop.
static const ULONGLONG kSameTargetMs = 60000;

enum
{
	SYNC_IDLE = 0,
	SYNC_LEAVING,  // join dropped, waiting for the menu VM
	SYNC_REJOINING // join made again, waiting for the level
};

static SRWLOCK s_lock = SRWLOCK_INIT;
static char s_szParts[kParts][256];
static bool s_bHave = false;
static bool s_bLevelSeen = false;

static volatile LONG s_eSync = SYNC_IDLE;
static std::string s_target; // under s_lock
static bool s_bTargetReplay = false;
static ULONGLONG s_nStateMs = 0;
static std::string s_lastTarget;
static ULONGLONG s_nLastTargetMs = 0;
static volatile LONG s_bMenuVmSeen = 0;
static volatile LONG s_bMenuVmAsked = 0;
// A dev reload uses the same leave, menu rebuild and rejoin walk; while set, the
// server set and the same-target guard are skipped and the session mask is untouched.
static volatile LONG s_bReloadReason = 0;
static ULONGLONG s_nLastReloadMs = 0; // under s_lock
static const ULONGLONG kReloadRateMs = 5000;

static bool ModSync_IdOk(const std::string& id)
{
	return !id.empty() && id.size() <= kIdMax
		&& id.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789._") == std::string::npos;
}

static bool ModSync_SameId(const std::string& a, const std::string& b)
{
	if (a.size() != b.size())
		return false;
	for (size_t i = 0; i < a.size(); ++i)
	{
		const char x = a[i] == '.' ? '_' : static_cast<char>(tolower(static_cast<unsigned char>(a[i])));
		const char y = b[i] == '.' ? '_' : static_cast<char>(tolower(static_cast<unsigned char>(b[i])));
		if (x != y)
			return false;
	}
	return true;
}

static bool ModSync_Contains(const std::vector<std::string>& ids, const std::string& id)
{
	for (const std::string& s : ids)
		if (ModSync_SameId(s, id))
			return true;
	return false;
}

// "-" and "" are the empty set; anything malformed fails the whole list.
static bool ModSync_ParseCsv(const std::string& csv, std::vector<std::string>& out)
{
	out.clear();
	if (csv.empty() || csv == "-")
		return true;
	if (csv.size() > kSetMax)
		return false;

	size_t nAt = 0;
	while (nAt <= csv.size())
	{
		const size_t nComma = csv.find(',', nAt);
		const std::string id = csv.substr(nAt, nComma == std::string::npos ? std::string::npos : nComma - nAt);
		if (!ModSync_IdOk(id))
			return false;
		if (!ModSync_Contains(out, id))
			out.push_back(id);
		if (nComma == std::string::npos)
			break;
		nAt = nComma + 1;
	}
	return true;
}

static std::string ModSync_Join(const std::vector<std::string>& ids)
{
	std::string out;
	for (const std::string& id : ids)
		out += (out.empty() ? "" : ",") + id;
	return out.empty() ? "-" : out;
}

void S30ModSync_Reset(void)
{
	AcquireSRWLockExclusive(&s_lock);
	memset(s_szParts, 0, sizeof(s_szParts));
	s_bHave = false;
	s_bLevelSeen = false;
	ReleaseSRWLockExclusive(&s_lock);
}

bool S30ModSync_OnServerVar(const char* const pszName, const char* const pszValue)
{
	static const char* const s_pszNames[kParts] = { "sv_bridge_mods", "sv_bridge_mods2", "sv_bridge_mods3", "sv_bridge_mods4" };
	for (int i = 0; i < kParts; ++i)
	{
		if (_stricmp(pszName, s_pszNames[i]) != 0)
			continue;
		AcquireSRWLockExclusive(&s_lock);
		strncpy_s(s_szParts[i], pszValue, _TRUNCATE);
		s_bHave = true;
		ReleaseSRWLockExclusive(&s_lock);
		return true;
	}
	return false;
}

// A server on this machine reads the same mods folder.
static bool ModSync_IsThisMachine(const char* const pszHost)
{
	return !strncmp(pszHost, "127.", 4) || !_strnicmp(pszHost, "localhost", 9) || !strncmp(pszHost, "[::1]", 5) || !strcmp(pszHost, "::1");
}

static void ModSync_SetState(const LONG eState)
{
	if (eState == SYNC_IDLE)
		InterlockedExchange(&s_bReloadReason, 0);
	InterlockedExchange(&s_eSync, eState);
	s_nStateMs = GetTickCount64();
}

static void ModSync_StartRejoin(const char* const pszWhy)
{
	std::string target;
	bool bReplay = false;
	AcquireSRWLockShared(&s_lock);
	target = s_target;
	bReplay = s_bTargetReplay;
	ReleaseSRWLockShared(&s_lock);

	ModSync_SetState(SYNC_REJOINING);
	S30Log("[MOD-SYNC] joining '%s' again (%s%s)\n", target.c_str(), pszWhy,
		InterlockedCompareExchange(&s_bReloadReason, 0, 0) ? ", moddev_reload" : "");
	if (bReplay)
	{
		if (!S30DemoPlay_Start(target.c_str(), 0.0f))
		{
			S30Log("[MOD-SYNC] replay '%s' did not start again\n", target.c_str());
			ModSync_SetState(SYNC_IDLE);
		}
		return;
	}
	S30Console_Submit(("connect " + target).c_str());
}

// Applies the server's set. True when that changed which mods are on.
static bool ModSync_Apply(std::string& target, bool& bReplay)
{
	std::string csv;
	AcquireSRWLockShared(&s_lock);
	const bool bHave = s_bHave;
	for (int i = 0; bHave && i < kParts; ++i)
	{
		if (!s_szParts[i][0])
			continue;
		csv += (csv.empty() ? "" : ",") + std::string(s_szParts[i]);
	}
	ReleaseSRWLockShared(&s_lock);

	bReplay = S30DemoPlay_CurrentName(target);
	char szHost[256] = {};
	const bool bHost = !bReplay && S30Bridge_LastConnectHost(szHost, sizeof(szHost));
	if (bHost)
		target = szHost;

	// This machine's own server, a server that names no set and one with a set too
	// large to name all run with every mod this client has on.
	std::vector<std::string> server;
	const bool bOwn = bHost && ModSync_IsThisMachine(szHost);
	if (bOwn || !bHave || csv.empty() || csv == "!" || !ModSync_ParseCsv(csv, server))
	{
		if (!bOwn && bHave && !csv.empty() && csv != "!")
			S30Log("[MOD-SYNC] server mod set unreadable -- joined with this client's own mods\n");
		else if (!bOwn && !bHave)
			S30Log("[MOD-SYNC] '%s' names no mod set (a server without the mod check) -- joined with this client's own mods [%s]\n",
				target.c_str(), S30Mods_Attestation());
		if (!S30Mods_ClearSessionOff())
			return false;
		S30DatatableDisk_OnModSetChanged();
		S30Log("[MOD-SYNC] '%s': every mod is on again\n", target.c_str());
		// Its own server is joined by the lobby code, which this must not interrupt; the
		// menu VM that follows a left join already carries every mod.
		return !bOwn;
	}

	// What the server runs and this client has off or lacks cannot be added to a running
	// game; the server decides whether that keeps the player out.
	std::vector<std::string> absent;
	const std::vector<const S30Mod_t*>& mods = S30Mods_Resolved();
	for (const std::string& id : server)
	{
		bool bOn = false;
		for (const S30Mod_t* pMod : mods)
			bOn |= pMod->enabled && ModSync_SameId(pMod->id, id);
		if (!bOn)
			absent.push_back(id);
	}

	std::vector<std::string> off;
	const bool bChanged = S30Mods_SetSessionKeep(server, off);
	if (bChanged)
		S30DatatableDisk_OnModSetChanged();
	if (bChanged || !absent.empty())
		S30Log("[MOD-SYNC] %s '%s' runs [%s]; off while joined [%s]; not on here [%s]%s\n",
			bReplay ? "replay" : "server", target.c_str(), ModSync_Join(server).c_str(),
			ModSync_Join(off).c_str(), ModSync_Join(absent).c_str(), bChanged ? "" : " (already set)");
	return bChanged;
}

// False: the join was dropped and is made again once the menu VM is rebuilt.
static bool ModSync_ApplyAndGate(void)
{
	const LONG eStateNow = InterlockedCompareExchange(&s_eSync, 0, 0);
	if (InterlockedCompareExchange(&s_bReloadReason, 0, 0))
	{
		if (eStateNow == SYNC_REJOINING)
		{
			ModSync_SetState(SYNC_IDLE);
		}
		return true;
	}
	std::string target;
	bool bReplay = false;
	const bool bChanged = ModSync_Apply(target, bReplay);
	const LONG eState = InterlockedCompareExchange(&s_eSync, 0, 0);
	if (!bChanged)
	{
		if (eState == SYNC_REJOINING)
			ModSync_SetState(SYNC_IDLE);
		return true;
	}

	const ULONGLONG nNow = GetTickCount64();
	if (target.empty() || eState != SYNC_IDLE || (target == s_lastTarget && nNow - s_nLastTargetMs < kSameTargetMs))
	{
		S30Log("[MOD-SYNC] the mods changed again for '%s' -- joining on without another rejoin\n", target.c_str());
		ModSync_SetState(SYNC_IDLE);
		return true;
	}

	AcquireSRWLockExclusive(&s_lock);
	s_target = target;
	s_bTargetReplay = bReplay;
	ReleaseSRWLockExclusive(&s_lock);
	s_lastTarget = target;
	s_nLastTargetMs = nNow;
	InterlockedExchange(&s_bMenuVmSeen, 0);
	InterlockedExchange(&s_bMenuVmAsked, 0);
	ModSync_SetState(SYNC_LEAVING);
	S30Log("[MOD-SYNC] leaving '%s' once so the menu and the level are built for its mods\n", target.c_str());
	if (bReplay)
		S30DemoPlay_Stop("mod set differs");
	else
		S30Console_Submit("bridge_disconnect");
	return false;
}

bool S30ModSync_OnLevel(void)
{
	AcquireSRWLockExclusive(&s_lock);
	s_bLevelSeen = true;
	ReleaseSRWLockExclusive(&s_lock);
	return ModSync_ApplyAndGate();
}

bool S30ModSync_OnLateSet(void)
{
	AcquireSRWLockShared(&s_lock);
	const bool bSeen = s_bLevelSeen;
	ReleaseSRWLockShared(&s_lock);
	return !bSeen || ModSync_ApplyAndGate();
}

void S30ModSync_OnUiVm(void)
{
	const LONG eState = InterlockedCompareExchange(&s_eSync, 0, 0);
	if (eState == SYNC_LEAVING)
		InterlockedExchange(&s_bMenuVmSeen, 1);
	if (eState != SYNC_IDLE)
		return;
	if (!S30Mods_ClearSessionOff())
		return;
	S30DatatableDisk_OnModSetChanged();
	S30Log("[MOD-SYNC] the join is over: every mod is on again\n");
}

void S30ModSync_OnUiReady(void)
{
	if (InterlockedCompareExchange(&s_eSync, 0, 0) == SYNC_LEAVING)
		ModSync_StartRejoin("menu rebuilt");
}

void S30ModSync_Pump(void)
{
	const LONG eState = InterlockedCompareExchange(&s_eSync, 0, 0);
	if (eState == SYNC_IDLE)
		return;
	const ULONGLONG nWaited = GetTickCount64() - s_nStateMs;
	if (eState == SYNC_LEAVING && nWaited > kMenuAskMs && !InterlockedCompareExchange(&s_bMenuVmSeen, 0, 0)
		&& !InterlockedExchange(&s_bMenuVmAsked, 1))
	{
		// The command is development only in the stock game; it is the engine's own menu VM rebuild.
		if (S30ConCommand_ClearFlags("uiscript_reset", 0x2 | 0x10 | 0x4000) == -1)
			S30Log("[MOD-SYNC] uiscript_reset is not registered -- the menu keeps the mods it was built with\n");
		else
		{
			S30Log("[MOD-SYNC] asking the engine to rebuild the menu VM\n");
			S30Console_SendToEngine("uiscript_reset");
		}
		return;
	}
	if (eState == SYNC_LEAVING && nWaited > kMenuWaitMs)
		ModSync_StartRejoin("menu was not rebuilt in time");
	else if (eState == SYNC_REJOINING && nWaited > kRejoinGiveUpMs)
	{
		S30Log("[MOD-SYNC] the rejoin did not reach the level\n");
		ModSync_SetState(SYNC_IDLE);
	}
}

// A join is under way (identity/token wait, bridge handshake or signon before FULL).
static bool ModSync_IsConnecting(void)
{
	if (S30Bridge_IsJoinPending())
		return true;
	const int nSignon = S30Signon_EngineSignonState();
	if (nSignon > 0 && nSignon < 8)
		return true;
	const char* const pszStage = S30Bridge_StateName();
	if (pszStage && (!strcmp(pszStage, "challenge sent") || !strcmp(pszStage, "connect sent")))
		return true;
	return pszStage && !strcmp(pszStage, "accepted") && nSignon != 8;
}

void S30ModSync_DevReload(void)
{
	if (!S30Mods_DevMode())
	{
		S30Log("[MODDEV] -moddev is not set; moddev_reload is a -moddev command\n");
		return;
	}
	if (InterlockedCompareExchange(&s_eSync, 0, 0) != SYNC_IDLE || S30ModSync_IsRejoining())
	{
		S30Log("[MODDEV] moddev_reload refused: another rejoin is running\n");
		return;
	}
	if (S30DemoPlay_IsActive())
	{
		S30Log("[MODDEV] moddev_reload refused: a demo is playing\n");
		return;
	}
	if (ModSync_IsConnecting())
	{
		S30Log("[MODDEV] moddev_reload refused: a join is connecting\n");
		return;
	}
	const ULONGLONG nNow = GetTickCount64();
	AcquireSRWLockExclusive(&s_lock);
	if (s_nLastReloadMs && nNow - s_nLastReloadMs < kReloadRateMs)
	{
		ReleaseSRWLockExclusive(&s_lock);
		S30Log("[MODDEV] moddev_reload refused: one reload per %llu s\n", (unsigned long long)(kReloadRateMs / 1000));
		return;
	}
	s_nLastReloadMs = nNow;
	ReleaseSRWLockExclusive(&s_lock);

	const bool bInLevel = S30Signon_EngineSignonState() == 8;
	char szHost[256] = {};
	if (bInLevel)
	{
		if (!S30Bridge_LastConnectHost(szHost, sizeof(szHost)) || !szHost[0])
		{
			S30Log("[MODDEV] moddev_reload refused: no server address to rejoin\n");
			return;
		}
	}
	S30ScriptsDisk_DevReload();
	if (!bInLevel)
	{
		// The command is development only in the stock game; it is the engine's own menu VM rebuild.
		if (S30ConCommand_ClearFlags("uiscript_reset", 0x2 | 0x10 | 0x4000) == -1)
			S30Log("[MODDEV] moddev_reload: uiscript_reset is not registered -- the menu VM is not rebuilt\n");
		else
		{
			S30Log("[MODDEV] moddev_reload: rebuilding the menu VM\n");
			S30Console_SendToEngine("uiscript_reset");
		}
		return;
	}
	AcquireSRWLockExclusive(&s_lock);
	s_target = szHost;
	s_bTargetReplay = false;
	ReleaseSRWLockExclusive(&s_lock);
	InterlockedExchange(&s_bReloadReason, 1);
	InterlockedExchange(&s_bMenuVmSeen, 0);
	InterlockedExchange(&s_bMenuVmAsked, 0);
	ModSync_SetState(SYNC_LEAVING);
	S30Log("[MODDEV] moddev_reload: leaving '%s' once so the menu and the level are rebuilt from disk\n", szHost);
	S30Console_Submit("bridge_disconnect");
}

bool S30ModSync_IsRejoining(void)
{
	return InterlockedCompareExchange(&s_eSync, 0, 0) != SYNC_IDLE;
}
