#ifndef PLUGINSYSTEM_MOD_SETTINGS_H
#define PLUGINSYSTEM_MOD_SETTINGS_H
//=============================================================================//
//
// Purpose: mod.vdf ConVar "Setting" block validation and record text, shared
// by the S3 dedi and S30 client parsers and the C++ unit tests.
//
//=============================================================================//
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

static const size_t MOD_SETTING_LABEL_MAX = 64;
static const size_t MOD_SETTING_CATEGORY_MAX = 32;
static const size_t MOD_SETTING_OPTIONS_MAX = 32;
static const size_t MOD_SETTING_OPTION_LEN_MAX = 48;
static const size_t MOD_SETTING_PER_MOD_MAX = 128;
static const size_t MOD_SETTING_HELP_MAX = 1024;
static const size_t MOD_SETTING_VALUE_MAX = 512;

static const int MOD_SETTING_FLAG_ARCHIVE = 1 << 7;
static const int MOD_SETTING_FLAG_ARCHIVE_PLAYERPROFILE = 1 << 24;

enum ModSettingType_e : int
{
	MOD_SETTING_TOGGLE = 0,
	MOD_SETTING_ENUM,
	MOD_SETTING_SLIDER,
	MOD_SETTING_INT,
	MOD_SETTING_FLOAT,
	MOD_SETTING_TEXT,
	MOD_SETTING_COLOR,
};

enum ModSettingStatus_e : int
{
	MOD_SETTING_NONE = 0,
	MOD_SETTING_OK,
	MOD_SETTING_BAD,
};

struct ModSettingRaw_t
{
	bool hasBlock = false;
	bool hidden = false;
	std::string label;
	std::string category;
	std::string type;
	std::string step;
	std::string options;
	std::string order;
	std::string helpText;
	std::string defaultValue;
	int flags = 0;
	bool hasMin = false;
	bool hasMax = false;
	float min = 0.0f;
	float max = 0.0f;
};

struct ModSetting_t
{
	int type = MOD_SETTING_TEXT;
	std::string label;
	std::string category;
	std::string helpText;
	std::string defaultValue;
	std::vector<std::string> options;
	bool hasMin = false;
	bool hasMax = false;
	float min = 0.0f;
	float max = 0.0f;
	float step = 0.0f;
	int order = 0;
};

inline const char* ModSetting_TypeName(const int type)
{
	switch (type)
	{
	case MOD_SETTING_TOGGLE: return "toggle";
	case MOD_SETTING_ENUM: return "enum";
	case MOD_SETTING_SLIDER: return "slider";
	case MOD_SETTING_INT: return "int";
	case MOD_SETTING_FLOAT: return "float";
	case MOD_SETTING_TEXT: return "text";
	case MOD_SETTING_COLOR: return "color";
	default: return "text";
	}
}

inline bool ModSetting_ParseType(const char* const pszName, int& out)
{
	if (!pszName)
		return false;
	if (!_stricmp(pszName, "toggle")) { out = MOD_SETTING_TOGGLE; return true; }
	if (!_stricmp(pszName, "enum")) { out = MOD_SETTING_ENUM; return true; }
	if (!_stricmp(pszName, "slider")) { out = MOD_SETTING_SLIDER; return true; }
	if (!_stricmp(pszName, "int")) { out = MOD_SETTING_INT; return true; }
	if (!_stricmp(pszName, "float")) { out = MOD_SETTING_FLOAT; return true; }
	if (!_stricmp(pszName, "text")) { out = MOD_SETTING_TEXT; return true; }
	if (!_stricmp(pszName, "color")) { out = MOD_SETTING_COLOR; return true; }
	return false;
}

inline bool ModSetting_HasControlByte(const std::string& text)
{
	for (const char c : text)
	{
		const unsigned char u = static_cast<unsigned char>(c);
		if (u < 0x20 || u == 0x7F)
			return true;
	}
	return false;
}

inline std::string ModSetting_Trim(const std::string& text)
{
	size_t a = 0;
	size_t b = text.size();
	while (a < b && (text[a] == ' ' || text[a] == '\t' || text[a] == '\r' || text[a] == '\n'))
		++a;
	while (b > a && (text[b - 1] == ' ' || text[b - 1] == '\t' || text[b - 1] == '\r' || text[b - 1] == '\n'))
		--b;
	return text.substr(a, b - a);
}

inline bool ModSetting_ParseFloatFull(const std::string& text, float& out)
{
	const std::string trimmed = ModSetting_Trim(text);
	if (trimmed.empty())
		return false;
	char* pEnd = nullptr;
	const double d = strtod(trimmed.c_str(), &pEnd);
	if (pEnd != trimmed.c_str() + trimmed.size() || !std::isfinite(d) || !(d > -3.0e38 && d < 3.0e38))
		return false;
	out = static_cast<float>(d);
	return true;
}

inline bool ModSetting_ParseIntFull(const std::string& text, int& out)
{
	const std::string trimmed = ModSetting_Trim(text);
	if (trimmed.empty())
		return false;
	char* pEnd = nullptr;
	const long long v = strtoll(trimmed.c_str(), &pEnd, 10);
	if (pEnd != trimmed.c_str() + trimmed.size() || v < -2147483647LL - 1LL || v > 2147483647LL)
		return false;
	out = static_cast<int>(v);
	return true;
}

inline bool ModSetting_ValueTextOk(const std::string& text, const size_t nMax = MOD_SETTING_VALUE_MAX)
{
	if (text.size() > nMax)
		return false;
	for (const char c : text)
	{
		const unsigned char u = static_cast<unsigned char>(c);
		if (u < 0x20 || u == 0x7F || c == '"')
			return false;
	}
	return true;
}

inline bool ModSetting_OptionListValid(const std::string& options, std::vector<std::string>& out, std::string& reason)
{
	out.clear();
	if (options.empty())
	{
		reason = "enum needs options";
		return false;
	}
	size_t nStart = 0;
	while (nStart <= options.size())
	{
		size_t nEnd = options.find('|', nStart);
		if (nEnd == std::string::npos)
			nEnd = options.size();
		std::string part = ModSetting_Trim(options.substr(nStart, nEnd - nStart));
		if (part.empty())
		{
			reason = "enum has an empty option";
			return false;
		}
		if (part.size() > MOD_SETTING_OPTION_LEN_MAX)
		{
			reason = "enum option over 48 bytes";
			return false;
		}
		if (ModSetting_HasControlByte(part))
		{
			reason = "enum option has a control byte";
			return false;
		}
		out.push_back(part);
		if (out.size() > MOD_SETTING_OPTIONS_MAX)
		{
			reason = "enum has more than 32 options";
			return false;
		}
		if (nEnd == options.size())
			break;
		nStart = nEnd + 1;
	}
	if (out.empty())
	{
		reason = "enum needs options";
		return false;
	}
	return true;
}

inline float ModSetting_InferStep(const float min, const float max)
{
	const double range = static_cast<double>(max) - static_cast<double>(min);
	if (range >= 10.0)
		return 1.0f;
	if (range >= 1.0)
		return 0.1f;
	return 0.01f;
}

inline bool ModSetting_DefaultIsToggle(const std::string& defaultValue)
{
	const std::string v = ModSetting_Trim(defaultValue);
	return v == "0" || v == "1";
}

inline ModSettingStatus_e ModSetting_Validate(const ModSettingRaw_t& raw, ModSetting_t& out, std::string& reason)
{
	reason.clear();
	out = ModSetting_t();
	if (raw.hidden)
		return MOD_SETTING_NONE;

	if (!raw.hasBlock)
	{
		if (raw.helpText.empty())
			return MOD_SETTING_NONE;
		if (!(raw.flags & (MOD_SETTING_FLAG_ARCHIVE | MOD_SETTING_FLAG_ARCHIVE_PLAYERPROFILE)))
			return MOD_SETTING_NONE;
		if (raw.label.empty() || raw.label.size() > MOD_SETTING_LABEL_MAX || ModSetting_HasControlByte(raw.label))
			return MOD_SETTING_NONE;
		out.label = raw.label;
		out.category.clear();
		out.helpText = raw.helpText;
		out.defaultValue = raw.defaultValue;
		const bool bFiniteMin = raw.hasMin && std::isfinite(raw.min);
		const bool bFiniteMax = raw.hasMax && std::isfinite(raw.max);
		if (bFiniteMin && bFiniteMax && raw.min == 0.0f && raw.max == 1.0f && ModSetting_DefaultIsToggle(raw.defaultValue))
		{
			out.type = MOD_SETTING_TOGGLE;
			out.hasMin = true;
			out.hasMax = true;
			out.min = 0.0f;
			out.max = 1.0f;
			out.step = 1.0f;
			return MOD_SETTING_OK;
		}
		if (bFiniteMin && bFiniteMax && raw.min < raw.max)
		{
			out.type = MOD_SETTING_SLIDER;
			out.hasMin = true;
			out.hasMax = true;
			out.min = raw.min;
			out.max = raw.max;
			out.step = ModSetting_InferStep(raw.min, raw.max);
			return MOD_SETTING_OK;
		}
		out.type = MOD_SETTING_TEXT;
		return MOD_SETTING_OK;
	}

	int nType = MOD_SETTING_TEXT;
	if (!ModSetting_ParseType(raw.type.c_str(), nType))
	{
		reason = "unknown type";
		return MOD_SETTING_BAD;
	}
	out.type = nType;

	if (raw.label.empty())
	{
		reason = "label is empty";
		return MOD_SETTING_BAD;
	}
	if (raw.label.size() > MOD_SETTING_LABEL_MAX)
	{
		reason = "label over 64 bytes";
		return MOD_SETTING_BAD;
	}
	if (ModSetting_HasControlByte(raw.label))
	{
		reason = "label has a control byte";
		return MOD_SETTING_BAD;
	}
	out.label = raw.label;

	if (raw.category.size() > MOD_SETTING_CATEGORY_MAX)
	{
		reason = "category over 32 bytes";
		return MOD_SETTING_BAD;
	}
	if (ModSetting_HasControlByte(raw.category))
	{
		reason = "category has a control byte";
		return MOD_SETTING_BAD;
	}
	out.category = raw.category;

	if (!raw.order.empty())
	{
		if (!ModSetting_ParseIntFull(raw.order, out.order))
		{
			reason = "order is not an integer";
			return MOD_SETTING_BAD;
		}
	}
	out.helpText = raw.helpText;
	out.defaultValue = raw.defaultValue;

	const bool bFiniteMin = raw.hasMin && std::isfinite(raw.min);
	const bool bFiniteMax = raw.hasMax && std::isfinite(raw.max);
	if (raw.hasMin && !bFiniteMin)
	{
		reason = "min is not finite";
		return MOD_SETTING_BAD;
	}
	if (raw.hasMax && !bFiniteMax)
	{
		reason = "max is not finite";
		return MOD_SETTING_BAD;
	}

	float fStep = 0.0f;
	const bool bHasStep = !raw.step.empty();
	if (bHasStep)
	{
		if (!ModSetting_ParseFloatFull(raw.step, fStep) || !(fStep > 0.0f))
		{
			reason = "step must be finite and over 0";
			return MOD_SETTING_BAD;
		}
	}

	switch (out.type)
	{
	case MOD_SETTING_TOGGLE:
		out.hasMin = true;
		out.hasMax = true;
		out.min = 0.0f;
		out.max = 1.0f;
		out.step = 1.0f;
		return MOD_SETTING_OK;

	case MOD_SETTING_ENUM:
		if (!ModSetting_OptionListValid(raw.options, out.options, reason))
			return MOD_SETTING_BAD;
		out.hasMin = true;
		out.hasMax = true;
		out.min = 0.0f;
		out.max = static_cast<float>(out.options.size() - 1);
		out.step = 1.0f;
		return MOD_SETTING_OK;

	case MOD_SETTING_SLIDER:
		if (!bFiniteMin || !bFiniteMax || !(raw.min < raw.max))
		{
			reason = "slider needs finite min < max";
			return MOD_SETTING_BAD;
		}
		if (!bHasStep)
		{
			reason = "slider needs step > 0";
			return MOD_SETTING_BAD;
		}
		out.hasMin = true;
		out.hasMax = true;
		out.min = raw.min;
		out.max = raw.max;
		out.step = fStep;
		return MOD_SETTING_OK;

	case MOD_SETTING_INT:
		if (raw.hasMin && raw.hasMax && !(raw.min < raw.max))
		{
			reason = "int needs min < max";
			return MOD_SETTING_BAD;
		}
		out.hasMin = raw.hasMin;
		out.hasMax = raw.hasMax;
		out.min = raw.min;
		out.max = raw.max;
		out.step = bHasStep ? fStep : 1.0f;
		return MOD_SETTING_OK;

	case MOD_SETTING_FLOAT:
		if (raw.hasMin && raw.hasMax && !(raw.min < raw.max))
		{
			reason = "float needs min < max";
			return MOD_SETTING_BAD;
		}
		out.hasMin = raw.hasMin;
		out.hasMax = raw.hasMax;
		out.min = raw.min;
		out.max = raw.max;
		out.step = bHasStep ? fStep : 0.0f;
		return MOD_SETTING_OK;

	case MOD_SETTING_TEXT:
	case MOD_SETTING_COLOR:
	default:
		out.hasMin = false;
		out.hasMax = false;
		out.min = 0.0f;
		out.max = 0.0f;
		out.step = 0.0f;
		return MOD_SETTING_OK;
	}
}

inline bool ModSetting_ClampStep(const double value, const double min, const double max, const double step, double& out)
{
	if (!std::isfinite(value))
		return false;
	if (!std::isfinite(min) || !std::isfinite(max) || min > max)
		return false;
	double x = value;
	if (x < min)
		x = min;
	if (x > max)
		x = max;
	if (std::isfinite(step) && step > 0.0)
	{
		const double n = std::floor((x - min) / step + 0.5);
		x = min + n * step;
		if (x < min)
			x = min;
		if (x > max)
			x = max;
		if (std::fabs(x - std::floor(x + 0.5)) < 1.0e-9)
			x = std::floor(x + 0.5);
	}
	out = x;
	return true;
}

struct ModSettingRecord_t
{
	std::string modId;
	std::string conVar;
	std::string label;
	std::string category;
	std::string options;
	std::string helpText;
	std::string defaultValue;
	int type = MOD_SETTING_TEXT;
	bool hasMin = false;
	bool hasMax = false;
	float min = 0.0f;
	float max = 0.0f;
	float step = 0.0f;
	int order = 0;
};

inline std::string ModSetting_StripSeparator(const std::string& text)
{
	std::string out;
	out.reserve(text.size());
	for (const char c : text)
		if (c != 0x1F)
			out.push_back(c);
	return out;
}

inline std::string ModSetting_FormatFloatField(const bool bHas, const float f)
{
	if (!bHas || !std::isfinite(f))
		return "";
	char sz[48];
	snprintf(sz, sizeof(sz), "%.9g", static_cast<double>(f));
	return sz;
}

inline std::string ModSetting_BuildRecord(const ModSettingRecord_t& rec)
{
	std::string fields[12];
	fields[0] = ModSetting_StripSeparator(rec.modId);
	fields[1] = ModSetting_StripSeparator(rec.conVar);
	fields[2] = ModSetting_StripSeparator(rec.label);
	fields[3] = ModSetting_StripSeparator(rec.category);
	fields[4] = ModSetting_TypeName(rec.type);
	fields[5] = ModSetting_FormatFloatField(rec.hasMin, rec.min);
	fields[6] = ModSetting_FormatFloatField(rec.hasMax, rec.max);
	fields[7] = (rec.step > 0.0f && std::isfinite(rec.step)) ? ModSetting_FormatFloatField(true, rec.step) : "";
	fields[8] = std::to_string(rec.order);
	fields[9] = ModSetting_StripSeparator(rec.options);
	fields[10] = ModSetting_StripSeparator(rec.helpText);
	fields[11] = ModSetting_StripSeparator(rec.defaultValue);
	std::string out;
	for (int i = 0; i < 12; ++i)
	{
		if (i)
			out.push_back('\x1F');
		out += fields[i];
	}
	return out;
}

inline bool ModSetting_ParseConfigLine(const char* const pszLine, std::string& name, std::string& value)
{
	name.clear();
	value.clear();
	if (!pszLine)
		return false;
	const char* p = pszLine;
	while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')
		++p;
	if (!*p || (p[0] == '/' && p[1] == '/'))
		return false;
	const char* const pNameStart = p;
	while (*p && *p != ' ' && *p != '\t' && *p != '\r' && *p != '\n' && *p != '"')
		++p;
	const size_t nName = static_cast<size_t>(p - pNameStart);
	if (nName == 0 || nName > 63)
		return false;
	name.assign(pNameStart, nName);
	if (ModSetting_HasControlByte(name) || name.find('"') != std::string::npos)
		return false;
	while (*p == ' ' || *p == '\t')
		++p;
	if (*p == '"')
	{
		++p;
		const char* const pValStart = p;
		while (*p && *p != '"' && *p != '\r' && *p != '\n')
			++p;
		if (*p != '"')
			return false;
		value.assign(pValStart, static_cast<size_t>(p - pValStart));
	}
	else
	{
		const char* const pValStart = p;
		while (*p && *p != '\r' && *p != '\n')
			++p;
		const char* pValEnd = p;
		while (pValEnd > pValStart && (pValEnd[-1] == ' ' || pValEnd[-1] == '\t'))
			--pValEnd;
		value.assign(pValStart, static_cast<size_t>(pValEnd - pValStart));
	}
	if (value.size() > MOD_SETTING_VALUE_MAX || ModSetting_HasControlByte(value) || value.find('"') != std::string::npos)
		return false;
	return true;
}

inline bool ModSetting_FormatConfigLine(const std::string& name, const std::string& value, std::string& out)
{
	if (name.empty() || name.size() > 63 || value.size() > MOD_SETTING_VALUE_MAX)
		return false;
	if (ModSetting_HasControlByte(name) || name.find('"') != std::string::npos || name.find(' ') != std::string::npos)
		return false;
	if (ModSetting_HasControlByte(value) || value.find('"') != std::string::npos)
		return false;
	out = name;
	out += " \"";
	out += value;
	out += "\"\n";
	return true;
}

#endif // PLUGINSYSTEM_MOD_SETTINGS_H
