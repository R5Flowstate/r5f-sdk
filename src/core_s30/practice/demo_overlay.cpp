//=============================================================================//
//
// Purpose: demo panel in the overlay's ImGui frame. It shows once the demo UI
// has started the overlay, the HUD mode is not off and a demo is playing.
//
//=============================================================================//
#include <atomic>
#include "thirdparty/imgui/imgui.h"
#include "demo_overlay.h"
#include "demo_play.h"
#include "demo_record.h"
#include "demo_view.h"
#include "overlay.h"

static const char* const kCamNames[S30_DEMO_CAM_COUNT] = { "first", "third", "free" };

static std::atomic<bool> s_bStarted{ false };
static std::atomic<int> s_nHudMode{ 0 };
static std::atomic<bool> s_bMouseLayer{ false };

static void DrawPanel(void)
{
	if (!s_bStarted.load() || s_nHudMode.load() == 0 || !S30DemoPlay_IsActive())
		return;
	const float flTime = S30DemoPlay_GetTime();
	const float flDuration = S30DemoPlay_GetDuration();
	ImGui::SetNextWindowPos(ImVec2(16.0f, 16.0f), ImGuiCond_FirstUseEver);
	ImGui::SetNextWindowBgAlpha(0.55f);
	if (ImGui::Begin("Demo", nullptr, ImGuiWindowFlags_AlwaysAutoResize))
	{
		ImGui::Text("%s%s", S30DemoPlay_IsPaused() ? "PAUSED" : "PLAYING", S30DemoRecord_IsRecording() ? "  REC" : "");
		ImGui::Text("%.1f / %.1f s   x%.2f", flTime, flDuration, S30DemoPlay_GetTimescale());
		const int nCam = S30DemoView_GetCamera();
		ImGui::Text("camera %s   view %d   path %s", kCamNames[nCam >= 0 && nCam < S30_DEMO_CAM_COUNT ? nCam : 0], S30DemoView_GetView(), S30DemoView_IsPathPlaying() ? "playing" : "off");
		ImGui::ProgressBar(flDuration > 0.0f ? flTime / flDuration : 0.0f, ImVec2(360.0f, 0.0f));
		char szInputs[160];
		if (S30DemoPlay_GetInputsAt(0, flTime, szInputs, sizeof(szInputs)))
			ImGui::Text("input %s", szInputs);
	}
	ImGui::End();
}

void S30DemoOverlay_Install(void)
{
	S30Overlay_AddFrameCallback(DrawPanel);
}

void S30DemoOverlay_Started(void)
{
	s_bStarted.store(true);
}

void S30DemoOverlay_SetHud(const int nMode)
{
	s_nHudMode.store(nMode);
}

int S30DemoOverlay_GetHud(void)
{
	return s_nHudMode.load();
}

void S30DemoOverlay_SetMouseLayer(const bool bOn)
{
	s_bMouseLayer.store(bOn);
}

bool S30DemoOverlay_MouseLayer(void)
{
	return s_bMouseLayer.load();
}
