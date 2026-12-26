#include "engine_mod_manifest.h"
#include "rapidjson/document.h"
#include <stdio.h>
#include <string.h>

static bool AsciiAll(const char* s, size_t n)
{
	for (size_t i = 0; i < n; ++i)
	{
		const unsigned char c = (unsigned char)s[i];
		if (c < 0x20 || c > 0x7e)
			return false;
	}
	return true;
}

bool EngineMod_IdOk(const char* s, size_t n)
{
	if (!s || n < 3 || n > 32)
		return false;
	for (size_t i = 0; i < n; ++i)
	{
		const char c = s[i];
		if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_'))
			return false;
	}
	return strstr(s, "__") != nullptr;
}

bool EngineMod_VersionOk(const char* s, size_t n)
{
	if (!s || n < 5 || n > 23)
		return false;
	int parts = 0;
	size_t start = 0;
	for (size_t i = 0; i <= n; ++i)
	{
		if (i < n && s[i] != '.')
		{
			if (s[i] < '0' || s[i] > '9')
				return false;
			continue;
		}
		if (i == start || i - start > 6)
			return false;
		++parts;
		start = i + 1;
	}
	return parts == 3;
}

bool EngineMod_ShaOk(const char* s, size_t n)
{
	if (!s || n != 64)
		return false;
	for (size_t i = 0; i < 64; ++i)
	{
		const char c = s[i];
		if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f')))
			return false;
	}
	return true;
}

bool EngineMod_DateOk(const char* s, size_t n)
{
	if (!s || n != 10 || s[4] != '-' || s[7] != '-')
		return false;
	for (size_t i = 0; i < 10; ++i)
	{
		if (i == 4 || i == 7)
			continue;
		if (s[i] < '0' || s[i] > '9')
			return false;
	}
	int mon = (s[5] - '0') * 10 + (s[6] - '0');
	int day = (s[8] - '0') * 10 + (s[9] - '0');
	return mon >= 1 && mon <= 12 && day >= 1 && day <= 31;
}

bool EngineMod_FileNameOk(const char* s, size_t n)
{
	if (!s || n < 1 || n > 64)
		return false;
	if (s[0] == '.' || s[n - 1] == '.')
		return false;
	for (size_t i = 0; i < n; ++i)
	{
		const char c = s[i];
		const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '-' || c == '.';
		if (!ok)
			return false;
	}
	if (n < 4 || s[n - 4] != '.' || (s[n - 3] != 'd' && s[n - 3] != 'D') || (s[n - 2] != 'l' && s[n - 2] != 'L') || (s[n - 1] != 'l' && s[n - 1] != 'L'))
		return false;
	return true;
}

static bool StrField(const rapidjson::Value& obj, const char* key, std::string& out, size_t maxLen)
{
	if (!obj.IsObject() || !obj.HasMember(key) || !obj[key].IsString())
		return false;
	const rapidjson::Value& v = obj[key];
	const uint32_t n = v.GetStringLength();
	const char* s = v.GetString();
	if (!s || strlen(s) != n || n == 0 || n > maxLen || !AsciiAll(s, n))
		return false;
	out.assign(s, n);
	return true;
}

static bool ProductField(const rapidjson::Value& obj, const char* key, EngineModProduct_t& out, std::string& err)
{
	out = EngineModProduct_t();
	if (!obj.HasMember(key))
		return true;
	const rapidjson::Value& p = obj[key];
	if (!p.IsObject())
	{
		err = std::string(key) + " must be an object";
		return false;
	}
	if (!StrField(p, "file", out.file, 64) || !EngineMod_FileNameOk(out.file.c_str(), out.file.size()))
	{
		err = std::string(key) + ".file is invalid";
		return false;
	}
	if (!StrField(p, "sha256", out.sha256, 64) || !EngineMod_ShaOk(out.sha256.c_str(), out.sha256.size()))
	{
		err = std::string(key) + ".sha256 is invalid";
		return false;
	}
	if (!p.HasMember("size") || !p["size"].IsUint64())
	{
		err = std::string(key) + ".size is invalid";
		return false;
	}
	out.size = p["size"].GetUint64();
	if (out.size == 0 || out.size > ENGINE_MOD_MAX_DLL_BYTES)
	{
		err = std::string(key) + ".size is out of range";
		return false;
	}
	if (!p.HasMember("builds") || !p["builds"].IsArray() || p["builds"].Size() == 0 || p["builds"].Size() > ENGINE_MOD_MAX_PRODUCT_BUILDS)
	{
		err = std::string(key) + ".builds is invalid";
		return false;
	}
	for (rapidjson::SizeType i = 0; i < p["builds"].Size(); ++i)
	{
		if (!p["builds"][i].IsUint())
		{
			err = std::string(key) + ".builds entry is invalid";
			return false;
		}
		out.builds.push_back(p["builds"][i].GetUint());
	}
	out.present = true;
	return true;
}

bool EngineMod_ParseManifest(const char* json, size_t len, EngineModManifest_t& out, std::string& err)
{
	out = EngineModManifest_t();
	err.clear();
	if (!json || len == 0 || len > ENGINE_MOD_MANIFEST_MAX_BYTES)
	{
		err = "manifest size";
		return false;
	}
	rapidjson::Document doc;
	doc.Parse(json, len);
	if (doc.HasParseError() || !doc.IsObject())
	{
		err = "manifest is not a JSON object";
		return false;
	}
	if (!StrField(doc, "id", out.id, 32) || !EngineMod_IdOk(out.id.c_str(), out.id.size()))
	{
		err = "manifest id is invalid";
		return false;
	}
	if (!StrField(doc, "version", out.version, 24) || !EngineMod_VersionOk(out.version.c_str(), out.version.size()))
	{
		err = "manifest version is invalid";
		return false;
	}
	if (!doc.HasMember("api") || !doc["api"].IsInt() || doc["api"].GetInt() != ENGINE_MOD_API)
	{
		err = "manifest api is unsupported";
		return false;
	}
	out.api = doc["api"].GetInt();
	if (!doc.HasMember("products") || !doc["products"].IsObject())
	{
		err = "manifest products is missing";
		return false;
	}
	const rapidjson::Value& products = doc["products"];
	if (!ProductField(products, "client", out.client, err))
		return false;
	if (!ProductField(products, "server", out.server, err))
		return false;
	if (!out.client.present && !out.server.present)
	{
		err = "manifest lists no product";
		return false;
	}
	if (out.extra.empty() && doc.HasMember("extra"))
	{
		const rapidjson::Value& extras = doc["extra"];
		if (!extras.IsArray() || extras.Size() > ENGINE_MOD_MAX_EXTRA_DLLS)
		{
			err = "manifest extra is invalid";
			return false;
		}
		for (rapidjson::SizeType i = 0; i < extras.Size(); ++i)
		{
			const rapidjson::Value& e = extras[i];
			if (!e.IsObject())
			{
				err = "manifest extra entry is invalid";
				return false;
			}
			EngineModExtra_t x;
			if (!StrField(e, "file", x.file, 64) || !EngineMod_FileNameOk(x.file.c_str(), x.file.size()))
			{
				err = "manifest extra file is invalid";
				return false;
			}
			if (!StrField(e, "sha256", x.sha256, 64) || !EngineMod_ShaOk(x.sha256.c_str(), x.sha256.size()))
			{
				err = "manifest extra sha256 is invalid";
				return false;
			}
			if (!e.HasMember("size") || !e["size"].IsUint64() || e["size"].GetUint64() == 0 || e["size"].GetUint64() > ENGINE_MOD_MAX_DLL_BYTES)
			{
				err = "manifest extra size is invalid";
				return false;
			}
			x.size = e["size"].GetUint64();
			for (const EngineModExtra_t& prev : out.extra)
			{
				if (_stricmp(prev.file.c_str(), x.file.c_str()) == 0)
				{
					err = "manifest extra duplicates a file";
					return false;
				}
			}
			if ((out.client.present && _stricmp(out.client.file.c_str(), x.file.c_str()) == 0) || (out.server.present && _stricmp(out.server.file.c_str(), x.file.c_str()) == 0))
			{
				err = "manifest extra duplicates a product file";
				return false;
			}
			out.extra.push_back(x);
		}
	}
	return true;
}

bool EngineMod_ParsePolicy(const char* json, size_t len, EngineModPolicy_t& out, std::string& err)
{
	out = EngineModPolicy_t();
	err.clear();
	if (!json || len == 0 || len > ENGINE_MOD_POLICY_MAX_BYTES)
	{
		err = "policy size";
		return false;
	}
	rapidjson::Document doc;
	doc.Parse(json, len);
	if (doc.HasParseError() || !doc.IsObject())
	{
		err = "policy is not a JSON object";
		return false;
	}
	if (!doc.HasMember("v") || !doc["v"].IsInt() || doc["v"].GetInt() != 1)
	{
		err = "policy version";
		return false;
	}
	if (!doc.HasMember("enabled") || !doc["enabled"].IsBool())
	{
		err = "policy enabled";
		return false;
	}
	out.enabled = doc["enabled"].GetBool();
	if (!doc.HasMember("approvals") || !doc["approvals"].IsArray() || doc["approvals"].Size() > ENGINE_MOD_MAX_APPROVALS)
	{
		err = "policy approvals";
		return false;
	}
	for (rapidjson::SizeType i = 0; i < doc["approvals"].Size(); ++i)
	{
		const rapidjson::Value& e = doc["approvals"][i];
		if (!e.IsObject())
		{
			err = "policy approval entry";
			return false;
		}
		EngineModApproval_t a;
		if (!StrField(e, "id", a.id, 32) || !EngineMod_IdOk(a.id.c_str(), a.id.size()))
		{
			err = "policy approval id";
			return false;
		}
		if (!StrField(e, "version", a.version, 24) || !EngineMod_VersionOk(a.version.c_str(), a.version.size()))
		{
			err = "policy approval version";
			return false;
		}
		if (!StrField(e, "product", a.product, 8) || (a.product != "client" && a.product != "server"))
		{
			err = "policy approval product";
			return false;
		}
		if (!StrField(e, "sha256", a.sha256, 64) || !EngineMod_ShaOk(a.sha256.c_str(), a.sha256.size()))
		{
			err = "policy approval sha256";
			return false;
		}
		if (!StrField(e, "date", a.date, 10) || !EngineMod_DateOk(a.date.c_str(), a.date.size()))
		{
			err = "policy approval date";
			return false;
		}
		out.approvals.push_back(a);
	}
	return true;
}

bool EngineMod_Approved(const EngineModPolicy_t& policy, const char* id, const char* version, const char* product, const char* sha256)
{
	if (!id || !version || !product || !sha256)
		return false;
	for (const EngineModApproval_t& a : policy.approvals)
	{
		if (a.id == id && a.version == version && a.product == product && a.sha256 == sha256)
			return true;
	}
	return false;
}

bool EngineMod_FormatAttestToken(const char* id, const char* sha8, char* out, size_t cap)
{
	if (!id || !sha8 || !out || cap < 4)
		return false;
	const int n = _snprintf_s(out, cap, _TRUNCATE, "e:%s@%s", id, sha8);
	return n > 0 && (size_t)n < cap;
}

bool EngineMod_IsAttestToken(const char* tok, size_t n)
{
	if (!tok || n < 4 + 3 + 1 + 8 || tok[0] != 'e' || tok[1] != ':')
		return false;
	size_t idLen = 0;
	size_t at = 0;
	for (size_t i = 2; i < n; ++i)
	{
		if (tok[i] == '@')
		{
			at = i;
			break;
		}
		const char c = tok[i];
		if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_'))
			return false;
		++idLen;
	}
	if (!at || idLen < 3 || idLen > 32)
		return false;
	if (n - at - 1 != 8)
		return false;
	for (size_t i = at + 1; i < n; ++i)
	{
		const char c = tok[i];
		if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F')))
			return false;
	}
	return true;
}

bool EngineMod_AttestTokenParts(const char* tok, size_t n, char* id, size_t idCap, char* sha8, size_t sha8Cap)
{
	if (!EngineMod_IsAttestToken(tok, n) || !id || !sha8 || idCap < 4 || sha8Cap < 9)
		return false;
	const char* at = (const char*)memchr(tok + 2, '@', n - 2);
	if (!at)
		return false;
	const size_t idLen = (size_t)(at - (tok + 2));
	if (idLen + 1 > idCap)
		return false;
	memcpy(id, tok + 2, idLen);
	id[idLen] = 0;
	memcpy(sha8, at + 1, 8);
	sha8[8] = 0;
	return true;
}
