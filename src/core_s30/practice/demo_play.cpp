//=============================================================================//
//
// Purpose: demo playback, the demo browser and the demo controls for the S30
// client. See demo_play_s30.h.
//
//=============================================================================//
#include <windows.h>
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <string>
#include <vector>
#include "bridge_datablock.h"
#include "bridge_handshake.h"
#include "bridge_netchan.h"
#include "bridge_signon.h"
#include "demo_play.h"
#include "demo_record.h"
#include "demo_view.h"
#include "s30_log.h"

static const char kMagic[8] = { 'R', '5', 'S', '3', '0', 'D', 'M', '1' };
static const size_t kHeaderSize = 32;
static const size_t kRecordHeaderSize = 9;
static const uint8_t kRecDatagram = 1;
static const uint8_t kRecEvent = 4;
static const uint8_t kRecSignonFragment = 5;
static const uint8_t kRecInput = 6;
static const uint32_t kMaxDatagram = 1264;
static const uint32_t kMaxFragment = 65536;
static const uint32_t kMaxEvent = 4096;
static const uint32_t kInputBytes = 28; // the recorder's input payload
static const size_t kFooterMax = 262144;
static const size_t kEventsMax = 4096;
static const size_t kInputsMax = 1000000;
static const size_t kKeysMax = 1024;
static const size_t kBrowserMax = 512;
static const DWORD kEngineWaitMs = 15000;
static const float kTimescaleMin = 0.05f;
static const float kTimescaleMax = 4.0f;
static const char kDemoFolder[] = "platform\\demos";
static const char kDemoPattern[] = "platform\\demos\\*.s30dem";
static const float kKeyWindowSec = 0.25f;

static CRITICAL_SECTION s_lock;
static bool s_bLockReady = false;
static HANDLE s_hThread = nullptr;
static volatile LONG s_bActive = 0;
static volatile LONG s_bPaused = 0;
static volatile LONG s_bStop = 0;
static volatile LONG s_bRestart = 0;
static volatile LONG s_bStepOnce = 0;
static volatile LONG s_bSeekPending = 0;

struct InputSample_t
{
	uint32_t nMs;
	uint32_t nButtons;
	float flMove[3];
	float flPitch;
	float flYaw;
};

struct CamKey_t
{
	float flTime;
	float flRoll;
	float flFov;
	float flFocus;
	float pos[3];
	float flPitch;
	float flYaw;
	bool bPose;
};

static std::string s_name;                    // under s_lock
static std::string s_server;                  // under s_lock
static std::string s_map;                     // under s_lock
static std::string s_meta = "{}";             // under s_lock
static std::vector<std::string> s_events;     // under s_lock
static std::vector<InputSample_t> s_inputs;   // under s_lock
static std::vector<CamKey_t> s_keys;          // under s_lock
static double s_baseMs = 0.0;                 // under s_lock: ms of the demo's first record
static double s_durationMs = 0.0;             // under s_lock
static double s_timeMs = 0.0;                 // under s_lock: position in the demo
static double s_startMs = 0.0;                // under s_lock
static double s_seekMs = 0.0;                 // under s_lock
static float s_flTimescale = 1.0f;            // under s_lock
static float s_camRoll = 0.0f;                // under s_lock
static float s_camFov = 0.0f;                 // under s_lock
static float s_camFocus = 0.0f;               // under s_lock
static float s_camRange = 0.0f;               // under s_lock

static bool ReadRecordHeader(FILE* f, uint8_t* pType, uint32_t* pMs, uint32_t* pLen)
{
	uint8_t hdr[kRecordHeaderSize];
	if (fread(hdr, 1, sizeof(hdr), f) != sizeof(hdr))
		return false;
	*pType = hdr[0];
	memcpy(pMs, hdr + 1, 4);
	memcpy(pLen, hdr + 5, 4);
	return true;
}

static bool JsonString(const std::string& json, const char* pszKey, std::string& out)
{
	const std::string needle = std::string("\"") + pszKey + "\":\"";
	const size_t begin = json.find(needle);
	if (begin == std::string::npos)
		return false;
	const size_t text = begin + needle.size();
	const size_t end = json.find('"', text);
	if (end == std::string::npos)
		return false;
	out = json.substr(text, end - text);
	return true;
}

static double JsonNumber(const std::string& json, const char* pszKey, double flDefault)
{
	const std::string needle = std::string("\"") + pszKey + "\":";
	const size_t begin = json.find(needle);
	if (begin == std::string::npos)
		return flDefault;
	return strtod(json.c_str() + begin + needle.size(), nullptr);
}

// The footer ends with its "meta" object, so the object runs to the footer's closing brace.
static std::string JsonMeta(const std::string& json)
{
	const size_t begin = json.find("\"meta\":");
	if (begin == std::string::npos || json.size() < 2)
		return "{}";
	const size_t text = begin + 7;
	const size_t end = json.size() - 1;
	return end > text ? json.substr(text, end - text) : std::string("{}");
}

static bool ReadFooter(FILE* f, uint64_t nFooter, std::string& out)
{
	if (nFooter < kHeaderSize || _fseeki64(f, static_cast<__int64>(nFooter), SEEK_SET) != 0)
		return false;
	std::vector<char> buf(kFooterMax);
	const size_t n = fread(buf.data(), 1, buf.size(), f);
	out.assign(buf.data(), n);
	return !out.empty() && out.front() == '{' && out.back() == '}';
}

static bool IsNativeReply(const uint8_t* p, uint32_t n)
{
	return n >= 5 && p[0] == 0xFF && p[1] == 0xFF && p[2] == 0xFF && p[3] == 0xFF && p[4] == 0x0C;
}

static void InjectDatagram(const uint8_t* p, uint32_t n)
{
	while (!s_bStop && S30Signon_QueueFree() <= 0)
		Sleep(1);
	if (!s_bStop && !S30Signon_QueueForEngine(p, static_cast<int>(n)))
		S30Log("[DEMO-PLAY] engine queue refused a %u-byte datagram\n", n);
}

static void InjectFragment(const uint8_t* p, uint32_t n)
{
	if (!S30DataBlock_OnFragment(p, static_cast<int>(n)))
		S30Log("[DEMO-PLAY] malformed DataBlock fragment (%u bytes) in the demo\n", n);
	if (S30DataBlock_TakeWake())
		S30Netchan_WakeForDataBlock();
}

// Advances the demo clock by the real time since tPrev, unless paused, and applies a
// pending forward seek. Call with s_lock held.
static void AdvanceClockLocked(ULONGLONG* pPrev)
{
	const ULONGLONG tNow = GetTickCount64();
	if (!s_bPaused)
		s_timeMs += static_cast<double>(tNow - *pPrev) * static_cast<double>(s_flTimescale);
	*pPrev = tNow;
	if (InterlockedCompareExchange(&s_bSeekPending, 0, 1) == 1)
		s_timeMs = s_seekMs;
}

static void KeyPath(const std::string& name, const char* pszExt, char* pszOut, size_t nOut)
{
	snprintf(pszOut, nOut, "%s\\%s%s", kDemoFolder, name.c_str(), pszExt);
}

// Keyframe values past this magnitude are rejected on load.
constexpr float kKeyValueMax = 1.0e6f;

static bool KeyInRange(const CamKey_t& k)
{
	const float v[] = { k.flTime, k.flRoll, k.flFov, k.flFocus, k.pos[0], k.pos[1], k.pos[2], k.flPitch, k.flYaw };
	for (const float x : v)
	{
		if (!std::isfinite(x) || std::fabs(x) > kKeyValueMax)
			return false;
	}
	return true;
}

// Camera keyframes of a demo: one line per key, "time roll fov focus", or with a pose,
// "time x y z pitch yaw roll fov focus".
static void LoadKeys(const std::string& name)
{
	char szPath[200];
	KeyPath(name, ".campath", szPath, sizeof(szPath));
	std::vector<CamKey_t> keys;
	FILE* f = nullptr;
	if (fopen_s(&f, szPath, "rb") == 0 && f)
	{
		char line[256];
		while (keys.size() < kKeysMax && fgets(line, sizeof(line), f))
		{
			CamKey_t k = {};
			float v[9] = {};
			const int nRead = sscanf_s(line, "%f %f %f %f %f %f %f %f %f", &v[0], &v[1], &v[2], &v[3], &v[4], &v[5], &v[6], &v[7], &v[8]);
			if (nRead != 4 && nRead != 9)
				continue;
			k.flTime = v[0];
			if (nRead == 9)
			{
				k.pos[0] = v[1];
				k.pos[1] = v[2];
				k.pos[2] = v[3];
				k.flPitch = v[4];
				k.flYaw = v[5];
				k.flRoll = v[6];
				k.flFov = v[7];
				k.flFocus = v[8];
				k.bPose = true;
			}
			else
			{
				k.flRoll = v[1];
				k.flFov = v[2];
				k.flFocus = v[3];
			}
			if (KeyInRange(k))
				keys.push_back(k);
		}
		fclose(f);
	}
	std::stable_sort(keys.begin(), keys.end(), [](const CamKey_t& a, const CamKey_t& b) { return a.flTime < b.flTime; });
	EnterCriticalSection(&s_lock);
	s_keys = keys;
	LeaveCriticalSection(&s_lock);
}

// Call with s_lock held; s_name is the demo the keys belong to.
static bool SaveKeysLocked(void)
{
	char szPath[200];
	KeyPath(s_name, ".campath", szPath, sizeof(szPath));
	FILE* f = nullptr;
	if (fopen_s(&f, szPath, "wb") != 0 || !f)
		return false;
	for (const CamKey_t& k : s_keys)
		if (k.bPose)
			fprintf(f, "%.3f %.3f %.3f %.3f %.3f %.3f %.3f %.3f %.3f\n", k.flTime, k.pos[0], k.pos[1], k.pos[2], k.flPitch, k.flYaw, k.flRoll, k.flFov, k.flFocus);
		else
			fprintf(f, "%.3f %.3f %.3f %.3f\n", k.flTime, k.flRoll, k.flFov, k.flFocus);
	fclose(f);
	return true;
}

static void PlayRun(void)
{
	std::string name;
	double startMs = 0.0;
	EnterCriticalSection(&s_lock);
	name = s_name;
	startMs = s_startMs;
	LeaveCriticalSection(&s_lock);

	char szPath[160];
	if (!S30Demo_PathFor(name.c_str(), szPath, sizeof(szPath)))
		return;
	FILE* const f = fopen(szPath, "rb");
	if (!f)
	{
		S30Log("[DEMO-PLAY] cannot open %s\n", szPath);
		return;
	}

	uint8_t hdr[kHeaderSize] = {};
	uint64_t nFooter = 0;
	std::string footer;
	if (fread(hdr, 1, sizeof(hdr), f) != sizeof(hdr) || memcmp(hdr, kMagic, sizeof(kMagic)) != 0)
	{
		S30Log("[DEMO-PLAY] %s is not an S30 demo\n", szPath);
		fclose(f);
		return;
	}
	memcpy(&nFooter, hdr + 16, sizeof(nFooter));
	if (!ReadFooter(f, nFooter, footer))
	{
		S30Log("[DEMO-PLAY] %s has no footer (the recording did not stop cleanly)\n", szPath);
		fclose(f);
		return;
	}

	std::string server;
	std::string map;
	JsonString(footer, "server", server);
	JsonString(footer, "map", map);
	const double flDurationMs = JsonNumber(footer, "durationMs", 0.0);

	std::vector<std::string> events;
	std::vector<InputSample_t> inputs;
	double baseMs = -1.0;
	_fseeki64(f, static_cast<__int64>(kHeaderSize), SEEK_SET);
	while (static_cast<uint64_t>(_ftelli64(f)) < nFooter)
	{
		uint8_t nType = 0;
		uint32_t nMs = 0, nLen = 0;
		if (!ReadRecordHeader(f, &nType, &nMs, &nLen))
			break;
		if (baseMs < 0.0)
			baseMs = static_cast<double>(nMs);
		if (nType == kRecEvent && nLen <= kMaxEvent && events.size() < kEventsMax)
		{
			std::string text(nLen, '\0');
			if (nLen && fread(&text[0], 1, nLen, f) != nLen)
				break;
			events.push_back(text);
		}
		else if (nType == kRecInput && nLen == kInputBytes && inputs.size() < kInputsMax)
		{
			uint8_t p[kInputBytes];
			if (fread(p, 1, sizeof(p), f) != sizeof(p))
				break;
			InputSample_t s = {};
			s.nMs = nMs;
			memcpy(&s.nButtons, p + 4, 4);
			memcpy(s.flMove, p + 8, sizeof(s.flMove));
			memcpy(&s.flPitch, p + 20, 4);
			memcpy(&s.flYaw, p + 24, 4);
			inputs.push_back(s);
		}
		else if (_fseeki64(f, static_cast<__int64>(nLen), SEEK_CUR) != 0)
			break;
	}
	EnterCriticalSection(&s_lock);
	s_server = server;
	s_map = map;
	s_meta = JsonMeta(footer);
	s_durationMs = flDurationMs;
	s_events = events;
	s_inputs = inputs;
	s_baseMs = baseMs < 0.0 ? 0.0 : baseMs;
	LeaveCriticalSection(&s_lock);
	LoadKeys(name);

	_fseeki64(f, static_cast<__int64>(kHeaderSize), SEEK_SET);
	if (server.empty())
	{
		S30Log("[DEMO-PLAY] %s recorded no server; nothing to replay\n", szPath);
		fclose(f);
		return;
	}
	if (!S30Bridge_BeginReplay(server.c_str()))
	{
		S30Log("[DEMO-PLAY] the replay connect to %s could not start\n", server.c_str());
		fclose(f);
		return;
	}

	const ULONGLONG tWait = GetTickCount64();
	while (!S30Signon_EngineSocketKnown() && !s_bStop && GetTickCount64() - tWait < kEngineWaitMs)
		Sleep(10);
	if (!S30Signon_EngineSocketKnown())
		S30Log("[DEMO-PLAY] the engine did not start its connect to %s\n", server.c_str());
	else if (!s_bStop && !map.empty())
	{
		S30Signon_OnConnAccept(map.c_str());
		S30Netchan_OnConnAccept();
	}

	ULONGLONG tPrev = GetTickCount64();
	double firstMs = -1.0;
	bool bReachedEnd = false;
	uint32_t nSkippedReplies = 0;
	if (S30Signon_EngineSocketKnown())
	{
		EnterCriticalSection(&s_lock);
		s_timeMs = startMs;
		LeaveCriticalSection(&s_lock);
		for (;;)
		{
			if (s_bStop)
				break;
			if (static_cast<uint64_t>(_ftelli64(f)) >= nFooter)
			{
				bReachedEnd = true;
				break;
			}
			uint8_t nType = 0;
			uint32_t nMs = 0, nLen = 0;
			if (!ReadRecordHeader(f, &nType, &nMs, &nLen))
			{
				bReachedEnd = true;
				break;
			}
			if (firstMs < 0.0)
				firstMs = static_cast<double>(nMs);
			const double recMs = static_cast<double>(nMs) - firstMs;

			bool bStepped = false;
			for (;;)
			{
				if (s_bStop)
					break;
				EnterCriticalSection(&s_lock);
				AdvanceClockLocked(&tPrev);
				const bool bDue = !s_bPaused && recMs <= s_timeMs;
				if (InterlockedCompareExchange(&s_bStepOnce, 0, 1) == 1)
				{
					bStepped = true;
					s_timeMs = recMs;
				}
				LeaveCriticalSection(&s_lock);
				if (bStepped || bDue)
					break;
				Sleep(2);
			}
			if (s_bStop)
				break;

			if (nType == kRecDatagram && nLen > 0 && nLen <= kMaxDatagram)
			{
				uint8_t buf[kMaxDatagram];
				if (fread(buf, 1, nLen, f) != nLen)
					break;
				if (IsNativeReply(buf, nLen))
					++nSkippedReplies;
				else
					InjectDatagram(buf, nLen);
			}
			else if (nType == kRecSignonFragment && nLen > 0 && nLen <= kMaxFragment)
			{
				std::vector<uint8_t> buf(nLen);
				if (fread(buf.data(), 1, nLen, f) != nLen)
					break;
				InjectFragment(buf.data(), nLen);
			}
			else if (_fseeki64(f, static_cast<__int64>(nLen), SEEK_CUR) != 0)
				break;
		}
		if (nSkippedReplies)
			S30Log("[DEMO-PLAY] %u recorded CONNACCEPT replies replaced by the replay connect\n", nSkippedReplies);
	}

	if (bReachedEnd && !s_bStop)
	{
		S30Log("[DEMO-PLAY] %s reached its end; the connection stays open until stop\n", szPath);
		while (!s_bStop)
			Sleep(50);
	}
	S30Bridge_EndReplay();
	fclose(f);
}

static DWORD WINAPI Play_Thread(LPVOID)
{
	for (;;)
	{
		PlayRun();
		if (InterlockedCompareExchange(&s_bRestart, 0, 1) != 1)
			break;
		Sleep(500);
		InterlockedExchange(&s_bStop, 0);
	}
	InterlockedExchange(&s_bActive, 0);
	S30DemoView_OnDemoChange();
	S30Log("[DEMO-PLAY] stopped\n");
	return 0;
}

bool S30DemoPlay_Install(void)
{
	if (s_bLockReady)
		return true;
	InitializeCriticalSection(&s_lock);
	s_bLockReady = true;
	return true;
}

bool S30DemoPlay_Start(const char* pszName, float flSeconds)
{
	if (!s_bLockReady || !S30Demo_ValidName(pszName))
		return false;
	if (S30DemoRecord_IsRecording())
	{
		S30Log("[DEMO-PLAY] stop the recording before playing a demo\n");
		return false;
	}
	if (InterlockedCompareExchange(&s_bActive, 1, 0) != 0)
	{
		S30Log("[DEMO-PLAY] a demo is already playing\n");
		return false;
	}
	EnterCriticalSection(&s_lock);
	s_name = pszName;
	s_startMs = (flSeconds > 0.0f ? flSeconds : 0.0f) * 1000.0;
	s_timeMs = s_startMs;
	s_events.clear();
	s_inputs.clear();
	s_keys.clear();
	s_server.clear();
	s_map.clear();
	s_meta = "{}";
	s_durationMs = 0.0;
	s_baseMs = 0.0;
	s_flTimescale = 1.0f;
	LeaveCriticalSection(&s_lock);
	InterlockedExchange(&s_bStop, 0);
	InterlockedExchange(&s_bRestart, 0);
	InterlockedExchange(&s_bPaused, 0);
	InterlockedExchange(&s_bStepOnce, 0);
	InterlockedExchange(&s_bSeekPending, 0);
	if (s_hThread)
		CloseHandle(s_hThread);
	s_hThread = CreateThread(nullptr, 0, Play_Thread, nullptr, 0, nullptr);
	if (!s_hThread)
	{
		InterlockedExchange(&s_bActive, 0);
		S30Log("[DEMO-PLAY] playback thread failed\n");
		return false;
	}
	S30Log("[DEMO-PLAY] playing %s from %.1f s\n", pszName, s_startMs / 1000.0);
	S30DemoView_OnDemoChange();
	return true;
}

void S30DemoPlay_Stop(const char* pszReason)
{
	if (!S30DemoPlay_IsActive())
		return;
	InterlockedExchange(&s_bRestart, 0);
	InterlockedExchange(&s_bStop, 1);
	S30Log("[DEMO-PLAY] stopping (%s)\n", pszReason ? pszReason : "stop");
}

bool S30DemoPlay_IsActive(void)
{
	return InterlockedCompareExchange(&s_bActive, 0, 0) != 0;
}

bool S30DemoPlay_CurrentName(std::string& out)
{
	if (!S30DemoPlay_IsActive())
		return false;
	EnterCriticalSection(&s_lock);
	out = s_name;
	LeaveCriticalSection(&s_lock);
	return !out.empty();
}

bool S30DemoPlay_IsPaused(void)
{
	return InterlockedCompareExchange(&s_bPaused, 0, 0) != 0;
}

bool S30DemoPlay_IsSeeking(void)
{
	return InterlockedCompareExchange(&s_bSeekPending, 0, 0) != 0 || InterlockedCompareExchange(&s_bRestart, 0, 0) != 0;
}

void S30DemoPlay_SetPaused(bool bPaused)
{
	if (S30DemoPlay_IsActive())
		InterlockedExchange(&s_bPaused, bPaused ? 1 : 0);
}

void S30DemoPlay_Step(void)
{
	if (!S30DemoPlay_IsActive())
		return;
	InterlockedExchange(&s_bPaused, 1);
	InterlockedExchange(&s_bStepOnce, 1);
}

bool S30DemoPlay_SetTimescale(float flScale)
{
	if (!(flScale >= kTimescaleMin && flScale <= kTimescaleMax))
		return false;
	EnterCriticalSection(&s_lock);
	s_flTimescale = flScale;
	LeaveCriticalSection(&s_lock);
	return true;
}

float S30DemoPlay_GetTimescale(void)
{
	EnterCriticalSection(&s_lock);
	const float fl = s_flTimescale;
	LeaveCriticalSection(&s_lock);
	return fl;
}

float S30DemoPlay_GetTime(void)
{
	EnterCriticalSection(&s_lock);
	const float fl = static_cast<float>(s_timeMs / 1000.0);
	LeaveCriticalSection(&s_lock);
	return fl;
}

float S30DemoPlay_GetDuration(void)
{
	EnterCriticalSection(&s_lock);
	const float fl = static_cast<float>(s_durationMs / 1000.0);
	LeaveCriticalSection(&s_lock);
	return fl;
}

void S30DemoPlay_Seek(float flSeconds)
{
	if (!S30DemoPlay_IsActive() || !(flSeconds >= 0.0f))
		return;
	EnterCriticalSection(&s_lock);
	const double flTargetMs = static_cast<double>(flSeconds) * 1000.0;
	if (flTargetMs >= s_timeMs)
	{
		s_seekMs = flTargetMs;
		InterlockedExchange(&s_bSeekPending, 1);
	}
	else
	{
		// Backward: the replay restarts from the top, which needs a fresh connect.
		s_startMs = flTargetMs;
		InterlockedExchange(&s_bRestart, 1);
		InterlockedExchange(&s_bStop, 1);
	}
	LeaveCriticalSection(&s_lock);
}

std::string S30DemoPlay_GetMetaJson(void)
{
	EnterCriticalSection(&s_lock);
	std::string meta = s_meta;
	LeaveCriticalSection(&s_lock);
	return meta;
}

void S30DemoPlay_GetEventsJson(std::vector<std::string>& out)
{
	EnterCriticalSection(&s_lock);
	out = s_events;
	LeaveCriticalSection(&s_lock);
}

void S30DemoPlay_GetCamKeyTimes(std::vector<float>& out)
{
	EnterCriticalSection(&s_lock);
	out.clear();
	out.reserve(s_keys.size());
	for (const CamKey_t& k : s_keys)
		out.push_back(k.flTime);
	LeaveCriticalSection(&s_lock);
}

void S30DemoPlay_GetCamKeyData(std::vector<float>& out)
{
	EnterCriticalSection(&s_lock);
	out.clear();
	out.reserve(s_keys.size() * 4);
	for (const CamKey_t& k : s_keys)
	{
		out.push_back(k.flTime);
		out.push_back(k.flRoll);
		out.push_back(k.flFov);
		out.push_back(k.flFocus);
	}
	LeaveCriticalSection(&s_lock);
}

int S30DemoPlay_InputCount(void)
{
	EnterCriticalSection(&s_lock);
	const int n = static_cast<int>(s_inputs.size());
	LeaveCriticalSection(&s_lock);
	return n;
}

bool S30DemoPlay_GetInputsAt(int nPov, float flSeconds, char* pszOut, size_t nOut)
{
	if (!pszOut || nOut == 0)
		return false;
	pszOut[0] = '\0';
	if (nPov != 0 || !(flSeconds >= 0.0f))
		return false;
	bool bOk = false;
	EnterCriticalSection(&s_lock);
	if (!s_inputs.empty())
	{
		const double target = s_baseMs + static_cast<double>(flSeconds) * 1000.0;
		size_t lo = 0;
		size_t hi = s_inputs.size();
		while (lo < hi)
		{
			const size_t mid = lo + (hi - lo) / 2;
			if (static_cast<double>(s_inputs[mid].nMs) < target)
				lo = mid + 1;
			else
				hi = mid;
		}
		size_t best = lo < s_inputs.size() ? lo : s_inputs.size() - 1;
		if (best > 0)
		{
			const double dPrev = target - static_cast<double>(s_inputs[best - 1].nMs);
			const double dCur = static_cast<double>(s_inputs[best].nMs) - target;
			if (dPrev < dCur)
				--best;
		}
		const InputSample_t& s = s_inputs[best];
		snprintf(pszOut, nOut, "%u|%.3f|%.3f|%.3f|%.3f|%.3f", s.nButtons, s.flMove[0], s.flMove[1], s.flMove[2],
			s.flPitch, s.flYaw);
		bOk = true;
	}
	LeaveCriticalSection(&s_lock);
	return bOk;
}

bool S30DemoPlay_AddBookmark(void)
{
	if (!S30DemoPlay_IsActive())
		return false;
	EnterCriticalSection(&s_lock);
	char szPath[200];
	KeyPath(s_name, ".marks", szPath, sizeof(szPath));
	const double flSeconds = s_timeMs / 1000.0;
	LeaveCriticalSection(&s_lock);
	FILE* f = nullptr;
	if (fopen_s(&f, szPath, "ab") != 0 || !f)
		return false;
	fprintf(f, "%.3f\n", flSeconds);
	fclose(f);
	return true;
}

bool S30DemoPlay_CopyCamPath(std::vector<S30CamPathKey_t>& out)
{
	out.clear();
	EnterCriticalSection(&s_lock);
	for (const CamKey_t& k : s_keys)
	{
		if (!k.bPose)
			continue;
		S30CamPathKey_t p = {};
		p.flTime = k.flTime;
		p.pos[0] = k.pos[0];
		p.pos[1] = k.pos[1];
		p.pos[2] = k.pos[2];
		p.flPitch = k.flPitch;
		p.flYaw = k.flYaw;
		p.flRoll = k.flRoll;
		p.flFov = k.flFov;
		p.flFocus = k.flFocus;
		out.push_back(p);
	}
	LeaveCriticalSection(&s_lock);
	return !out.empty();
}

bool S30DemoPlay_CamKeyAdd(void)
{
	if (!S30DemoPlay_IsActive())
		return false;
	float pos[3] = {}, flPitch = 0.0f, flYaw = 0.0f;
	S30DemoView_CurrentPose(pos, &flPitch, &flYaw);
	EnterCriticalSection(&s_lock);
	const float flNow = static_cast<float>(s_timeMs / 1000.0);
	const CamKey_t key = { flNow, s_camRoll, s_camFov, s_camFocus, { pos[0], pos[1], pos[2] }, flPitch, flYaw, true };
	bool bReplaced = false;
	for (CamKey_t& k : s_keys)
	{
		if (std::fabs(k.flTime - flNow) <= kKeyWindowSec)
		{
			k = key;
			bReplaced = true;
			break;
		}
	}
	if (!bReplaced)
	{
		if (s_keys.size() >= kKeysMax)
		{
			LeaveCriticalSection(&s_lock);
			return false;
		}
		s_keys.push_back(key);
	}
	std::sort(s_keys.begin(), s_keys.end(), [](const CamKey_t& a, const CamKey_t& b) { return a.flTime < b.flTime; });
	const bool bOk = SaveKeysLocked();
	LeaveCriticalSection(&s_lock);
	return bOk;
}

bool S30DemoPlay_CamKeyRemove(int nIndex)
{
	if (!S30DemoPlay_IsActive())
		return false;
	EnterCriticalSection(&s_lock);
	const bool bOk = nIndex >= 0 && static_cast<size_t>(nIndex) < s_keys.size();
	if (bOk)
	{
		s_keys.erase(s_keys.begin() + nIndex);
		SaveKeysLocked();
	}
	LeaveCriticalSection(&s_lock);
	return bOk;
}

void S30DemoPlay_CamKeyClear(void)
{
	if (!S30DemoPlay_IsActive())
		return;
	EnterCriticalSection(&s_lock);
	s_keys.clear();
	SaveKeysLocked();
	LeaveCriticalSection(&s_lock);
}

bool S30DemoPlay_CamKeyGoto(int nIndex)
{
	if (!S30DemoPlay_IsActive())
		return false;
	EnterCriticalSection(&s_lock);
	const bool bValid = nIndex >= 0 && static_cast<size_t>(nIndex) < s_keys.size();
	const float flTime = bValid ? s_keys[nIndex].flTime : 0.0f;
	LeaveCriticalSection(&s_lock);
	if (!bValid)
		return false;
	S30DemoPlay_Seek(flTime);
	return true;
}

bool S30DemoPlay_CamKeyStep(int nDir)
{
	if (!S30DemoPlay_IsActive() || nDir == 0)
		return false;
	EnterCriticalSection(&s_lock);
	const float flNow = static_cast<float>(s_timeMs / 1000.0);
	bool bFound = false;
	float flTime = 0.0f;
	if (nDir > 0)
	{
		for (const CamKey_t& k : s_keys)
		{
			if (k.flTime > flNow + kKeyWindowSec * 0.2f)
			{
				flTime = k.flTime;
				bFound = true;
				break;
			}
		}
	}
	else
	{
		for (size_t i = s_keys.size(); i-- > 0;)
		{
			if (s_keys[i].flTime < flNow - kKeyWindowSec * 0.2f)
			{
				flTime = s_keys[i].flTime;
				bFound = true;
				break;
			}
		}
	}
	LeaveCriticalSection(&s_lock);
	if (!bFound)
		return false;
	S30DemoPlay_Seek(flTime);
	return true;
}

int S30DemoPlay_CamKeyAtNow(void)
{
	EnterCriticalSection(&s_lock);
	const float flNow = static_cast<float>(s_timeMs / 1000.0);
	int nFound = -1;
	for (size_t i = 0; i < s_keys.size(); ++i)
	{
		if (std::fabs(s_keys[i].flTime - flNow) <= kKeyWindowSec)
		{
			nFound = static_cast<int>(i);
			break;
		}
	}
	LeaveCriticalSection(&s_lock);
	return nFound;
}

bool S30DemoPlay_SaveClip(float flStart, float flEnd, char* pszOut, size_t nOut)
{
	if (!pszOut || nOut == 0)
		return false;
	pszOut[0] = '\0';
	if (!S30DemoPlay_IsActive() || !(flStart >= 0.0f) || !(flEnd > flStart))
		return false;

	std::string src;
	std::string server;
	std::string map;
	std::string meta;
	double baseMs = 0.0;
	EnterCriticalSection(&s_lock);
	src = s_name;
	server = s_server;
	map = s_map;
	meta = s_meta;
	baseMs = s_baseMs;
	LeaveCriticalSection(&s_lock);

	const int nMinutes = static_cast<int>(flStart) / 60;
	const int nSeconds = static_cast<int>(flStart) % 60;
	char szTail[16];
	snprintf(szTail, sizeof(szTail), "_c%02d%02d", nMinutes, nSeconds);
	const std::string clip = src.substr(0, 40) + szTail;
	char srcPath[160];
	char dstPath[160];
	if (!S30Demo_PathFor(src.c_str(), srcPath, sizeof(srcPath)) || !S30Demo_PathFor(clip.c_str(), dstPath, sizeof(dstPath)))
		return false;
	if (GetFileAttributesA(dstPath) != INVALID_FILE_ATTRIBUTES)
		return false;

	FILE* const in = fopen(srcPath, "rb");
	if (!in)
		return false;
	uint8_t srcHdr[kHeaderSize] = {};
	uint64_t nFooter = 0;
	std::string footer;
	bool bOk = fread(srcHdr, 1, sizeof(srcHdr), in) == sizeof(srcHdr) && memcmp(srcHdr, kMagic, sizeof(kMagic)) == 0;
	if (bOk)
	{
		memcpy(&nFooter, srcHdr + 16, sizeof(nFooter));
		bOk = ReadFooter(in, nFooter, footer);
	}
	FILE* const out = bOk ? fopen(dstPath, "wb") : nullptr;
	if (!out)
	{
		fclose(in);
		return false;
	}

	uint8_t hdr[kHeaderSize] = {};
	memcpy(hdr, kMagic, sizeof(kMagic));
	const uint32_t nVersion = 1;
	memcpy(hdr + 8, &nVersion, sizeof(nVersion));
	const uint64_t nCreated = static_cast<uint64_t>(time(nullptr));
	memcpy(hdr + 24, &nCreated, sizeof(nCreated));
	fwrite(hdr, 1, sizeof(hdr), out);

	const double endMs = baseMs + static_cast<double>(flEnd) * 1000.0;
	_fseeki64(in, static_cast<__int64>(kHeaderSize), SEEK_SET);
	std::vector<uint8_t> buf;
	while (static_cast<uint64_t>(_ftelli64(in)) < nFooter)
	{
		uint8_t nType = 0;
		uint32_t nMs = 0, nLen = 0;
		if (!ReadRecordHeader(in, &nType, &nMs, &nLen) || static_cast<double>(nMs) > endMs)
			break;
		const uint64_t nPos = static_cast<uint64_t>(_ftelli64(in));
		if (nPos > nFooter || nLen > nFooter - nPos)
			break;
		buf.resize(nLen);
		if (nLen && fread(buf.data(), 1, nLen, in) != nLen)
			break;
		uint8_t rec[kRecordHeaderSize];
		rec[0] = nType;
		memcpy(rec + 1, &nMs, 4);
		memcpy(rec + 5, &nLen, 4);
		fwrite(rec, 1, sizeof(rec), out);
		if (nLen)
			fwrite(buf.data(), 1, nLen, out);
	}
	const uint64_t nClipFooter = static_cast<uint64_t>(_ftelli64(out));
	const std::string clipFooter = "{\"format\":\"s30demo\",\"version\":1,\"name\":\"" + clip
		+ "\",\"clipOf\":\"" + src + "\",\"clipStart\":" + std::to_string(static_cast<double>(flStart))
		+ ",\"clipEnd\":" + std::to_string(static_cast<double>(flEnd))
		+ ",\"durationMs\":" + std::to_string(static_cast<double>(flEnd) * 1000.0)
		+ ",\"server\":\"" + server + "\",\"map\":\"" + map + "\",\"reason\":\"clip\",\"meta\":" + meta + "}";
	fwrite(clipFooter.data(), 1, clipFooter.size(), out);
	fseek(out, 16, SEEK_SET);
	fwrite(&nClipFooter, 1, sizeof(nClipFooter), out);
	fclose(out);
	fclose(in);

	strncpy_s(pszOut, nOut, clip.c_str(), _TRUNCATE);
	S30Log("[DEMO-PLAY] clip %s from %s, %.1f to %.1f s\n", clip.c_str(), src.c_str(), flStart, flEnd);
	return true;
}

bool S30DemoPlay_SetCamRoll(float flDegrees)
{
	if (!(flDegrees >= -360.0f && flDegrees <= 360.0f))
		return false;
	EnterCriticalSection(&s_lock);
	s_camRoll = flDegrees;
	LeaveCriticalSection(&s_lock);
	return true;
}

float S30DemoPlay_GetCamRoll(void)
{
	EnterCriticalSection(&s_lock);
	const float fl = s_camRoll;
	LeaveCriticalSection(&s_lock);
	return fl;
}

bool S30DemoPlay_SetCamFov(float flDegrees)
{
	if (!(flDegrees >= 0.0f && flDegrees <= 150.0f))
		return false;
	EnterCriticalSection(&s_lock);
	s_camFov = flDegrees;
	LeaveCriticalSection(&s_lock);
	return true;
}

float S30DemoPlay_GetCamFov(void)
{
	EnterCriticalSection(&s_lock);
	const float fl = s_camFov;
	LeaveCriticalSection(&s_lock);
	return fl;
}

bool S30DemoPlay_SetCamDof(float flFocus, float flRange)
{
	if (!(flFocus >= 0.0f && flFocus <= 20000.0f) || !(flRange >= 0.0f && flRange <= 10000.0f))
		return false;
	EnterCriticalSection(&s_lock);
	s_camFocus = flFocus;
	s_camRange = flRange;
	LeaveCriticalSection(&s_lock);
	return true;
}

float S30DemoPlay_GetCamDof(void)
{
	EnterCriticalSection(&s_lock);
	const float fl = s_camFocus;
	LeaveCriticalSection(&s_lock);
	return fl;
}

float S30DemoPlay_GetCamDofRange(void)
{
	EnterCriticalSection(&s_lock);
	const float fl = s_camRange;
	LeaveCriticalSection(&s_lock);
	return fl;
}

void S30DemoBrowser_List(std::vector<std::string>& out)
{
	out.clear();
	WIN32_FIND_DATAA find = {};
	HANDLE hFind = FindFirstFileA(kDemoPattern, &find);
	if (hFind == INVALID_HANDLE_VALUE)
		return;
	do
	{
		if (find.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
			continue;
		std::string name = find.cFileName;
		const size_t dot = name.rfind(".s30dem");
		if (dot == std::string::npos || dot + 7 != name.size())
			continue;
		name.resize(dot);
		if (S30Demo_ValidName(name.c_str()))
			out.push_back(name);
	} while (out.size() < kBrowserMax && FindNextFileA(hFind, &find));
	FindClose(hFind);
}

bool S30DemoBrowser_Summary(const char* pszName, bool bMetaOnly, std::string& out)
{
	out.clear();
	char szPath[160];
	if (!S30Demo_PathFor(pszName, szPath, sizeof(szPath)))
		return false;
	FILE* const f = fopen(szPath, "rb");
	if (!f)
		return false;
	uint8_t hdr[kHeaderSize] = {};
	uint64_t nFooter = 0;
	std::string footer;
	const bool bOk = fread(hdr, 1, sizeof(hdr), f) == sizeof(hdr) && memcmp(hdr, kMagic, sizeof(kMagic)) == 0;
	if (bOk)
	{
		memcpy(&nFooter, hdr + 16, sizeof(nFooter));
		if (ReadFooter(f, nFooter, footer))
			out = bMetaOnly ? JsonMeta(footer) : footer;
	}
	fclose(f);
	return bOk && !out.empty();
}

bool S30DemoBrowser_MenuSummary(const char* pszName, std::string& out)
{
	out.clear();
	std::string footer;
	if (!S30DemoBrowser_Summary(pszName, false, footer))
		return false;

	std::string map, server, reason, recorder, mode, modeTitle;
	JsonString(footer, "map", map);
	JsonString(footer, "server", server);
	JsonString(footer, "reason", reason);
	const std::string meta = JsonMeta(footer);
	if (!JsonString(meta, "recorder", recorder))
		JsonString(footer, "recorder", recorder);
	if (!JsonString(meta, "mode", mode))
		JsonString(footer, "mode", mode);
	JsonString(meta, "modeTitle", modeTitle);
	const double flDurationMs = JsonNumber(footer, "durationMs", 0.0);
	const bool bPartial = reason == "recovered" || reason == "size cap or write error";
	const bool bPlayable = !server.empty() && !map.empty()
		&& JsonNumber(footer, "fragments", 0.0) > 0.0 && JsonNumber(footer, "datagrams", 0.0) > 0.0;

	auto field = [](const std::string& s) -> std::string
	{
		if (s.empty())
			return " ";
		std::string r = s;
		for (char& c : r)
		{
			if (c == '|' || static_cast<unsigned char>(c) < 0x20)
				c = ' ';
		}
		return r;
	};
	out =field(map) + "|" + field(recorder) + "|1|" + field(recorder) + "| |-1|"
		+ std::to_string(flDurationMs / 1000.0) + "|0|" + (bPartial ? "1" : "0") + "|" + (bPlayable ? "1" : "0")
		+ "|" + field(mode) + "|" + field(modeTitle);
	return true;
}

bool S30DemoBrowser_Delete(const char* pszName)
{
	char szPath[160];
	if (!S30Demo_PathFor(pszName, szPath, sizeof(szPath)))
		return false;
	if (S30DemoPlay_IsActive())
	{
		EnterCriticalSection(&s_lock);
		const bool bPlaying = s_name == pszName;
		LeaveCriticalSection(&s_lock);
		if (bPlaying)
			return false;
	}
	if (S30DemoRecord_IsRecording())
		return false;
	return DeleteFileA(szPath) != 0;
}
