//=============================================================================//
//
// Purpose: developer preset commands for the S30 overlay (see the header).
//
// The tree is edited by console commands (any thread) and drawn on the render
// thread, so it sits behind a lock; a clicked preset runs after the lock is
// released because its command may itself edit the tree.
//
//=============================================================================//
#include <windows.h>
#include <algorithm>
#include <cctype>
#include <functional>
#include <string>
#include <vector>
#include "thirdparty/imgui/imgui.h"
#include "thirdparty/imgui/imgui_internal.h"
#include "console.h"
#include "devmenu.h"
#include "movementlab.h"
#include "s30_log.h"
#include "sdk_commands.h"

struct PresetCommand_t
{
	std::string label;
	std::string command;
	std::string tooltip;
	std::vector<PresetCommand_t> children;
};

static SRWLOCK s_lock = SRWLOCK_INIT;
static std::vector<PresetCommand_t> s_roots;
static const size_t s_nMaxDepth = 16;
static const size_t s_nMaxPresets = 512;
static size_t s_nPresets = 0;

static std::vector<std::string> DevMenu_SplitPath(const char* pszPath)
{
	std::vector<std::string> parts;
	std::string part;
	for (const char* p = pszPath; ; ++p)
	{
		if (*p == '/' || !*p)
		{
			if (!part.empty())
				parts.push_back(part);
			part.clear();
			if (!*p)
				break;
			continue;
		}
		part.push_back(*p);
	}
	return parts;
}

static void DevMenu_Add(const char* pszPath, const char* pszCommand, const char* pszTooltip)
{
	const std::vector<std::string> parts = DevMenu_SplitPath(pszPath);
	if (parts.empty() || parts.size() > s_nMaxDepth)
		return;
	AcquireSRWLockExclusive(&s_lock);
	if (s_nPresets >= s_nMaxPresets)
	{
		ReleaseSRWLockExclusive(&s_lock);
		S30Log("[DEVMENU] preset limit (%zu) reached, %s not added\n", s_nMaxPresets, pszPath);
		return;
	}
	std::vector<PresetCommand_t>* pLevel = &s_roots;
	for (size_t i = 0; i + 1 < parts.size(); ++i)
	{
		auto it = std::find_if(pLevel->begin(), pLevel->end(), [&](const PresetCommand_t& c) { return c.label == parts[i]; });
		if (it == pLevel->end())
		{
			pLevel->push_back({ parts[i], "", "", {} });
			pLevel = &pLevel->back().children;
		}
		else
			pLevel = &it->children;
	}
	auto it = std::find_if(pLevel->begin(), pLevel->end(), [&](const PresetCommand_t& c) { return c.label == parts.back(); });
	if (it != pLevel->end())
	{
		it->command = pszCommand;
		it->tooltip = pszTooltip;
		it->children.clear();
	}
	else
	{
		pLevel->push_back({ parts.back(), pszCommand, pszTooltip, {} });
		++s_nPresets;
	}
	ReleaseSRWLockExclusive(&s_lock);
}

static void DevMenu_Remove(const char* pszPath)
{
	const std::vector<std::string> parts = DevMenu_SplitPath(pszPath);
	if (parts.empty())
		return;
	AcquireSRWLockExclusive(&s_lock);
	std::vector<PresetCommand_t>* pLevel = &s_roots;
	for (size_t i = 0; i + 1 < parts.size() && pLevel; ++i)
	{
		auto it = std::find_if(pLevel->begin(), pLevel->end(), [&](const PresetCommand_t& c) { return c.label == parts[i]; });
		pLevel = it == pLevel->end() ? nullptr : &it->children;
	}
	if (pLevel)
		pLevel->erase(std::remove_if(pLevel->begin(), pLevel->end(), [&](const PresetCommand_t& c) { return c.label == parts.back(); }),
			pLevel->end());
	ReleaseSRWLockExclusive(&s_lock);
}

static void DevMenu_Exec(const std::string& command)
{
	if (command.empty())
		return;
	S30Console_Submit(command.c_str());
	S30Log("(DevMenu) Executed command: %s\n", command.c_str());
}

static void DevMenu_DrawTree(const std::vector<PresetCommand_t>& commands, std::string& toRun)
{
	for (const PresetCommand_t& command : commands)
	{
		if (!command.children.empty())
		{
			if (ImGui::TreeNodeEx(command.label.c_str(), ImGuiTreeNodeFlags_SpanAvailWidth | ImGuiTreeNodeFlags_FramePadding))
			{
				DevMenu_DrawTree(command.children, toRun);
				ImGui::TreePop();
			}
			continue;
		}
		ImGui::PushID(&command);
		if (ImGui::Selectable(command.label.c_str(), false, ImGuiSelectableFlags_SpanAvailWidth))
			toRun = command.command;
		ImGui::PopID();
		if (ImGui::IsItemHovered() && !command.tooltip.empty())
			ImGui::SetTooltip("%s", command.tooltip.c_str());
	}
}

static void DevMenu_DrawRecursive(const std::vector<PresetCommand_t>& commands, std::string& toRun)
{
	for (const PresetCommand_t& command : commands)
	{
		if (!command.children.empty())
		{
			if (ImGui::BeginMenu(command.label.c_str()))
			{
				DevMenu_DrawRecursive(command.children, toRun);
				ImGui::EndMenu();
			}
			continue;
		}
		if (ImGui::MenuItem(command.label.c_str()))
			toRun = command.command;
		if (ImGui::IsItemHovered() && !command.tooltip.empty())
			ImGui::SetTooltip("%s", command.tooltip.c_str());
	}
}

void S30DevMenu_DrawTopBarItems(void)
{
	std::string toRun;
	AcquireSRWLockShared(&s_lock);
	DevMenu_DrawRecursive(s_roots, toRun);
	ReleaseSRWLockShared(&s_lock);
	DevMenu_Exec(toRun);
}

static std::string DevMenu_Lower(const std::string& s)
{
	std::string out(s);
	std::transform(out.begin(), out.end(), out.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
	return out;
}

void S30DevMenu_Draw(bool* pbOpen)
{
	int nStyleVars = 0;
	ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 6.0f); ++nStyleVars;
	ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(10.0f, 10.0f)); ++nStyleVars;
	ImGui::SetNextWindowSize(ImVec2(900, 640), ImGuiCond_FirstUseEver);
	if (!ImGui::Begin("Developer Menu", pbOpen, ImGuiWindowFlags_NoCollapse))
	{
		ImGui::End();
		ImGui::PopStyleVar(nStyleVars);
		return;
	}
	ImGui::Separator();

	std::string toRun;
	AcquireSRWLockShared(&s_lock);
	if (ImGui::BeginTabBar("##DevMenuTabs"))
	{
		if (ImGui::BeginTabItem("Movement Lab"))
		{
			S30MovementLab_Draw();
			ImGui::EndTabItem();
		}
		if (ImGui::BeginTabItem("Commands"))
		{
			ImGui::PushStyleVar(ImGuiStyleVar_IndentSpacing, 18.0f);
			ImGui::BeginChild("##DevCmdsChild", ImVec2(0, 0), ImGuiChildFlags_Borders, ImGuiWindowFlags_AlwaysUseWindowPadding);
			if (s_roots.empty())
				ImGui::TextDisabled("No commands. Add one with: dev_menu_add \"path/name\" \"command\"");
			else
				DevMenu_DrawTree(s_roots, toRun);
			ImGui::EndChild();
			ImGui::PopStyleVar();
			ImGui::EndTabItem();
		}
		if (ImGui::BeginTabItem("Search"))
		{
			static char s_szFilter[128] = {};
			ImGui::PushItemWidth(ImGui::GetFontSize() * 16);
			ImGui::InputTextWithHint("##devmenu_filter", "Search commands...", s_szFilter, IM_ARRAYSIZE(s_szFilter));
			ImGui::PopItemWidth();
			ImGui::Spacing();
			ImGui::BeginChild("##DevSearchChild", ImVec2(0, 0), ImGuiChildFlags_Borders, ImGuiWindowFlags_AlwaysUseWindowPadding);
			if (ImGui::BeginTable("##DevSearchTable", 3, ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerV | ImGuiTableFlags_SizingStretchProp))
			{
				ImGui::TableSetupColumn("Name", ImGuiTableColumnFlags_WidthStretch, 0.35f);
				ImGui::TableSetupColumn("Command", ImGuiTableColumnFlags_WidthStretch, 0.55f);
				ImGui::TableSetupColumn("", ImGuiTableColumnFlags_WidthFixed, 90.0f);
				ImGui::TableHeadersRow();
				const std::string needle = DevMenu_Lower(s_szFilter);
				std::function<void(const std::vector<PresetCommand_t>&)> drawSearch = [&](const std::vector<PresetCommand_t>& nodes)
				{
					for (const PresetCommand_t& node : nodes)
					{
						if (!node.children.empty())
						{
							drawSearch(node.children);
							continue;
						}
						if (node.command.empty())
							continue;
						if (!needle.empty() && DevMenu_Lower(node.label).find(needle) == std::string::npos
							&& DevMenu_Lower(node.command).find(needle) == std::string::npos)
							continue;
						ImGui::TableNextRow();
						ImGui::TableNextColumn();
						ImGui::TextUnformatted(node.label.c_str());
						ImGui::TableNextColumn();
						ImGui::TextDisabled("%s", node.command.c_str());
						ImGui::TableNextColumn();
						ImGui::PushID(&node);
						if (ImGui::Button("Exec", ImVec2(90.0f, 0)))
							toRun = node.command;
						ImGui::PopID();
						if (!node.tooltip.empty() && ImGui::IsItemHovered())
							ImGui::SetTooltip("%s", node.tooltip.c_str());
					}
				};
				drawSearch(s_roots);
				ImGui::EndTable();
			}
			ImGui::EndChild();
			ImGui::EndTabItem();
		}
		ImGui::EndTabBar();
	}
	ReleaseSRWLockShared(&s_lock);
	ImGui::End();
	ImGui::PopStyleVar(nStyleVars);
	DevMenu_Exec(toRun);
}

static void Cmd_DevMenuAdd(int nArgs, const char* const* ppszArgs)
{
	if (nArgs < 3)
	{
		S30Log("Usage: dev_menu_add \"<path/to/item>\" \"<command>\" [\"<tooltip>\"]\n");
		return;
	}
	DevMenu_Add(ppszArgs[1], ppszArgs[2], nArgs > 3 ? ppszArgs[3] : "");
}

static void Cmd_DevMenuRemove(int nArgs, const char* const* ppszArgs)
{
	if (nArgs != 2)
	{
		S30Log("Usage: dev_menu_remove \"<path/to/item>\"\n");
		return;
	}
	DevMenu_Remove(ppszArgs[1]);
}

static void Cmd_DevMenuClear(int, const char* const*)
{
	AcquireSRWLockExclusive(&s_lock);
	s_roots.clear();
	s_nPresets = 0;
	ReleaseSRWLockExclusive(&s_lock);
}

void S30DevMenu_RegisterCommands(void)
{
	S30Commands_Register("dev_menu_add", "Adds a hierarchical preset command to the top bar.", Cmd_DevMenuAdd);
	S30Commands_Register("dev_menu_remove", "Removes a preset command from the top bar by its path.", Cmd_DevMenuRemove);
	S30Commands_Register("dev_menu_clear", "Removes all preset commands from the top bar.", Cmd_DevMenuClear);
}
