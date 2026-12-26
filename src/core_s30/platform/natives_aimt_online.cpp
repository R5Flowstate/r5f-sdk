//=============================================================================//
//
// Purpose: aim trainer online boards, S30 UI VM. Posts a finished challenge
// run with the player's platform token and fetches public boards from the
// master server. Replies reach script as bounded key=value lines, one request
// at a time.
//
//=============================================================================//
#include <windows.h>
#include <cctype>
#include <cerrno>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include "rapidjson/document.h"
#include "rapidjson/stringbuffer.h"
#include "rapidjson/writer.h"
#include "slop/aimtrainer/shared/aimtrainer_record_format.h"
#include "identity.h"
#include "natives_http.h"
#include "net_guard.h"
#include "natives.h"
#include "s30_log.h"
#include "script_natives.h"
#include "spire.h"

static const size_t kBodyCap = 64 * 1024;
static const size_t kFieldsCap = 2048;
static const size_t kScenarioCap = 16 * 1024;
static const size_t kScenarioIdMax = 96;
static const size_t kPathMax = 200;
static const size_t kValueCap = 64;
static const int kLinesCap = 400;
static const size_t kReplyCap = 48 * 1024;
static const int kTimeoutMs = 10000;
// A run record rides the submit body as base64; uploads need longer than a board fetch.
static const int kSubmitTimeoutMs = 45000;
static const size_t kPersonaMax = 64;
static const char kRunDir[] = "platform\\aimtrainer\\runs";

static volatile LONG s_bBusy = 0;
static volatile LONG s_bDone = 0;
static SRWLOCK s_lock = SRWLOCK_INIT;
static std::string s_reply; // under s_lock
static int s_nNextRequest = 1;

struct AimTJob_t
{
	int nRequest;
	std::string host;
	std::string path;
	std::string body;
	std::string recordPath;
};

static std::string AimT_Clean(const char* psz, size_t nLen)
{
	std::string out;
	for (size_t i = 0; i < nLen && out.size() < kValueCap; ++i)
	{
		const char c = psz[i];
		if (c >= 0x20 && c <= 0x7E && c != '|' && c != '=')
			out.push_back(c);
	}
	return out;
}

static std::string AimT_Scalar(const rapidjson::Value& v)
{
	char sz[64];
	if (v.IsString())
		return AimT_Clean(v.GetString(), v.GetStringLength());
	if (v.IsBool())
		return v.GetBool() ? "1" : "0";
	if (v.IsInt64())
	{
		snprintf(sz, sizeof(sz), "%lld", static_cast<long long>(v.GetInt64()));
		return sz;
	}
	if (v.IsNumber())
	{
		const double d = v.GetDouble();
		snprintf(sz, sizeof(sz), "%.3f", std::isfinite(d) ? d : 0.0);
		return sz;
	}
	return "";
}

// Root scalars become key=value, one-level objects key.sub=value, arrays of
// objects one line per element: row.key=f1:v1|f2:v2.
static void AimT_Flatten(const rapidjson::Value& root, std::string& out)
{
	int nLines = 0;
	auto emit = [&](const std::string& line)
	{
		if (nLines >= kLinesCap || out.size() + line.size() + 1 > kReplyCap)
			return;
		out += line;
		out.push_back('\n');
		++nLines;
	};
	for (auto m = root.MemberBegin(); m != root.MemberEnd(); ++m)
	{
		const std::string key = AimT_Clean(m->name.GetString(), m->name.GetStringLength());
		const rapidjson::Value& v = m->value;
		if (v.IsObject())
		{
			for (auto s = v.MemberBegin(); s != v.MemberEnd(); ++s)
			{
				if (!s->value.IsObject() && !s->value.IsArray())
					emit(key + "." + AimT_Clean(s->name.GetString(), s->name.GetStringLength()) + "=" + AimT_Scalar(s->value));
			}
		}
		else if (v.IsArray())
		{
			for (const rapidjson::Value& e : v.GetArray())
			{
				if (e.IsObject())
				{
					std::string row = "row." + key + "=";
					bool bFirst = true;
					for (auto f = e.MemberBegin(); f != e.MemberEnd(); ++f)
					{
						if (f->value.IsObject() || f->value.IsArray())
							continue;
						row += (bFirst ? "" : "|") + AimT_Clean(f->name.GetString(), f->name.GetStringLength()) + ":" + AimT_Scalar(f->value);
						bFirst = false;
					}
					emit(row);
				}
				else if (!e.IsArray())
					emit("item." + key + "=" + AimT_Scalar(e));
			}
		}
		else
			emit(key + "=" + AimT_Scalar(v));
	}
}

static void AimT_Finish(int nRequest, int nHttp, bool bOk, const std::string& body)
{
	char szHead[96];
	snprintf(szHead, sizeof(szHead), "req=%d\nstatus=%d\n", nRequest, nHttp);
	std::string reply = szHead;
	std::string flat;
	bool bParsed = false;
	if (!body.empty())
	{
		rapidjson::Document doc;
		doc.Parse<rapidjson::kParseIterativeFlag>(body.c_str(), body.size());
		if (!doc.HasParseError() && doc.IsObject())
		{
			AimT_Flatten(doc, flat);
			bParsed = true;
		}
	}
	reply += (bOk && bParsed) ? "ok=1\n" : "ok=0\n";
	reply += flat;
	AcquireSRWLockExclusive(&s_lock);
	s_reply.swap(reply);
	ReleaseSRWLockExclusive(&s_lock);
	InterlockedExchange(&s_bDone, 1);
}

static DWORD WINAPI AimT_Worker(LPVOID pParam)
{
	AimTJob_t* const pJob = static_cast<AimTJob_t*>(pParam);
	S30HttpsReply_t reply;
	S30NetGuard_AllowHost(pJob->host.c_str());
	const bool bTransport = S30Https_Request(pJob->host.c_str(), pJob->path.c_str(), pJob->body, kBodyCap,
		pJob->recordPath.empty() ? kTimeoutMs : kSubmitTimeoutMs, reply);
	if (!bTransport && !reply.nStatus)
		S30Log("[AIMT-ONLINE] request %d failed to reach the master server\n", pJob->nRequest);
	// The server has decided this record (accepted or refused for good); a retry cannot change it.
	if (!pJob->recordPath.empty() && bTransport && reply.nStatus >= 200 && reply.nStatus < 500 && reply.nStatus != 429)
		DeleteFileA(pJob->recordPath.c_str());
	AimT_Finish(pJob->nRequest, reply.nStatus, bTransport && reply.nStatus == 200, reply.bOverflow ? std::string() : reply.body);
	delete pJob;
	return 0;
}

// The master server host from spire_matchmaking_hostname, as a bare host name.
static bool AimT_Host(std::string& out)
{
	const char* psz = S30Spire_HostName();
	if (!psz)
		return false;
	if (!_strnicmp(psz, "https://", 8))
		psz += 8;
	else if (strstr(psz, "://"))
		return false;
	out = psz;
	if (out.empty() || out.size() > 128)
		return false;
	for (const char c : out)
	{
		if (!(isalnum(static_cast<unsigned char>(c)) || c == '.' || c == '-'))
			return false;
	}
	return true;
}

static int AimT_Start(const char* pszPath, std::string body, std::string recordPath = std::string())
{
	std::string host;
	if (!S30Spire_IsEnabled() || !AimT_Host(host))
	{
		S30Log("[AIMT-ONLINE] master server disabled or not a plain https host name\n");
		return 0;
	}
	if (InterlockedCompareExchange(&s_bBusy, 1, 0) != 0)
		return 0;
	const int nRequest = s_nNextRequest++;
	if (s_nNextRequest > 1000000)
		s_nNextRequest = 1;
	AimTJob_t* const pJob = new AimTJob_t{ nRequest, host, pszPath, std::move(body), std::move(recordPath) };
	const HANDLE hThread = CreateThread(nullptr, 0, AimT_Worker, pJob, 0, nullptr);
	if (!hThread)
	{
		delete pJob;
		InterlockedExchange(&s_bBusy, 0);
		return 0;
	}
	CloseHandle(hThread);
	return nRequest;
}

static bool AimT_PathOk(const std::string& path)
{
	static const char kPrefix[] = "/stats/aimt/";
	if (path.size() > kPathMax || path.compare(0, sizeof(kPrefix) - 1, kPrefix) != 0 || path.find("..") != std::string::npos)
		return false;
	for (const char c : path)
	{
		if (!(isalnum(static_cast<unsigned char>(c)) || strchr("/_.?=&-", c)))
			return false;
	}
	return true;
}

static bool AimT_ParseNumber(const std::string& s, double& out)
{
	if (s.empty() || s.size() > 32)
		return false;
	char* pEnd = nullptr;
	errno = 0;
	out = strtod(s.c_str(), &pEnd);
	return errno == 0 && pEnd && *pEnd == '\0' && std::isfinite(out);
}

static bool AimT_ScenarioIdOk(const std::string& id)
{
	if (id.empty() || id.size() > kScenarioIdMax || id.find("..") != std::string::npos)
		return false;
	return id.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789_./-") == std::string::npos;
}

static bool AimT_ScenarioTextOk(const std::string& text)
{
	for (const char c : text)
	{
		if (c != '\n' && (c < 32 || c > 126))
			return false;
	}
	return true;
}

static bool AimT_IsTicket(const std::string& s)
{
	return s.size() == 32 && s.find_first_not_of("0123456789abcdef") == std::string::npos;
}

static std::string AimT_Base64(const std::string& in)
{
	static const char s_szTable[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
	std::string out;
	out.reserve(((in.size() + 2) / 3) * 4);
	size_t i = 0;
	for (; i + 2 < in.size(); i += 3)
	{
		const uint32_t n = (static_cast<uint8_t>(in[i]) << 16) | (static_cast<uint8_t>(in[i + 1]) << 8) | static_cast<uint8_t>(in[i + 2]);
		out += s_szTable[(n >> 18) & 63];
		out += s_szTable[(n >> 12) & 63];
		out += s_szTable[(n >> 6) & 63];
		out += s_szTable[n & 63];
	}
	if (i < in.size())
	{
		uint32_t n = static_cast<uint8_t>(in[i]) << 16;
		if (i + 1 < in.size())
			n |= static_cast<uint8_t>(in[i + 1]) << 8;
		out += s_szTable[(n >> 18) & 63];
		out += s_szTable[(n >> 12) & 63];
		out += i + 1 < in.size() ? s_szTable[(n >> 6) & 63] : '=';
		out += '=';
	}
	return out;
}

// Reads the run record the local server wrote for this ticket. The path is built from the validated hex id only.
static bool AimT_LoadRecord(const std::string& ticket, std::string& outBytes, std::string& outPath)
{
	if (!AimT_IsTicket(ticket))
		return false;
	outPath = std::string(kRunDir) + "\\" + ticket + ".rec";
	const HANDLE h = CreateFileA(outPath.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
	if (h == INVALID_HANDLE_VALUE)
	{
		S30Log("[AIMT-ONLINE] run record %s is missing\n", outPath.c_str());
		return false;
	}
	LARGE_INTEGER size;
	bool bOk = GetFileSizeEx(h, &size) && size.QuadPart >= static_cast<LONGLONG>(sizeof(AimTRecHeader_s))
		&& size.QuadPart <= static_cast<LONGLONG>(AIMTREC_MAX_BYTES);
	if (bOk)
	{
		outBytes.resize(static_cast<size_t>(size.QuadPart));
		DWORD nRead = 0;
		bOk = ReadFile(h, &outBytes[0], static_cast<DWORD>(outBytes.size()), &nRead, nullptr) && nRead == outBytes.size();
	}
	CloseHandle(h);
	if (!bOk)
		return false;
	const AimTRecHeader_s* const pHeader = reinterpret_cast<const AimTRecHeader_s*>(outBytes.data());
	if (memcmp(pHeader->magic, AIMTREC_MAGIC, sizeof(pHeader->magic)) != 0 || pHeader->version != AIMTREC_VERSION)
		return false;
	char szHex[33];
	for (int i = 0; i < 16; ++i)
		snprintf(szHex + i * 2, 3, "%02x", pHeader->ticket[i]);
	return ticket == szHex;
}

// Identity fields are added here so script never handles the credential.
static bool AimT_AddIdentity(rapidjson::Document& doc)
{
	const uint64_t nId = S30Identity_NucleusId();
	const char* const pszPersona = S30Identity_Persona();
	const char* const pszToken = S30Identity_PlatformToken();
	if (!nId || !pszPersona || !pszPersona[0] || !pszToken || !pszToken[0])
		return false;
	rapidjson::Document::AllocatorType& a = doc.GetAllocator();
	char szId[32];
	snprintf(szId, sizeof(szId), "%llu", static_cast<unsigned long long>(nId));
	doc.AddMember("id", rapidjson::Value(szId, a), a);
	doc.AddMember("personaName", rapidjson::Value(pszPersona, static_cast<rapidjson::SizeType>(strnlen(pszPersona, kPersonaMax)), a), a);
	doc.AddMember("platformToken", rapidjson::Value(pszToken, a), a);
	return true;
}

static std::string AimT_Serialize(const rapidjson::Document& doc)
{
	rapidjson::StringBuffer sb;
	rapidjson::Writer<rapidjson::StringBuffer> w(sb);
	doc.Accept(w);
	return std::string(sb.GetString(), sb.GetSize());
}

// "key=value;key=value" from script -> the submit JSON. Only known keys pass.
static bool AimT_BuildSubmit(const std::string& fields, const std::string& scenarioId, const std::string& scenario,
	std::string& outJson, std::string& outRecordPath)
{
	static const char* const s_pszNumbers[] = { "score", "kills", "hits", "shots", "overshots", "deaths", "reloads", "damage",
		"damagePossible", "damageTaken", "distance", "elapsed", "mbs", "mirror", "antimirror", "sync", "strafeTime" };
	static const char* const s_pszInts[] = { "kills", "hits", "shots", "overshots", "deaths", "reloads" };

	rapidjson::Document doc;
	doc.SetObject();
	if (!AimT_AddIdentity(doc))
		return false;
	rapidjson::Document::AllocatorType& a = doc.GetAllocator();

	int nHashes = 0;
	size_t nStart = 0;
	while (nStart < fields.size())
	{
		size_t nEnd = fields.find(';', nStart);
		if (nEnd == std::string::npos)
			nEnd = fields.size();
		const std::string pair = fields.substr(nStart, nEnd - nStart);
		nStart = nEnd + 1;
		const size_t nEq = pair.find('=');
		if (nEq == std::string::npos || nEq == 0)
			return false;
		const std::string key = pair.substr(0, nEq);
		const std::string val = pair.substr(nEq + 1);
		if (key == "hash")
		{
			if (val.size() != 8 || val.find_first_not_of("0123456789abcdef") != std::string::npos || doc.HasMember("hash"))
				return false;
			doc.AddMember("hash", rapidjson::Value(val.c_str(), a), a);
			++nHashes;
			continue;
		}
		if (key == "ticket")
		{
			std::string bytes;
			if (doc.HasMember("ticket") || !AimT_LoadRecord(val, bytes, outRecordPath))
				continue;
			const std::string b64 = AimT_Base64(bytes);
			doc.AddMember("ticket", rapidjson::Value(val.c_str(), a), a);
			doc.AddMember("record", rapidjson::Value(b64.c_str(), static_cast<rapidjson::SizeType>(b64.size()), a), a);
			continue;
		}
		if (key == "weapon")
		{
			if (val.size() > 48 || val.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789_") != std::string::npos
				|| doc.HasMember("weapon"))
				return false;
			doc.AddMember("weapon", rapidjson::Value(val.c_str(), a), a);
			continue;
		}
		bool bKnown = false, bInt = false;
		for (const char* psz : s_pszNumbers)
			bKnown = bKnown || key == psz;
		for (const char* psz : s_pszInts)
			bInt = bInt || key == psz;
		if (!bKnown || doc.HasMember(key.c_str()))
			return false;
		double d = 0.0;
		if (!AimT_ParseNumber(val, d) || fabs(d) > 1e9)
			return false;
		rapidjson::Value name(key.c_str(), a);
		if (bInt)
			doc.AddMember(name, rapidjson::Value(static_cast<int64_t>(d)), a);
		else
			doc.AddMember(name, rapidjson::Value(d), a);
	}
	if (nHashes != 1)
		return false;
	if (!scenario.empty())
	{
		if (!AimT_ScenarioIdOk(scenarioId) || !AimT_ScenarioTextOk(scenario))
			return false;
		doc.AddMember("scenarioId", rapidjson::Value(scenarioId.c_str(), a), a);
		doc.AddMember("scenario", rapidjson::Value(scenario.c_str(), static_cast<rapidjson::SizeType>(scenario.size()), a), a);
	}
	outJson = AimT_Serialize(doc);
	return true;
}

static int64_t UIScript_AimT_OnlineSubmit(HSQUIRRELVM_S30 v)
{
	std::string fields, scenarioId, scenario, body, recordPath;
	int nRequest = 0;
	if (S30Sq_GetStringBounded(v, 1, fields, kFieldsCap) && S30Sq_GetStringBounded(v, 2, scenarioId, kScenarioIdMax)
		&& S30Sq_GetStringBounded(v, 3, scenario, kScenarioCap) && AimT_BuildSubmit(fields, scenarioId, scenario, body, recordPath))
		nRequest = AimT_Start("/stats/aimt/submit", std::move(body), std::move(recordPath));
	return S30Sq_ReturnInt(v, nRequest);
}

// Asks for a run ticket on a scenario version; the reply carries ticket= and seed=.
static int64_t UIScript_AimT_OnlineTicket(HSQUIRRELVM_S30 v)
{
	std::string hash;
	int nRequest = 0;
	if (S30Sq_GetStringBounded(v, 1, hash, 8) && hash.size() == 8 && hash.find_first_not_of("0123456789abcdef") == std::string::npos)
	{
		rapidjson::Document doc;
		doc.SetObject();
		if (AimT_AddIdentity(doc))
		{
			doc.AddMember("hash", rapidjson::Value(hash.c_str(), doc.GetAllocator()), doc.GetAllocator());
			nRequest = AimT_Start("/stats/aimt/ticket", AimT_Serialize(doc));
		}
	}
	return S30Sq_ReturnInt(v, nRequest);
}

static int64_t UIScript_AimT_OnlineFetch(HSQUIRRELVM_S30 v)
{
	std::string path;
	int nRequest = 0;
	if (S30Sq_GetStringBounded(v, 1, path, kPathMax) && AimT_PathOk(path))
		nRequest = AimT_Start(path.c_str(), std::string());
	return S30Sq_ReturnInt(v, nRequest);
}

// Empty until the request in flight completes; then its reply, once.
static int64_t UIScript_AimT_OnlinePoll(HSQUIRRELVM_S30 v)
{
	std::string reply;
	if (InterlockedExchange(&s_bDone, 0))
	{
		AcquireSRWLockExclusive(&s_lock);
		reply.swap(s_reply);
		ReleaseSRWLockExclusive(&s_lock);
		InterlockedExchange(&s_bBusy, 0);
	}
	return S30Sq_ReturnString(v, reply.c_str());
}

// The account id, or empty while no request could be sent (offline, no master server, no
// signed-in identity). The scripts read empty as "play unranked" and skip the ticket wait.
static int64_t UIScript_AimT_OnlineAccount(HSQUIRRELVM_S30 v)
{
	char szId[32] = "";
	std::string host;
	rapidjson::Document identity;
	identity.SetObject();
	if (S30Spire_IsEnabled() && AimT_Host(host) && AimT_AddIdentity(identity))
		snprintf(szId, sizeof(szId), "%llu", static_cast<unsigned long long>(S30Identity_NucleusId()));
	return S30Sq_ReturnString(v, szId);
}

void S30AimTOnline_Register(void)
{
	S30Natives_Add(S30_VM_UI, "AimT_OnlineSubmit", "int", "string fields, string scenarioId, string scenario", UIScript_AimT_OnlineSubmit);
	S30Natives_Add(S30_VM_UI, "AimT_OnlineFetch", "int", "string path", UIScript_AimT_OnlineFetch);
	S30Natives_Add(S30_VM_UI, "AimT_OnlineTicket", "int", "string hash", UIScript_AimT_OnlineTicket);
	S30Natives_Add(S30_VM_UI, "AimT_OnlinePoll", "string", "", UIScript_AimT_OnlinePoll);
	S30Natives_Add(S30_VM_UI, "AimT_OnlineAccount", "string", "", UIScript_AimT_OnlineAccount);
}
