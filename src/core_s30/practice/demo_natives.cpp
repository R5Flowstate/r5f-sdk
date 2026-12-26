//=============================================================================//
//
// Purpose: Demo_* script natives on the S30 CLIENT and UI VMs. Recording,
// playback, the browser, the input display, bookmarks, camera keyframes, the
// camera values, clips, the pov, the freecam, follow and camera mode are live
// (demo_record_s30.cpp, demo_play_s30.cpp, demo_view_s30.cpp). The demo panel
// (demo_overlay_s30.cpp) draws the playback state once the UI starts the overlay;
// the HUD mode and the mouse layer are its switches.
//
//=============================================================================//
#include <string>
#include <vector>
#include "demo_play.h"
#include "demo_overlay.h"
#include "demo_record.h"
#include "demo_view.h"
#include "s30_log.h"
#include "script_natives.h"

static const size_t kMetaArgMax = 4096;
static const size_t kTextArgMax = 128;
static const size_t kNameArgMax = 48;
static const size_t kInputsOutMax = 160;
static const size_t kClipNameMax = 64;

static int64_t Demo_IsFreecam(HSQUIRRELVM_S30 v)
{
	return S30Sq_ReturnBool(v, S30DemoView_GetCamera() == S30_DEMO_CAM_FREE);
}

static int64_t Demo_IsCamFollow(HSQUIRRELVM_S30 v)
{
	return S30Sq_ReturnBool(v, S30DemoView_GetCamera() == S30_DEMO_CAM_THIRD);
}

static int64_t Demo_SetCamera(HSQUIRRELVM_S30 v)
{
	return S30Sq_ReturnBool(v, S30DemoView_SetCamera(S30Sq_GetInt(v, 1)));
}

static int64_t Demo_GetCamera(HSQUIRRELVM_S30 v)
{
	return S30Sq_ReturnInt(v, S30DemoView_GetCamera());
}

static int64_t Demo_GetView(HSQUIRRELVM_S30 v)
{
	return S30Sq_ReturnInt(v, S30DemoView_GetView());
}

static int64_t Demo_SetPov(HSQUIRRELVM_S30 v)
{
	S30DemoView_SetPov(S30Sq_GetInt(v, 1));
	return S30Sq_ReturnVoid(v);
}

static int64_t Demo_SetView(HSQUIRRELVM_S30 v)
{
	S30DemoView_SetView(S30Sq_GetInt(v, 1));
	return S30Sq_ReturnVoid(v);
}

static int64_t Demo_SetFreecam(HSQUIRRELVM_S30 v)
{
	S30DemoView_SetCamera(S30Sq_GetBool(v, 1) ? S30_DEMO_CAM_FREE : S30_DEMO_CAM_FIRST);
	return S30Sq_ReturnVoid(v);
}

static int64_t Demo_GetCamKeyTimes(HSQUIRRELVM_S30 v)
{
	std::vector<float> times;
	S30DemoPlay_GetCamKeyTimes(times);
	return S30Sq_ReturnFloatArray(v, times);
}

static int64_t Demo_GetCamKeyData(HSQUIRRELVM_S30 v)
{
	std::vector<float> data;
	S30DemoPlay_GetCamKeyData(data);
	return S30Sq_ReturnFloatArray(v, data);
}

static int64_t Demo_IsPlaying(HSQUIRRELVM_S30 v)
{
	return S30Sq_ReturnBool(v, S30DemoPlay_IsActive());
}

static int64_t Demo_IsRecording(HSQUIRRELVM_S30 v)
{
	return S30Sq_ReturnBool(v, S30DemoRecord_IsRecording());
}

static int64_t Demo_InputDiag(HSQUIRRELVM_S30 v)
{
	return S30Sq_ReturnBool(v, S30DemoPlay_InputCount() > 0);
}

static int64_t Demo_GetTime(HSQUIRRELVM_S30 v)
{
	return S30Sq_ReturnFloat(v, S30DemoPlay_GetTime());
}

static int64_t Demo_GetDuration(HSQUIRRELVM_S30 v)
{
	return S30Sq_ReturnFloat(v, S30DemoPlay_GetDuration());
}

static int64_t Demo_GetPovCount(HSQUIRRELVM_S30 v)
{
	return S30Sq_ReturnInt(v, S30DemoPlay_IsActive() ? 1 : 0);
}

static int64_t Demo_GetPov(HSQUIRRELVM_S30 v)
{
	return S30Sq_ReturnInt(v, 0);
}

static int64_t Demo_GetPovName(HSQUIRRELVM_S30 v)
{
	const int nPov = S30Sq_GetInt(v, 1);
	return S30Sq_ReturnString(v, (S30DemoPlay_IsActive() && nPov == 0) ? "recorded view" : "");
}

static int64_t Demo_GetMetaJson(HSQUIRRELVM_S30 v)
{
	const std::string meta = S30DemoPlay_GetMetaJson();
	return S30Sq_ReturnString(v, meta.c_str());
}

static int64_t Demo_GetEventsJson(HSQUIRRELVM_S30 v)
{
	std::vector<std::string> events;
	S30DemoPlay_GetEventsJson(events);
	return S30Sq_ReturnStringArray(v, events);
}

static int64_t Demo_GetInputsAt(HSQUIRRELVM_S30 v)
{
	char szOut[kInputsOutMax];
	const bool bOk = S30DemoPlay_GetInputsAt(S30Sq_GetInt(v, 1), S30Sq_GetFloat(v, 2), szOut, sizeof(szOut));
	return S30Sq_ReturnString(v, bOk ? szOut : "");
}

static int64_t Demo_IsPaused(HSQUIRRELVM_S30 v)
{
	return S30Sq_ReturnBool(v, S30DemoPlay_IsPaused());
}

static int64_t Demo_IsSeeking(HSQUIRRELVM_S30 v)
{
	return S30Sq_ReturnBool(v, S30DemoPlay_IsSeeking());
}

static int64_t Demo_GetTimescale(HSQUIRRELVM_S30 v)
{
	return S30Sq_ReturnFloat(v, S30DemoPlay_GetTimescale());
}

static int64_t Demo_Stop(HSQUIRRELVM_S30 v)
{
	if (S30DemoRecord_IsRecording())
		S30DemoRecord_Stop("script");
	else
		S30DemoPlay_Stop("script");
	return S30Sq_ReturnVoid(v);
}

static int64_t Demo_Pause(HSQUIRRELVM_S30 v)
{
	S30DemoPlay_SetPaused(S30Sq_GetBool(v, 1));
	return S30Sq_ReturnVoid(v);
}

static int64_t Demo_Step(HSQUIRRELVM_S30 v)
{
	S30DemoPlay_Step();
	return S30Sq_ReturnVoid(v);
}

static int64_t Demo_SetTimescale(HSQUIRRELVM_S30 v)
{
	const float fl = S30Sq_GetFloat(v, 1);
	if (!S30DemoPlay_SetTimescale(fl))
		S30Log("[DEMO-PLAY] Demo_SetTimescale %.3f outside 0.05..4 -- ignored\n", fl);
	return S30Sq_ReturnVoid(v);
}

static int64_t Demo_Seek(HSQUIRRELVM_S30 v)
{
	S30DemoPlay_Seek(S30Sq_GetFloat(v, 1));
	return S30Sq_ReturnVoid(v);
}

static int64_t Demo_AddBookmark(HSQUIRRELVM_S30 v)
{
	return S30Sq_ReturnBool(v, S30DemoPlay_AddBookmark());
}

static int64_t Demo_CamKeyAdd(HSQUIRRELVM_S30 v)
{
	return S30Sq_ReturnBool(v, S30DemoPlay_CamKeyAdd());
}

static int64_t Demo_CamKeyRemove(HSQUIRRELVM_S30 v)
{
	return S30Sq_ReturnBool(v, S30DemoPlay_CamKeyRemove(S30Sq_GetInt(v, 1)));
}

static int64_t Demo_CamKeyClear(HSQUIRRELVM_S30 v)
{
	S30DemoPlay_CamKeyClear();
	return S30Sq_ReturnVoid(v);
}

static int64_t Demo_CamKeyGoto(HSQUIRRELVM_S30 v)
{
	return S30Sq_ReturnBool(v, S30DemoPlay_CamKeyGoto(S30Sq_GetInt(v, 1)));
}

static int64_t Demo_CamKeyStep(HSQUIRRELVM_S30 v)
{
	return S30Sq_ReturnBool(v, S30DemoPlay_CamKeyStep(S30Sq_GetInt(v, 1)));
}

static int64_t Demo_CamKeyAtNow(HSQUIRRELVM_S30 v)
{
	return S30Sq_ReturnInt(v, S30DemoPlay_CamKeyAtNow());
}

static int64_t Demo_SetCamPathPlaying(HSQUIRRELVM_S30 v)
{
	return S30Sq_ReturnBool(v, S30DemoView_SetPathPlaying(S30Sq_GetBool(v, 1)));
}

static int64_t Demo_IsCamPathPlaying(HSQUIRRELVM_S30 v)
{
	return S30Sq_ReturnBool(v, S30DemoView_IsPathPlaying());
}

static int64_t Demo_SaveClip(HSQUIRRELVM_S30 v)
{
	char szName[kClipNameMax];
	const bool bOk = S30DemoPlay_SaveClip(S30Sq_GetFloat(v, 1), S30Sq_GetFloat(v, 2), szName, sizeof(szName));
	return S30Sq_ReturnString(v, bOk ? szName : "");
}

static int64_t Demo_SetCamRoll(HSQUIRRELVM_S30 v)
{
	const float fl = S30Sq_GetFloat(v, 1);
	if (!S30DemoPlay_SetCamRoll(fl))
		S30Log("[DEMO-PLAY] Demo_SetCamRoll %.3f outside -360..360 -- ignored\n", fl);
	return S30Sq_ReturnVoid(v);
}

static int64_t Demo_GetCamRoll(HSQUIRRELVM_S30 v)
{
	return S30Sq_ReturnFloat(v, S30DemoPlay_GetCamRoll());
}

static int64_t Demo_SetCamFov(HSQUIRRELVM_S30 v)
{
	const float fl = S30Sq_GetFloat(v, 1);
	if (!S30DemoPlay_SetCamFov(fl))
		S30Log("[DEMO-PLAY] Demo_SetCamFov %.3f outside 0..150 -- ignored\n", fl);
	return S30Sq_ReturnVoid(v);
}

static int64_t Demo_GetCamFov(HSQUIRRELVM_S30 v)
{
	return S30Sq_ReturnFloat(v, S30DemoPlay_GetCamFov());
}

static int64_t Demo_SetCamDof(HSQUIRRELVM_S30 v)
{
	const float flFocus = S30Sq_GetFloat(v, 1);
	const float flRange = S30Sq_GetFloat(v, 2);
	if (!S30DemoPlay_SetCamDof(flFocus, flRange))
		S30Log("[DEMO-PLAY] Demo_SetCamDof %.1f %.1f outside 0..20000 / 0..10000 -- ignored\n", flFocus, flRange);
	return S30Sq_ReturnVoid(v);
}

static int64_t Demo_GetCamDof(HSQUIRRELVM_S30 v)
{
	return S30Sq_ReturnFloat(v, S30DemoPlay_GetCamDof());
}

static int64_t Demo_GetCamDofRange(HSQUIRRELVM_S30 v)
{
	return S30Sq_ReturnFloat(v, S30DemoPlay_GetCamDofRange());
}

static int64_t Demo_SetHud(HSQUIRRELVM_S30 v)
{
	S30DemoOverlay_SetHud(S30Sq_GetInt(v, 1));
	return S30Sq_ReturnVoid(v);
}

static int64_t Demo_GetHud(HSQUIRRELVM_S30 v)
{
	return S30Sq_ReturnInt(v, S30DemoOverlay_GetHud());
}

static int64_t Demo_OverlayStarted(HSQUIRRELVM_S30 v)
{
	S30DemoOverlay_Started();
	return S30Sq_ReturnVoid(v);
}

static int64_t Demo_SetMouseLayer(HSQUIRRELVM_S30 v)
{
	S30DemoOverlay_SetMouseLayer(S30Sq_GetBool(v, 1));
	return S30Sq_ReturnVoid(v);
}

static int64_t Demo_SetMeta(HSQUIRRELVM_S30 v)
{
	std::string json;
	if (S30Sq_GetStringBounded(v, 1, json, kMetaArgMax))
		S30DemoRecord_SetMeta(json.c_str());
	return S30Sq_ReturnVoid(v);
}

static int64_t Demo_RecordEvent(HSQUIRRELVM_S30 v)
{
	std::string type;
	std::string attacker;
	std::string victim;
	std::string weapon;
	const bool bOk = S30Sq_GetStringBounded(v, 1, type, kTextArgMax)
		&& S30Sq_GetStringBounded(v, 2, attacker, kTextArgMax)
		&& S30Sq_GetStringBounded(v, 3, victim, kTextArgMax)
		&& S30Sq_GetStringBounded(v, 4, weapon, kTextArgMax)
		&& S30DemoRecord_AddEvent(type.c_str(), attacker.c_str(), victim.c_str(), weapon.c_str(), S30Sq_GetFloat(v, 5));
	return S30Sq_ReturnBool(v, bOk);
}

static int64_t Demo_ListFiles(HSQUIRRELVM_S30 v)
{
	std::vector<std::string> names;
	S30DemoBrowser_List(names);
	return S30Sq_ReturnStringArray(v, names);
}

static int64_t Demo_GetFileMetaJson(HSQUIRRELVM_S30 v)
{
	std::string name;
	std::string json;
	if (S30Sq_GetStringBounded(v, 1, name, kNameArgMax) && S30DemoBrowser_Summary(name.c_str(), true, json))
		return S30Sq_ReturnString(v, json.c_str());
	return S30Sq_ReturnString(v, "");
}

static int64_t Demo_GetFileSummary(HSQUIRRELVM_S30 v)
{
	std::string name;
	std::string json;
	if (S30Sq_GetStringBounded(v, 1, name, kNameArgMax) && S30DemoBrowser_MenuSummary(name.c_str(), json))
		return S30Sq_ReturnString(v, json.c_str());
	return S30Sq_ReturnString(v, "");
}

static int64_t Demo_DeleteFile(HSQUIRRELVM_S30 v)
{
	std::string name;
	const bool bOk = S30Sq_GetStringBounded(v, 1, name, kNameArgMax) && S30DemoBrowser_Delete(name.c_str());
	return S30Sq_ReturnBool(v, bOk);
}

static int64_t Demo_Play(HSQUIRRELVM_S30 v)
{
	std::string name;
	if (S30Sq_GetStringBounded(v, 1, name, kNameArgMax))
		S30DemoPlay_Start(name.c_str(), 0.0f);
	return S30Sq_ReturnVoid(v);
}

static int64_t Demo_PlayPov(HSQUIRRELVM_S30 v)
{
	std::string name;
	if (S30Sq_GetStringBounded(v, 1, name, kNameArgMax) && S30DemoPlay_Start(name.c_str(), 0.0f))
		S30_NATIVE_STUB("Demo_PlayPov", "the pov argument is ignored; the recorded view plays");
	return S30Sq_ReturnVoid(v);
}

void S30Demo_RegisterNatives(void)
{
	S30Natives_Add(S30_VM_CLIENT | S30_VM_UI, "Demo_IsPlaying", "bool", "", Demo_IsPlaying);
	S30Natives_Add(S30_VM_CLIENT | S30_VM_UI, "Demo_InputDiag", "bool", "", Demo_InputDiag);
	S30Natives_Add(S30_VM_CLIENT, "Demo_IsRecording", "bool", "", Demo_IsRecording);
	S30Natives_Add(S30_VM_CLIENT, "Demo_GetTime", "float", "", Demo_GetTime);
	S30Natives_Add(S30_VM_CLIENT, "Demo_GetDuration", "float", "", Demo_GetDuration);
	S30Natives_Add(S30_VM_CLIENT, "Demo_GetPovCount", "int", "", Demo_GetPovCount);
	S30Natives_Add(S30_VM_CLIENT, "Demo_GetPov", "int", "", Demo_GetPov);
	S30Natives_Add(S30_VM_CLIENT, "Demo_GetPovName", "string", "int povId", Demo_GetPovName);
	S30Natives_Add(S30_VM_CLIENT, "Demo_GetMetaJson", "string", "", Demo_GetMetaJson);
	S30Natives_Add(S30_VM_CLIENT, "Demo_GetEventsJson", "array< string >", "", Demo_GetEventsJson);
	S30Natives_Add(S30_VM_CLIENT, "Demo_GetEventRecords", "array< string >", "", Demo_GetEventsJson);
	S30Natives_Add(S30_VM_CLIENT, "Demo_GetInputsAt", "string", "int povId, float seconds", Demo_GetInputsAt);
	S30Natives_Add(S30_VM_CLIENT, "Demo_IsPaused", "bool", "", Demo_IsPaused);
	S30Natives_Add(S30_VM_CLIENT, "Demo_IsSeeking", "bool", "", Demo_IsSeeking);
	S30Natives_Add(S30_VM_CLIENT, "Demo_GetTimescale", "float", "", Demo_GetTimescale);
	S30Natives_Add(S30_VM_CLIENT, "Demo_GetView", "int", "", Demo_GetView);
	S30Natives_Add(S30_VM_CLIENT, "Demo_IsFreecam", "bool", "", Demo_IsFreecam);
	S30Natives_Add(S30_VM_CLIENT, "Demo_IsCamFollow", "bool", "", Demo_IsCamFollow);
	S30Natives_Add(S30_VM_CLIENT, "Demo_SetCamera", "bool", "int mode", Demo_SetCamera);
	S30Natives_Add(S30_VM_CLIENT, "Demo_GetCamera", "int", "", Demo_GetCamera);
	S30Natives_Add(S30_VM_CLIENT, "Demo_SetCamRoll", "void", "float degrees", Demo_SetCamRoll);
	S30Natives_Add(S30_VM_CLIENT, "Demo_GetCamRoll", "float", "", Demo_GetCamRoll);
	S30Natives_Add(S30_VM_CLIENT, "Demo_SetCamFov", "void", "float degrees", Demo_SetCamFov);
	S30Natives_Add(S30_VM_CLIENT, "Demo_GetCamFov", "float", "", Demo_GetCamFov);
	S30Natives_Add(S30_VM_CLIENT, "Demo_SetCamDof", "void", "float focus, float range", Demo_SetCamDof);
	S30Natives_Add(S30_VM_CLIENT, "Demo_GetCamDof", "float", "", Demo_GetCamDof);
	S30Natives_Add(S30_VM_CLIENT, "Demo_GetCamDofRange", "float", "", Demo_GetCamDofRange);
	S30Natives_Add(S30_VM_CLIENT, "Demo_CamKeyAdd", "bool", "", Demo_CamKeyAdd);
	S30Natives_Add(S30_VM_CLIENT, "Demo_CamKeyRemove", "bool", "int index", Demo_CamKeyRemove);
	S30Natives_Add(S30_VM_CLIENT, "Demo_CamKeyClear", "void", "", Demo_CamKeyClear);
	S30Natives_Add(S30_VM_CLIENT, "Demo_CamKeyGoto", "bool", "int index", Demo_CamKeyGoto);
	S30Natives_Add(S30_VM_CLIENT, "Demo_CamKeyStep", "bool", "int dir", Demo_CamKeyStep);
	S30Natives_Add(S30_VM_CLIENT, "Demo_GetCamKeyTimes", "array< float >", "", Demo_GetCamKeyTimes);
	S30Natives_Add(S30_VM_CLIENT, "Demo_GetCamKeyData", "array< float >", "", Demo_GetCamKeyData);
	S30Natives_Add(S30_VM_CLIENT, "Demo_GetCamKeyAtNow", "int", "", Demo_CamKeyAtNow);
	S30Natives_Add(S30_VM_CLIENT, "Demo_SetCamPathPlaying", "bool", "bool on", Demo_SetCamPathPlaying);
	S30Natives_Add(S30_VM_CLIENT, "Demo_IsCamPathPlaying", "bool", "", Demo_IsCamPathPlaying);
	S30Natives_Add(S30_VM_CLIENT, "Demo_AddBookmark", "bool", "", Demo_AddBookmark);
	S30Natives_Add(S30_VM_CLIENT, "Demo_SaveClip", "string", "float startSeconds, float endSeconds", Demo_SaveClip);
	S30Natives_Add(S30_VM_CLIENT, "Demo_Stop", "void", "", Demo_Stop);
	S30Natives_Add(S30_VM_CLIENT, "Demo_Pause", "void", "bool paused", Demo_Pause);
	S30Natives_Add(S30_VM_CLIENT, "Demo_Step", "void", "", Demo_Step);
	S30Natives_Add(S30_VM_CLIENT, "Demo_SetTimescale", "void", "float scale", Demo_SetTimescale);
	S30Natives_Add(S30_VM_CLIENT, "Demo_Seek", "void", "float seconds", Demo_Seek);
	S30Natives_Add(S30_VM_CLIENT, "Demo_SetPov", "void", "int povId", Demo_SetPov);
	S30Natives_Add(S30_VM_CLIENT, "Demo_SetView", "void", "int povId", Demo_SetView);
	S30Natives_Add(S30_VM_CLIENT, "Demo_SetFreecam", "void", "bool on", Demo_SetFreecam);
	S30Natives_Add(S30_VM_CLIENT, "Demo_SetHud", "void", "int mode", Demo_SetHud);
	S30Natives_Add(S30_VM_CLIENT, "Demo_GetHud", "int", "", Demo_GetHud);
	S30Natives_Add(S30_VM_CLIENT, "Demo_SetMeta", "void", "string json", Demo_SetMeta);
	S30Natives_Add(S30_VM_CLIENT, "Demo_RecordEvent", "bool", "string type, string attacker, string victim, string weapon, float damage", Demo_RecordEvent);
	S30Natives_Add(S30_VM_CLIENT, "Demo_OverlayStarted", "void", "", Demo_OverlayStarted);
	S30Natives_Add(S30_VM_CLIENT, "Demo_SetMouseLayer", "void", "bool on", Demo_SetMouseLayer);

	S30Natives_Add(S30_VM_UI, "Demo_ListFiles", "array< string >", "", Demo_ListFiles);
	S30Natives_Add(S30_VM_UI, "Demo_GetFileMetaJson", "string", "string name", Demo_GetFileMetaJson);
	S30Natives_Add(S30_VM_UI, "Demo_GetFileSummary", "string", "string name", Demo_GetFileSummary);
	S30Natives_Add(S30_VM_UI, "Demo_DeleteFile", "bool", "string name", Demo_DeleteFile);
	S30Natives_Add(S30_VM_UI, "Demo_Play", "void", "string name", Demo_Play);
	S30Natives_Add(S30_VM_UI, "Demo_PlayPov", "void", "string name, int povId", Demo_PlayPov);
}
