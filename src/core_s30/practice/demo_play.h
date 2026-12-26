#ifndef CORE_S30_DEMO_PLAY_H
#define CORE_S30_DEMO_PLAY_H
//=============================================================================//
//
// Purpose: demo playback, the demo browser and the demo controls on the S30 client.
//
// A demo replays what the dedi sent. The bridge starts a native connect to the
// recorded server with its socket-free replay state; the recorded datagrams and
// DataBlock fragments are then injected on their recorded schedule. Nothing
// leaves the client while a demo plays: the bridge send path refuses, and the
// engine's sends to the recorded server are dropped.
//
// The camera values (roll, field of view, depth of field) are stored with the
// demo and keyframed; the view override applies them while a camera mode is on.
//
//=============================================================================//
#include <cstddef>
#include <string>
#include <vector>

bool S30DemoPlay_Install(void);
// Starts playing a demo at flSeconds. False when busy, the name is bad or the file is missing.
bool S30DemoPlay_Start(const char* pszName, float flSeconds);
void S30DemoPlay_Stop(const char* pszReason);
// Playing, connecting or paused.
bool S30DemoPlay_IsActive(void);
// The demo that is playing. False when none is.
bool S30DemoPlay_CurrentName(std::string& out);
bool S30DemoPlay_IsPaused(void);
bool S30DemoPlay_IsSeeking(void);
void S30DemoPlay_SetPaused(bool bPaused);
// Pauses and releases the next record.
void S30DemoPlay_Step(void);
bool S30DemoPlay_SetTimescale(float flScale);
float S30DemoPlay_GetTimescale(void);
float S30DemoPlay_GetTime(void);
float S30DemoPlay_GetDuration(void);
void S30DemoPlay_Seek(float flSeconds);
std::string S30DemoPlay_GetMetaJson(void);
void S30DemoPlay_GetEventsJson(std::vector<std::string>& out);
// Camera keys, sorted by time: the times, and four floats per key (time, roll, fov, focus).
void S30DemoPlay_GetCamKeyTimes(std::vector<float>& out);
void S30DemoPlay_GetCamKeyData(std::vector<float>& out);
// A camera path key that carries a pose: its replay time and the camera it was set at.
struct S30CamPathKey_t
{
	float flTime;
	float pos[3];
	float flPitch;
	float flYaw;
	float flRoll;
	float flFov;
	float flFocus;
};
// Copies the keys that carry a pose, in time order. False when there are none.
bool S30DemoPlay_CopyCamPath(std::vector<S30CamPathKey_t>& out);

// Recorded input samples: "buttons|forward|side|up|pitch|yaw" of the sample nearest
// flSeconds for pov 0 (the recorded view).
int S30DemoPlay_InputCount(void);
bool S30DemoPlay_GetInputsAt(int nPov, float flSeconds, char* pszOut, size_t nOut);

bool S30DemoPlay_AddBookmark(void);
bool S30DemoPlay_CamKeyAdd(void);
bool S30DemoPlay_CamKeyRemove(int nIndex);
void S30DemoPlay_CamKeyClear(void);
bool S30DemoPlay_CamKeyGoto(int nIndex);
bool S30DemoPlay_CamKeyStep(int nDir);
int S30DemoPlay_CamKeyAtNow(void);
// Writes the playing demo's records up to flEnd as a new demo "<name>_c<mmss>" and names it.
bool S30DemoPlay_SaveClip(float flStart, float flEnd, char* pszOut, size_t nOut);

bool S30DemoPlay_SetCamRoll(float flDegrees);
float S30DemoPlay_GetCamRoll(void);
bool S30DemoPlay_SetCamFov(float flDegrees);
float S30DemoPlay_GetCamFov(void);
bool S30DemoPlay_SetCamDof(float flFocus, float flRange);
float S30DemoPlay_GetCamDof(void);
float S30DemoPlay_GetCamDofRange(void);

// Demo browser: the files under platform\demos, and each file's footer.
void S30DemoBrowser_List(std::vector<std::string>& out);
bool S30DemoBrowser_Summary(const char* pszName, bool bMetaOnly, std::string& out);
// The Replays menu row: "map|recorder|povCount|pov0|pov1|winner|durationSec|startUnix|partial|playable|mode|modeTitle",
// an empty field sent as a space (script split() drops empty fields).
bool S30DemoBrowser_MenuSummary(const char* pszName, std::string& out);
bool S30DemoBrowser_Delete(const char* pszName);

#endif // CORE_S30_DEMO_PLAY_H
