//=============================================================================//
//
// Purpose: overlay settings shared with the S21 SDK (see the header).
//
//=============================================================================//
#include <windows.h>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>
#include "thirdparty/imgui/imgui.h"
#include "thirdparty/imgui/imgui_internal.h"
#include "kv.h"
#include "s30_log.h"
#include "ui_config.h"

extern ImGuiKey ImGui_ImplWin32_KeyEventToImGuiKey(WPARAM wParam, LPARAM lParam);

static const char* const s_pszKeymapDir = "platform\\cfg\\user";
static const char* const s_pszKeymapPath = "platform\\cfg\\user\\keymap.vdf";
static const char* const s_pszFontConfigPath = "platform\\resource\\imgui_fonts.txt";
static const int s_nMaxFonts = 8;

static const char* const s_ppszBindKeys[S30_BIND_COUNT] = { "Console", "Browser", "Local", "DevMenu" };
static const int s_nDefaultBinds[S30_BIND_COUNT][2] =
{
	{ ImGuiKey_GraveAccent, ImGuiKey_F10 },
	{ ImGuiKey_Insert, ImGuiKey_F11 },
	{ ImGuiKey_F12, ImGuiKey_F12 },
	{ ImGuiKey_F3, ImGuiKey_Delete },
};
static int s_nBinds[S30_BIND_COUNT][2] =
{
	{ ImGuiKey_GraveAccent, ImGuiKey_F10 },
	{ ImGuiKey_Insert, ImGuiKey_F11 },
	{ ImGuiKey_F12, ImGuiKey_F12 },
	{ ImGuiKey_F3, ImGuiKey_Delete },
};
static ImGuiStyle_t s_eStyle = ImGuiStyle_t::DEFAULT;

void S30Ui_LoadBinds(void)
{
	KvNode_t root;
	if (!Kv_ParseFile(s_pszKeymapPath, root, 64 * 1024) || root.children.empty())
		return;
	const KvNode_t& keyMap = root.children[0];
	for (int i = 0; i < S30_BIND_COUNT; ++i)
	{
		const KvNode_t* const pBind = Kv_Find(keyMap, s_ppszBindKeys[i]);
		if (!pBind)
			continue;
		const int nPrimary = Kv_GetInt(*pBind, "$primaryKey", s_nDefaultBinds[i][0]);
		const int nSecondary = Kv_GetInt(*pBind, "$secondaryKey", s_nDefaultBinds[i][1]);
		s_nBinds[i][0] = ImGui::IsNamedKey(static_cast<ImGuiKey>(nPrimary)) ? nPrimary : s_nDefaultBinds[i][0];
		s_nBinds[i][1] = ImGui::IsNamedKey(static_cast<ImGuiKey>(nSecondary)) ? nSecondary : s_nDefaultBinds[i][1];
	}
	S30Log("[OVERLAY] hotkeys loaded from %s\n", s_pszKeymapPath);
}

void S30Ui_SaveBinds(void)
{
	KvNode_t root;
	KvNode_t keyMap;
	keyMap.key = "KeyMap";
	for (int i = 0; i < S30_BIND_COUNT; ++i)
	{
		KvNode_t bind;
		bind.key = s_ppszBindKeys[i];
		bind.children.push_back({ "$primaryKey", std::to_string(s_nBinds[i][0]), {} });
		bind.children.push_back({ "$secondaryKey", std::to_string(s_nBinds[i][1]), {} });
		keyMap.children.push_back(std::move(bind));
	}
	root.children.push_back(std::move(keyMap));
	std::string text;
	Kv_Write(root, text);

	CreateDirectoryA("platform\\cfg", NULL);
	CreateDirectoryA(s_pszKeymapDir, NULL);
	FILE* f = nullptr;
	if (fopen_s(&f, s_pszKeymapPath, "wb") != 0 || !f)
	{
		S30Log("[OVERLAY] could not write %s\n", s_pszKeymapPath);
		return;
	}
	fwrite(text.data(), 1, text.size(), f);
	fclose(f);
}

int S30Ui_GetBind(S30UiBind_t eBind, int nSlot)
{
	return s_nBinds[eBind][nSlot ? 1 : 0];
}

bool S30Ui_SetBind(S30UiBind_t eBind, int nSlot, int nKey)
{
	for (int i = 0; i < S30_BIND_COUNT; ++i)
		if (s_nBinds[i][0] == nKey || s_nBinds[i][1] == nKey)
			return false;
	s_nBinds[eBind][nSlot ? 1 : 0] = nKey;
	S30Ui_SaveBinds();
	return true;
}

S30UiBind_t S30Ui_BindForKey(WPARAM wParam, LPARAM lParam)
{
	// The key under Esc by scan code: its virtual key depends on the layout.
	const UINT nScan = (static_cast<UINT>(lParam) >> 16) & 0xFF;
	const bool bExtended = (lParam & (1 << 24)) != 0;
	const int nKey = (nScan == 0x29 && !bExtended) ? ImGuiKey_GraveAccent : ImGui_ImplWin32_KeyEventToImGuiKey(wParam, lParam);
	if (nKey == ImGuiKey_None)
		return S30_BIND_COUNT;
	for (int i = 0; i < S30_BIND_COUNT; ++i)
		if (s_nBinds[i][0] == nKey || s_nBinds[i][1] == nKey)
			return static_cast<S30UiBind_t>(i);
	return S30_BIND_COUNT;
}

void S30Ui_SetupStyle(void)
{
	const char* const pszCommandLine = GetCommandLineA();
	const char* pszTheme = pszCommandLine ? strstr(pszCommandLine, "-imgui_theme") : nullptr;
	// S30 defaults to the blue theme; "default" picks the S21 default.
	s_eStyle = ImGuiStyle_t::BLUE;
	if (pszTheme)
	{
		pszTheme += strlen("-imgui_theme");
		while (*pszTheme == ' ' || *pszTheme == '"')
			++pszTheme;
		if (!_strnicmp(pszTheme, "legacy", 6))
			s_eStyle = ImGuiStyle_t::LEGACY;
		else if (!_strnicmp(pszTheme, "modern", 6))
			s_eStyle = ImGuiStyle_t::MODERN;
		else if (!_strnicmp(pszTheme, "og", 2))
			s_eStyle = ImGuiStyle_t::OG;
		else if (!_strnicmp(pszTheme, "default", 7))
			s_eStyle = ImGuiStyle_t::DEFAULT;
	}
	ImGui_SetStyle(s_eStyle);
}

ImGuiStyle_t S30Ui_Style(void)
{
	return s_eStyle;
}

static const ImWchar* Ui_GlyphRange(const char* pszRange, ImFontAtlas* pAtlas)
{
	if (!_stricmp(pszRange, "latin"))      return pAtlas->GetGlyphRangesDefault();
	if (!_stricmp(pszRange, "greek"))      return pAtlas->GetGlyphRangesGreek();
	if (!_stricmp(pszRange, "korean"))     return pAtlas->GetGlyphRangesKorean();
	if (!_stricmp(pszRange, "japanese"))   return pAtlas->GetGlyphRangesJapanese();
	if (!_stricmp(pszRange, "tchinese"))   return pAtlas->GetGlyphRangesChineseFull();
	if (!_stricmp(pszRange, "schinese"))   return pAtlas->GetGlyphRangesChineseSimplifiedCommon();
	if (!_stricmp(pszRange, "cyrillic"))   return pAtlas->GetGlyphRangesCyrillic();
	if (!_stricmp(pszRange, "thai"))       return pAtlas->GetGlyphRangesThai();
	if (!_stricmp(pszRange, "vietnamese")) return pAtlas->GetGlyphRangesVietnamese();
	return nullptr;
}

// The first font is the base; every later one merges into it.
void S30Ui_LoadFonts(float flScale)
{
	// Glyph ranges must outlive the atlas build.
	static ImVector<ImWchar> s_ranges[s_nMaxFonts];
	ImFontAtlas* const pAtlas = ImGui::GetIO().Fonts;

	KvNode_t root;
	int nLoaded = 0;
	if (Kv_ParseFile(s_pszFontConfigPath, root, 64 * 1024) && !root.children.empty())
	{
		for (const KvNode_t& font : root.children[0].children)
		{
			if (nLoaded >= s_nMaxFonts)
				break;
			if (font.key.find("..") != std::string::npos || font.key.find(':') != std::string::npos)
				continue;
			const std::string path = "platform\\" + font.key;
			if (GetFileAttributesA(path.c_str()) == INVALID_FILE_ATTRIBUTES)
			{
				S30Log("[OVERLAY] font %s not found\n", path.c_str());
				continue;
			}
			const KvNode_t* const pSize = Kv_Find(font, "size");
			const float flSize = pSize ? static_cast<float>(atof(pSize->value.c_str())) : 13.0f;

			bool bHaveRange = false;
			ImFontGlyphRangesBuilder builder;
			if (const KvNode_t* const pRanges = Kv_Find(font, "ranges"))
			{
				for (const KvNode_t& range : pRanges->children)
				{
					if (const ImWchar* const pRange = Ui_GlyphRange(range.value.c_str(), pAtlas))
					{
						builder.AddRanges(pRange);
						bHaveRange = true;
					}
				}
			}
			ImVector<ImWchar>& ranges = s_ranges[nLoaded];
			ranges.clear();
			if (bHaveRange)
				builder.BuildRanges(&ranges);

			ImFontConfig config;
			config.MergeMode = nLoaded > 0;
			if (pAtlas->AddFontFromFileTTF(path.c_str(), (flSize > 0.0f ? flSize : 13.0f) * flScale, &config, bHaveRange ? ranges.Data : nullptr))
				++nLoaded;
		}
	}
	if (!nLoaded)
	{
		ImFontConfig config;
		config.SizePixels = 13.0f * flScale;
		pAtlas->AddFontDefault(&config);
		S30Log("[OVERLAY] %s gave no fonts -- using the built-in font\n", s_pszFontConfigPath);
	}
	else
		S30Log("[OVERLAY] %d font(s) from %s\n", nLoaded, s_pszFontConfigPath);
}
