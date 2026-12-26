//=============================================================================//
//
// Purpose: ImGui panels of the S30 SDK overlay, laid out like the S21 client:
// a top bar with the developer presets, one "Console" window with Console /
// Server Browser / Manage Local tabs, and the Developer Menu window.
//
// Drawn inside the overlay's ImGui frame (render thread, under the ImGui lock).
// Tab and window toggles come from the window procedure and console commands
// on other threads, so that state is interlocked.
//
//=============================================================================//
#include <windows.h>
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>
#include "thirdparty/imgui/imgui.h"
#include "thirdparty/imgui/imgui_internal.h"
#include "thirdparty/imgui/misc/imgui_logger.h"
#include "s30_image.h"
#include "browser.h"
#include "concommand.h"
#include "console.h"
#include "devmenu.h"
#include "movementlab.h"
#include "hostctl.h"
#include "identity.h"
#include "net_guard.h"
#include "overlay.h"
#include "s30_log.h"
#include "sdk_commands.h"
#include "ui_config.h"

static const int FCVAR_HIDDEN = 1 << 4;
static const int s_nMaxHistory = 512;
static const size_t s_nMaxSuggest = 128;
static const float s_flSuggestPanelHeight = 220.0f;

static volatile LONG s_bMainOpen = 0;
static volatile LONG s_bDevMenuOpen = 0;
static volatile LONG s_nSelectTab = -1;
static volatile LONG s_bReclaimFocus = 1;
static S30OverlayTab_t s_eCurrentTab = S30_TAB_CONSOLE;

// Console state (render thread only).
struct Suggest_t
{
	std::string text;
	int nFlags;
	bool bCompletion;
	bool operator<(const Suggest_t& other) const { return text < other.text; }
};

static ImGuiWindow* s_pMainWindow = nullptr;
static char s_szInput[512] = {};
static char s_szSummary[256] = {};
static std::vector<std::string> s_history;
static int s_nHistoryPos = -1;
static std::vector<Suggest_t> s_suggest;
static int s_nSuggestPos = -1;
static bool s_bCanAutoComplete = false;
static bool s_bAutoCompleteActive = false;
static bool s_bAutoCompletePosMoved = false;
static bool s_bInputModified = false;
static std::string s_selectedSuggestion;
static ImVec2 s_autoCompletePos;
static ImVec2 s_autoCompleteRect;
static CTextLogger s_logger;
static unsigned long long s_nLoggerFed = 0;
static unsigned int s_nLoggerClears = 0;
static int s_nScrollBack = 0;
static float s_flLogScrollY = 0.0f;
static float s_flFadeAlpha = 0.0f;

// con_history / con_clearhistory run on the console thread; the history is
// render-thread state, so they only post a request.
enum HistoryRequest_t { HISTORY_PRINT = 1, HISTORY_CLEAR = 2 };
static volatile LONG s_nHistoryRequest = 0;

//-----------------------------------------------------------------------------
// Open/close
//-----------------------------------------------------------------------------
static void Panels_SyncVisible(void)
{
	S30Overlay_SetVisible(s_bMainOpen || s_bDevMenuOpen);
}

void S30Panels_ToggleTab(S30OverlayTab_t eTab)
{
	if (!s_bMainOpen)
	{
		InterlockedExchange(&s_nSelectTab, eTab);
		InterlockedExchange(&s_bMainOpen, 1);
	}
	else if (s_eCurrentTab == eTab && s_nSelectTab < 0)
		InterlockedExchange(&s_bMainOpen, 0);
	else
		InterlockedExchange(&s_nSelectTab, eTab);
	if (eTab == S30_TAB_CONSOLE)
		InterlockedExchange(&s_bReclaimFocus, 1);
	Panels_SyncVisible();
}

void S30Panels_ToggleDevMenu(void)
{
	InterlockedExchange(&s_bDevMenuOpen, s_bDevMenuOpen ? 0 : 1);
	Panels_SyncVisible();
}

void S30Panels_OnVisibilityChanged(bool bVisible)
{
	if (bVisible && !s_bMainOpen && !s_bDevMenuOpen)
	{
		InterlockedExchange(&s_nSelectTab, S30_TAB_CONSOLE);
		InterlockedExchange(&s_bMainOpen, 1);
	}
	else if (!bVisible)
	{
		InterlockedExchange(&s_bMainOpen, 0);
		InterlockedExchange(&s_bDevMenuOpen, 0);
	}
	if (bVisible)
		InterlockedExchange(&s_bReclaimFocus, 1);
}

void S30Panels_Init(void)
{
	snprintf(s_szSummary, sizeof(s_szSummary), "%zu history items", s_history.size());
}

//-----------------------------------------------------------------------------
// Console: history and summary
//-----------------------------------------------------------------------------
static void Console_AddHistory(const char* pszCommand)
{
	for (size_t i = s_history.size(); i-- > 0;)
	{
		if (s_history[i] == pszCommand)
		{
			s_history.erase(s_history.begin() + static_cast<ptrdiff_t>(i));
			break;
		}
	}
	s_history.emplace_back(pszCommand);
	while (static_cast<int>(s_history.size()) > s_nMaxHistory)
		s_history.erase(s_history.begin());
}

// A convar's current and default value, else the history count.
static void Console_BuildSummary(const char* pszText, size_t nLen)
{
	if (nLen > 0)
	{
		std::string name(pszText, nLen);
		while (!name.empty() && (name.back() == ' ' || name.back() == ';'))
			name.pop_back();
		S30ConCommandInfo_t info;
		if (!name.empty() && S30ConCommand_GetInfo(name.c_str(), info) && info.bConVar && !(info.nFlags & FCVAR_HIDDEN))
		{
			snprintf(s_szSummary, sizeof(s_szSummary), "(\"%s\", default \"%s\")", info.pszValue ? info.pszValue : "",
				info.pszDefault ? info.pszDefault : "");
			return;
		}
	}
	snprintf(s_szSummary, sizeof(s_szSummary), "%zu history items", s_history.size());
}

//-----------------------------------------------------------------------------
// Console: autocomplete
//-----------------------------------------------------------------------------
static void Console_ResetAutoComplete(void)
{
	s_nSuggestPos = -1;
	s_bCanAutoComplete = false;
	s_bAutoCompleteActive = false;
	s_bAutoCompletePosMoved = true;
	s_suggest.clear();
}

static bool Console_ContainsNoCase(const char* pszHaystack, const char* pszNeedle)
{
	const size_t nNeedle = strlen(pszNeedle);
	for (const char* p = pszHaystack; *p; ++p)
		if (!_strnicmp(p, pszNeedle, nNeedle))
			return true;
	return false;
}

static void Console_AppendEncased(std::string& out, const char* pszText, const char* pszOpen, const char* pszClose)
{
	out += pszOpen;
	out += pszText;
	out += pszClose;
}

static bool Console_CollectOne(const S30ConCommandInfo_t& info, void*)
{
	if ((info.nFlags & FCVAR_HIDDEN) || !Console_ContainsNoCase(info.pszName, s_szInput))
		return true;
	for (const Suggest_t& existing : s_suggest)
		if (!existing.bCompletion && !existing.text.compare(0, strlen(info.pszName), info.pszName)
			&& (existing.text.size() == strlen(info.pszName) || existing.text[strlen(info.pszName)] == ' '))
			return true;
	std::string text = info.pszName;
	if (info.bConVar)
		Console_AppendEncased(text, info.pszValue ? info.pszValue : "", " = [", "]");
	if (info.pszHelp && info.pszHelp[0])
		Console_AppendEncased(text, info.pszHelp, " - \"", "\"");
	if (info.pszUsage && info.pszUsage[0])
		Console_AppendEncased(text, info.pszUsage, " - \"", "\"");
	s_suggest.push_back({ text, info.nFlags, false });
	return s_suggest.size() < s_nMaxSuggest;
}

static void Console_CreateSuggestions(void)
{
	Console_ResetAutoComplete();
	S30ConCommand_VisitAll(Console_CollectOne, nullptr);
	// SDK commands that are not engine commands (registration can lag the engine).
	const char* ppszNames[S30_MAX_COMMANDS];
	const char* ppszHelp[S30_MAX_COMMANDS];
	const int nSdk = S30Commands_List(ppszNames, ppszHelp, S30_MAX_COMMANDS);
	for (int i = 0; i < nSdk && s_suggest.size() < s_nMaxSuggest; ++i)
	{
		if (!Console_ContainsNoCase(ppszNames[i], s_szInput) || S30ConCommand_FindCommandBase(ppszNames[i]))
			continue;
		std::string text = ppszNames[i];
		if (ppszHelp[i] && ppszHelp[i][0])
			Console_AppendEncased(text, ppszHelp[i], " - \"", "\"");
		s_suggest.push_back({ text, 0, false });
	}
	std::sort(s_suggest.begin(), s_suggest.end());
}

static bool Console_RunAutoComplete(void)
{
	if (!s_szInput[0] || strchr(s_szInput, ';'))
	{
		if (s_bAutoCompleteActive)
			Console_ResetAutoComplete();
		return false;
	}
	// Engine command completion callbacks are not wired on S30; only names complete.
	if (strchr(s_szInput, ' '))
	{
		if (s_bCanAutoComplete)
			Console_ResetAutoComplete();
		return false;
	}
	if (s_bCanAutoComplete)
		Console_CreateSuggestions();
	if (s_suggest.empty())
		return false;
	s_bAutoCompleteActive = true;
	return true;
}

static std::string Console_InputFromSuggestion(const Suggest_t& suggest)
{
	if (suggest.bCompletion)
		return suggest.text + ' ';
	return suggest.text.substr(0, suggest.text.find(' ')) + ' ';
}

static void Console_DrawAutoCompletePanel(void)
{
	const ImGuiWindowFlags nFlags = ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings
		| ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_AlwaysVerticalScrollbar | ImGuiWindowFlags_AlwaysHorizontalScrollbar;
	ImGui::Begin("##Console_DrawAutoCompletePanel_Suggest", nullptr, nFlags);
	ImGui::PushItemFlag(ImGuiItemFlags_NoTabStop, true);
	ImGuiWindow* const pWindow = ImGui::GetCurrentWindow();
	if (s_pMainWindow)
		ImGui::BringWindowToDisplayBehind(pWindow, s_pMainWindow);

	const ImGuiStyle& style = ImGui::GetStyle();
	const ImVec2 start = ImGui::GetCursorScreenPos();
	ImGui::SetCursorScreenPos(ImVec2(start.x, start.y + style.FramePadding.y));

	for (size_t i = 0; i < s_suggest.size(); ++i)
	{
		const Suggest_t& suggest = s_suggest[i];
		const bool bActive = s_nSuggestPos == static_cast<int>(i);
		ImGui::PushID(static_cast<int>(i));
		if (ImGui::Selectable(suggest.text.c_str(), bActive))
		{
			const std::string input = Console_InputFromSuggestion(suggest);
			strncpy_s(s_szInput, input.c_str(), _TRUNCATE);
			s_bCanAutoComplete = true;
			InterlockedExchange(&s_bReclaimFocus, 1);
			Console_BuildSummary(input.c_str(), input.size());
		}
		if (ImGui::IsItemHovered() && suggest.nFlags)
			ImGui::SetTooltip("flags 0x%X", suggest.nFlags);
		ImGui::PopID();

		if (s_bAutoCompletePosMoved)
		{
			if (bActive)
			{
				ImRect rect = ImGui::GetCurrentContext()->LastItemData.Rect;
				rect.Min.x = pWindow->InnerRect.Min.x;
				rect.Max.x = pWindow->InnerRect.Max.x;
				rect.Min.y -= 2.0f;
				rect.Max.y -= 1.0f;
				ImGui::ScrollToRect(pWindow, rect);
				s_bAutoCompletePosMoved = false;
			}
			else if (s_nSuggestPos == -1)
			{
				ImGui::SetScrollX(0.0f);
				ImGui::SetScrollY(0.0f);
				s_bAutoCompletePosMoved = false;
			}
		}
	}
	const float flContent = (ImGui::GetCursorScreenPos().y - start.y) + style.WindowPadding.y + style.ScrollbarSize;
	s_autoCompleteRect.y = ImMin(flContent, s_flSuggestPanelHeight);
	ImGui::PopItemFlag();
	ImGui::End();
}

//-----------------------------------------------------------------------------
// Console: input
//-----------------------------------------------------------------------------
static void Console_ProcessCommand(const char* pszInput)
{
	std::string command(pszInput);
	while (!command.empty() && command.back() == ' ')
		command.pop_back();
	if (command.empty())
		return;
	const char* pszVerb = command.c_str();
	if (pszVerb[0] == '/')
		++pszVerb;
	if (!_stricmp(pszVerb, "clear") || !_stricmp(pszVerb, "con_clearlines"))
		S30Console_ClearLines();
	else
		S30Console_Submit(command.c_str());
	s_nHistoryPos = -1;
	Console_AddHistory(command.c_str());
	s_logger.ShouldScrollToStart(true);
	s_logger.ShouldScrollToBottom(true);
}

static void Console_HandleCommand(void)
{
	if (s_szInput[0])
	{
		Console_ProcessCommand(s_szInput);
		Console_ResetAutoComplete();
		s_bInputModified = true;
	}
	Console_BuildSummary("", 0);
	InterlockedExchange(&s_bReclaimFocus, 1);
}

static void Console_HandleSuggest(void)
{
	if (s_suggest.empty())
		return;
	const int nIndex = s_nSuggestPos < 0 ? 0 : s_nSuggestPos;
	s_selectedSuggestion = Console_InputFromSuggestion(s_suggest[static_cast<size_t>(nIndex)]);
	Console_BuildSummary(s_selectedSuggestion.c_str(), s_selectedSuggestion.size());
	s_bInputModified = true;
	InterlockedExchange(&s_bReclaimFocus, 1);
}

static int Console_InputCallback(ImGuiInputTextCallbackData* pData)
{
	switch (pData->EventFlag)
	{
	case ImGuiInputTextFlags_CallbackHistory:
	{
		if (s_bAutoCompleteActive)
		{
			if (pData->EventKey == ImGuiKey_UpArrow && s_nSuggestPos > -1)
			{
				--s_nSuggestPos;
				s_bAutoCompletePosMoved = true;
			}
			else if (pData->EventKey == ImGuiKey_DownArrow && s_nSuggestPos < static_cast<int>(s_suggest.size()) - 1)
			{
				++s_nSuggestPos;
				s_bAutoCompletePosMoved = true;
			}
		}
		else
		{
			const int nPrev = s_nHistoryPos;
			if (pData->EventKey == ImGuiKey_UpArrow)
			{
				if (s_nHistoryPos == -1)
					s_nHistoryPos = static_cast<int>(s_history.size()) - 1;
				else if (s_nHistoryPos > 0)
					--s_nHistoryPos;
			}
			else if (pData->EventKey == ImGuiKey_DownArrow && s_nHistoryPos != -1)
			{
				if (++s_nHistoryPos >= static_cast<int>(s_history.size()))
					s_nHistoryPos = -1;
			}
			if (nPrev != s_nHistoryPos)
			{
				std::string text = s_nHistoryPos >= 0 ? s_history[static_cast<size_t>(s_nHistoryPos)] : "";
				if (!text.empty() && text.find(' ') == std::string::npos)
					text.append(" ");
				pData->DeleteChars(0, pData->BufTextLen);
				pData->InsertChars(0, text.c_str());
			}
		}
		Console_BuildSummary(pData->Buf, static_cast<size_t>(pData->BufTextLen));
		break;
	}
	case ImGuiInputTextFlags_CallbackAlways:
		if (s_bInputModified)
		{
			pData->DeleteChars(0, pData->BufTextLen);
			if (!s_selectedSuggestion.empty())
			{
				pData->InsertChars(0, s_selectedSuggestion.c_str());
				s_selectedSuggestion.clear();
				s_bCanAutoComplete = true;
				InterlockedExchange(&s_bReclaimFocus, 1);
			}
			s_bInputModified = false;
		}
		break;
	case ImGuiInputTextFlags_CallbackCharFilter:
	{
		const ImWchar c = pData->EventChar;
		if ((c == '~' && !pData->BufTextLen) || c == '`')
		{
			pData->EventChar = 0;
			return 1;
		}
		return 0;
	}
	case ImGuiInputTextFlags_CallbackEdit:
		while (pData->Buf[0] == '~' || pData->Buf[0] == ' ')
			pData->DeleteChars(0, 1);
		if (pData->BufTextLen)
			s_bCanAutoComplete = true;
		else
			Console_ResetAutoComplete();
		Console_BuildSummary(pData->Buf, static_cast<size_t>(pData->BufTextLen));
		break;
	default:
		break;
	}
	return 0;
}

//-----------------------------------------------------------------------------
// Console: log
//-----------------------------------------------------------------------------
// The ring keeps 2000 lines; one more for the logger's trailing empty line.
static const int s_nLoggerMaxLines = 2001;

static void Console_FeedLine(const char* pszLine, unsigned int nColor, void*)
{
	char szLine[520];
	snprintf(szLine, sizeof(szLine), "%s\n", pszLine);
	s_logger.InsertText(szLine, nColor);
}

static void Console_ClearLogger(void)
{
	s_logger.RemoveLine(0, s_logger.GetTotalLines() - 1);
}

// con_removeline: start and end packed as start << 32 | end; -1 is no request.
static volatile LONG64 s_nRemoveRequest = -1;

static void Console_RemoveLines(int nStart, int nEnd)
{
	const int nLines = s_logger.GetTotalLines();
	if (nLines <= 1)
		return;
	nStart = ImClamp(nStart, 0, nLines - 1);
	nEnd = ImClamp(nEnd, 0, nLines - 1);
	if (nStart >= nEnd)
		return;
	s_logger.RemoveLine(nStart, nEnd);
}

static void Console_SyncLogger(void)
{
	unsigned int nClears = 0;
	S30Console_VisitLinesSince(~0ull, [](const char*, unsigned int, void*) {}, nullptr, &nClears);
	if (nClears != s_nLoggerClears)
	{
		Console_ClearLogger();
		s_nLoggerClears = nClears;
	}
	s_nLoggerFed = S30Console_VisitLinesSince(s_nLoggerFed, Console_FeedLine, nullptr, nullptr);

	int nRemoved = 0;
	while (s_logger.GetTotalLines() > s_nLoggerMaxLines)
	{
		s_logger.RemoveLine(0);
		++nRemoved;
	}
	if (nRemoved)
	{
		s_nScrollBack += nRemoved;
		s_logger.MoveSelection(nRemoved, false);
		s_logger.MoveCursor(nRemoved, false);
	}
}

static void Console_DrawHotkeyRow(const char* pszLabel, S30UiBind_t eBind)
{
	ImGui::TextEx(pszLabel, nullptr, ImGuiTextFlags_NoWidthForLargeClippedText);
	ImGui::SameLine();
	for (int nSlot = 0; nSlot < 2; ++nSlot)
	{
		ImGui::PushID(eBind * 2 + nSlot);
		int nKey = S30Ui_GetBind(eBind, nSlot);
		if (ImGui::Hotkey("##hotkey", &nKey, ImVec2(80, 80)))
			S30Ui_SetBind(eBind, nSlot, nKey);
		ImGui::PopID();
		if (!nSlot)
			ImGui::SameLine();
	}
}

static void Console_DrawOptionsPanel(void)
{
	ImGui::Checkbox("Auto-scroll##Console_DrawOptionsPanel", &s_logger.m_bAutoScroll);
	ImGui::SameLine();
	ImGui::Spacing();
	ImGui::SameLine();
	if (ImGui::SmallButton("Clear Text##Console_DrawOptionsPanel"))
		S30Console_ClearLines();
	ImGui::SameLine();
	ImGui::Spacing();
	ImGui::SameLine();
	if (ImGui::SmallButton("Copy Text##Console_DrawOptionsPanel"))
		s_logger.Copy(true);
	Console_DrawHotkeyRow("Console HotKey:", S30_BIND_CONSOLE);
	Console_DrawHotkeyRow("Browser HotKey:", S30_BIND_BROWSER);
	Console_DrawHotkeyRow("Local HotKey:", S30_BIND_LOCAL);
	Console_DrawHotkeyRow("DevMenu HotKey:", S30_BIND_DEVMENU);
	ImGui::EndPopup();
}

static void Console_DrawPanel(void)
{
	const ImGuiStyle& style = ImGui::GetStyle();
	const bool bLegacy = S30Ui_Style() == ImGuiStyle_t::LEGACY;

	if (ImGui::BeginPopup("Options##Console_DrawSurface"))
		Console_DrawOptionsPanel();
	if (ImGui::Button("Options##Console_DrawSurface"))
		ImGui::OpenPopup("Options##Console_DrawSurface");
	ImGui::SameLine();
	const float flWidthReserve = style.ItemSpacing.y + ImGui::GetWindowWidth();
	s_logger.GetFilter().Draw("Filter (inc,-exc)", flWidthReserve - 350);
	ImGui::Separator();

	Console_SyncLogger();

	float flFooter = ImGui::GetFrameHeight() * 2;
	ImGuiChildFlags nChildFlags = ImGuiChildFlags_None;
	int nStyleVars = 0;
	if (bLegacy)
	{
		nChildFlags |= ImGuiChildFlags_Borders;
		ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(1.0f, 1.0f)); ++nStyleVars;
		flFooter += style.ItemSpacing.y;
	}
	// The horizontal scrollbar takes its own row so it never covers the last line.
	const ImGuiWindowFlags nLogFlags = ImGuiWindowFlags_NoMove | ImGuiWindowFlags_HorizontalScrollbar | ImGuiWindowFlags_NoNavInputs;
	const float flAlpha = ImMax(s_flFadeAlpha, 0.01f);
	ImGui::PushStyleVar(ImGuiStyleVar_Alpha, flAlpha); ++nStyleVars;
	// Lines trimmed off the top would otherwise slide the view while reading back.
	if (s_nScrollBack > 0 && !s_logger.IsScrolledToBottom())
		ImGui::SetNextWindowScroll(ImVec2(-1.0f, ImMax(0.0f, s_flLogScrollY - s_nScrollBack * ImGui::GetTextLineHeightWithSpacing())));
	s_nScrollBack = 0;
	if (ImGui::BeginChild("LoggingRegion", ImVec2(0, -flFooter), nChildFlags, nLogFlags))
	{
		s_logger.Render(flAlpha);
		s_flLogScrollY = ImGui::GetScrollY();
	}
	ImGui::EndChild();
	if (nStyleVars)
		ImGui::PopStyleVar(nStyleVars);
	if (bLegacy)
		ImGui::Separator();
	ImGui::Text("%s", s_szSummary);

	const ImGuiInputTextFlags nInputFlags = ImGuiInputTextFlags_EnterReturnsTrue | ImGuiInputTextFlags_CallbackCompletion
		| ImGuiInputTextFlags_CallbackHistory | ImGuiInputTextFlags_CallbackAlways | ImGuiInputTextFlags_CallbackCharFilter
		| ImGuiInputTextFlags_CallbackEdit | ImGuiInputTextFlags_AutoCaretEnd;
	ImGui::PushItemWidth(flWidthReserve - 80);
	if (ImGui::InputText("##Console_DrawSurface_Input", s_szInput, IM_ARRAYSIZE(s_szInput), nInputFlags, Console_InputCallback))
	{
		if (s_nSuggestPos > -1)
			Console_HandleSuggest();
		else
			Console_HandleCommand();
	}
	if (ImGui::IsKeyPressed(ImGuiKey_Tab))
		Console_HandleSuggest();
	ImGui::SetItemDefaultFocus();
	if (InterlockedExchange(&s_bReclaimFocus, 0))
		ImGui::SetKeyboardFocusHere(-1);

	if (!s_suggest.empty())
	{
		s_autoCompletePos = ImGui::GetItemRectMin();
		s_autoCompletePos.y += ImGui::GetItemRectSize().y;
		s_autoCompleteRect.x = ImGui::GetItemRectSize().x;
	}
	ImGui::PopItemWidth();
	ImGui::SameLine();
	if (ImGui::Button("Submit##Console_DrawSurface"))
		Console_HandleCommand();
}

//-----------------------------------------------------------------------------
// Top bar and main window
//-----------------------------------------------------------------------------
static void Panels_DrawTopBar(void)
{
	const ImGuiViewport* const pViewport = ImGui::GetMainViewport();
	ImGui::SetNextWindowPos(pViewport->WorkPos);
	ImGui::SetNextWindowSize(ImVec2(pViewport->WorkSize.x, 10));
	ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 0.0f);
	ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(5.0f, 5.0f));
	if (ImGui::BeginMainMenuBar())
	{
		S30DevMenu_DrawTopBarItems();
		if (ImGui::BeginMenu("Status"))
		{
			const S30Image_t* const pImage = S30Image_Get();
			ImGui::Text("Host build: %s", pImage ? pImage->pszBuild : "(unknown)");
			ImGui::Text("Frames presented: %lld", S30Overlay_PresentCount());
			ImGui::Text("Platform: %s", S30Platform_IsOffline() ? "offline" : "online (EA app)");
			ImGui::Text("Network guard: %ld outbound attempts refused", S30NetGuard_BlockedCount());
			ImGui::Text("ImGui %s, %.0f fps (overlay)", IMGUI_VERSION, ImGui::GetIO().Framerate);
			ImGui::Separator();
			ImGui::TextDisabled("Full log: platform/logs/client_s30/");
			ImGui::EndMenu();
		}
		ImGui::EndMainMenuBar();
	}
	ImGui::PopStyleVar(2);
}

static void Panels_DrawMain(void)
{
	ImVec2 minRect;
	int nStyleVars = 0;
	if (S30Ui_Style() == ImGuiStyle_t::MODERN)
	{
		ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(8.0f, 10.0f)); ++nStyleVars;
		minRect = ImVec2(621.0f, 532.0f);
	}
	else
	{
		minRect = S30Ui_Style() == ImGuiStyle_t::LEGACY ? ImVec2(619.0f, 530.0f) : ImVec2(618.0f, 524.0f);
		ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(6.0f, 6.0f)); ++nStyleVars;
	}
	ImGui::PushStyleVar(ImGuiStyleVar_WindowMinSize, minRect); ++nStyleVars;
	s_flFadeAlpha = ImClamp(s_flFadeAlpha + 5.0f * ImGui::GetIO().DeltaTime, 0.0f, 1.0f);
	ImGui::PushStyleVar(ImGuiStyleVar_Alpha, s_flFadeAlpha); ++nStyleVars;

	bool bOpen = true;
	ImGui::SetNextWindowSize(ImVec2(1200, 524), ImGuiCond_FirstUseEver);
	ImGui::SetNextWindowPos(ImVec2(50, 50), ImGuiCond_FirstUseEver);
	const bool bDrawn = ImGui::Begin("Console", &bOpen);
	if (bDrawn)
	{
		s_pMainWindow = ImGui::GetCurrentWindow();
		const LONG nSelect = InterlockedExchange(&s_nSelectTab, -1);
		if (ImGui::BeginTabBar("##SdkOverlayTabs"))
		{
			if (ImGui::BeginTabItem("Console##SdkOverlay", nullptr, nSelect == S30_TAB_CONSOLE ? ImGuiTabItemFlags_SetSelected : 0))
			{
				s_eCurrentTab = S30_TAB_CONSOLE;
				Console_DrawPanel();
				ImGui::EndTabItem();
			}
			if (ImGui::BeginTabItem("Server Browser##SdkOverlay", nullptr, nSelect == S30_TAB_BROWSER ? ImGuiTabItemFlags_SetSelected : 0))
			{
				s_eCurrentTab = S30_TAB_BROWSER;
				ImGui::PushID("tab_browser");
				S30Browser_DrawPanel();
				ImGui::PopID();
				ImGui::EndTabItem();
			}
			if (ImGui::BeginTabItem("Manage Local##SdkOverlay", nullptr, nSelect == S30_TAB_MANAGE_LOCAL ? ImGuiTabItemFlags_SetSelected : 0))
			{
				s_eCurrentTab = S30_TAB_MANAGE_LOCAL;
				ImGui::PushID("tab_local");
				S30HostCtl_DrawPanel();
				ImGui::PopID();
				ImGui::EndTabItem();
			}
			ImGui::EndTabBar();
		}
	}
	ImGui::End();
	ImGui::PopStyleVar(nStyleVars);

	if (!bOpen)
	{
		s_flFadeAlpha = 0.0f;
		InterlockedExchange(&s_bMainOpen, 0);
		Panels_SyncVisible();
		return;
	}
	if (bDrawn && s_eCurrentTab == S30_TAB_CONSOLE && Console_RunAutoComplete())
	{
		if (S30Ui_Style() == ImGuiStyle_t::MODERN)
			s_autoCompletePos.y += ImGui::GetStyle().WindowPadding.y + 1.5f;
		ImGui::SetNextWindowPos(s_autoCompletePos);
		ImGui::SetNextWindowSize(s_autoCompleteRect);
		ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 1.0f);
		ImGui::PushStyleVar(ImGuiStyleVar_Alpha, s_flFadeAlpha);
		Console_DrawAutoCompletePanel();
		ImGui::PopStyleVar(2);
	}
}

void S30Panels_Draw(void)
{
	const LONG nHistoryRequest = InterlockedExchange(&s_nHistoryRequest, 0);
	if (nHistoryRequest & HISTORY_PRINT)
		for (size_t i = 0; i < s_history.size(); ++i)
			S30Log("%3zu: %s\n", i, s_history[i].c_str());
	if (nHistoryRequest & HISTORY_CLEAR)
	{
		s_history.clear();
		Console_BuildSummary("", 0);
	}

	const LONG64 nRemove = InterlockedExchange64(&s_nRemoveRequest, -1);
	if (nRemove >= 0)
		Console_RemoveLines(static_cast<int>(nRemove >> 32), static_cast<int>(nRemove & 0x7FFFFFFF));

	S30MovementLab_RunFrame();
	Panels_DrawTopBar();
	if (s_bMainOpen)
		Panels_DrawMain();
	else
		s_flFadeAlpha = 0.0f;
	if (s_bDevMenuOpen)
	{
		bool bOpen = true;
		S30DevMenu_Draw(&bOpen);
		if (!bOpen)
		{
			InterlockedExchange(&s_bDevMenuOpen, 0);
			Panels_SyncVisible();
		}
	}
}

//-----------------------------------------------------------------------------
// Commands
//-----------------------------------------------------------------------------
static void Cmd_ConHistory(int, const char* const*)
{
	InterlockedOr(&s_nHistoryRequest, HISTORY_PRINT);
}

static void Cmd_ConClearHistory(int, const char* const*)
{
	InterlockedOr(&s_nHistoryRequest, HISTORY_CLEAR);
}

static void Cmd_ConClearLines(int, const char* const*)
{
	S30Console_ClearLines();
}

static void Cmd_ConRemoveLine(int nArgs, const char* const* ppszArgs)
{
	if (nArgs < 3)
	{
		S30Log("Usage 'con_removeline': start(int) end(int)\n");
		return;
	}
	const LONG64 nStart = ImClamp(atoi(ppszArgs[1]), 0, 0x7FFFFFFF);
	const LONG64 nEnd = ImClamp(atoi(ppszArgs[2]), 0, 0x7FFFFFFF);
	InterlockedExchange64(&s_nRemoveRequest, (nStart << 32) | nEnd);
}

static void Cmd_ToggleConsole(int, const char* const*)
{
	S30Panels_ToggleTab(S30_TAB_CONSOLE);
}

static void Engine_ToggleConsole(const unsigned char*)
{
	S30Panels_ToggleTab(S30_TAB_CONSOLE);
}

void S30Panels_RegisterCommands(void)
{
	S30Commands_Register("con_history", "Shows the developer console submission history", Cmd_ConHistory);
	S30Commands_Register("con_clearhistory", "Clears all submissions from the developer console history", Cmd_ConClearHistory);
	S30Commands_Register("con_clearlines", "Clears all lines from the developer console", Cmd_ConClearLines);
	S30Commands_Register("con_removeline", "Removes a range of lines from the developer console", Cmd_ConRemoveLine);
	S30Commands_Register("toggleconsole", "Show/hide the developer console.", Cmd_ToggleConsole);
	S30DevMenu_RegisterCommands();
}

void S30Panels_OnEngineCommandsReady(void)
{
	S30ConCommand_ReplaceCallback("toggleconsole", Engine_ToggleConsole);
	S30MovementLab_OnEngineCommandsReady();
}
