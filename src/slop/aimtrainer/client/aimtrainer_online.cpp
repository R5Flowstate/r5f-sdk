//=============================================================================//
//
// Purpose: aim trainer online boards, client half. Posts a finished challenge
// run with the player's platform token and fetches public boards from the
// master server. Replies reach the UI VM as bounded key=value lines.
//
//=============================================================================//
#include "core/stdafx.h"
#include "tier0/dbg.h"
#include "tier0/utility.h"
#include "tier1/strtools.h"
#include "tier1/cvar.h"
#include "tier2/curlutils.h"
#include "networksystem/spire.h"
#include "ebisusdk/EbisuSDK.h"
#include "vscript/vsquirrel_s21.h"
#include "vscript/languages/squirrel_re/include/sqobject.h"
#include "vscript/languages/squirrel_re/include/sqstring.h"
#include "rapidjson/document.h"
#include "rapidjson/stringbuffer.h"
#include "rapidjson/writer.h"
#include "slop/aimtrainer/client/aimtrainer_online.h"
#include "slop/aimtrainer/shared/aimtrainer_record_format.h"

#include <atomic>
#include <cctype>
#include <cerrno>
#include <cmath>
#include <cstdlib>
#include <fstream>
#include <mutex>
#include <new>
#include <string>
#include <thread>

static constexpr size_t kAimTOnlineBodyCap = 64 * 1024;
static constexpr size_t kAimTOnlineFieldsCap = 2048;
// Canonical scenario text; the master server creates a board from it on first play.
static constexpr size_t kAimTOnlineScenarioCap = 16 * 1024;
static constexpr size_t kAimTOnlineScenarioIdMax = 96;
static constexpr size_t kAimTOnlinePathMax = 200;
static constexpr size_t kAimTOnlineValueCap = 64;
static constexpr int kAimTOnlineLinesCap = 400;
static constexpr size_t kAimTOnlineReplyCap = 48 * 1024;
static constexpr long kAimTOnlineTimeoutSec = 10;
// A run record rides the submit body as base64; uploads need longer than a board fetch.
static constexpr long kAimTOnlineSubmitTimeoutSec = 45;
static constexpr char kAimTRunDir[] = "platform/aimtrainer/runs";

static std::atomic<bool> s_bBusy{ false };
static std::atomic<bool> s_bDone{ false };
static std::mutex s_ReplyMutex;
static std::string s_szReply;
static int s_nNextRequest = 1;

struct AimTOnlineCap_t
{
	std::string data;
	bool overflow = false;
};

static size_t AimTOnline_WriteCb(char* data, size_t size, size_t nmemb, void* user)
{
	AimTOnlineCap_t* cap = static_cast<AimTOnlineCap_t*>(user);
	if (!cap || !data || size == 0 || nmemb > static_cast<size_t>(-1) / size)
		return 0;
	const size_t add = size * nmemb;
	if (cap->data.size() > kAimTOnlineBodyCap || add > kAimTOnlineBodyCap - cap->data.size())
	{
		cap->overflow = true;
		return 0;
	}
	cap->data.append(data, add);
	return add;
}

static bool AimTOnline_IsUiVm(HSQUIRRELVM v)
{
	if (SQVM_GetVMType_S21(v) != eDLL_T::SCRIPT_UI)
	{
		Warning(eDLL_T::CLIENT, "[AIMT-ONLINE] refused native on a non-UI VM\n");
		return false;
	}
	return true;
}

static bool AimTOnline_ArgString(HSQUIRRELVM v, SQInteger idx, std::string& out, size_t cap)
{
	SQObject obj;
	if (SQ_FAILED(sq_getstackobj(v, idx, &obj)) || sq_type(obj) != OT_STRING || !_string(obj))
		return false;
	const SQChar* s = _stringval(obj);
	if (!s)
		return false;
	const size_t len = strnlen(s, cap + 1);
	if (len > cap)
		return false;
	out.assign(s, len);
	return true;
}

// The master server host comes from a convar; only a bare host[:port] reaches the URL.
static bool AimTOnline_HostOk(const char* host)
{
	if (!host || !host[0] || strlen(host) > 128)
		return false;
	for (const char* c = host; *c; ++c)
	{
		if (!(isalnum(static_cast<unsigned char>(*c)) || *c == '.' || *c == '-' || *c == ':'))
			return false;
	}
	return true;
}

static bool AimTOnline_PathOk(const std::string& path)
{
	static const char kPrefix[] = "/stats/aimt/";
	if (path.size() > kAimTOnlinePathMax || path.compare(0, sizeof(kPrefix) - 1, kPrefix) != 0 || path.find("..") != std::string::npos)
		return false;
	for (const char c : path)
	{
		if (!(isalnum(static_cast<unsigned char>(c)) || strchr("/_.?=&-", c)))
			return false;
	}
	return true;
}

static std::string AimTOnline_Clean(const char* s, size_t len)
{
	std::string out;
	for (size_t i = 0; i < len && out.size() < kAimTOnlineValueCap; ++i)
	{
		const char c = s[i];
		if (c >= 0x20 && c <= 0x7E && c != '|' && c != '=')
			out.push_back(c);
	}
	return out;
}

static std::string AimTOnline_Scalar(const rapidjson::Value& v)
{
	char buf[64];
	if (v.IsString())
		return AimTOnline_Clean(v.GetString(), v.GetStringLength());
	if (v.IsBool())
		return v.GetBool() ? "1" : "0";
	if (v.IsInt64())
	{
		V_snprintf(buf, sizeof(buf), "%lld", static_cast<long long>(v.GetInt64()));
		return buf;
	}
	if (v.IsNumber())
	{
		const double d = v.GetDouble();
		V_snprintf(buf, sizeof(buf), "%.3f", std::isfinite(d) ? d : 0.0);
		return buf;
	}
	return "";
}

// Root scalars become key=value, one-level objects key.sub=value, arrays of
// objects one line per element: row.key=f1=v1|f2=v2.
static void AimTOnline_Flatten(const rapidjson::Value& root, std::string& out)
{
	int lines = 0;
	auto emit = [&](const std::string& line)
	{
		if (lines >= kAimTOnlineLinesCap || out.size() + line.size() + 1 > kAimTOnlineReplyCap)
			return;
		out += line;
		out.push_back('\n');
		++lines;
	};
	for (auto m = root.MemberBegin(); m != root.MemberEnd(); ++m)
	{
		const std::string key = AimTOnline_Clean(m->name.GetString(), m->name.GetStringLength());
		const rapidjson::Value& v = m->value;
		if (v.IsObject())
		{
			for (auto s = v.MemberBegin(); s != v.MemberEnd(); ++s)
			{
				if (!s->value.IsObject() && !s->value.IsArray())
					emit(key + "." + AimTOnline_Clean(s->name.GetString(), s->name.GetStringLength()) + "=" + AimTOnline_Scalar(s->value));
			}
		}
		else if (v.IsArray())
		{
			for (const rapidjson::Value& e : v.GetArray())
			{
				if (e.IsObject())
				{
					std::string row = "row." + key + "=";
					bool first = true;
					for (auto f = e.MemberBegin(); f != e.MemberEnd(); ++f)
					{
						if (f->value.IsObject() || f->value.IsArray())
							continue;
						row += (first ? "" : "|") + AimTOnline_Clean(f->name.GetString(), f->name.GetStringLength()) + ":" + AimTOnline_Scalar(f->value);
						first = false;
					}
					emit(row);
				}
				else if (!e.IsArray())
					emit("item." + key + "=" + AimTOnline_Scalar(e));
			}
		}
		else
			emit(key + "=" + AimTOnline_Scalar(v));
	}
}

static void AimTOnline_Finish(int nRequest, long nHttp, bool bOk, const std::string& szBody)
{
	std::string reply;
	reply.reserve(256 + szBody.size());
	char head[96];
	V_snprintf(head, sizeof(head), "req=%d\nstatus=%ld\n", nRequest, nHttp);
	reply += head;
	std::string flat;
	bool parsed = false;
	if (!szBody.empty())
	{
		rapidjson::Document doc;
		doc.Parse<rapidjson::kParseIterativeFlag>(szBody.c_str(), szBody.size());
		if (!doc.HasParseError() && doc.IsObject())
		{
			AimTOnline_Flatten(doc, flat);
			parsed = true;
		}
	}
	reply += (bOk && parsed) ? "ok=1\n" : "ok=0\n";
	reply += flat;
	{
		std::lock_guard<std::mutex> lock(s_ReplyMutex);
		s_szReply = std::move(reply);
	}
	s_bDone.store(true, std::memory_order_release);
}

static void AimTOnline_Worker(int nRequest, std::string szUrl, std::string szBody, std::string szRecordPath)
{
	AimTOnlineCap_t cap;
	std::string unused;
	curl_slist* slist = nullptr;
	CURLParams params;
	params.verifyPeer = true;
	params.followRedirect = false;
	const long timeout = szRecordPath.empty() ? kAimTOnlineTimeoutSec : kAimTOnlineSubmitTimeoutSec;
	params.timeout = timeout;
	params.writeFunction = reinterpret_cast<void*>(AimTOnline_WriteCb);

	const bool bPost = !szBody.empty();
	CURL* curl = CURLInitRequest(szUrl.c_str(), bPost ? szBody.c_str() : nullptr, unused, slist, params);
	if (!curl)
	{
		if (slist)
			curl_slist_free_all(slist);
		AimTOnline_Finish(nRequest, 0, false, std::string());
		return;
	}
	curl_easy_setopt(curl, CURLOPT_WRITEDATA, &cap);
	curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, AimTOnline_WriteCb);
	// The submit body carries a live platform credential: https only, no redirects.
	curl_easy_setopt(curl, CURLOPT_PROTOCOLS, static_cast<long>(CURLPROTO_HTTPS));
	curl_easy_setopt(curl, CURLOPT_REDIR_PROTOCOLS, static_cast<long>(CURLPROTO_HTTPS));
	curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 0L);
	curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 1L);
	curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 2L);
	curl_easy_setopt(curl, CURLOPT_MAXFILESIZE_LARGE, static_cast<curl_off_t>(kAimTOnlineBodyCap));
	curl_easy_setopt(curl, CURLOPT_TIMEOUT, timeout);
	curl_easy_setopt(curl, CURLOPT_IPRESOLVE, CURL_IPRESOLVE_V4);
	if (!bPost)
		curl_easy_setopt(curl, CURLOPT_HTTPGET, 1L);

	const CURLcode rc = CURLSubmitRequest(curl, slist);
	long http = 0;
	curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &http);
	curl_easy_cleanup(curl);

	const bool ok = rc == CURLE_OK && http == 200 && !cap.overflow;
	if (rc != CURLE_OK)
		Warning(eDLL_T::CLIENT, "[AIMT-ONLINE] request %d failed: curl %d\n", nRequest, static_cast<int>(rc));
	// The server has decided this record (accepted or refused for good); a retry cannot change it.
	if (!szRecordPath.empty() && rc == CURLE_OK && http >= 200 && http < 500 && http != 429)
		DeleteFileA(szRecordPath.c_str());
	AimTOnline_Finish(nRequest, http, ok, cap.overflow ? std::string() : cap.data);
}

static int AimTOnline_Start(const std::string& path, std::string body, std::string recordPath = std::string())
{
	const char* host = spire_matchmaking_hostname.GetString();
	if (!AimTOnline_HostOk(host))
	{
		Warning(eDLL_T::CLIENT, "[AIMT-ONLINE] master server host is not a plain host name\n");
		return 0;
	}
	if (s_bBusy.exchange(true))
		return 0;
	const int nRequest = s_nNextRequest++;
	if (s_nNextRequest > 1000000)
		s_nNextRequest = 1;
	std::string url = std::string("https://") + host + path;
	std::thread(AimTOnline_Worker, nRequest, std::move(url), std::move(body), std::move(recordPath)).detach();
	return nRequest;
}

static bool AimTOnline_ParseNumber(const std::string& s, double& out)
{
	if (s.empty() || s.size() > 32)
		return false;
	char* end = nullptr;
	errno = 0;
	out = strtod(s.c_str(), &end);
	return errno == 0 && end && *end == '\0' && std::isfinite(out);
}

// "key=value;key=value" from script -> the submit JSON. Only known keys pass, and the
// identity fields are added here so script never handles the credential.
static bool AimTOnline_ScenarioIdOk(const std::string& id)
{
	if (id.empty() || id.size() > kAimTOnlineScenarioIdMax || id.find("..") != std::string::npos)
		return false;
	return id.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789_./-") == std::string::npos;
}

static bool AimTOnline_ScenarioTextOk(const std::string& text)
{
	for (const char c : text)
	{
		if (c != '\n' && (c < 32 || c > 126))
			return false;
	}
	return true;
}

static bool AimTOnline_IsTicket(const std::string& s)
{
	return s.size() == 32 && s.find_first_not_of("0123456789abcdef") == std::string::npos;
}

// Reads the run record the local server wrote for this ticket. The path is built from the validated hex id only.
static bool AimTOnline_LoadRecord(const std::string& ticket, std::string& outBytes, std::string& outPath)
{
	if (!AimTOnline_IsTicket(ticket))
		return false;
	outPath = std::string(kAimTRunDir) + "/" + ticket + ".rec";
	std::ifstream f(outPath, std::ios::binary | std::ios::ate);
	if (!f)
	{
		Warning(eDLL_T::CLIENT, "[AIMT-ONLINE] run record %s is missing\n", outPath.c_str());
		return false;
	}
	const std::streamoff size = f.tellg();
	if (size < static_cast<std::streamoff>(sizeof(AimTRecHeader_s)) || size > static_cast<std::streamoff>(AIMTREC_MAX_BYTES))
		return false;
	outBytes.resize(static_cast<size_t>(size));
	f.seekg(0);
	if (!f.read(&outBytes[0], size))
		return false;
	const AimTRecHeader_s* const hdr = reinterpret_cast<const AimTRecHeader_s*>(outBytes.data());
	if (memcmp(hdr->magic, AIMTREC_MAGIC, sizeof(hdr->magic)) != 0 || hdr->version != AIMTREC_VERSION)
		return false;
	char hex[33];
	for (int i = 0; i < 16; ++i)
		V_snprintf(hex + i * 2, 3, "%02x", hdr->ticket[i]);
	return ticket == hex;
}

static bool AimTOnline_BuildSubmit(const std::string& fields, const std::string& scenarioId,
	const std::string& scenario, std::string& outJson, std::string& outRecordPath)
{
	static const char* const kNumbers[] = { "score", "kills", "hits", "shots", "overshots", "deaths", "reloads", "damage",
		"damagePossible", "damageTaken", "distance", "elapsed", "mbs", "mirror", "antimirror", "sync", "strafeTime" };
	static const char* const kInts[] = { "kills", "hits", "shots", "overshots", "deaths", "reloads" };

	if (!g_NucleusID || *g_NucleusID == 0 || !g_PersonaName)
		return false;
	const char* token = EbisuSDK_GetPlatformToken();
	if (!token || !token[0])
		return false;

	rapidjson::Document doc;
	doc.SetObject();
	rapidjson::Document::AllocatorType& a = doc.GetAllocator();
	char idStr[32];
	V_snprintf(idStr, sizeof(idStr), "%llu", static_cast<unsigned long long>(*g_NucleusID));
	doc.AddMember("id", rapidjson::Value(idStr, a), a);
	doc.AddMember("personaName", rapidjson::Value(g_PersonaName, static_cast<rapidjson::SizeType>(strnlen(g_PersonaName, MAX_PERSONA_NAME_LEN)), a), a);
	doc.AddMember("platformToken", rapidjson::Value(token, a), a);

	int seen = 0;
	size_t start = 0;
	while (start < fields.size())
	{
		size_t end = fields.find(';', start);
		if (end == std::string::npos)
			end = fields.size();
		const std::string pair = fields.substr(start, end - start);
		start = end + 1;
		const size_t eq = pair.find('=');
		if (eq == std::string::npos || eq == 0)
			return false;
		const std::string key = pair.substr(0, eq);
		const std::string val = pair.substr(eq + 1);
		if (key == "hash")
		{
			if (val.size() != 8 || val.find_first_not_of("0123456789abcdef") != std::string::npos)
				return false;
			doc.AddMember("hash", rapidjson::Value(val.c_str(), a), a);
			++seen;
			continue;
		}
		if (key == "ticket")
		{
			std::string bytes;
			if (doc.HasMember("ticket") || !AimTOnline_LoadRecord(val, bytes, outRecordPath))
				continue;
			const std::string b64 = Base64Encode(bytes);
			doc.AddMember("ticket", rapidjson::Value(val.c_str(), a), a);
			doc.AddMember("record", rapidjson::Value(b64.c_str(), static_cast<rapidjson::SizeType>(b64.size()), a), a);
			continue;
		}
		if (key == "weapon")
		{
			if (val.size() > 48 || val.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789_") != std::string::npos)
				return false;
			doc.AddMember("weapon", rapidjson::Value(val.c_str(), a), a);
			continue;
		}
		bool known = false;
		for (const char* n : kNumbers)
			known = known || key == n;
		if (!known || doc.HasMember(key.c_str()))
			return false;
		double d = 0.0;
		if (!AimTOnline_ParseNumber(val, d) || fabs(d) > 1e9)
			return false;
		bool isInt = false;
		for (const char* n : kInts)
			isInt = isInt || key == n;
		rapidjson::Value name(key.c_str(), a);
		if (isInt)
			doc.AddMember(name, rapidjson::Value(static_cast<int64_t>(d)), a);
		else
			doc.AddMember(name, rapidjson::Value(d), a);
	}
	if (seen != 1)
		return false;
	if (!scenario.empty())
	{
		if (!AimTOnline_ScenarioIdOk(scenarioId) || !AimTOnline_ScenarioTextOk(scenario))
			return false;
		doc.AddMember("scenarioId", rapidjson::Value(scenarioId.c_str(), a), a);
		doc.AddMember("scenario", rapidjson::Value(scenario.c_str(), static_cast<rapidjson::SizeType>(scenario.size()), a), a);
	}

	rapidjson::StringBuffer sb;
	rapidjson::Writer<rapidjson::StringBuffer> w(sb);
	doc.Accept(w);
	outJson.assign(sb.GetString(), sb.GetSize());
	return true;
}

static SQRESULT UIScript_AimT_OnlineSubmit(HSQUIRRELVM v)
{
	std::string fields;
	std::string scenarioId;
	std::string scenario;
	std::string body;
	std::string recordPath;
	int nRequest = 0;
	if (AimTOnline_IsUiVm(v) && AimTOnline_ArgString(v, 2, fields, kAimTOnlineFieldsCap)
		&& AimTOnline_ArgString(v, 3, scenarioId, kAimTOnlineScenarioIdMax)
		&& AimTOnline_ArgString(v, 4, scenario, kAimTOnlineScenarioCap)
		&& AimTOnline_BuildSubmit(fields, scenarioId, scenario, body, recordPath))
		nRequest = AimTOnline_Start("/stats/aimt/submit", std::move(body), std::move(recordPath));
	sq_pushinteger(v, nRequest);
	return SQ_OK;
}

// Asks the master server for a run ticket on a scenario version; the reply carries ticket= and seed=.
static SQRESULT UIScript_AimT_OnlineTicket(HSQUIRRELVM v)
{
	std::string hash;
	int nRequest = 0;
	if (AimTOnline_IsUiVm(v) && AimTOnline_ArgString(v, 2, hash, 8) && hash.size() == 8
		&& hash.find_first_not_of("0123456789abcdef") == std::string::npos
		&& g_NucleusID && *g_NucleusID != 0 && g_PersonaName)
	{
		const char* token = EbisuSDK_GetPlatformToken();
		if (token && token[0])
		{
			rapidjson::Document doc;
			doc.SetObject();
			rapidjson::Document::AllocatorType& a = doc.GetAllocator();
			char idStr[32];
			V_snprintf(idStr, sizeof(idStr), "%llu", static_cast<unsigned long long>(*g_NucleusID));
			doc.AddMember("id", rapidjson::Value(idStr, a), a);
			doc.AddMember("personaName", rapidjson::Value(g_PersonaName, static_cast<rapidjson::SizeType>(strnlen(g_PersonaName, MAX_PERSONA_NAME_LEN)), a), a);
			doc.AddMember("platformToken", rapidjson::Value(token, a), a);
			doc.AddMember("hash", rapidjson::Value(hash.c_str(), a), a);
			rapidjson::StringBuffer sb;
			rapidjson::Writer<rapidjson::StringBuffer> w(sb);
			doc.Accept(w);
			nRequest = AimTOnline_Start("/stats/aimt/ticket", std::string(sb.GetString(), sb.GetSize()));
		}
	}
	sq_pushinteger(v, nRequest);
	return SQ_OK;
}

static SQRESULT UIScript_AimT_OnlineFetch(HSQUIRRELVM v)
{
	std::string path;
	int nRequest = 0;
	if (AimTOnline_IsUiVm(v) && AimTOnline_ArgString(v, 2, path, kAimTOnlinePathMax) && AimTOnline_PathOk(path))
		nRequest = AimTOnline_Start(path, std::string());
	sq_pushinteger(v, nRequest);
	return SQ_OK;
}

// Empty until the request in flight completes; then its reply, once.
static SQRESULT UIScript_AimT_OnlinePoll(HSQUIRRELVM v)
{
	std::string reply;
	if (AimTOnline_IsUiVm(v) && s_bDone.exchange(false, std::memory_order_acq_rel))
	{
		{
			std::lock_guard<std::mutex> lock(s_ReplyMutex);
			reply.swap(s_szReply);
		}
		s_bBusy.store(false, std::memory_order_release);
	}
	sq_pushstring(v, reply.c_str(), static_cast<SQInteger>(reply.size()));
	return SQ_OK;
}

static SQRESULT UIScript_AimT_OnlineAccount(HSQUIRRELVM v)
{
	char idStr[32] = "";
	if (AimTOnline_IsUiVm(v) && g_NucleusID && *g_NucleusID != 0)
		V_snprintf(idStr, sizeof(idStr), "%llu", static_cast<unsigned long long>(*g_NucleusID));
	sq_pushstring(v, idStr, -1);
	return SQ_OK;
}

void AimTOnline_RegisterUIFunctions(CSquirrelVM* s)
{
	if (!s)
	{
		Warning(eDLL_T::CLIENT, "[AIMT-ONLINE] UI VM null; natives not registered\n");
		return;
	}

	struct Reg_s
	{
		const char* name;
		void* func;
		const char* ret;
		const char* params;
	};

	static const Reg_s kReg[] =
	{
		{ "AimT_OnlineSubmit", reinterpret_cast<void*>(UIScript_AimT_OnlineSubmit), "int", "string fields, string scenarioId, string scenario" },
		{ "AimT_OnlineFetch", reinterpret_cast<void*>(UIScript_AimT_OnlineFetch), "int", "string path" },
		{ "AimT_OnlineTicket", reinterpret_cast<void*>(UIScript_AimT_OnlineTicket), "int", "string hash" },
		{ "AimT_OnlinePoll", reinterpret_cast<void*>(UIScript_AimT_OnlinePoll), "string", "" },
		{ "AimT_OnlineAccount", reinterpret_cast<void*>(UIScript_AimT_OnlineAccount), "string", "" },
	};

	for (const Reg_s& n : kReg)
	{
		if (Script_RegisterFuncTC_S21(s, n.name, n.func, n.ret, n.params) == SQ_ERROR)
			Warning(eDLL_T::CLIENT, "[S21-REG] %s registration FAILED\n", n.name);
	}
}
