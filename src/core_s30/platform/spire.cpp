//=============================================================================//
//
// Purpose: master server client for the S30 client.
//
// The wire is frozen (r5fms spec section 3) and shared with the S21 client:
// request and reply field names and JSON types must not change. S30 builds
// send their own release string (SDK_VERSION_S30), so the master server lists
// only servers that serve this client.
//
//=============================================================================//
#include <windows.h>
#include <cstdio>
#include <cstring>
#include "rapidjson/document.h"
#include "rapidjson/stringbuffer.h"
#include "rapidjson/writer.h"
#include "rapidjson/error/en.h"
#include "tier0/basetypes.h"
#include "concommand.h"
#include "http.h"
#include "identity.h"
#include "net_guard.h"
#include "s30_log.h"
#include "spire.h"

static const char s_szDefaultHost[] = "play.r5flowstate.org";
static const size_t kMaxServerListings = 512;
static const size_t kMaxModIds = 64;
static const size_t kMaxModIdLen = 64;

static SRWLOCK s_languageLock = SRWLOCK_INIT;
static char s_szLanguage[33] = "english";

void S30Spire_SetLanguage(const char* pszLanguage)
{
	if (!pszLanguage)
		return;
	const size_t nLen = strnlen(pszLanguage, 33);
	if (!nLen || nLen > 32)
		return;
	for (size_t i = 0; i < nLen; ++i)
	{
		const char c = pszLanguage[i];
		if (!((c >= 'a' && c <= 'z') || c == '_'))
			return;
	}
	AcquireSRWLockExclusive(&s_languageLock);
	memcpy(s_szLanguage, pszLanguage, nLen + 1);
	ReleaseSRWLockExclusive(&s_languageLock);
}

static void Json_ModIdList(const rapidjson::Value& value, const char* pszKey, std::vector<std::string>& out)
{
	const auto it = value.FindMember(pszKey);
	if (it == value.MemberEnd() || !it->value.IsArray())
		return;
	for (const rapidjson::Value& item : it->value.GetArray())
	{
		if (out.size() >= kMaxModIds)
			break;
		if (item.IsString() && item.GetStringLength() && item.GetStringLength() <= kMaxModIdLen)
			out.emplace_back(item.GetString(), item.GetStringLength());
	}
}

void S30Spire_RegisterConVars(void)
{
	int n = 0;
	n += S30ConCommand_RegisterConVar("spire_matchmaking_enabled", "1", "Whether to use the Spire matchmaking server");
	n += S30ConCommand_RegisterConVar("spire_matchmaking_hostname", s_szDefaultHost, "Holds the Spire matchmaking hostname");
	n += S30ConCommand_RegisterConVar("spire_matchmaking_insecure", "0",
		"Reach the Spire matchmaking host over plain HTTP instead of HTTPS (local master servers)");
	n += S30ConCommand_RegisterConVar("spire_showdebuginfo", "0", "Shows debug output for Spire");
	S30Log("[SPIRE] registered %d of 4 convars\n", n);
}

static bool Spire_VarBool(const char* pszName, bool bDefault)
{
	const char* const psz = S30ConCommand_GetString(pszName);
	return psz && psz[0] ? atoi(psz) != 0 : bDefault;
}

const char* S30Spire_HostName(void)
{
	const char* const psz = S30ConCommand_GetString("spire_matchmaking_hostname");
	return psz && psz[0] ? psz : s_szDefaultHost;
}

bool S30Spire_IsEnabled(void)
{
	return !S30Platform_IsOffline() && Spire_VarBool("spire_matchmaking_enabled", true);
}

// A dotted address, never a name: 127.example.net resolves wherever its owner says.
static bool Spire_IsLoopbackHost(const char* pszHost)
{
	if (!_stricmp(pszHost, "localhost"))
		return true;
	unsigned a = 0, b = 0, c = 0, d = 0;
	char chExtra = 0;
	return sscanf_s(pszHost, "%u.%u.%u.%u%c", &a, &b, &c, &d, &chExtra, 1) == 4 && a == 127 && b < 256 && c < 256 && d < 256;
}

static bool Spire_IsCredentialEndpoint(const char* pszEndpoint)
{
	return !strcmp(pszEndpoint, "/spire/session/mint");
}

static bool Spire_IsSensitiveField(const char* pszName)
{
	return !_stricmp(pszName, "token") || !_stricmp(pszName, "platformToken") || !_stricmp(pszName, "password")
		|| !_stricmp(pszName, "key");
}

static void Spire_RedactFields(rapidjson::Value& value, rapidjson::Document::AllocatorType& allocator)
{
	if (value.IsObject())
	{
		for (auto it = value.MemberBegin(); it != value.MemberEnd(); ++it)
		{
			if (it->value.IsString() && Spire_IsSensitiveField(it->name.GetString()))
				it->value.SetString("[redacted]", allocator);
			else
				Spire_RedactFields(it->value, allocator);
		}
	}
	else if (value.IsArray())
	{
		for (rapidjson::Value& item : value.GetArray())
			Spire_RedactFields(item, allocator);
	}
}

// Debug log form of a request: credential members are never written to the log.
static std::string Spire_RedactedJson(const rapidjson::Document& request)
{
	rapidjson::Document copy;
	copy.CopyFrom(request, copy.GetAllocator());
	Spire_RedactFields(copy, copy.GetAllocator());
	rapidjson::StringBuffer buffer;
	rapidjson::Writer<rapidjson::StringBuffer> writer(buffer);
	copy.Accept(writer);
	return std::string(buffer.GetString(), buffer.GetSize());
}

static void Spire_ErrorFrom(const rapidjson::Document& doc, int nStatus, const char* pszErrorText, std::string& message)
{
	if (doc.IsObject())
	{
		const auto it = doc.FindMember("error");
		if (it != doc.MemberEnd() && it->value.IsString())
		{
			message = it->value.GetString();
			return;
		}
	}
	char sz[160];
	snprintf(sz, sizeof(sz), "Failed with status: %d (%s)", nStatus, pszErrorText ? pszErrorText : "unknown error");
	message = sz;
}

static bool Spire_Send(const char* pszEndpoint, const rapidjson::Document& request, rapidjson::Document& reply,
	std::string& message, const char* pszErrorText)
{
	if (!S30Spire_IsEnabled())
	{
		message = "matchmaking disabled";
		return false;
	}

	rapidjson::StringBuffer buffer;
	rapidjson::Writer<rapidjson::StringBuffer> writer(buffer);
	request.Accept(writer);

	const char* const pszHost = S30Spire_HostName();
	const bool bInsecure = Spire_VarBool("spire_matchmaking_insecure", false);
	std::string base = pszHost;
	if (bInsecure && _strnicmp(pszHost, "http://", 7) && _strnicmp(pszHost, "https://", 8))
		base = std::string("http://") + pszHost;
	const std::string host = S30Http_HostOf(base.c_str());
	const bool bPlain = !_strnicmp(base.c_str(), "http://", 7);
	// The platform token is a live EA bearer credential: never in clear text off this PC.
	if (bPlain && Spire_IsCredentialEndpoint(pszEndpoint) && !Spire_IsLoopbackHost(host.c_str()))
	{
		message = "refusing to send sign-in credentials over plain HTTP";
		return false;
	}
	S30NetGuard_AllowHost(host.c_str());

	const bool bDebug = Spire_VarBool("spire_showdebuginfo", false);
	if (bDebug)
	{
		if (Spire_IsCredentialEndpoint(pszEndpoint))
			S30Log("[SPIRE] POST %s%s (body withheld)\n", base.c_str(), pszEndpoint);
		else
			S30Log("[SPIRE] POST %s%s: %s\n", base.c_str(), pszEndpoint, Spire_RedactedJson(request).c_str());
	}

	std::string path = pszEndpoint;
	path += "?language=";
	AcquireSRWLockShared(&s_languageLock);
	path += s_szLanguage;
	ReleaseSRWLockShared(&s_languageLock);
	S30HttpResult_t result;
	if (!S30Http_PostJson(base.c_str(), bInsecure || bPlain, path.c_str(), std::string(buffer.GetString(), buffer.GetSize()), result))
	{
		message = result.nStatus ? result.error : "Failed to reach server: " + result.error;
		return false;
	}
	if (bDebug)
		S30Log("[SPIRE] %s replied %d (%zu bytes)\n", pszEndpoint, result.nStatus, result.body.size());

	reply.Parse<rapidjson::kParseIterativeFlag>(result.body.c_str(), result.body.size());
	if (result.nStatus != 200)
	{
		Spire_ErrorFrom(reply, result.nStatus, pszErrorText, message);
		return false;
	}
	if (reply.HasParseError() || !reply.IsObject())
	{
		message = "invalid reply from the master server";
		return false;
	}
	const auto itSuccess = reply.FindMember("success");
	if (itSuccess == reply.MemberEnd() || !itSuccess->value.IsBool() || !itSuccess->value.GetBool())
	{
		Spire_ErrorFrom(reply, result.nStatus, pszErrorText, message);
		return false;
	}
	return true;
}

static bool Json_String(const rapidjson::Value& obj, const char* pszKey, std::string& out, size_t nMax = 1024)
{
	const auto it = obj.FindMember(pszKey);
	if (it == obj.MemberEnd() || !it->value.IsString() || it->value.GetStringLength() > nMax)
		return false;
	out.assign(it->value.GetString(), it->value.GetStringLength());
	return true;
}

static bool Json_Int(const rapidjson::Value& obj, const char* pszKey, int& out)
{
	const auto it = obj.FindMember(pszKey);
	if (it == obj.MemberEnd() || !it->value.IsInt())
		return false;
	out = it->value.GetInt();
	return true;
}

static bool Json_Bool(const rapidjson::Value& obj, const char* pszKey, bool& out)
{
	const auto it = obj.FindMember(pszKey);
	if (it == obj.MemberEnd() || !it->value.IsBool())
		return false;
	out = it->value.GetBool();
	return true;
}

static bool Spire_ReadListing(const rapidjson::Value& value, S30Server_t& out)
{
	if (!value.IsObject())
		return false;
	const auto itChecksum = value.FindMember("checksum");
	if (itChecksum == value.MemberEnd() || !itChecksum->value.IsUint())
		return false;
	out.checksum = itChecksum->value.GetUint();
	if (!(Json_String(value, "name", out.name, 256) && Json_String(value, "description", out.description)
		&& Json_Bool(value, "hidden", out.hidden) && Json_String(value, "map", out.map, 64)
		&& Json_String(value, "playlist", out.playlist, 64) && Json_String(value, "ip", out.address, 64)
		&& Json_Int(value, "port", out.port) && Json_String(value, "key", out.netKey, 128)
		&& Json_Int(value, "numPlayers", out.numPlayers) && Json_Int(value, "maxPlayers", out.maxPlayers)))
	{
		return false;
	}
	if (out.port <= 0 || out.port > 65535)
		return false;
	Json_Bool(value, "hasPassword", out.hasPassword);
	Json_String(value, "region", out.region, 64);
	Json_Int(value, "tickRate", out.tickRate);
	Json_String(value, "modsProfile", out.modsProfile, 128);
	Json_ModIdList(value, "requiredMods", out.requiredMods);
	Json_ModIdList(value, "allowedMods", out.allowedMods);
	return true;
}

bool S30Spire_GetServerList(std::vector<S30Server_t>& out, std::string& message)
{
	rapidjson::Document request;
	request.SetObject();
	request.AddMember("version", rapidjson::StringRef(SDK_VERSION_S30), request.GetAllocator());
	rapidjson::Document reply;
	if (!Spire_Send("/spire/hosts", request, reply, message, "server list error"))
		return false;

	const auto it = reply.FindMember("servers");
	if (it == reply.MemberEnd() || !it->value.IsArray())
	{
		message = "invalid server list";
		return false;
	}
	out.clear();
	for (const rapidjson::Value& item : it->value.GetArray())
	{
		if (out.size() >= kMaxServerListings)
			break;
		S30Server_t server;
		if (Spire_ReadListing(item, server))
			out.push_back(std::move(server));
	}
	return true;
}

bool S30Spire_ClaimServer(const std::string& token, S30Server_t& out, std::string& message)
{
	rapidjson::Document request;
	request.SetObject();
	auto& allocator = request.GetAllocator();
	request.AddMember("version", rapidjson::StringRef(SDK_VERSION_S30), allocator);
	request.AddMember("token", rapidjson::Value(token.c_str(), static_cast<rapidjson::SizeType>(token.size()), allocator), allocator);
	rapidjson::Document reply;
	if (!Spire_Send("/spire/host/claim", request, reply, message, "server not found"))
		return false;
	const auto it = reply.FindMember("server");
	if (it == reply.MemberEnd() || !Spire_ReadListing(it->value, out))
	{
		message = "invalid server listing";
		return false;
	}
	return true;
}

bool S30Spire_MintSession(uint64_t nAccountId, const char* pszServerAddress, const char* pszPersona,
	const char* pszAuthCode, const char* pszPlatformToken, std::string& token, std::string& message)
{
	rapidjson::Document request;
	request.SetObject();
	auto& allocator = request.GetAllocator();
	// A string: JSON numbers lose precision past 2^53.
	char szId[32];
	snprintf(szId, sizeof(szId), "%llu", static_cast<unsigned long long>(nAccountId));
	request.AddMember("id", rapidjson::Value(szId, allocator), allocator);
	request.AddMember("ip", rapidjson::Value(pszServerAddress ? pszServerAddress : "", allocator), allocator);
	request.AddMember("personaName", rapidjson::Value(pszPersona ? pszPersona : "", allocator), allocator);
	request.AddMember("code", rapidjson::Value(pszAuthCode ? pszAuthCode : "", allocator), allocator);
	request.AddMember("platformToken", rapidjson::Value(pszPlatformToken ? pszPlatformToken : "", allocator), allocator);

	rapidjson::Document reply;
	const bool bOk = Spire_Send("/spire/session/mint", request, reply, message, "platform auth error");
	// The request held a live credential.
	rapidjson::Value& platformToken = request["platformToken"];
	if (platformToken.IsString() && platformToken.GetStringLength())
		SecureZeroMemory(const_cast<char*>(platformToken.GetString()), platformToken.GetStringLength());
	if (!bOk)
		return false;
	if (!Json_String(reply, "token", token, 4096) || token.empty())
	{
		message = "Master server returned no authentication token";
		return false;
	}
	return true;
}

bool S30Spire_GetNotice(S30Notice_t& out, std::string& message)
{
	rapidjson::Document request;
	request.SetObject();
	rapidjson::Document reply;
	if (!Spire_Send("/spire/notice", request, reply, message, "eula fetch error"))
		return false;
	const auto it = reply.FindMember("data");
	if (it == reply.MemberEnd() || !it->value.IsObject() || !Json_String(it->value, "contents", out.contents, 1u << 20))
	{
		message = "schema is invalid";
		return false;
	}
	if (!Json_Int(it->value, "version", out.version))
		out.version = 0;
	if (!Json_String(it->value, "lang", out.language, 32))
		out.language = "english";
	return true;
}
