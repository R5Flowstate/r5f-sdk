//=============================================================================//
//
// Purpose: server browser panel of the S30 SDK overlay.
//
// Listings come from the master server on a worker thread; the panel draws a
// snapshot under a lock. Every listing field is server-authored: it is drawn
// as text only and never reaches a command line.
//
//=============================================================================//
#include <windows.h>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>
#include <algorithm>
#include "thirdparty/imgui/imgui.h"
#include "thirdparty/imgui/imgui_internal.h"
#include "bridge_handshake.h"
#include "browser.h"
#include "identity.h"
#include "overlay.h"
#include "s30_log.h"
#include "sdk_commands.h"
#include "spire.h"
#include "ui_config.h"

static const ULONGLONG kAutoRefreshMs = 30000;

static SRWLOCK s_lock = SRWLOCK_INIT;
static std::vector<S30Server_t> s_servers;
static std::string s_listMessage;
static S30Server_t s_claimed;
static bool s_bHaveClaimed = false;
static std::string s_claimMessage;
static volatile LONG s_bRefreshing = 0;
static volatile LONG s_bClaiming = 0;
static ULONGLONG s_nLastRefreshMs = 0;

static ImGuiTextFilter s_filter;
static bool s_bHideEmpty = false;
static bool s_bHideFull = false;
static bool s_bHideLocked = false;
static bool s_bHideIncompatible = false;
static bool s_bAutoRefresh = true;

static char s_szDirect[128] = "127.0.0.1:37015";
static char s_szDirectPassword[128] = {};
static char s_szPromptPassword[128] = {};
static char s_szPromptTarget[96] = {};
static char s_szPromptName[128] = {};
static bool s_bOpenPasswordPrompt = false;
static char s_szClaimToken[128] = {};
static bool s_bClaimFocus = true;
static bool s_bClaimMessageOk = false;

static void Browser_SetClaimMessage(const char* pszMessage, bool bOk)
{
	AcquireSRWLockExclusive(&s_lock);
	s_claimMessage = pszMessage;
	s_bClaimMessageOk = bOk;
	ReleaseSRWLockExclusive(&s_lock);
}

static DWORD WINAPI Browser_RefreshWorker(LPVOID)
{
	std::vector<S30Server_t> servers;
	std::string message;
	const bool bOk = S30Spire_GetServerList(servers, message);
	AcquireSRWLockExclusive(&s_lock);
	if (bOk)
	{
		s_servers.swap(servers);
		s_listMessage.clear();
	}
	else
		s_listMessage = message;
	ReleaseSRWLockExclusive(&s_lock);
	if (!bOk)
		S30Log("[BROWSER] server list: %s\n", message.c_str());
	InterlockedExchange(&s_bRefreshing, 0);
	return 0;
}

void S30Browser_Refresh(void)
{
	if (InterlockedCompareExchange(&s_bRefreshing, 1, 0) != 0)
		return;
	s_nLastRefreshMs = GetTickCount64();
	const HANDLE hThread = CreateThread(NULL, 0, Browser_RefreshWorker, nullptr, 0, NULL);
	if (hThread)
		CloseHandle(hThread);
	else
		InterlockedExchange(&s_bRefreshing, 0);
}

static DWORD WINAPI Browser_ClaimWorker(LPVOID pParam)
{
	std::string* const pToken = static_cast<std::string*>(pParam);
	S30Server_t server;
	std::string message;
	const bool bOk = S30Spire_ClaimServer(*pToken, server, message);
	delete pToken;
	AcquireSRWLockExclusive(&s_lock);
	s_bHaveClaimed = bOk;
	s_bClaimMessageOk = false;
	if (bOk)
	{
		s_claimed = server;
		s_claimMessage.clear();
	}
	else
		s_claimMessage = message.empty() ? "Unknown error." : "Error: " + message;
	ReleaseSRWLockExclusive(&s_lock);
	InterlockedExchange(&s_bClaiming, 0);
	return 0;
}

static bool Browser_TokenCharsOk(const char* psz)
{
	if (!psz[0])
		return false;
	for (const char* p = psz; *p; ++p)
	{
		const char c = *p;
		if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-'))
			return false;
	}
	return true;
}

static void Browser_Join(const S30Server_t& server, const char* pszPassword)
{
	char szTarget[96];
	snprintf(szTarget, sizeof(szTarget), "%s:%d", server.address.c_str(), server.port);
	S30Log("[BROWSER] joining '%s' at %s\n", server.name.c_str(), szTarget);
	S30Bridge_ConnectWithPassword(szTarget, pszPassword);
}

static void Browser_RequestJoin(const S30Server_t& server)
{
	if (server.hasPassword)
	{
		snprintf(s_szPromptTarget, sizeof(s_szPromptTarget), "%s:%d", server.address.c_str(), server.port);
		strncpy_s(s_szPromptName, server.name.c_str(), _TRUNCATE);
		s_szPromptPassword[0] = '\0';
		s_bOpenPasswordPrompt = true;
		return;
	}
	Browser_Join(server, nullptr);
}

// A server that requires mods kicks a client without them, and S30 loads none yet.
static bool Browser_IsJoinable(const S30Server_t& server)
{
	return server.requiredMods.empty();
}

static bool Browser_Matches(const S30Server_t& server)
{
	if (!s_filter.PassFilter(server.name.c_str()) && !s_filter.PassFilter(server.map.c_str())
		&& !s_filter.PassFilter(server.playlist.c_str()) && !s_filter.PassFilter(server.region.c_str()))
		return false;
	if (s_bHideLocked && server.hasPassword)
		return false;
	if (s_bHideEmpty && server.numPlayers <= 0)
		return false;
	if (s_bHideFull && server.maxPlayers > 0 && server.numPlayers >= server.maxPlayers)
		return false;
	if (s_bHideIncompatible && !Browser_IsJoinable(server))
		return false;
	return true;
}

static void Browser_DrawIdentity(void)
{
	switch (S30Identity_State())
	{
	case S30_IDENTITY_NOT_REQUIRED:
		ImGui::TextColored(ImVec4(0.95f, 0.75f, 0.20f, 1.0f), "Offline launch: only local servers can be joined.");
		break;
	case S30_IDENTITY_READY:
		ImGui::TextColored(ImVec4(0.35f, 0.85f, 0.40f, 1.0f), "Signed in as %s", S30Identity_Persona());
		break;
	case S30_IDENTITY_SLOW:
		ImGui::TextColored(ImVec4(0.95f, 0.75f, 0.20f, 1.0f), "Signing in to the EA app is taking longer than usual...");
		break;
	default:
		ImGui::TextDisabled("Signing in to the EA app...");
		break;
	}
	if (S30Bridge_IsJoinPending())
	{
		ImGui::SameLine();
		ImGui::TextDisabled("  joining...");
	}
	char szError[256];
	S30Bridge_LastError(szError, sizeof(szError));
	if (szError[0])
		ImGui::TextColored(ImVec4(1.0f, 0.40f, 0.40f, 1.0f), "%s", szError);
}

// Locked rows have a padlock in the first column (drawn, no texture).
static void Browser_DrawLock(void)
{
	const ImVec2 pos = ImGui::GetCursorScreenPos();
	const float flSize = ImGui::GetTextLineHeight();
	ImDrawList* const pDraw = ImGui::GetWindowDrawList();
	const ImU32 nColor = ImGui::GetColorU32(ImVec4(1.00f, 0.85f, 0.00f, 1.00f));
	const float flW = flSize * 0.70f;
	const float x0 = pos.x + (flSize - flW) * 0.5f;
	const float yBody = pos.y + flSize * 0.45f;
	pDraw->AddRectFilled(ImVec2(x0, yBody), ImVec2(x0 + flW, pos.y + flSize * 0.95f), nColor, 1.5f);
	pDraw->PathArcTo(ImVec2(x0 + flW * 0.5f, yBody), flW * 0.32f, IM_PI, 2.0f * IM_PI, 8);
	pDraw->PathStroke(nColor, 0, 1.5f);
	ImGui::Dummy(ImVec2(flSize, flSize));
}

static void Browser_DrawServerTooltip(const S30Server_t& server)
{
	if (!ImGui::BeginItemTooltip())
		return;
	ImGui::TextUnformatted(server.name.c_str());
	if (!server.description.empty())
		ImGui::TextDisabled("%s", server.description.c_str());
	ImGui::Separator();
	ImGui::Text("Address  : %s:%d", server.address.c_str(), server.port);
	ImGui::Text("Region   : %s", server.region.empty() ? "unknown" : server.region.c_str());
	ImGui::Text("Map      : %s", server.map.c_str());
	ImGui::Text("Playlist : %s", server.playlist.c_str());
	ImGui::Text("Players  : %d/%d", server.numPlayers, server.maxPlayers);
	if (server.tickRate > 0 && server.tickRate <= 1000)
		ImGui::Text("Tickrate : %d Hz", server.tickRate);
	ImGui::Text("Checksum : %08X", server.checksum);
	if (!server.modsProfile.empty())
		ImGui::Text("Profile  : %s", server.modsProfile.c_str());
	if (!server.requiredMods.empty())
	{
		ImGui::Separator();
		ImGui::TextUnformatted("Required mods:");
		for (const std::string& mod : server.requiredMods)
			ImGui::BulletText("%s", mod.c_str());
		ImGui::Separator();
		ImGui::TextColored(ImVec4(1.00f, 0.35f, 0.35f, 1.00f), "Mods are not supported on this client yet.");
	}
	ImGui::EndTooltip();
}

static void Browser_DrawPasswordPrompt(void)
{
	const char* const pszPopup = "Enter Password##ServerBrowser_PasswordPrompt";
	if (s_bOpenPasswordPrompt)
	{
		ImGui::OpenPopup(pszPopup);
		s_bOpenPasswordPrompt = false;
	}
	if (!ImGui::BeginPopupModal(pszPopup, nullptr, ImGuiWindowFlags_AlwaysAutoResize))
		return;
	ImGui::Text("'%s' requires a password.", s_szPromptName);
	ImGui::Spacing();
	if (ImGui::IsWindowAppearing())
		ImGui::SetKeyboardFocusHere();
	const bool bSubmit = ImGui::InputText("Password##ServerBrowser_PasswordPrompt", s_szPromptPassword, sizeof(s_szPromptPassword),
		ImGuiInputTextFlags_Password | ImGuiInputTextFlags_EnterReturnsTrue);
	ImGui::Spacing();
	if (ImGui::Button("Connect", ImVec2(120, 0)) || bSubmit)
	{
		S30Bridge_ConnectWithPassword(s_szPromptTarget, s_szPromptPassword);
		SecureZeroMemory(s_szPromptPassword, sizeof(s_szPromptPassword));
		ImGui::CloseCurrentPopup();
	}
	ImGui::SameLine();
	if (ImGui::Button("Cancel", ImVec2(120, 0)))
	{
		SecureZeroMemory(s_szPromptPassword, sizeof(s_szPromptPassword));
		ImGui::CloseCurrentPopup();
	}
	ImGui::EndPopup();
}

static void Browser_StartClaim(void)
{
	AcquireSRWLockExclusive(&s_lock);
	s_bHaveClaimed = false;
	s_claimMessage.clear();
	ReleaseSRWLockExclusive(&s_lock);
	if (!s_szClaimToken[0])
	{
		Browser_SetClaimMessage("Token is required.", false);
		return;
	}
	if (!Browser_TokenCharsOk(s_szClaimToken))
	{
		Browser_SetClaimMessage("Error: that is not a server token.", false);
		return;
	}
	if (InterlockedCompareExchange(&s_bClaiming, 1, 0) != 0)
		return;
	std::string* const pToken = new std::string(s_szClaimToken);
	const HANDLE hThread = CreateThread(NULL, 0, Browser_ClaimWorker, pToken, 0, NULL);
	if (hThread)
		CloseHandle(hThread);
	else
	{
		delete pToken;
		InterlockedExchange(&s_bClaiming, 0);
	}
}

// Private servers are found by the token their host shared, then joined.
static void Browser_DrawClaim(void)
{
	bool bStillOpen = true;
	ImGui::SetNextWindowSize(ImVec2(408.0f, 0.0f), ImGuiCond_Always);
	if (!ImGui::BeginPopupModal("Private Server##ServerBrowser_HiddenServersModal", &bStillOpen, ImGuiWindowFlags_NoResize))
	{
		if (!bStillOpen)
			s_bClaimFocus = true;
		return;
	}
	Browser_DrawLock();
	ImGui::SameLine();
	ImGui::Text("Enter token to connect");

	const float flWidth = ImGui::GetContentRegionAvail().x;
	ImGui::PushItemWidth(flWidth);
	const bool bEnter = ImGui::InputTextWithHint("##ServerBrowser_HiddenServersModal_TokenInput", "Token (required)",
		s_szClaimToken, sizeof(s_szClaimToken), ImGuiInputTextFlags_EnterReturnsTrue);
	ImGui::PopItemWidth();
	if (s_bClaimFocus)
	{
		ImGui::SetKeyboardFocusHere(-1);
		s_bClaimFocus = false;
	}
	ImGui::Dummy(ImVec2(flWidth, 19.0f));

	const bool bClaiming = s_bClaiming != 0;
	AcquireSRWLockExclusive(&s_lock);
	const bool bFound = s_bHaveClaimed;
	const S30Server_t claimed = s_claimed;
	if (bFound)
		s_bHaveClaimed = false;
	const std::string message = s_claimMessage;
	const bool bMessageOk = s_bClaimMessageOk;
	ReleaseSRWLockExclusive(&s_lock);

	if (bFound)
	{
		if (!Browser_IsJoinable(claimed))
			Browser_SetClaimMessage("Missing required mods: mods are not supported on this client yet.", false);
		else
		{
			char szFound[256];
			snprintf(szFound, sizeof(szFound), "Found server: %s", claimed.name.c_str());
			Browser_SetClaimMessage(szFound, true);
			Browser_RequestJoin(claimed);
			ImGui::CloseCurrentPopup();
		}
	}

	if (bClaiming)
		ImGui::TextDisabled("Looking up...");
	else
		ImGui::TextColored(bMessageOk ? ImVec4(0.00f, 1.00f, 0.00f, 1.00f) : ImVec4(1.00f, 0.00f, 0.00f, 1.00f), "%s", message.c_str());
	ImGui::Separator();

	ImGui::BeginDisabled(bClaiming);
	if (ImGui::Button("Connect##ServerBrowser_HiddenServersModal", ImVec2(flWidth, 24)) || (bEnter && !bClaiming))
	{
		s_bClaimFocus = true;
		Browser_StartClaim();
	}
	ImGui::EndDisabled();
	if (ImGui::Button("Close##ServerBrowser_HiddenServersModal", ImVec2(flWidth, 24)))
	{
		Browser_SetClaimMessage("", false);
		s_bClaimFocus = true;
		ImGui::CloseCurrentPopup();
	}
	ImGui::EndPopup();
}

enum BrowserColumn_t
{
	BROWSER_COLUMN_LOCK = 0,
	BROWSER_COLUMN_NAME,
	BROWSER_COLUMN_REGION,
	BROWSER_COLUMN_MAP,
	BROWSER_COLUMN_PLAYLIST,
	BROWSER_COLUMN_MODS,
	BROWSER_COLUMN_PLAYERS,
	BROWSER_COLUMN_PORT,
	BROWSER_COLUMN_CONNECT,
};

static int Browser_CompareColumn(ImGuiID nColumn, const S30Server_t& a, const S30Server_t& b)
{
	switch (nColumn)
	{
	case BROWSER_COLUMN_NAME:     return _stricmp(a.name.c_str(), b.name.c_str());
	case BROWSER_COLUMN_REGION:   return _stricmp(a.region.c_str(), b.region.c_str());
	case BROWSER_COLUMN_MAP:      return _stricmp(a.map.c_str(), b.map.c_str());
	case BROWSER_COLUMN_PLAYLIST: return _stricmp(a.playlist.c_str(), b.playlist.c_str());
	case BROWSER_COLUMN_MODS:     return static_cast<int>(a.requiredMods.size()) - static_cast<int>(b.requiredMods.size());
	case BROWSER_COLUMN_PLAYERS:  return a.numPlayers - b.numPlayers;
	case BROWSER_COLUMN_PORT:     return a.port - b.port;
	default:                      return 0;
	}
}

void S30Browser_DrawPanel(void)
{
	if (S30Spire_IsEnabled() && !s_nLastRefreshMs)
		S30Browser_Refresh();
	if (s_bAutoRefresh && S30Spire_IsEnabled() && GetTickCount64() - s_nLastRefreshMs > kAutoRefreshMs)
		S30Browser_Refresh();

	const bool bRefreshing = s_bRefreshing != 0;
	ImGui::BeginGroup();
	s_filter.Draw("Filter (inc,-exc)##ServerBrowser");
	ImGui::SameLine();
	ImGui::BeginDisabled(bRefreshing || !S30Spire_IsEnabled());
	if (ImGui::Button(bRefreshing ? "Refreshing...##ServerBrowser_DrawBrowserPanel" : "Refresh##ServerBrowser_DrawBrowserPanel"))
		S30Browser_Refresh();
	ImGui::EndDisabled();
	if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
		ImGui::SetTooltip("Matchmaking host: %s", S30Spire_HostName());
	ImGui::SameLine();
	if (ImGui::Checkbox("Auto##ServerBrowser_AutoRefresh", &s_bAutoRefresh) && s_bAutoRefresh && S30Spire_IsEnabled())
		S30Browser_Refresh();
	if (ImGui::IsItemHovered())
		ImGui::SetTooltip("Refresh every %.0f seconds while the browser is open.", kAutoRefreshMs / 1000.0);
	ImGui::EndGroup();

	ImGui::BeginGroup();
	ImGui::Checkbox("Hide locked##ServerBrowser_HideLocked", &s_bHideLocked);
	ImGui::SameLine();
	ImGui::Checkbox("Hide empty##ServerBrowser_HideEmpty", &s_bHideEmpty);
	ImGui::SameLine();
	ImGui::Checkbox("Hide full##ServerBrowser_HideFull", &s_bHideFull);
	ImGui::SameLine();
	ImGui::Checkbox("Hide incompatible##ServerBrowser_HideIncompatible", &s_bHideIncompatible);
	if (ImGui::IsItemHovered())
		ImGui::SetTooltip("Hide servers requiring mods that are not enabled locally.");
	ImGui::EndGroup();

	AcquireSRWLockShared(&s_lock);
	const std::vector<S30Server_t> servers = s_servers;
	const std::string listMessage = s_listMessage;
	ReleaseSRWLockShared(&s_lock);

	Browser_DrawIdentity();
	ImGui::TextColored(ImVec4(1.00f, 0.00f, 0.00f, 1.00f), "%s", listMessage.c_str());
	ImGui::Separator();

	int nStyleVars = 0;
	ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(1.0f, 0.0f)); ++nStyleVars;
	const float flFooter = ImGui::GetStyle().ItemSpacing.y + ImGui::GetFrameHeightWithSpacing() + ImGui::GetTextLineHeightWithSpacing();

	const S30Server_t* pConnect = nullptr;
	int nListedPlayers = 0;
	std::vector<const S30Server_t*> rows;
	const ImGuiTableFlags nTableFlags = ImGuiTableFlags_Resizable | ImGuiTableFlags_Reorderable | ImGuiTableFlags_Hideable
		| ImGuiTableFlags_Sortable | ImGuiTableFlags_SortMulti | ImGuiTableFlags_RowBg | ImGuiTableFlags_ScrollY;
	if (ImGui::BeginTable("##ServerBrowser_DrawBrowserPanel_ServerListTable_v3", 9, nTableFlags, ImVec2(0, -flFooter)))
	{
		ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(S30Ui_Style() == ImGuiStyle_t::MODERN ? 8.0f : 4.0f, 0.0f)); ++nStyleVars;
		ImGui::TableSetupColumn("##lock", ImGuiTableColumnFlags_WidthFixed | ImGuiTableColumnFlags_NoSort, 12, BROWSER_COLUMN_LOCK);
		ImGui::TableSetupColumn("Name", ImGuiTableColumnFlags_WidthStretch | ImGuiTableColumnFlags_DefaultSort, 25, BROWSER_COLUMN_NAME);
		ImGui::TableSetupColumn("Region", ImGuiTableColumnFlags_WidthStretch | ImGuiTableColumnFlags_DefaultHide, 8, BROWSER_COLUMN_REGION);
		ImGui::TableSetupColumn("Map", ImGuiTableColumnFlags_WidthStretch, 18, BROWSER_COLUMN_MAP);
		ImGui::TableSetupColumn("Playlist", ImGuiTableColumnFlags_WidthStretch, 10, BROWSER_COLUMN_PLAYLIST);
		ImGui::TableSetupColumn("Required Mods", ImGuiTableColumnFlags_WidthStretch | ImGuiTableColumnFlags_DefaultHide, 14, BROWSER_COLUMN_MODS);
		ImGui::TableSetupColumn("Players", ImGuiTableColumnFlags_WidthStretch | ImGuiTableColumnFlags_PreferSortDescending, 6, BROWSER_COLUMN_PLAYERS);
		ImGui::TableSetupColumn("Port", ImGuiTableColumnFlags_WidthStretch, 5, BROWSER_COLUMN_PORT);
		ImGui::TableSetupColumn("##connect", ImGuiTableColumnFlags_WidthStretch | ImGuiTableColumnFlags_NoSort | ImGuiTableColumnFlags_NoHide, 8, BROWSER_COLUMN_CONNECT);
		ImGui::TableSetupScrollFreeze(0, 1);
		ImGui::TableHeadersRow();

		for (const S30Server_t& server : servers)
		{
			if (!Browser_Matches(server))
				continue;
			nListedPlayers += server.numPlayers;
			rows.push_back(&server);
		}
		if (ImGuiTableSortSpecs* const pSort = ImGui::TableGetSortSpecs())
		{
			if (pSort->SpecsCount > 0)
			{
				std::stable_sort(rows.begin(), rows.end(), [pSort](const S30Server_t* a, const S30Server_t* b)
				{
					for (int n = 0; n < pSort->SpecsCount; ++n)
					{
						const ImGuiTableColumnSortSpecs& spec = pSort->Specs[n];
						const int nDelta = Browser_CompareColumn(spec.ColumnUserID, *a, *b);
						if (nDelta)
							return spec.SortDirection == ImGuiSortDirection_Ascending ? nDelta < 0 : nDelta > 0;
					}
					return false;
				});
			}
			pSort->SpecsDirty = false;
		}

		ImGuiListClipper clipper;
		clipper.Begin(static_cast<int>(rows.size()));
		while (clipper.Step())
		{
			for (int i = clipper.DisplayStart; i < clipper.DisplayEnd; ++i)
			{
				const S30Server_t& server = *rows[i];
				const bool bLocked = server.hasPassword;
				const bool bJoinable = Browser_IsJoinable(server);
				const ImGuiTextFlags nTextFlags = ImGuiTextFlags_NoWidthForLargeClippedText;
				ImGui::TableNextRow();
				ImGui::PushID(i);

				ImGui::TableNextColumn();
				if (bLocked)
					Browser_DrawLock();

				ImGui::TableNextColumn();
				if (bLocked)
					ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.00f, 0.85f, 0.00f, 1.00f));
				ImGui::TextEx(server.name.c_str(), server.name.c_str() + server.name.length(), nTextFlags);
				if (bLocked)
					ImGui::PopStyleColor();
				Browser_DrawServerTooltip(server);

				ImGui::TableNextColumn();
				if (server.region.empty())
					ImGui::TextDisabled("-");
				else
					ImGui::TextEx(server.region.c_str(), server.region.c_str() + server.region.length(), nTextFlags);

				ImGui::TableNextColumn();
				ImGui::TextEx(server.map.c_str(), server.map.c_str() + server.map.length(), nTextFlags);
				ImGui::TableNextColumn();
				ImGui::TextEx(server.playlist.c_str(), server.playlist.c_str() + server.playlist.length(), nTextFlags);

				ImGui::TableNextColumn();
				if (server.requiredMods.empty())
					ImGui::TextDisabled("-");
				else
				{
					std::string mods;
					for (size_t m = 0; m < server.requiredMods.size(); ++m)
					{
						if (m)
							mods.append(", ");
						mods.append(server.requiredMods[m]);
					}
					ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.00f, 0.35f, 0.35f, 1.00f));
					ImGui::TextEx(mods.c_str(), mods.c_str() + mods.length(), nTextFlags);
					ImGui::PopStyleColor();
				}

				ImGui::TableNextColumn();
				ImGui::Text("%3d/%3d", server.numPlayers, server.maxPlayers);
				ImGui::TableNextColumn();
				ImGui::Text("%d", server.port);

				ImGui::TableNextColumn();
				ImGui::BeginDisabled(!bJoinable);
				if (ImGui::Button(bLocked ? "Enter password##row" : "Connect##row"))
					pConnect = &server;
				ImGui::EndDisabled();
				if (!bJoinable && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
					ImGui::SetTooltip("Missing required mods: mods are not supported on this client yet.");
				ImGui::PopID();
			}
		}
		ImGui::PopStyleVar(nStyleVars);
		ImGui::EndTable();
	}
	else
		ImGui::PopStyleVar(nStyleVars);

	if (pConnect)
		Browser_RequestJoin(*pConnect);
	Browser_DrawPasswordPrompt();
	ImGui::Separator();

	const int nListed = static_cast<int>(rows.size());
	const int nTotal = static_cast<int>(servers.size());
	if (!s_nLastRefreshMs)
		ImGui::TextDisabled("Server list has not been refreshed yet.");
	else
	{
		const double flAge = (GetTickCount64() - s_nLastRefreshMs) / 1000.0;
		const char* const pszServers = nListed == 1 ? "" : "s";
		const char* const pszPlayers = nListedPlayers == 1 ? "" : "s";
		if (nListed == nTotal)
			ImGui::TextDisabled("%d server%s, %d player%s -- refreshed %.0fs ago", nListed, pszServers, nListedPlayers, pszPlayers, flAge);
		else
			ImGui::TextDisabled("%d of %d server%s, %d player%s -- refreshed %.0fs ago", nListed, nTotal, pszServers, nListedPlayers, pszPlayers, flAge);
	}

	// Address, password, Connect, Private servers, Disconnect.
	const ImGuiStyle& style = ImGui::GetStyle();
	const float flItem = (ImGui::GetContentRegionAvail().x - 4.0f * style.ItemSpacing.x) / 5.0f;
	ImGui::PushItemWidth(flItem);
	ImGui::InputTextWithHint("##ServerBrowser_DrawBrowserPanel_ServerAddress", "Server address and port", s_szDirect, sizeof(s_szDirect));
	ImGui::SameLine();
	ImGui::InputTextWithHint("##ServerBrowser_DrawBrowserPanel_ServerPassword", "Server Password", s_szDirectPassword, sizeof(s_szDirectPassword),
		ImGuiInputTextFlags_Password);
	ImGui::SameLine();
	if (ImGui::Button("Connect##ServerBrowser_DrawBrowserPanel_ServerConnect", ImVec2(flItem, ImGui::GetFrameHeight())) && s_szDirect[0])
	{
		S30Bridge_ConnectWithPassword(s_szDirect, s_szDirectPassword);
		SecureZeroMemory(s_szDirectPassword, sizeof(s_szDirectPassword));
	}
	ImGui::SameLine();
	if (ImGui::Button("Private servers##ServerBrowser_DrawBrowserPanel", ImVec2(flItem, ImGui::GetFrameHeight())))
	{
		s_bClaimFocus = true;
		ImGui::OpenPopup("Private Server##ServerBrowser_HiddenServersModal");
	}
	ImGui::SameLine();
	if (ImGui::Button("Disconnect##ServerBrowser_DrawBrowserPanel", ImVec2(flItem - 9.0f, ImGui::GetFrameHeight())))
		S30Bridge_Disconnect();
	Browser_DrawClaim();
	ImGui::PopItemWidth();
}

static void Cmd_ServerList(int, const char* const*)
{
	S30Browser_Refresh();
}

static void Cmd_ServerBrowser(int, const char* const*)
{
	S30Panels_ToggleTab(S30_TAB_BROWSER);
}

static void Cmd_ManageLocal(int, const char* const*)
{
	S30Panels_ToggleTab(S30_TAB_MANAGE_LOCAL);
}

void S30Browser_RegisterCommands(void)
{
	S30Commands_Register("sdk_serverlist", "refresh the server browser's list from the master server", Cmd_ServerList);
	S30Commands_Register("serverbrowser", "open the server browser", Cmd_ServerBrowser);
	S30Commands_Register("managelocal", "open the local server manager", Cmd_ManageLocal);
}
