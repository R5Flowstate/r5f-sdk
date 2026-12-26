//=============================================================================//
//
// Purpose: demo recorder for the S30 client. See demo_record_s30.h.
//
//=============================================================================//
#include <windows.h>
#include <io.h>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <string>
#include <vector>
#include <algorithm>
#include "bridge_usercmd.h"
#include "concommand.h"
#include "demo_play.h"
#include "demo_record.h"
#include "bridge_handshake.h"
#include "identity.h"
#include "s30_image.h"
#include "s30_log.h"
#include "sdk_commands.h"

static const char kDemoRoot[] = "platform";
static const char kDemoDir[] = "platform\\demos";
static const char kDemoExt[] = ".s30dem";
static const uint8_t kMagic[8] = { 'R', '5', 'S', '3', '0', 'D', 'M', '1' };
static const uint32_t kFormatVersion = 1;
static const size_t kHeaderSize = 32;
static const size_t kRecordHeaderSize = 9;
static const uint8_t kRecDatagram = 1;
static const uint8_t kRecEvent = 4;
static const uint8_t kRecSignonFragment = 5;
static const uint8_t kRecInput = 6;
// First record: {"server","map"} as JSON, so a file that never got its footer can be finalized.
static const uint8_t kRecInfo = 7;
static const uint32_t kInputBytes = 28; // command number, buttons, forward/side/up, pitch, yaw
static const DWORD kInputPollMs = 10;
static const uint64_t kMaxFileBytes = 2ull << 30;
static const int kMaxDatagram = 1264; // the engine's receive buffer
static const int kMaxFragment = 65536; // the bridge's receive buffer
static const size_t kNameMax = 48;
static const size_t kMetaMax = 4096;
static const size_t kTextMax = 128;

static CRITICAL_SECTION s_lock;
static bool s_bLockReady = false;
static FILE* s_pFile = nullptr;
static std::string s_name;
static std::string s_meta = "{}";
static std::string s_server;
static std::string s_map;
static uint64_t s_nBytes = 0;
static DWORD s_nStartTick = 0;
static int s_nDatagrams = 0;
static int s_nFragments = 0;
static int s_nEvents = 0;
static int s_nInputs = 0;

bool S30Demo_ValidName(const char* psz)
{
	if (!psz)
		return false;
	const size_t n = strlen(psz);
	if (n == 0 || n > kNameMax)
		return false;
	for (size_t i = 0; i < n; ++i)
	{
		const unsigned char c = static_cast<unsigned char>(psz[i]);
		if (!isalnum(c) && c != '_' && c != '-')
			return false;
	}
	return true;
}

bool S30Demo_PathFor(const char* pszName, char* pszOut, size_t nOut)
{
	if (!S30Demo_ValidName(pszName) || !pszOut)
		return false;
	const int n = snprintf(pszOut, nOut, "%s\\%s%s", kDemoDir, pszName, kDemoExt);
	return n > 0 && static_cast<size_t>(n) < nOut;
}

static std::string JsonText(const char* psz, size_t nMax)
{
	std::string out;
	if (!psz)
		return out;
	for (size_t i = 0; psz[i] && i < nMax; ++i)
	{
		const unsigned char c = static_cast<unsigned char>(psz[i]);
		if (c == '"' || c == '\\')
		{
			out.push_back('\\');
			out.push_back(static_cast<char>(c));
		}
		else if (c >= 0x20 && c < 0x7F)
			out.push_back(static_cast<char>(c));
		else
			out.push_back('?');
	}
	return out;
}

static std::string BuildName(void)
{
	const S30Image_t* const pImage = S30Image_Get();
	return pImage ? JsonText(pImage->pszBuild, 128) : std::string("unknown");
}

static bool WriteBytes_Locked(const void* pData, size_t nLen)
{
	if (fwrite(pData, 1, nLen, s_pFile) != nLen)
		return false;
	s_nBytes += nLen;
	return true;
}

static bool WriteRecord_Locked(uint8_t nType, const uint8_t* pData, uint32_t nLen)
{
	if (s_nBytes + kRecordHeaderSize + nLen > kMaxFileBytes)
		return false;
	const uint32_t nMs = static_cast<uint32_t>(GetTickCount() - s_nStartTick);
	uint8_t hdr[kRecordHeaderSize];
	hdr[0] = nType;
	memcpy(hdr + 1, &nMs, 4);
	memcpy(hdr + 5, &nLen, 4);
	if (!WriteBytes_Locked(hdr, sizeof(hdr)))
		return false;
	return nLen == 0 || WriteBytes_Locked(pData, nLen);
}

struct DemoCounts_t
{
	unsigned long nDurationMs;
	int nDatagrams, nFragments, nInputs, nEvents;
};

// What the recording is of: written as the info record at start and repeated in the footer.
struct DemoInfo_t
{
	std::string server, map, recorder, mode;
};

static std::string InfoJson(const DemoInfo_t& info)
{
	return "\"server\":\"" + JsonText(info.server.c_str(), 64) + "\",\"map\":\"" + JsonText(info.map.c_str(), 64)
		+ "\",\"recorder\":\"" + JsonText(info.recorder.c_str(), 64) + "\",\"mode\":\"" + JsonText(info.mode.c_str(), 64) + "\"";
}

static std::string BuildFooter(const std::string& name, const DemoCounts_t& c, const DemoInfo_t& info,
	const char* pszReason, const std::string& meta)
{
	return "{\"format\":\"s30demo\",\"version\":1,\"name\":\"" + name
		+ "\",\"build\":\"" + BuildName() + "\",\"durationMs\":" + std::to_string(c.nDurationMs)
		+ ",\"datagrams\":" + std::to_string(c.nDatagrams) + ",\"fragments\":" + std::to_string(c.nFragments)
		+ ",\"inputs\":" + std::to_string(c.nInputs) + ",\"events\":" + std::to_string(c.nEvents) + "," + InfoJson(info)
		+ ",\"reason\":\"" + JsonText(pszReason, 64) + "\",\"meta\":" + meta + "}";
}

static DemoInfo_t s_info;

static void StopLocked(const char* pszReason)
{
	if (!s_pFile)
		return;
	const DemoCounts_t counts = { static_cast<unsigned long>(GetTickCount() - s_nStartTick), s_nDatagrams, s_nFragments, s_nInputs, s_nEvents };
	const std::string footer = BuildFooter(s_name, counts, s_info, pszReason, s_meta);
	const uint64_t nFooterOffset = s_nBytes;
	fwrite(footer.data(), 1, footer.size(), s_pFile);
	fseek(s_pFile, 16, SEEK_SET);
	fwrite(&nFooterOffset, 1, sizeof(nFooterOffset), s_pFile);
	fclose(s_pFile);
	S30Log("[DEMO-REC] stopped %s: %llu bytes, %d datagrams, %d fragments, %d events (%s)\n", s_name.c_str(),
		static_cast<unsigned long long>(nFooterOffset + footer.size()), s_nDatagrams, s_nFragments, s_nEvents, pszReason);
	s_pFile = nullptr;
	s_name.clear();
	s_meta = "{}";
}

bool S30DemoRecord_Start(const char* pszName)
{
	if (!s_bLockReady)
		return false;
	if (S30DemoPlay_IsActive())
	{
		S30Log("[DEMO-REC] stop the playback before recording\n");
		return false;
	}
	std::string name = pszName && *pszName ? pszName : "";
	if (name.empty())
		name = "demo_" + std::to_string(static_cast<unsigned long long>(time(nullptr)));
	char szPath[kNameMax + 96];
	if (!S30Demo_PathFor(name.c_str(), szPath, sizeof(szPath)))
	{
		S30Log("[DEMO-REC] name rejected: 1 to %d of A-Z a-z 0-9 _ -\n", static_cast<int>(kNameMax));
		return false;
	}

	const char* const pszPersona = S30Identity_Persona();
	char szAcceptedMap[64] = {}, szMode[64] = {};
	S30Bridge_AcceptedLevel(szAcceptedMap, sizeof(szAcceptedMap), szMode, sizeof(szMode));

	EnterCriticalSection(&s_lock);
	bool bOk = false;
	if (!s_pFile && GetFileAttributesA(szPath) == INVALID_FILE_ATTRIBUTES)
	{
		CreateDirectoryA(kDemoRoot, nullptr);
		CreateDirectoryA(kDemoDir, nullptr);
		s_pFile = fopen(szPath, "wb");
		if (s_pFile)
		{
			uint8_t hdr[kHeaderSize] = {};
			memcpy(hdr, kMagic, sizeof(kMagic));
			memcpy(hdr + 8, &kFormatVersion, sizeof(kFormatVersion));
			const uint64_t nCreated = static_cast<uint64_t>(time(nullptr));
			memcpy(hdr + 24, &nCreated, sizeof(nCreated));
			s_nBytes = 0;
			s_nStartTick = GetTickCount();
			s_info.server = s_server;
			s_info.map = s_map;
			s_info.recorder = pszPersona ? pszPersona : "";
			s_info.mode = szMode;
			const std::string info = "{" + InfoJson(s_info) + "}";
			if (WriteBytes_Locked(hdr, sizeof(hdr))
				&& WriteRecord_Locked(kRecInfo, reinterpret_cast<const uint8_t*>(info.data()), static_cast<uint32_t>(info.size())))
			{
				s_name = name;
				s_nInputs = 0;
				s_nDatagrams = 0;
				s_nFragments = 0;
				s_nEvents = 0;
				bOk = true;
			}
			else
			{
				fclose(s_pFile);
				s_pFile = nullptr;
			}
		}
	}
	LeaveCriticalSection(&s_lock);
	if (bOk)
		S30Log("[DEMO-REC] recording %s\n", szPath);
	else
		S30Log("[DEMO-REC] could not start %s (already recording, the name exists, or the file failed)\n", szPath);
	return bOk;
}

void S30DemoRecord_Stop(const char* pszReason)
{
	if (!s_bLockReady)
		return;
	EnterCriticalSection(&s_lock);
	StopLocked(pszReason ? pszReason : "stop");
	LeaveCriticalSection(&s_lock);
}

bool S30DemoRecord_IsRecording(void)
{
	if (!s_bLockReady)
		return false;
	EnterCriticalSection(&s_lock);
	const bool bRecording = s_pFile != nullptr;
	LeaveCriticalSection(&s_lock);
	return bRecording;
}

void S30DemoRecord_SetMeta(const char* pszJson)
{
	if (!s_bLockReady || !pszJson)
		return;
	size_t n = 0;
	while (n <= kMetaMax && pszJson[n])
		++n;
	bool bValid = n >= 2 && n <= kMetaMax && pszJson[0] == '{' && pszJson[n - 1] == '}';
	for (size_t i = 0; bValid && i < n; ++i)
	{
		const unsigned char c = static_cast<unsigned char>(pszJson[i]);
		bValid = c >= 0x20 && c < 0x7F;
	}
	if (!bValid)
	{
		S30Log("[DEMO-REC] meta rejected: not a printable JSON object within %d bytes\n", static_cast<int>(kMetaMax));
		return;
	}
	EnterCriticalSection(&s_lock);
	s_meta.assign(pszJson, n);
	LeaveCriticalSection(&s_lock);
}

bool S30DemoRecord_AddEvent(const char* pszType, const char* pszAttacker, const char* pszVictim,
	const char* pszWeapon, float flDamage)
{
	if (!s_bLockReady || !pszType)
		return false;
	char szDamage[32];
	snprintf(szDamage, sizeof(szDamage), "%.3f", std::isfinite(flDamage) ? flDamage : 0.0f);

	EnterCriticalSection(&s_lock);
	bool bOk = false;
	if (s_pFile)
	{
		const std::string json = "{\"t\":" + std::to_string(static_cast<unsigned long>(GetTickCount() - s_nStartTick))
			+ ",\"type\":\"" + JsonText(pszType, kTextMax)
			+ "\",\"attacker\":\"" + JsonText(pszAttacker, kTextMax)
			+ "\",\"victim\":\"" + JsonText(pszVictim, kTextMax)
			+ "\",\"weapon\":\"" + JsonText(pszWeapon, kTextMax)
			+ "\",\"damage\":" + szDamage + "}";
		bOk = WriteRecord_Locked(kRecEvent, reinterpret_cast<const uint8_t*>(json.data()), static_cast<uint32_t>(json.size()));
		if (bOk)
			++s_nEvents;
		else
			StopLocked("size cap or write error");
	}
	LeaveCriticalSection(&s_lock);
	return bOk;
}

void S30Demo_OnDatagram(const uint8_t* pData, int nLen)
{
	if (!s_bLockReady || !pData || nLen <= 0 || nLen > kMaxDatagram)
		return;
	EnterCriticalSection(&s_lock);
	if (s_pFile)
	{
		if (WriteRecord_Locked(kRecDatagram, pData, static_cast<uint32_t>(nLen)))
			++s_nDatagrams;
		else
			StopLocked("size cap or write error");
	}
	LeaveCriticalSection(&s_lock);
}

void S30Demo_OnSignonFragment(const uint8_t* pData, int nLen)
{
	if (!s_bLockReady || !pData || nLen <= 0 || nLen > kMaxFragment)
		return;
	EnterCriticalSection(&s_lock);
	if (s_pFile)
	{
		if (WriteRecord_Locked(kRecSignonFragment, pData, static_cast<uint32_t>(nLen)))
			++s_nFragments;
		else
			StopLocked("size cap or write error");
	}
	LeaveCriticalSection(&s_lock);
}

void S30Demo_NoteServer(const char* pszHostPort)
{
	if (!s_bLockReady || !pszHostPort)
		return;
	EnterCriticalSection(&s_lock);
	s_server = pszHostPort;
	LeaveCriticalSection(&s_lock);
}

void S30Demo_NoteMap(const char* pszMap)
{
	if (!s_bLockReady || !pszMap)
		return;
	EnterCriticalSection(&s_lock);
	s_map = pszMap;
	LeaveCriticalSection(&s_lock);
}

//-----------------------------------------------------------------------------
// Automatic match recording and retention
//-----------------------------------------------------------------------------
static bool s_bAutoRecording = false;
static float* s_pflAutoRecord = nullptr;
static float* s_pflAutoMinSec = nullptr;
static float* s_pflKeepDays = nullptr;
static float* s_pflMaxMb = nullptr;

void S30DemoRecord_RegisterConVars(void)
{
	const int nFlags = S30_FCVAR_RELEASE | S30_FCVAR_CLIENTDLL | S30_FCVAR_ARCHIVE;
	S30ConCommand_RegisterConVarEx("demo_auto_record", "1",
		"Record every match you play to platform/demos (the lobby is skipped). They show up in the Replays menu.",
		nFlags, true, 0.0f, true, 1.0f);
	S30ConCommand_RegisterConVarEx("demo_auto_min_s", "0",
		"Automatic recordings shorter than this many seconds are discarded.", nFlags, true, 0.0f, true, 3600.0f);
	S30ConCommand_RegisterConVarEx("demo_keep_days", "14",
		"Replays older than this are deleted when a new recording starts. 0 = keep forever.", nFlags, true, 0.0f, true, 3650.0f);
	S30ConCommand_RegisterConVarEx("demo_max_mb", "4096",
		"Total size cap of platform/demos; the oldest replays go first. 0 = no cap.", nFlags, true, 0.0f, true, 1048576.0f);
	s_pflAutoRecord = S30ConCommand_GetFloatSlot("demo_auto_record");
	s_pflAutoMinSec = S30ConCommand_GetFloatSlot("demo_auto_min_s");
	s_pflKeepDays = S30ConCommand_GetFloatSlot("demo_keep_days");
	s_pflMaxMb = S30ConCommand_GetFloatSlot("demo_max_mb");
}

struct DemoFile_t
{
	std::string path;
	uint64_t nBytes;
	uint64_t nWriteTime;
};

static void Demo_Prune(void)
{
	const int nKeepDays = s_pflKeepDays ? static_cast<int>(*s_pflKeepDays) : 0;
	const uint64_t nMaxBytes = s_pflMaxMb ? static_cast<uint64_t>(*s_pflMaxMb) * 1024ull * 1024ull : 0;
	if (nKeepDays <= 0 && nMaxBytes == 0)
		return;

	std::vector<DemoFile_t> files;
	char szPattern[MAX_PATH];
	snprintf(szPattern, sizeof(szPattern), "%s\\*%s", kDemoDir, kDemoExt);
	WIN32_FIND_DATAA fd;
	const HANDLE hFind = FindFirstFileA(szPattern, &fd);
	if (hFind == INVALID_HANDLE_VALUE)
		return;
	do
	{
		if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
			continue;
		DemoFile_t f;
		f.path = std::string(kDemoDir) + "\\" + fd.cFileName;
		f.nBytes = (static_cast<uint64_t>(fd.nFileSizeHigh) << 32) | fd.nFileSizeLow;
		f.nWriteTime = (static_cast<uint64_t>(fd.ftLastWriteTime.dwHighDateTime) << 32) | fd.ftLastWriteTime.dwLowDateTime;
		files.push_back(f);
	} while (files.size() < 100000 && FindNextFileA(hFind, &fd));
	FindClose(hFind);

	std::sort(files.begin(), files.end(), [](const DemoFile_t& a, const DemoFile_t& b) { return a.nWriteTime < b.nWriteTime; });

	FILETIME ftNow;
	GetSystemTimeAsFileTime(&ftNow);
	const uint64_t nNow = (static_cast<uint64_t>(ftNow.dwHighDateTime) << 32) | ftNow.dwLowDateTime;
	const uint64_t nMaxAge = static_cast<uint64_t>(nKeepDays) * 24ull * 3600ull * 10000000ull;

	uint64_t nTotal = 0;
	for (const DemoFile_t& f : files)
		nTotal += f.nBytes;

	int nDeleted = 0;
	for (const DemoFile_t& f : files)
	{
		const bool bTooOld = nKeepDays > 0 && nNow > f.nWriteTime && nNow - f.nWriteTime > nMaxAge;
		const bool bOverCap = nMaxBytes > 0 && nTotal > nMaxBytes;
		if (!bTooOld && !bOverCap)
			continue;
		if (DeleteFileA(f.path.c_str()))
		{
			nTotal -= f.nBytes;
			++nDeleted;
		}
	}
	if (nDeleted)
		S30Log("[DEMO-REC] pruned %d old replay(s)\n", nDeleted);
}

void S30DemoRecord_AutoStart(const char* pszMap)
{
	if (!s_bLockReady || !s_pflAutoRecord || *s_pflAutoRecord == 0.0f || S30DemoPlay_IsActive() || S30DemoRecord_IsRecording())
		return;
	if (!pszMap || !pszMap[0] || _strnicmp(pszMap, "mp_lobby", 8) == 0)
		return;

	Demo_Prune();

	const time_t now = time(nullptr);
	tm local = {};
	localtime_s(&local, &now);
	char szName[kNameMax + 1];
	const size_t nWhen = strftime(szName, sizeof(szName), "%Y-%m-%d_%H-%M-%S_", &local);
	size_t n = nWhen;
	for (const char* p = pszMap; *p && n < kNameMax; ++p)
	{
		const char c = *p;
		if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '-')
			szName[n++] = c;
	}
	szName[n] = '\0';

	if (S30DemoRecord_Start(szName))
	{
		EnterCriticalSection(&s_lock);
		s_bAutoRecording = true;
		LeaveCriticalSection(&s_lock);
	}
	else
		S30Log("[DEMO-REC] automatic recording could not start\n");
}

void S30DemoRecord_AutoStop(const char* pszReason)
{
	if (!s_bLockReady)
		return;
	EnterCriticalSection(&s_lock);
	if (!s_bAutoRecording || !s_pFile)
	{
		s_bAutoRecording = false;
		LeaveCriticalSection(&s_lock);
		return;
	}
	s_bAutoRecording = false;
	const DWORD nMs = GetTickCount() - s_nStartTick;
	const bool bTooShort = s_pflAutoMinSec && static_cast<float>(nMs) < *s_pflAutoMinSec * 1000.0f;
	char szPath[kNameMax + 96] = "";
	if (bTooShort)
		S30Demo_PathFor(s_name.c_str(), szPath, sizeof(szPath));
	StopLocked(pszReason);
	LeaveCriticalSection(&s_lock);
	if (bTooShort && szPath[0] && DeleteFileA(szPath))
		S30Log("[DEMO-REC] discarded %s (shorter than demo_auto_min_s)\n", szPath);
}

// Samples the newest usercmd every 10 ms and records each new command while a demo records.
static DWORD WINAPI Input_Thread(LPVOID)
{
	uint32_t nLastCmd = 0;
	for (;;)
	{
		Sleep(kInputPollMs);
		uint32_t nCmd = 0;
		uint32_t nButtons = 0;
		uint32_t nSeen = 0;
		S30Usercmd_Recent(&nCmd, &nButtons, &nSeen);
		if (!S30DemoRecord_IsRecording())
		{
			nLastCmd = nCmd;
			continue;
		}
		if (nCmd == nLastCmd)
			continue;
		float flView[3] = {};
		float flMove[3] = {};
		if (!S30Usercmd_RecentViewAngles(flView) || !S30Usercmd_RecentMove(flMove))
			continue;
		nLastCmd = nCmd;
		uint8_t payload[kInputBytes];
		memcpy(payload, &nCmd, 4);
		memcpy(payload + 4, &nButtons, 4);
		memcpy(payload + 8, flMove, 12);
		memcpy(payload + 20, flView, 8);
		EnterCriticalSection(&s_lock);
		if (s_pFile)
		{
			if (WriteRecord_Locked(kRecInput, payload, kInputBytes))
				++s_nInputs;
			else
				StopLocked("size cap or write error");
		}
		LeaveCriticalSection(&s_lock);
	}
}

static void Cmd_DemoRecord(int nArgs, const char* const* ppszArgs)
{
	S30DemoRecord_Start(nArgs > 1 ? ppszArgs[1] : nullptr);
}

static void Cmd_DemoPlay(int nArgs, const char* const* ppszArgs)
{
	if (nArgs < 2)
	{
		S30Log("[DEMO-PLAY] usage: sdk_demo_play <name>\n");
		return;
	}
	S30DemoPlay_Start(ppszArgs[1], 0.0f);
}

static void Cmd_DemoStop(int nArgs, const char* const* ppszArgs)
{
	(void)nArgs;
	(void)ppszArgs;
	if (S30DemoPlay_IsActive())
		S30DemoPlay_Stop("command");
	if (S30DemoRecord_IsRecording())
		S30DemoRecord_Stop("command");
}

//-----------------------------------------------------------------------------
// Finalizing recordings that never stopped (the process was killed or crashed)
//-----------------------------------------------------------------------------
static const char kDefaultReplayServer[] = "127.0.0.1:37015";
static const size_t kStampLen = 20; // "YYYY-MM-DD_HH-MM-SS_" of an automatic recording

static bool InfoField(const std::string& json, const char* pszKey, std::string& out)
{
	const std::string needle = std::string("\"") + pszKey + "\":\"";
	const size_t begin = json.find(needle);
	if (begin == std::string::npos)
		return false;
	const size_t start = begin + needle.size();
	const size_t end = json.find('"', start);
	if (end == std::string::npos)
		return false;
	out = json.substr(start, end - start);
	return true;
}

static bool IsMapChar(uint8_t c)
{
	return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_';
}

// The longest map-name run in the payload that starts with prefix (an automatic name may cut the map).
static bool ExtendMapFromPayload(const std::vector<uint8_t>& buf, const std::string& prefix, std::string& out)
{
	if (prefix.empty() || buf.size() < prefix.size())
		return false;
	const auto it = std::search(buf.begin(), buf.end(), prefix.begin(), prefix.end());
	if (it == buf.end())
		return false;
	size_t n = static_cast<size_t>(it - buf.begin()) + prefix.size();
	while (n < buf.size() && IsMapChar(buf[n]) && n - static_cast<size_t>(it - buf.begin()) < 64)
		++n;
	out.assign(reinterpret_cast<const char*>(&*it), n - static_cast<size_t>(it - buf.begin()));
	return true;
}

static void Demo_FinalizeFile(const std::string& path, const std::string& name)
{
	FILE* const f = fopen(path.c_str(), "r+b");
	if (!f)
		return;
	uint8_t hdr[kHeaderSize] = {};
	uint64_t nFooterOffset = 1;
	if (fread(hdr, 1, sizeof(hdr), f) == sizeof(hdr) && memcmp(hdr, kMagic, sizeof(kMagic)) == 0)
		memcpy(&nFooterOffset, hdr + 16, sizeof(nFooterOffset));
	if (nFooterOffset != 0)
	{
		fclose(f);
		return;
	}
	_fseeki64(f, 0, SEEK_END);
	const uint64_t nSize = static_cast<uint64_t>(_ftelli64(f));

	DemoCounts_t counts = {};
	DemoInfo_t info;
	const bool bStamped = name.size() > kStampLen && name[4] == '-' && name[10] == '_' && name[19] == '_';
	const std::string nameMap = bStamped ? name.substr(kStampLen) : std::string();
	bool bHasInfo = false, bMapFromStream = false;
	std::vector<uint8_t> buf;
	uint64_t nPos = kHeaderSize;
	while (nPos + kRecordHeaderSize <= nSize)
	{
		uint8_t rec[kRecordHeaderSize];
		_fseeki64(f, static_cast<__int64>(nPos), SEEK_SET);
		if (fread(rec, 1, sizeof(rec), f) != sizeof(rec))
			break;
		const uint8_t nType = rec[0];
		uint32_t nMs = 0, nLen = 0;
		memcpy(&nMs, rec + 1, 4);
		memcpy(&nLen, rec + 5, 4);
		const bool bKnown = nType == kRecDatagram || nType == kRecEvent || nType == kRecSignonFragment
			|| nType == kRecInput || nType == kRecInfo;
		if (!bKnown || nLen > static_cast<uint32_t>(kMaxFragment) || nPos + kRecordHeaderSize + nLen > nSize)
			break;

		const bool bFirst = nPos == kHeaderSize;
		const bool bReadInfo = nType == kRecInfo && bFirst && nLen <= kMetaMax;
		const bool bScanMap = !bHasInfo && !bMapFromStream && !nameMap.empty() && (nType == kRecDatagram || nType == kRecSignonFragment);
		if (bReadInfo || bScanMap)
		{
			buf.resize(nLen);
			if (nLen && fread(buf.data(), 1, nLen, f) != nLen)
				break;
			if (bReadInfo)
			{
				const std::string text(buf.begin(), buf.end());
				bHasInfo = true;
				InfoField(text, "server", info.server);
				InfoField(text, "map", info.map);
				InfoField(text, "recorder", info.recorder);
				InfoField(text, "mode", info.mode);
			}
			else
				bMapFromStream = ExtendMapFromPayload(buf, nameMap, info.map);
		}
		if (nType == kRecDatagram)
			++counts.nDatagrams;
		else if (nType == kRecSignonFragment)
			++counts.nFragments;
		else if (nType == kRecInput)
			++counts.nInputs;
		else if (nType == kRecEvent)
			++counts.nEvents;
		counts.nDurationMs = nMs;
		nPos += kRecordHeaderSize + nLen;
	}
	if (info.map.empty())
		info.map = nameMap;
	if (info.server.empty())
		info.server = kDefaultReplayServer;

	const std::string footer = BuildFooter(name, counts, info, "recovered", "{}");
	bool bOk = _fseeki64(f, static_cast<__int64>(nPos), SEEK_SET) == 0
		&& fwrite(footer.data(), 1, footer.size(), f) == footer.size()
		&& fflush(f) == 0
		&& _chsize_s(_fileno(f), static_cast<__int64>(nPos + footer.size())) == 0
		&& _fseeki64(f, 16, SEEK_SET) == 0
		&& fwrite(&nPos, 1, sizeof(nPos), f) == sizeof(nPos);
	bOk = fclose(f) == 0 && bOk;
	S30Log("[DEMO-REC] %s %s: %.0f s, map '%s', %llu partial bytes cut\n", bOk ? "finalized" : "could not finalize",
		name.c_str(), counts.nDurationMs / 1000.0, info.map.c_str(), static_cast<unsigned long long>(nSize - nPos));
}

static DWORD WINAPI Demo_FinalizeThread(LPVOID)
{
	char szPattern[MAX_PATH];
	snprintf(szPattern, sizeof(szPattern), "%s\\*%s", kDemoDir, kDemoExt);
	std::vector<std::string> names;
	WIN32_FIND_DATAA fd;
	const HANDLE hFind = FindFirstFileA(szPattern, &fd);
	if (hFind == INVALID_HANDLE_VALUE)
		return 0;
	do
	{
		const size_t nLen = strlen(fd.cFileName);
		if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) && nLen > sizeof(kDemoExt) - 1)
			names.emplace_back(fd.cFileName, nLen - (sizeof(kDemoExt) - 1));
	} while (names.size() < 100000 && FindNextFileA(hFind, &fd));
	FindClose(hFind);

	for (const std::string& name : names)
	{
		EnterCriticalSection(&s_lock);
		const bool bOpen = s_pFile && s_name == name;
		LeaveCriticalSection(&s_lock);
		if (!bOpen)
			Demo_FinalizeFile(std::string(kDemoDir) + "\\" + name + kDemoExt, name);
	}
	return 0;
}

bool S30Demo_Install(void)
{
	if (s_bLockReady)
		return true;
	InitializeCriticalSection(&s_lock);
	s_bLockReady = true;
	S30Commands_Register("sdk_demo_record", "record a demo: sdk_demo_record [name]", Cmd_DemoRecord);
	S30Commands_Register("sdk_demo_play", "play a recorded demo: sdk_demo_play <name>", Cmd_DemoPlay);
	S30Commands_Register("sdk_demo_stop", "stop the demo recording or playback", Cmd_DemoStop);
	const HANDLE hInput = CreateThread(nullptr, 0, Input_Thread, nullptr, 0, nullptr);
	if (hInput)
		CloseHandle(hInput);
	const HANDLE hFinalize = CreateThread(nullptr, 0, Demo_FinalizeThread, nullptr, 0, nullptr);
	if (hFinalize)
		CloseHandle(hFinalize);
	S30DemoPlay_Install();
	S30Log("[DEMO-REC] recorder ready\n");
	return true;
}
