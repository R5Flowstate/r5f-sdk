//=============================================================================//
//
// Purpose: Movement Lab for the S30 overlay (see the header).
//
// Edits are queued as `set`/`setall` lines and sent one per interval: the
// engine writes the local value and forwards it to the server, which applies
// it only with sv_cheats on.
//
//=============================================================================//
#include <windows.h>
#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>
#include "thirdparty/imgui/imgui.h"
#include "classvar.h"
#include "concommand.h"
#include "console.h"
#include "movementlab.h"
#include "s30_log.h"

static const int s_nEnumMax = 8192;
static const size_t s_nQueueMax = 256;
static const ULONGLONG s_nSendIntervalMs = 50;
static const ULONGLONG s_nRetryIntervalMs = 1000;
static const char* const s_pszProfileDir = "platform\\cfg\\movementlab";
static const int s_nProfileMaxRows = 512;
static const float s_flMaxAbs = 100000.0f;

struct LabPreset_t
{
	const char* pszKey;
	const char* pszValue;
};

// Titanfall 2 single-player pilot defaults. The first six are stand-pose fields;
// -1 falls back to the engine's own acceleration.
static const LabPreset_t s_TitanfallPilot[] =
{
	{ "speed", "162.5" }, { "sprintspeed", "243" }, { "acceleration", "2500" },
	{ "deceleration", "-1" }, { "lowSpeed", "-1" }, { "lowAcceleration", "-1" },
	{ "sprintAcceleration", "-1" }, { "sprintDeceleration", "-1" },
	{ "doubleJump", "1" }, { "wallrun", "1" }, { "climbEnabled", "0" },
	{ "gravityScale", "0.75" }, { "jumpHeight", "60" }, { "stepHeight", "18" },
	{ "airSpeed", "60" }, { "airAcceleration", "500" },
	{ "superjumpMinHeight", "60" }, { "superjumpMaxHeight", "60" },
	{ "superjumpHorzSpeed", "180" }, { "superjumpLimit", "1" },
	{ "wallrun_timeLimit", "1.75" }, { "wallrun_hangTimeLimit", "4" },
	{ "wallrunAccelerateHorizontal", "1400" }, { "wallrunAccelerateVertical", "360" },
	{ "wallrunMaxSpeedHorizontal", "340" }, { "wallrunMaxSpeedVertical", "225" },
	{ "wallrunMaxSpeedHorizontalBackward", "50" }, { "wallrunSameWallAllowed", "1" },
	{ "wallrunJumpOutwardSpeed", "205" }, { "wallrunJumpUpSpeed", "230" },
	{ "wallrunJumpInputDirSpeed", "75" },
	{ "slideAccel", "50" }, { "slideDecel", "50" }, { "slideVelocityDecay", "0.7" },
	{ "slideRequiredStartSpeed", "200" }, { "slideSpeedBoost", "150" },
	{ "slideSpeedBoostCap", "400" }, { "slideJumpHeight", "50" },
	{ "slideMaxJumpSpeed", "350" }, { "slideStopSpeed", "125" },
	{ "slideMaxStopSpeed", "350" }, { "slideWantToStopDecel", "400" },
	{ "sprintStartDelay", "0.2" }, { "sprintStartDuration", "0.8" },
	{ "sprintStartFastDuration", "0.2" }, { "sprintEndDuration", "0.15" },
	{ "mantleAngleScale", "1" }, { "speedScaleSide", "1" }, { "speedScaleBack", "1" },
	{ "pitchMaxUp", "85" }, { "pitchMaxDown", "89" },
};

struct LabField_t
{
	S30ClassVarField_t field;
	std::string name; // engine name pool can be rebuilt under us
	float flBaseline;
	float flScratch;
};

static std::vector<LabField_t> s_fields;
static std::vector<size_t> s_order;
static std::vector<std::string> s_queue;
static std::vector<std::string> s_profiles;
static uintptr_t s_nBlock = 0;
static ULONGLONG s_nLastSend = 0;
static ULONGLONG s_nLastRefresh = 0;
static bool s_bNeedRefresh = true;
static bool s_bModifiedOnly = false;
static bool s_bShowReadOnly = false;
static bool s_bApplyToAll = false;
static bool s_bProfilesScanned = false;
static char s_szFilter[128] = {};
static char s_szProfile[48] = {};

void S30MovementLab_OnEngineCommandsReady(void)
{
	// The engine's set is development-only; the cheat flag stays.
	const int nOld = S30ConCommand_ClearFlags("set", 0x2 /*DEVELOPMENTONLY*/);
	S30Log("[CVLAB] set %s (flags 0x%X)\n", nOld < 0 ? "not found" : "unlocked", nOld);
	S30ClassVar_Init();
}

static float Lab_Live(const LabField_t& lab)
{
	float flValue = lab.flBaseline;
	S30ClassVar_ReadNumber(lab.field, &flValue);
	return flValue;
}

static bool Lab_IsModified(const LabField_t& lab)
{
	if (lab.field.nType >= 3)
		return false;
	const float flBase = lab.flBaseline;
	const float flTol = 1e-6f * (fabsf(flBase) > 1.0f ? fabsf(flBase) : 1.0f);
	return fabsf(Lab_Live(lab) - flBase) > flTol;
}

static void Lab_Refresh(void)
{
	std::vector<S30ClassVarField_t> fields(s_nEnumMax);
	const int nCount = S30ClassVar_EnumFields(fields.data(), s_nEnumMax);

	s_fields.clear();
	s_order.clear();
	for (int i = 0; i < nCount; ++i)
	{
		LabField_t lab;
		lab.field = fields[i];
		lab.name = fields[i].pszName;
		lab.field.pszName = nullptr;
		lab.flBaseline = 0.0f;
		S30ClassVar_ReadNumber(lab.field, &lab.flBaseline);
		lab.flScratch = lab.flBaseline;
		s_fields.push_back(std::move(lab));
		s_order.push_back(s_order.size());
	}
	std::sort(s_order.begin(), s_order.end(), [](size_t a, size_t b) { return s_fields[a].name < s_fields[b].name; });

	s_nBlock = S30ClassVar_LocalBlock();
	s_nLastRefresh = GetTickCount64();
	s_bNeedRefresh = false;
}

static const LabField_t* Lab_FindField(const char* pszKey)
{
	for (const LabField_t& lab : s_fields)
		if (!_stricmp(lab.name.c_str(), pszKey))
			return &lab;
	return nullptr;
}

static void Lab_Queue(const char* pszKey, const char* pszValue)
{
	if (!pszKey || !pszKey[0] || !pszValue || !pszValue[0])
		return;
	if (s_queue.size() >= s_nQueueMax)
	{
		S30Log("[CVLAB] queue full -- dropping 'set %s %s'\n", pszKey, pszValue);
		return;
	}
	char szLine[256];
	snprintf(szLine, sizeof(szLine), "%s %s %s", s_bApplyToAll ? "setall" : "set", pszKey, pszValue);
	s_queue.emplace_back(szLine);
}

static void Lab_FormatNumber(const LabField_t& lab, float flValue, char* pszBuf, size_t nBufLen)
{
	if (lab.field.nType == 0)
		snprintf(pszBuf, nBufLen, "%d", flValue >= 0.5f ? 1 : 0);
	else if (lab.field.nType == 1)
		snprintf(pszBuf, nBufLen, "%d", static_cast<int>(flValue));
	else
		snprintf(pszBuf, nBufLen, "%g", static_cast<double>(flValue));
}

static void Lab_QueuePreset(const LabPreset_t* pPresets, size_t nCount)
{
	int nMissing = 0;
	for (size_t i = 0; i < nCount; ++i)
	{
		const LabField_t* const pLab = Lab_FindField(pPresets[i].pszKey);
		if (!pLab)
		{
			++nMissing;
			continue;
		}
		Lab_Queue(pLab->name.c_str(), pPresets[i].pszValue);
	}
	if (nMissing)
		S30Log("[CVLAB] preset: %d key(s) not in this build's class-var table, skipped\n", nMissing);
}

static bool Lab_ProfileNameOk(const char* pszName)
{
	if (!pszName || !pszName[0])
		return false;
	for (const char* p = pszName; *p; ++p)
	{
		const char c = *p;
		const bool bOk = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '-';
		if (!bOk || (p - pszName) >= 32)
			return false;
	}
	return true;
}

static void Lab_ScanProfiles(void)
{
	s_profiles.clear();
	s_bProfilesScanned = true;

	char szGlob[MAX_PATH];
	snprintf(szGlob, sizeof(szGlob), "%s\\*.csv", s_pszProfileDir);
	WIN32_FIND_DATAA fd;
	const HANDLE hFind = FindFirstFileA(szGlob, &fd);
	if (hFind == INVALID_HANDLE_VALUE)
		return;
	int nGuard = 0;
	do
	{
		if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
			continue;
		std::string name(fd.cFileName);
		if (name.size() > 4)
			name.resize(name.size() - 4);
		if (Lab_ProfileNameOk(name.c_str()))
			s_profiles.push_back(name);
	} while (FindNextFileA(hFind, &fd) && ++nGuard < 512);
	FindClose(hFind);
	std::sort(s_profiles.begin(), s_profiles.end());
}

static void Lab_SaveProfile(const char* pszName)
{
	if (!Lab_ProfileNameOk(pszName))
	{
		S30Log("[CVLAB] profile name must be 1-32 chars of [A-Za-z0-9_-]\n");
		return;
	}
	CreateDirectoryA("platform\\cfg", nullptr);
	CreateDirectoryA(s_pszProfileDir, nullptr);

	char szPath[MAX_PATH];
	snprintf(szPath, sizeof(szPath), "%s\\%s.csv", s_pszProfileDir, pszName);
	FILE* pFile = nullptr;
	if (fopen_s(&pFile, szPath, "w") != 0 || !pFile)
	{
		S30Log("[CVLAB] cannot write %s\n", szPath);
		return;
	}
	int nRows = 0;
	for (const LabField_t& lab : s_fields)
	{
		if (lab.field.nType > 2 || !Lab_IsModified(lab))
			continue;
		char szValue[64];
		Lab_FormatNumber(lab, Lab_Live(lab), szValue, sizeof(szValue));
		fprintf(pFile, "%s,%s\n", lab.name.c_str(), szValue);
		++nRows;
	}
	fclose(pFile);
	S30Log("[CVLAB] saved %d field(s) to %s\n", nRows, szPath);
	Lab_ScanProfiles();
}

static void Lab_LoadProfile(const char* pszName)
{
	if (!Lab_ProfileNameOk(pszName))
		return;
	char szPath[MAX_PATH];
	snprintf(szPath, sizeof(szPath), "%s\\%s.csv", s_pszProfileDir, pszName);
	FILE* pFile = nullptr;
	if (fopen_s(&pFile, szPath, "r") != 0 || !pFile)
	{
		S30Log("[CVLAB] cannot read %s\n", szPath);
		return;
	}

	int nRows = 0;
	int nSkipped = 0;
	char szLine[256];
	while (nRows + nSkipped < s_nProfileMaxRows && fgets(szLine, sizeof(szLine), pFile))
	{
		char* const pszComma = strchr(szLine, ',');
		if (!pszComma)
			continue;
		*pszComma = '\0';
		char* pszValue = pszComma + 1;
		while (*pszValue == ' ' || *pszValue == '\t')
			++pszValue;
		char* pszEnd = pszValue + strlen(pszValue);
		while (pszEnd > pszValue && (pszEnd[-1] == '\n' || pszEnd[-1] == '\r' || pszEnd[-1] == ' '))
			*--pszEnd = '\0';

		// The file is user-editable: only keys the live table knows, only numbers.
		const LabField_t* const pLab = Lab_FindField(szLine);
		char* pszNumEnd = nullptr;
		const float flValue = strtof(pszValue, &pszNumEnd);
		if (!pLab || pLab->field.nType > 2 || !pszValue[0] || !pszNumEnd || *pszNumEnd
			|| !std::isfinite(flValue) || fabsf(flValue) > s_flMaxAbs)
		{
			S30Log("[CVLAB] %s: skipped '%s,%s'\n", pszName, szLine, pszValue);
			++nSkipped;
			continue;
		}
		Lab_Queue(pLab->name.c_str(), pszValue);
		++nRows;
	}
	fclose(pFile);
	S30Log("[CVLAB] loaded %d field(s) from %s (%d skipped)\n", nRows, szPath, nSkipped);
}

static const char* Lab_TypeText(uint16_t nType)
{
	switch (nType)
	{
	case 0: return "bool";
	case 1: return "int";
	case 2: return "float";
	case 3: return "float2";
	case 4: return "float3";
	default: return "string";
	}
}

static std::string Lab_Prefix(const std::string& name)
{
	std::string out;
	for (char c : name)
	{
		if ((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_')
			break;
		out.push_back(c);
	}
	return out;
}

static std::string Lab_Lower(const std::string& s)
{
	std::string out(s);
	std::transform(out.begin(), out.end(), out.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
	return out;
}

static void Lab_DrawRow(LabField_t& lab)
{
	const bool bModified = Lab_IsModified(lab);
	float flLive = lab.flBaseline;
	const bool bLive = S30ClassVar_ReadNumber(lab.field, &flLive);

	ImGui::PushID(lab.name.c_str());
	ImGui::TableNextRow();
	if (bModified)
		ImGui::TableSetBgColor(ImGuiTableBgTarget_RowBg0, ImGui::GetColorU32(ImVec4(0.45f, 0.35f, 0.12f, 0.65f)));

	ImGui::TableNextColumn();
	ImGui::TextUnformatted(lab.name.c_str());
	ImGui::TableNextColumn();
	ImGui::TextUnformatted(Lab_TypeText(lab.field.nType));

	ImGui::TableNextColumn();
	ImGui::SetNextItemWidth(-FLT_MIN);
	if (lab.field.nType == 0)
	{
		bool bValue = flLive >= 0.5f;
		if (ImGui::Checkbox("##value", &bValue))
			Lab_Queue(lab.name.c_str(), bValue ? "1" : "0");
	}
	else if (lab.field.nType == 1)
	{
		int nValue = static_cast<int>(lab.flScratch);
		ImGui::InputInt("##value", &nValue, 0, 0);
		if (ImGui::IsItemDeactivatedAfterEdit())
		{
			char szValue[32];
			snprintf(szValue, sizeof(szValue), "%d", nValue);
			Lab_Queue(lab.name.c_str(), szValue);
		}
		else if (!ImGui::IsItemActive())
			nValue = static_cast<int>(flLive);
		lab.flScratch = static_cast<float>(nValue);
	}
	else if (lab.field.nType == 2)
	{
		const float flStep = fabsf(lab.flBaseline) * 0.005f;
		ImGui::DragFloat("##value", &lab.flScratch, flStep > 0.01f ? flStep : 0.01f, 0.0f, 0.0f, "%.4g");
		if (ImGui::IsItemDeactivatedAfterEdit())
		{
			if (std::isfinite(lab.flScratch) && fabsf(lab.flScratch) <= s_flMaxAbs)
			{
				char szValue[32];
				snprintf(szValue, sizeof(szValue), "%g", static_cast<double>(lab.flScratch));
				Lab_Queue(lab.name.c_str(), szValue);
			}
		}
		else if (!ImGui::IsItemActive())
			lab.flScratch = flLive;
	}
	else
	{
		char szValue[256];
		S30ClassVar_FormatValue(lab.field, szValue, sizeof(szValue));
		ImGui::TextDisabled("%s", szValue);
	}
	if (!bLive && lab.field.nType < 3 && ImGui::IsItemHovered())
		ImGui::SetTooltip("No local player: showing the value captured at refresh.");

	ImGui::TableNextColumn();
	if (lab.field.nType <= 2)
	{
		char szBase[64];
		Lab_FormatNumber(lab, lab.flBaseline, szBase, sizeof(szBase));
		ImGui::TextUnformatted(lab.field.nType == 0 ? (lab.flBaseline >= 0.5f ? "true" : "false") : szBase);
	}
	else
		ImGui::TextDisabled("n/a");

	ImGui::TableNextColumn();
	ImGui::BeginDisabled(!bModified);
	if (ImGui::Button("Reset"))
	{
		char szValue[64];
		Lab_FormatNumber(lab, lab.flBaseline, szValue, sizeof(szValue));
		Lab_Queue(lab.name.c_str(), szValue);
	}
	ImGui::EndDisabled();
	ImGui::PopID();
}

static void Lab_DrawGroup(const char* pszLabel, const std::vector<size_t>& rows, bool bForceOpen)
{
	if (bForceOpen)
		ImGui::SetNextItemOpen(true);
	else
		ImGui::SetNextItemOpen(false, ImGuiCond_FirstUseEver);
	char szHeader[160];
	snprintf(szHeader, sizeof(szHeader), "%s  (%zu)###cvlab_hdr_%s", pszLabel, rows.size(), pszLabel);
	if (!ImGui::CollapsingHeader(szHeader))
		return;

	char szId[128];
	snprintf(szId, sizeof(szId), "##cvlab_%s", pszLabel);
	if (ImGui::BeginTable(szId, 5, ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerV | ImGuiTableFlags_SizingStretchProp))
	{
		ImGui::TableSetupColumn("Name", ImGuiTableColumnFlags_WidthStretch, 0.35f);
		ImGui::TableSetupColumn("Type", ImGuiTableColumnFlags_WidthFixed, 60.0f);
		ImGui::TableSetupColumn("Value", ImGuiTableColumnFlags_WidthStretch, 0.35f);
		ImGui::TableSetupColumn("Default", ImGuiTableColumnFlags_WidthStretch, 0.2f);
		ImGui::TableSetupColumn("", ImGuiTableColumnFlags_WidthFixed, 60.0f);
		ImGui::TableHeadersRow();
		for (size_t n : rows)
			Lab_DrawRow(s_fields[n]);
		ImGui::EndTable();
	}
}

static void Lab_DrawToolbar(bool bCheats)
{
	ImGui::BeginDisabled(!bCheats);
	if (ImGui::Button("Moon Gravity"))
		Lab_Queue("gravityScale", "0.2");
	ImGui::SameLine();
	if (ImGui::Button("Low Gravity"))
		Lab_Queue("gravityScale", "0.5");
	ImGui::SameLine();
	if (ImGui::Button("Normal Gravity"))
		Lab_Queue("gravityScale", "1.0");
	ImGui::SameLine();
	if (ImGui::Button("Slide Lab"))
	{
		Lab_Queue("slideSpeedBoost", "3.0");
		Lab_Queue("slideRequiredStartSpeed", "50");
	}
	ImGui::SameLine();
	if (ImGui::Button("Wallrun Lab"))
	{
		Lab_Queue("wallrunMaxSpeedVertical", "600");
		Lab_Queue("wallrun_timeLimit", "30");
	}
	ImGui::SameLine();
	if (ImGui::Button("Floaty Air"))
	{
		Lab_Queue("gravityScale", "0.6");
		Lab_Queue("airSpeed", "500");
	}
	ImGui::SameLine();
	if (ImGui::Button("Long Dodge"))
	{
		Lab_Queue("dodgeSpeed", "600");
		Lab_Queue("dodgeDuration", "0.6");
	}
	ImGui::SameLine();
	if (ImGui::Button("Titanfall 2 Movement"))
	{
		if (S30ClassVar_LocalPoseIndex() == 0)
			Lab_QueuePreset(s_TitanfallPilot, sizeof(s_TitanfallPilot) / sizeof(s_TitanfallPilot[0]));
		else
			S30Log("[CVLAB] Titanfall 2 Movement: stand up first -- speed and acceleration write the current stance\n");
	}
	if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
		ImGui::SetTooltip("Titanfall 2 pilot movement: wallrun, double jump, air control, slide.\nApply while standing. Reset All restores the legend's values.");
	ImGui::SameLine();
	if (ImGui::Button("Reset All"))
	{
		for (const LabField_t& lab : s_fields)
		{
			if (lab.field.nType > 2 || !Lab_IsModified(lab))
				continue;
			char szValue[64];
			Lab_FormatNumber(lab, lab.flBaseline, szValue, sizeof(szValue));
			Lab_Queue(lab.name.c_str(), szValue);
		}
	}
	ImGui::EndDisabled();
}

static void Lab_DrawProfiles(bool bCheats)
{
	if (!s_bProfilesScanned)
		Lab_ScanProfiles();
	ImGui::BeginDisabled(!bCheats);
	ImGui::PushItemWidth(ImGui::GetFontSize() * 12);
	ImGui::InputTextWithHint("##cvlab_profile", "Profile name", s_szProfile, IM_ARRAYSIZE(s_szProfile));
	ImGui::PopItemWidth();
	ImGui::SameLine();
	if (ImGui::Button("Save"))
		Lab_SaveProfile(s_szProfile);
	if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
		ImGui::SetTooltip("Writes the modified fields to platform/cfg/movementlab/<name>.csv (key,value per line).");
	ImGui::SameLine();
	if (ImGui::Button("Load"))
		Lab_LoadProfile(s_szProfile);
	ImGui::SameLine();
	ImGui::PushItemWidth(ImGui::GetFontSize() * 12);
	if (ImGui::BeginCombo("##cvlab_profiles", s_profiles.empty() ? "no saved profiles" : "saved profiles..."))
	{
		for (const std::string& name : s_profiles)
		{
			if (ImGui::Selectable(name.c_str()))
			{
				strncpy_s(s_szProfile, name.c_str(), _TRUNCATE);
				Lab_LoadProfile(s_szProfile);
			}
		}
		ImGui::EndCombo();
	}
	ImGui::PopItemWidth();
	ImGui::EndDisabled();
}

void S30MovementLab_Draw(void)
{
	const uintptr_t nBlock = S30ClassVar_LocalBlock();
	if (s_bNeedRefresh || nBlock != s_nBlock
		|| (s_fields.empty() && GetTickCount64() - s_nLastRefresh > s_nRetryIntervalMs))
		Lab_Refresh();

	const char* const pszCheats = S30ConCommand_GetString("sv_cheats");
	const bool bCheats = pszCheats && atoi(pszCheats) != 0;
	const bool bPlayer = nBlock != 0;

	int nModified = 0;
	for (const LabField_t& lab : s_fields)
		if (Lab_IsModified(lab))
			++nModified;

	ImGui::Text("sv_cheats %d | local player %s | fields %d | modified %d | queued %d",
		bCheats ? 1 : 0, bPlayer ? "yes" : "no", static_cast<int>(s_fields.size()), nModified, static_cast<int>(s_queue.size()));
	if (!bCheats)
		ImGui::TextColored(ImVec4(1.0f, 0.85f, 0.25f, 1.0f), "set is cheat-gated: enable sv_cheats on the server");
	if (!S30ClassVar_Init())
		ImGui::TextColored(ImVec4(1.0f, 0.45f, 0.40f, 1.0f), "class-var tables unresolved on this build (see log)");

	Lab_DrawToolbar(bCheats);

	ImGui::PushItemWidth(ImGui::GetFontSize() * 16);
	ImGui::InputTextWithHint("##cvlab_filter", "Filter fields...", s_szFilter, IM_ARRAYSIZE(s_szFilter));
	ImGui::PopItemWidth();
	ImGui::SameLine();
	ImGui::Checkbox("Modified only", &s_bModifiedOnly);
	ImGui::SameLine();
	ImGui::Checkbox("Show read-only", &s_bShowReadOnly);
	ImGui::SameLine();
	if (ImGui::Button("Refresh"))
		s_bNeedRefresh = true;
	ImGui::SameLine();
	ImGui::Checkbox("Apply to all players", &s_bApplyToAll);
	if (ImGui::IsItemHovered())
		ImGui::SetTooltip("Routes every edit through 'setall' -- host seat only, the server refuses anyone else.");

	Lab_DrawProfiles(bCheats);

	struct Group_t
	{
		std::string prefix;
		std::vector<size_t> rows;
		bool bModified;
	};
	const std::string needle = Lab_Lower(s_szFilter);
	const bool bFiltering = !needle.empty();
	std::vector<size_t> secondary;
	std::vector<Group_t> groups;
	for (size_t n : s_order)
	{
		const LabField_t& lab = s_fields[n];
		if (lab.field.nType >= 3 && !s_bShowReadOnly)
			continue;
		if (s_bModifiedOnly && !Lab_IsModified(lab))
			continue;
		if (bFiltering && Lab_Lower(lab.name).find(needle) == std::string::npos)
			continue;
		if (lab.field.bSecondary)
		{
			secondary.push_back(n);
			continue;
		}
		std::string prefix = Lab_Prefix(lab.name);
		if (prefix.empty())
			prefix = "other";
		if (!groups.empty() && groups.back().prefix == prefix)
			groups.back().rows.push_back(n);
		else
			groups.push_back({ prefix, { n }, false });
	}

	Group_t other = { "other", {}, false };
	std::vector<Group_t> named;
	for (Group_t& group : groups)
	{
		for (size_t n : group.rows)
			if (Lab_IsModified(s_fields[n]))
				group.bModified = true;
		if (group.rows.size() < 2)
		{
			other.rows.insert(other.rows.end(), group.rows.begin(), group.rows.end());
			other.bModified |= group.bModified;
		}
		else
			named.push_back(std::move(group));
	}

	ImGui::BeginDisabled(!bCheats);
	ImGui::BeginChild("##cvlab_child", ImVec2(0, 0), ImGuiChildFlags_Borders, ImGuiWindowFlags_AlwaysUseWindowPadding);
	if (s_fields.empty())
		ImGui::TextDisabled("No class-var fields yet. Join a match and spawn as a player.");
	for (const Group_t& group : named)
		Lab_DrawGroup(group.prefix.c_str(), group.rows, bFiltering || group.bModified);
	if (!other.rows.empty())
		Lab_DrawGroup("other", other.rows, bFiltering || other.bModified);
	if (!secondary.empty())
		Lab_DrawGroup("poseSettings (current pose)", secondary, bFiltering);
	ImGui::EndChild();
	ImGui::EndDisabled();
}

void S30MovementLab_RunFrame(void)
{
	if (s_queue.empty())
		return;
	const ULONGLONG nNow = GetTickCount64();
	if (nNow - s_nLastSend < s_nSendIntervalMs)
		return;
	s_nLastSend = nNow;

	const std::string line = s_queue.front();
	s_queue.erase(s_queue.begin());
	S30Console_Submit(line.c_str());
}
