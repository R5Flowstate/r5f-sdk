#include "core/stdafx.h"
#include "cafe_plugin/cafe_plugin.h"
#include "plugin_verify.h"
#include "pluginhost.h"
#include "plugin_keys.h"

#include <bcrypt.h>
#include <wincrypt.h>

static const char* const s_capNames[] =
{
	"log", "convars", "script", "events", "usercmd", "entities", "net", "storage",
	"files", "timers", "http"
};

static const int kCapCount = (int)(sizeof(s_capNames) / sizeof(s_capNames[0]));

static const char* const s_stmtKeys[] =
{
	"v", "id", "version", "tier", "realm", "first_party", "api", "caps",
	"artifact_sha256", "artifact_size", "source_sha256", "builders", "approved_by"
};

const char* PluginVerify_CapName(int index)
{
	if (index < 0 || index >= kCapCount)
		return "";
	return s_capNames[index];
}

int PluginVerify_CapCount(void)
{
	return kCapCount;
}

bool PluginVerify_HostOk(const char* s, uint32_t n)
{
	if (!s || n < 1 || n > 64)
		return false;
	if (s[0] == '.' || s[n - 1] == '.')
		return false;
	if (n == 9 && !_strnicmp(s, "localhost", 9))
		return false;
	if (n > 10 && !_strnicmp(s + n - 10, ".localhost", 10))
		return false;
	if (n > 6 && !_strnicmp(s + n - 6, ".local", 6))
		return false;
	bool bDigitsDots = true;
	for (uint32_t i = 0; i < n; ++i)
	{
		char c = s[i];
		bool ok = (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '.' || c == '-';
		if (!ok)
			return false;
		if ((c < '0' || c > '9') && c != '.')
			bDigitsDots = false;
		if (c == '.' && i + 1 < n && s[i + 1] == '.')
			return false;
	}
	return !bDigitsDots;
}

static bool SpanOk(const char* s, uint32_t n, uint32_t minN, uint32_t maxN, bool (*pred)(char))
{
	if (!s || n < minN || n > maxN)
		return false;
	for (uint32_t i = 0; i < n; ++i)
	{
		if (!pred(s[i]))
			return false;
	}
	return true;
}

static bool IsIdChar(char c)
{
	return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_';
}

static bool IsVerChar(char c)
{
	return c >= '0' && c <= '9';
}

static bool IsNameChar(char c)
{
	return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '.' || c == '-';
}

static bool IsHex(char c)
{
	return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
}

bool PluginVerify_IdOk(const char* s, uint32_t n)
{
	// A leading '_' is the host's own (plugin_data/_list).
	return SpanOk(s, n, 3, 32, IsIdChar) && s[0] != '_';
}

static bool VersionGroups(const char* s, uint32_t n)
{
	uint32_t i = 0;
	for (int g = 0; g < 3; ++g)
	{
		uint32_t c = 0;
		while (i < n && IsVerChar(s[i]))
		{
			++c;
			++i;
			if (c > 6)
				return false;
		}
		if (c < 1)
			return false;
		if (g < 2)
		{
			if (i >= n || s[i] != '.')
				return false;
			++i;
		}
	}
	return i == n;
}

bool PluginVerify_VersionOk(const char* s, uint32_t n)
{
	if (!s || n < 5 || n > 20)
		return false;
	return VersionGroups(s, n);
}

bool PluginVerify_PinSplit(const char* s, uint32_t n, char* id, uint32_t idCap, char* ver, uint32_t verCap)
{
	if (!s || !id || !ver || n < 5 || n > 64)
		return false;
	uint32_t at = n;
	for (uint32_t i = 0; i < n; ++i)
	{
		if (s[i] == '@')
		{
			at = i;
			break;
		}
	}
	if (at == n || at == 0 || at + 1 >= n)
		return false;
	if (!PluginVerify_IdOk(s, at) || !PluginVerify_VersionOk(s + at + 1, n - at - 1))
		return false;
	if (at + 1 > idCap || (n - at) > verCap)
		return false;
	memcpy(id, s, at);
	id[at] = 0;
	memcpy(ver, s + at + 1, n - at - 1);
	ver[n - at - 1] = 0;
	return true;
}

uint32_t PluginVerify_Caps(const char* const* names, int count)
{
	uint32_t bits = 0;
	if (!names || count < 0)
		return 0;
	for (int i = 0; i < count; ++i)
	{
		for (int c = 0; c < kCapCount; ++c)
		{
			if (strcmp(names[i], s_capNames[c]) == 0)
				bits |= (1u << c);
		}
	}
	return bits;
}

static bool PemBlank(const char* pem)
{
	if (!pem)
		return true;
	for (const char* p = pem; *p; ++p)
	{
		if (*p != ' ' && *p != '\t' && *p != '\r' && *p != '\n')
			return false;
	}
	return true;
}

static void NoteEmptyPlg1(void)
{
	static int noted = 0;
	if (noted)
		return;
	noted = 1;
	Warning(eDLL_T::ENGINE, "[PLUGIN] plg1 public key is empty; plugin statements will not verify\n");
}

bool PluginVerify_Sha256(const void* data, uint32_t len, uint8_t out[32])
{
	if (!out || (!data && len))
		return false;
	BCRYPT_ALG_HANDLE alg = NULL;
	BCRYPT_HASH_HANDLE hash = NULL;
	bool ok = false;
	if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, NULL, 0) != 0)
		return false;
	if (BCryptCreateHash(alg, &hash, NULL, 0, NULL, 0, 0) == 0)
	{
		if (BCryptHashData(hash, (PUCHAR)data, len, 0) == 0 && BCryptFinishHash(hash, out, 32, 0) == 0)
			ok = true;
		BCryptDestroyHash(hash);
	}
	BCryptCloseAlgorithmProvider(alg, 0);
	return ok;
}

void PluginVerify_Hex(const uint8_t in[32], char out[65])
{
	static const char* hex = "0123456789abcdef";
	for (int i = 0; i < 32; ++i)
	{
		out[i * 2] = hex[in[i] >> 4];
		out[i * 2 + 1] = hex[in[i] & 0xf];
	}
	out[64] = 0;
}

bool PluginVerify_Unhex(const char* text, uint8_t out[32])
{
	if (!text || !out)
		return false;
	for (int i = 0; i < 64; ++i)
	{
		if (!IsHex(text[i]))
			return false;
	}
	if (text[64] != 0)
		return false;
	for (int i = 0; i < 32; ++i)
	{
		char a = text[i * 2];
		char b = text[i * 2 + 1];
		uint8_t hi = (uint8_t)(a <= '9' ? a - '0' : a - 'a' + 10);
		uint8_t lo = (uint8_t)(b <= '9' ? b - '0' : b - 'a' + 10);
		out[i] = (uint8_t)((hi << 4) | lo);
	}
	return true;
}

int64_t PluginVerify_Now(void)
{
	FILETIME ft;
	GetSystemTimeAsFileTime(&ft);
	ULARGE_INTEGER u;
	u.LowPart = ft.dwLowDateTime;
	u.HighPart = ft.dwHighDateTime;
	return (int64_t)(u.QuadPart / 10000000ULL) - 11644473600LL;
}

static bool RsaVerify(const char* pem, const uint8_t* msg, uint32_t msgLen, const uint8_t* sig, uint32_t sigLen)
{
	if (PemBlank(pem) || !msg || !sig || sigLen == 0 || sigLen > 1024)
		return false;

	DWORD derLen = 0;
	if (!CryptStringToBinaryA(pem, 0, CRYPT_STRING_BASE64HEADER, NULL, &derLen, NULL, NULL) || derLen == 0 || derLen > 4096)
		return false;
	uint8_t* der = (uint8_t*)malloc(derLen);
	if (!der)
		return false;
	if (!CryptStringToBinaryA(pem, 0, CRYPT_STRING_BASE64HEADER, der, &derLen, NULL, NULL))
	{
		free(der);
		return false;
	}

	PCERT_PUBLIC_KEY_INFO info = NULL;
	DWORD infoLen = 0;
	if (!CryptDecodeObjectEx(X509_ASN_ENCODING, X509_PUBLIC_KEY_INFO, der, derLen, CRYPT_DECODE_ALLOC_FLAG, NULL, &info, &infoLen))
	{
		free(der);
		return false;
	}
	free(der);

	BCRYPT_KEY_HANDLE key = NULL;
	if (!CryptImportPublicKeyInfoEx2(X509_ASN_ENCODING, info, 0, NULL, &key))
	{
		LocalFree(info);
		return false;
	}
	LocalFree(info);

	DWORD bits = 0;
	DWORD cb = 0;
	if (BCryptGetProperty(key, BCRYPT_KEY_LENGTH, (PUCHAR)&bits, sizeof(bits), &cb, 0) != 0 || bits < 3072)
	{
		BCryptDestroyKey(key);
		return false;
	}

	uint8_t digest[32];
	if (!PluginVerify_Sha256(msg, msgLen, digest))
	{
		BCryptDestroyKey(key);
		return false;
	}

	BCRYPT_PKCS1_PADDING_INFO pad;
	pad.pszAlgId = BCRYPT_SHA256_ALGORITHM;
	NTSTATUS st = BCryptVerifySignature(key, &pad, digest, 32, (PUCHAR)sig, sigLen, BCRYPT_PAD_PKCS1);
	BCryptDestroyKey(key);
	return st == 0;
}

static bool VerifyKeyId(const char* keyId, const uint8_t* msg, uint32_t msgLen, const uint8_t* sig, uint32_t sigLen, bool* anyPem)
{
	if (anyPem)
		*anyPem = false;
	bool saw = false;
	for (int i = 0; i < g_cafeKeySlotCount; ++i)
	{
		if (strcmp(g_cafeKeySlots[i].id, keyId) != 0)
			continue;
		if (PemBlank(g_cafeKeySlots[i].pem))
			continue;
		saw = true;
		if (RsaVerify(g_cafeKeySlots[i].pem, msg, msgLen, sig, sigLen))
		{
			if (anyPem)
				*anyPem = true;
			return true;
		}
	}
	if (anyPem)
		*anyPem = saw;
	return false;
}

struct JsonBuf
{
	char* p;
	uint32_t n;
	uint32_t cap;
	bool overflow;
};

static void JbAdd(JsonBuf* b, const char* s, uint32_t n)
{
	if (b->overflow)
		return;
	if (b->n + n > b->cap)
	{
		b->overflow = true;
		return;
	}
	memcpy(b->p + b->n, s, n);
	b->n += n;
}

static void JbChar(JsonBuf* b, char c)
{
	JbAdd(b, &c, 1);
}

static void JbStr(JsonBuf* b, const char* s, uint32_t n)
{
	JbChar(b, '"');
	for (uint32_t i = 0; i < n; ++i)
	{
		unsigned char c = (unsigned char)s[i];
		if (c == '"')
			JbAdd(b, "\\\"", 2);
		else if (c == '\\')
			JbAdd(b, "\\\\", 2);
		else if (c < 0x20 || c > 0x7E)
		{
			char esc[6];
			static const char* hex = "0123456789abcdef";
			esc[0] = '\\';
			esc[1] = 'u';
			unsigned int u = c;
			esc[2] = hex[(u >> 12) & 0xf];
			esc[3] = hex[(u >> 8) & 0xf];
			esc[4] = hex[(u >> 4) & 0xf];
			esc[5] = hex[u & 0xf];
			JbAdd(b, esc, 6);
		}
		else
			JbChar(b, (char)c);
	}
	JbChar(b, '"');
}

static void JbI64(JsonBuf* b, int64_t v)
{
	char tmp[32];
	int n = sprintf_s(tmp, sizeof(tmp), "%lld", (long long)v);
	if (n < 0)
	{
		b->overflow = true;
		return;
	}
	JbAdd(b, tmp, (uint32_t)n);
}

static bool B64(const char* text, uint8_t** out, uint32_t* outLen, uint32_t cap)
{
	*out = NULL;
	*outLen = 0;
	if (!text || !text[0])
		return false;
	DWORD n = 0;
	if (!CryptStringToBinaryA(text, 0, CRYPT_STRING_BASE64, NULL, &n, NULL, NULL))
		return false;
	if (n == 0 || n > cap)
		return false;
	uint8_t* p = (uint8_t*)malloc(n + 1);
	if (!p)
		return false;
	if (!CryptStringToBinaryA(text, 0, CRYPT_STRING_BASE64, p, &n, NULL, NULL))
	{
		free(p);
		return false;
	}
	p[n] = 0;
	*out = p;
	*outLen = n;
	return true;
}

static bool WholeString(const rapidjson::Value& v, const char** out, uint32_t* n)
{
	if (!v.IsString() || !out || !n)
		return false;
	const char* s = v.GetString();
	uint32_t len = (uint32_t)v.GetStringLength();
	if (!s || (uint32_t)strlen(s) != len)
		return false;
	*out = s;
	*n = len;
	return true;
}

static bool CopyField(char* dst, uint32_t cap, const rapidjson::Value& v)
{
	const char* s = NULL;
	uint32_t n = 0;
	if (!dst || !WholeString(v, &s, &n) || n + 1 > cap)
		return false;
	memcpy(dst, s, n);
	dst[n] = 0;
	return true;
}

static bool ReadStrings(const rapidjson::Value& v, int maxRead, const char** out, int* outCount, int outCap)
{
	*outCount = 0;
	if (!v.IsArray())
		return false;
	int n = 0;
	for (rapidjson::SizeType i = 0; i < v.Size(); ++i)
	{
		if (n >= maxRead || n >= outCap)
			return false;
		const char* s = NULL;
		uint32_t len = 0;
		if (!WholeString(v[i], &s, &len))
			return false;
		out[n++] = s;
	}
	*outCount = n;
	return true;
}

static bool NamesOk(const char** names, int count, int exactMin, int exactMax)
{
	if (count < exactMin || count > exactMax)
		return false;
	for (int i = 0; i < count; ++i)
	{
		uint32_t n = (uint32_t)strlen(names[i]);
		if (!SpanOk(names[i], n, 1, 64, IsNameChar))
			return false;
		for (int j = 0; j < i; ++j)
		{
			if (strcmp(names[i], names[j]) == 0)
				return false;
		}
	}
	return true;
}

static bool CapsOk(const char** names, int count, uint32_t* bits)
{
	*bits = 0;
	if (count < 0 || count > 12)
		return false;
	for (int i = 0; i < count; ++i)
	{
		int found = -1;
		for (int c = 0; c < kCapCount; ++c)
		{
			if (strcmp(names[i], s_capNames[c]) == 0)
			{
				found = c;
				break;
			}
		}
		if (found < 0)
			return false;
		uint32_t bit = 1u << found;
		if (*bits & bit)
			return false;
		*bits |= bit;
	}
	return true;
}

static bool StatementOk(const uint8_t* raw, uint32_t rawLen, CafeSignedPlugin* out)
{
	if (!raw || rawLen == 0 || rawLen > 4096)
		return false;
	for (uint32_t i = 0; i < rawLen; ++i)
	{
		if (raw[i] < 32 || raw[i] > 126)
			return false;
	}

	rapidjson::Document doc;
	doc.Parse((const char*)raw, rawLen);
	if (doc.HasParseError() || !doc.IsObject())
		return false;

	int seen = 0;
	for (rapidjson::Value::ConstMemberIterator it = doc.MemberBegin(); it != doc.MemberEnd(); ++it)
	{
		if (seen >= 13 || strcmp(it->name.GetString(), s_stmtKeys[seen]) != 0)
			return false;
		++seen;
	}
	if (seen != 13)
		return false;

	if (!doc["v"].IsInt())
		return false;
	int v = doc["v"].GetInt();
	if (!doc["id"].IsString() || !doc["version"].IsString() || !doc["tier"].IsString() || !doc["realm"].IsString())
		return false;
	if (!doc["first_party"].IsBool() || !doc["api"].IsInt() || !doc["artifact_size"].IsInt64())
		return false;
	if (!doc["artifact_sha256"].IsString() || !doc["source_sha256"].IsString())
		return false;

	const char* caps[12];
	const char* builders[4];
	const char* approved[4];
	int nCaps = 0;
	int nBuilders = 0;
	int nApproved = 0;
	if (!ReadStrings(doc["caps"], 12, caps, &nCaps, 12))
		return false;
	if (!ReadStrings(doc["builders"], 3, builders, &nBuilders, 4))
		return false;
	if (!ReadStrings(doc["approved_by"], 5, approved, &nApproved, 4))
		return false;

	char canon[4100];
	JsonBuf jb;
	jb.p = canon;
	jb.n = 0;
	jb.cap = 4096;
	jb.overflow = false;
	JbAdd(&jb, "{\"v\":", 5);
	JbI64(&jb, v);
	JbAdd(&jb, ",\"id\":", 6);
	JbStr(&jb, doc["id"].GetString(), (uint32_t)doc["id"].GetStringLength());
	JbAdd(&jb, ",\"version\":", 11);
	JbStr(&jb, doc["version"].GetString(), (uint32_t)doc["version"].GetStringLength());
	JbAdd(&jb, ",\"tier\":", 8);
	JbStr(&jb, doc["tier"].GetString(), (uint32_t)doc["tier"].GetStringLength());
	JbAdd(&jb, ",\"realm\":", 9);
	JbStr(&jb, doc["realm"].GetString(), (uint32_t)doc["realm"].GetStringLength());
	JbAdd(&jb, ",\"first_party\":", 15);
	JbAdd(&jb, doc["first_party"].GetBool() ? "true" : "false", doc["first_party"].GetBool() ? 4 : 5);
	JbAdd(&jb, ",\"api\":", 7);
	JbI64(&jb, doc["api"].GetInt());
	JbAdd(&jb, ",\"caps\":[", 9);
	for (int i = 0; i < nCaps; ++i)
	{
		if (i)
			JbChar(&jb, ',');
		JbStr(&jb, caps[i], (uint32_t)strlen(caps[i]));
	}
	JbAdd(&jb, "],\"artifact_sha256\":", 20);
	JbStr(&jb, doc["artifact_sha256"].GetString(), (uint32_t)doc["artifact_sha256"].GetStringLength());
	JbAdd(&jb, ",\"artifact_size\":", 17);
	JbI64(&jb, doc["artifact_size"].GetInt64());
	JbAdd(&jb, ",\"source_sha256\":", 17);
	JbStr(&jb, doc["source_sha256"].GetString(), (uint32_t)doc["source_sha256"].GetStringLength());
	JbAdd(&jb, ",\"builders\":[", 13);
	for (int i = 0; i < nBuilders; ++i)
	{
		if (i)
			JbChar(&jb, ',');
		JbStr(&jb, builders[i], (uint32_t)strlen(builders[i]));
	}
	JbAdd(&jb, "],\"approved_by\":[", 16);
	for (int i = 0; i < nApproved; ++i)
	{
		if (i)
			JbChar(&jb, ',');
		JbStr(&jb, approved[i], (uint32_t)strlen(approved[i]));
	}
	JbChar(&jb, ']');
	JbChar(&jb, '}');
	if (jb.overflow || jb.n != rawLen || memcmp(canon, raw, rawLen) != 0)
		return false;

	if (!CopyField(out->id, sizeof(out->id), doc["id"]))
		return false;
	if (!CopyField(out->version, sizeof(out->version), doc["version"]))
		return false;
	if (!CopyField(out->tier, sizeof(out->tier), doc["tier"]))
		return false;
	if (!CopyField(out->realm, sizeof(out->realm), doc["realm"]))
		return false;

	uint32_t idN = (uint32_t)strlen(out->id);
	uint32_t verN = (uint32_t)strlen(out->version);
	if (v != 1 || !PluginVerify_IdOk(out->id, idN) || !PluginVerify_VersionOk(out->version, verN))
		return false;
	if (strcmp(out->tier, "wasm") != 0 && strcmp(out->tier, "native") != 0)
		return false;
	if (strcmp(out->realm, "client") != 0 && strcmp(out->realm, "server") != 0 && strcmp(out->realm, "both") != 0)
		return false;

	out->firstParty = doc["first_party"].GetBool() ? 1 : 0;
	out->api = doc["api"].GetInt();
	if (out->api < 1 || out->api > CAFE_PLUGIN_API_VERSION)
		return false;
	if (!CapsOk(caps, nCaps, &out->caps))
		return false;
	if (out->caps & CAFE_CAP_HTTP)
		return false;
	if ((out->caps & (CAFE_CAP_FILES | CAFE_CAP_TIMERS)) && out->api < 2)
		return false;

	const char* ash = NULL;
	const char* ssh = NULL;
	uint32_t ashN = 0;
	uint32_t sshN = 0;
	if (!WholeString(doc["artifact_sha256"], &ash, &ashN) || !WholeString(doc["source_sha256"], &ssh, &sshN))
		return false;
	if (ashN != 64 || sshN != 64)
		return false;
	if (!PluginVerify_Unhex(ash, out->sha))
		return false;
	uint8_t sourceSha[32];
	if (!PluginVerify_Unhex(ssh, sourceSha))
		return false;
	memcpy(out->shaHex, ash, 65);

	out->artifactSize = doc["artifact_size"].GetInt64();
	int64_t maxSize = (strcmp(out->tier, "native") == 0) ? 16777216 : 8388608;
	if (out->artifactSize < 1 || out->artifactSize > maxSize)
		return false;
	if (!NamesOk(builders, nBuilders, 2, 2) || !NamesOk(approved, nApproved, 1, 4))
		return false;
	if (strcmp(out->tier, "native") == 0 && (strcmp(out->realm, "client") == 0 || strcmp(out->realm, "both") == 0) && !out->firstParty)
		return false;
	return true;
}

bool PluginVerify_ArtifactUrl(const char* url, const char* shaHex)
{
	if (!url || !shaHex)
		return false;
	uint32_t n = (uint32_t)strlen(url);
	if (n == 0 || n > 2048)
		return false;
	for (uint32_t i = 0; i < n; ++i)
	{
		char c = url[i];
		if (c == '\\' || c == '%' || c == '?' || c == '#' || c == '@' || c == ' ' || c == '\n' || c == '\r')
			return false;
	}
	if (strstr(url, "..") != NULL)
		return false;
	if (n < 8 || _strnicmp(url, "https://", 8) != 0)
		return false;
	const char* host = url + 8;
	const char* slash = strchr(host, '/');
	if (!slash || slash == host)
		return false;
	uint32_t hostLen = (uint32_t)(slash - host);
	if (hostLen != 19 || _strnicmp(host, "cdn.r5flowstate.org", 19) != 0)
		return false;
	const char* leaf = strrchr(slash, '/');
	if (!leaf || leaf[1] == 0)
		return false;
	++leaf;
	if (strncmp(leaf, shaHex, 64) != 0)
		return false;
	if (leaf[64] == 0)
		return true;
	if (leaf[64] != '.')
		return false;
	const char* ext = leaf + 65;
	uint32_t extN = (uint32_t)strlen(ext);
	if (extN < 1 || extN > 8)
		return false;
	for (uint32_t i = 0; i < extN; ++i)
	{
		char c = ext[i];
		if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9')))
			return false;
	}
	return true;
}

bool PluginVerify_ParseManifest(const uint8_t* json, uint32_t len, CafeManifest* out)
{
	if (!json || !out || len == 0 || len > 4096)
		return false;
	rapidjson::Document doc;
	doc.Parse((const char*)json, len);
	if (doc.HasParseError() || !doc.IsObject())
		return false;
	bool hasHosts = false;
	int members = 0;
	for (rapidjson::Value::ConstMemberIterator it = doc.MemberBegin(); it != doc.MemberEnd(); ++it)
	{
		const char* k = it->name.GetString();
		if (strcmp(k, "id") != 0 && strcmp(k, "version") != 0 && strcmp(k, "tier") != 0 && strcmp(k, "realm") != 0 && strcmp(k, "api") != 0 && strcmp(k, "caps") != 0)
		{
			if (strcmp(k, "hosts") != 0 || hasHosts)
				return false;
			hasHosts = true;
		}
		++members;
	}
	if (members != (hasHosts ? 7 : 6))
		return false;
	if (!doc.HasMember("id") || !doc.HasMember("version") || !doc.HasMember("tier") || !doc.HasMember("realm") || !doc.HasMember("api") || !doc.HasMember("caps"))
		return false;
	memset(out, 0, sizeof(*out));
	if (!CopyField(out->id, sizeof(out->id), doc["id"]))
		return false;
	if (!CopyField(out->version, sizeof(out->version), doc["version"]))
		return false;
	if (!CopyField(out->tier, sizeof(out->tier), doc["tier"]))
		return false;
	if (!CopyField(out->realm, sizeof(out->realm), doc["realm"]))
		return false;
	if (!doc["api"].IsInt())
		return false;
	out->api = doc["api"].GetInt();
	const char* caps[12];
	int nCaps = 0;
	if (!ReadStrings(doc["caps"], 12, caps, &nCaps, 12))
		return false;
	if (!PluginVerify_IdOk(out->id, (uint32_t)strlen(out->id)))
		return false;
	if (!PluginVerify_VersionOk(out->version, (uint32_t)strlen(out->version)))
		return false;
	if (strcmp(out->tier, "wasm") != 0 && strcmp(out->tier, "native") != 0)
		return false;
	if (strcmp(out->realm, "client") != 0 && strcmp(out->realm, "server") != 0 && strcmp(out->realm, "both") != 0)
		return false;
	if (out->api < 1 || out->api > CAFE_PLUGIN_API_VERSION)
		return false;
	if (!CapsOk(caps, nCaps, &out->caps))
		return false;
	if (hasHosts)
	{
		if (!doc["hosts"].IsArray() || doc["hosts"].Size() > CAFE_HOSTS_MAX)
			return false;
		for (rapidjson::SizeType i = 0; i < doc["hosts"].Size(); ++i)
		{
			const char* s = NULL;
			uint32_t n = 0;
			if (!WholeString(doc["hosts"][i], &s, &n) || n + 1 > (uint32_t)sizeof(out->hosts[0]))
				return false;
			if (!PluginVerify_HostOk(s, n))
				return false;
			memcpy(out->hosts[out->nHosts], s, n);
			out->hosts[out->nHosts][n] = 0;
			out->nHosts++;
		}
	}
	const bool httpCap = (out->caps & CAFE_CAP_HTTP) != 0;
	if (httpCap && out->nHosts == 0)
		return false;
	if (!httpCap && out->nHosts != 0)
		return false;
	if (((out->caps & (CAFE_CAP_FILES | CAFE_CAP_TIMERS | CAFE_CAP_HTTP)) != 0 || hasHosts) && out->api < 2)
		return false;
	return true;
}

static bool ParseIso(const char* s, int64_t* out)
{
	if (!s)
		return false;
	uint32_t n = (uint32_t)strlen(s);
	if (n < 20 || n > 40)
		return false;
	int y = 0, mo = 0, d = 0, h = 0, mi = 0, se = 0;
	for (int i = 0; i < 19; ++i)
	{
		char c = s[i];
		if (i == 4 || i == 7)
		{
			if (c != '-')
				return false;
		}
		else if (i == 10)
		{
			if (c != 'T')
				return false;
		}
		else if (i == 13 || i == 16)
		{
			if (c != ':')
				return false;
		}
		else if (c < '0' || c > '9')
			return false;
	}
	y = (s[0] - '0') * 1000 + (s[1] - '0') * 100 + (s[2] - '0') * 10 + (s[3] - '0');
	mo = (s[5] - '0') * 10 + (s[6] - '0');
	d = (s[8] - '0') * 10 + (s[9] - '0');
	h = (s[11] - '0') * 10 + (s[12] - '0');
	mi = (s[14] - '0') * 10 + (s[15] - '0');
	se = (s[17] - '0') * 10 + (s[18] - '0');
	const char* p = s + 19;
	if (*p == '.')
	{
		++p;
		if (*p < '0' || *p > '9')
			return false;
		while (*p >= '0' && *p <= '9')
			++p;
	}
	int sign = 0;
	int oh = 0;
	int om = 0;
	if (p[0] == 'Z' && p[1] == 0)
		sign = 0;
	else if ((p[0] == '+' || p[0] == '-') && strlen(p) == 6 && p[3] == ':')
	{
		if (p[1] < '0' || p[1] > '9' || p[2] < '0' || p[2] > '9' || p[4] < '0' || p[4] > '9' || p[5] < '0' || p[5] > '9')
			return false;
		oh = (p[1] - '0') * 10 + (p[2] - '0');
		om = (p[4] - '0') * 10 + (p[5] - '0');
		if (oh > 14 || om > 59)
			return false;
		sign = (p[0] == '+') ? 1 : -1;
	}
	else
		return false;

	SYSTEMTIME st;
	memset(&st, 0, sizeof(st));
	st.wYear = (WORD)y;
	st.wMonth = (WORD)mo;
	st.wDay = (WORD)d;
	st.wHour = (WORD)h;
	st.wMinute = (WORD)mi;
	st.wSecond = (WORD)se;
	FILETIME ft;
	if (!SystemTimeToFileTime(&st, &ft))
		return false;
	ULARGE_INTEGER u;
	u.LowPart = ft.dwLowDateTime;
	u.HighPart = ft.dwHighDateTime;
	int64_t unix = (int64_t)(u.QuadPart / 10000000ULL) - 11644473600LL;
	unix -= (int64_t)sign * (oh * 3600 + om * 60);
	*out = unix;
	return true;
}

static bool ReasonOk(const char* s, uint32_t n)
{
	if (!s || n < 1 || n > 200)
		return false;
	for (uint32_t i = 0; i < n; ++i)
	{
		unsigned char c = (unsigned char)s[i];
		if (c < 0x20 || c > 0x7E)
			return false;
	}
	return true;
}

static int64_t ReadSerial(const wchar_t* path)
{
	HANDLE h = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
	if (h == INVALID_HANDLE_VALUE)
		return 0;
	char buf[64];
	DWORD got = 0;
	BOOL ok = ReadFile(h, buf, sizeof(buf) - 1, &got, NULL);
	CloseHandle(h);
	if (!ok || got == 0 || got >= sizeof(buf))
		return -1;
	buf[got] = 0;
	char* end = NULL;
	long long v = strtoll(buf, &end, 10);
	if (end == buf)
		return -1;
	while (*end == '\r' || *end == '\n' || *end == ' ')
		++end;
	if (*end != 0)
		return -1;
	if (v < 0)
		return -1;
	return (int64_t)v;
}

static bool WriteSerial(const wchar_t* path, int64_t serial)
{
	wchar_t tmp[MAX_PATH];
	if (wcslen(path) + 5 >= MAX_PATH)
		return false;
	_snwprintf_s(tmp, _TRUNCATE, L"%s.tmp", path);
	HANDLE h = CreateFileW(tmp, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
	if (h == INVALID_HANDLE_VALUE)
		return false;
	char text[32];
	int n = sprintf_s(text, sizeof(text), "%lld", (long long)serial);
	DWORD wrote = 0;
	BOOL ok = n > 0 && WriteFile(h, text, (DWORD)n, &wrote, NULL) && wrote == (DWORD)n;
	if (ok)
		ok = FlushFileBuffers(h);
	CloseHandle(h);
	if (!ok)
	{
		DeleteFileW(tmp);
		return false;
	}
	if (!MoveFileExW(tmp, path, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
	{
		DeleteFileW(tmp);
		return false;
	}
	return true;
}

static bool RevokedPathFromSerial(const wchar_t* serialPath, wchar_t* out, uint32_t cap)
{
	if (!serialPath || !out || cap < 8)
		return false;
	const wchar_t* slash = wcsrchr(serialPath, L'\\');
	const wchar_t* leaf = slash ? slash + 1 : serialPath;
	if (wcsncmp(leaf, L"serial_", 7) != 0 || leaf[7] == 0)
		return false;
	const wchar_t* realm = leaf + 7;
	if (slash)
	{
		wchar_t dir[MAX_PATH];
		const size_t n = (size_t)(slash - serialPath);
		if (n >= MAX_PATH)
			return false;
		memcpy(dir, serialPath, n * sizeof(wchar_t));
		dir[n] = 0;
		return _snwprintf_s(out, cap, _TRUNCATE, L"%s\\revoked_%s.txt", dir, realm) >= 0;
	}
	return _snwprintf_s(out, cap, _TRUNCATE, L"revoked_%s.txt", realm) >= 0;
}

static void EnsureParent(const wchar_t* filePath);

static bool PinInBuf(const char* buf, uint32_t n, const char* id, const char* ver)
{
	if (!buf || !id || !ver)
		return false;
	uint32_t i = 0;
	while (i < n)
	{
		const uint32_t start = i;
		while (i < n && buf[i] != '\n' && buf[i] != '\r')
			++i;
		char pinId[33];
		char pinVer[24];
		if (PluginVerify_PinSplit(buf + start, i - start, pinId, sizeof(pinId), pinVer, sizeof(pinVer))
			&& strcmp(pinId, id) == 0 && strcmp(pinVer, ver) == 0)
			return true;
		while (i < n && (buf[i] == '\n' || buf[i] == '\r'))
			++i;
	}
	return false;
}

static void AppendRevokedFile(const wchar_t* serialPath, const CafePin* rows, int n)
{
	if (!serialPath || !rows || n <= 0)
		return;
	wchar_t path[MAX_PATH];
	if (!RevokedPathFromSerial(serialPath, path, MAX_PATH))
		return;
	EnsureParent(path);

	char* existing = NULL;
	uint32_t got = 0;
	HANDLE hr = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
	if (hr != INVALID_HANDLE_VALUE)
	{
		LARGE_INTEGER sz;
		if (GetFileSizeEx(hr, &sz) && sz.QuadPart > 0 && sz.QuadPart <= (256 * 1024))
		{
			existing = (char*)malloc((size_t)sz.QuadPart + 1);
			if (existing)
			{
				DWORD nread = 0;
				if (ReadFile(hr, existing, (DWORD)sz.QuadPart, &nread, NULL) && nread == (DWORD)sz.QuadPart)
				{
					got = nread;
					existing[got] = 0;
				}
				else
				{
					free(existing);
					existing = NULL;
				}
			}
		}
		CloseHandle(hr);
	}

	HANDLE h = CreateFileW(path, FILE_APPEND_DATA, FILE_SHARE_READ, NULL, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
	if (h == INVALID_HANDLE_VALUE)
	{
		free(existing);
		Warning(eDLL_T::ENGINE, "[PLUGIN] revoked list persist failed\n");
		return;
	}
	bool ok = true;
	bool wrote = false;
	for (int i = 0; i < n && ok; ++i)
	{
		if (existing && PinInBuf(existing, got, rows[i].id, rows[i].version))
			continue;
		char line[80];
		const int len = sprintf_s(line, sizeof(line), "%s@%s\n", rows[i].id, rows[i].version);
		if (len <= 0)
			continue;
		DWORD nwrite = 0;
		if (!WriteFile(h, line, (DWORD)len, &nwrite, NULL) || nwrite != (DWORD)len)
			ok = false;
		else
			wrote = true;
	}
	if (ok && wrote)
		ok = FlushFileBuffers(h) != 0;
	CloseHandle(h);
	free(existing);
	if (!ok)
		Warning(eDLL_T::ENGINE, "[PLUGIN] revoked list persist failed\n");
}

static void EnsureParent(const wchar_t* filePath)
{
	wchar_t dir[MAX_PATH];
	if (wcslen(filePath) >= MAX_PATH)
		return;
	wcscpy_s(dir, filePath);
	wchar_t* slash = wcsrchr(dir, L'\\');
	if (!slash)
		return;
	*slash = 0;
	CreateDirectoryW(dir, NULL);
}

void PluginVerify_FreeList(CafeCurated* list)
{
	if (!list)
		return;
	free(list->plugins);
	free(list->revoked);
	list->plugins = NULL;
	list->revoked = NULL;
	list->nPlugins = 0;
	list->nRevoked = 0;
}

static void RefuseEntry(CafeCurated* out, int bucket)
{
	if (bucket >= 0 && bucket < CAFE_REF_COUNT)
		out->refuse[bucket] += 1;
}

int PluginVerify_LoadList(const wchar_t* path, const wchar_t* serialPath, CafeCurated* out)
{
	if (!out)
		return CAFE_LIST_BAD;
	memset(out, 0, sizeof(*out));
	if (!path || !serialPath)
		return CAFE_LIST_BAD;

	HANDLE h = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
	if (h == INVALID_HANDLE_VALUE)
		return CAFE_LIST_MISSING;
	LARGE_INTEGER sz;
	if (!GetFileSizeEx(h, &sz) || sz.QuadPart <= 0 || sz.QuadPart > (6 * 1024 * 1024))
	{
		CloseHandle(h);
		Warning(eDLL_T::ENGINE, "[PLUGIN] curated list refused: envelope size\n");
		RefuseEntry(out, CAFE_REF_OTHER);
		return CAFE_LIST_BAD;
	}
	uint32_t n = (uint32_t)sz.QuadPart;
	uint8_t* file = (uint8_t*)malloc((size_t)n + 1);
	if (!file)
	{
		CloseHandle(h);
		RefuseEntry(out, CAFE_REF_OTHER);
		return CAFE_LIST_BAD;
	}
	DWORD got = 0;
	BOOL readOk = ReadFile(h, file, n, &got, NULL);
	CloseHandle(h);
	if (!readOk || got != n)
	{
		free(file);
		Warning(eDLL_T::ENGINE, "[PLUGIN] curated list refused: read\n");
		RefuseEntry(out, CAFE_REF_OTHER);
		return CAFE_LIST_BAD;
	}
	file[n] = 0;

	rapidjson::Document env;
	env.Parse((const char*)file, n);
	free(file);
	if (env.HasParseError() || !env.IsObject() || !env.HasMember("v") || !env["v"].IsInt() || env["v"].GetInt() != 1)
	{
		Warning(eDLL_T::ENGINE, "[PLUGIN] curated list refused: envelope\n");
		RefuseEntry(out, CAFE_REF_SIG);
		return CAFE_LIST_BAD;
	}
	if (!env.HasMember("key_id") || !env["key_id"].IsString() || !env.HasMember("payload") || !env["payload"].IsString() || !env.HasMember("sig") || !env["sig"].IsString())
	{
		Warning(eDLL_T::ENGINE, "[PLUGIN] curated list refused: envelope\n");
		RefuseEntry(out, CAFE_REF_SIG);
		return CAFE_LIST_BAD;
	}

	const char* keyId = NULL;
	uint32_t keyN = 0;
	if (!WholeString(env["key_id"], &keyId, &keyN))
	{
		Warning(eDLL_T::ENGINE, "[PLUGIN] curated list refused: unknown key\n");
		RefuseEntry(out, CAFE_REF_SIG);
		return CAFE_LIST_BAD;
	}
	if (strcmp(keyId, "cur1") != 0 || keyN == 0 || keyN > 64)
	{
		Warning(eDLL_T::ENGINE, "[PLUGIN] curated list refused: unknown key\n");
		RefuseEntry(out, CAFE_REF_SIG);
		return CAFE_LIST_BAD;
	}

	uint8_t* payload = NULL;
	uint32_t payloadLen = 0;
	uint8_t* sig = NULL;
	uint32_t sigLen = 0;
	if (!B64(env["payload"].GetString(), &payload, &payloadLen, 4 * 1024 * 1024) || !B64(env["sig"].GetString(), &sig, &sigLen, 1024))
	{
		free(payload);
		free(sig);
		Warning(eDLL_T::ENGINE, "[PLUGIN] curated list refused: envelope\n");
		RefuseEntry(out, CAFE_REF_SIG);
		return CAFE_LIST_BAD;
	}

	bool anyPem = false;
	bool sigOk = VerifyKeyId(keyId, payload, payloadLen, sig, sigLen, &anyPem);
	free(sig);
	if (!sigOk)
	{
		free(payload);
		if (!anyPem)
			Warning(eDLL_T::ENGINE, "[PLUGIN] curated list refused: empty key\n");
		else
			Warning(eDLL_T::ENGINE, "[PLUGIN] curated list refused: bad signature\n");
		RefuseEntry(out, CAFE_REF_SIG);
		return CAFE_LIST_BAD;
	}

	rapidjson::Document doc;
	doc.Parse((const char*)payload, payloadLen);
	free(payload);
	if (doc.HasParseError() || !doc.IsObject())
	{
		Warning(eDLL_T::ENGINE, "[PLUGIN] curated list refused: payload\n");
		RefuseEntry(out, CAFE_REF_OTHER);
		return CAFE_LIST_BAD;
	}

	const char* community = NULL;
	uint32_t communityN = 0;
	if (!doc.HasMember("v") || !doc["v"].IsInt() || doc["v"].GetInt() != 1 || !doc.HasMember("community") || !WholeString(doc["community"], &community, &communityN) || communityN == 0 || communityN > 32 || strcmp(community, "r5flowstate") != 0)
	{
		Warning(eDLL_T::ENGINE, "[PLUGIN] curated list refused: payload\n");
		RefuseEntry(out, CAFE_REF_OTHER);
		return CAFE_LIST_BAD;
	}
	if (!doc.HasMember("serial") || !doc["serial"].IsInt64() || doc["serial"].GetInt64() < 1)
	{
		Warning(eDLL_T::ENGINE, "[PLUGIN] curated list refused: serial\n");
		RefuseEntry(out, CAFE_REF_OTHER);
		return CAFE_LIST_BAD;
	}
	if (!doc.HasMember("issued_at") || !doc["issued_at"].IsString() || !doc.HasMember("expires_at") || !doc["expires_at"].IsString())
	{
		Warning(eDLL_T::ENGINE, "[PLUGIN] curated list refused: lifetime\n");
		RefuseEntry(out, CAFE_REF_OTHER);
		return CAFE_LIST_BAD;
	}
	int64_t issued = 0;
	int64_t expires = 0;
	const char* issuedText = NULL;
	const char* expiresText = NULL;
	uint32_t issuedN = 0;
	uint32_t expiresN = 0;
	if (!WholeString(doc["issued_at"], &issuedText, &issuedN) || !WholeString(doc["expires_at"], &expiresText, &expiresN) || issuedN > 40 || expiresN > 40 || !ParseIso(issuedText, &issued) || !ParseIso(expiresText, &expires) || expires <= issued)
	{
		Warning(eDLL_T::ENGINE, "[PLUGIN] curated list refused: lifetime\n");
		RefuseEntry(out, CAFE_REF_OTHER);
		return CAFE_LIST_BAD;
	}
	const int64_t maxLife = (72 * 3600) + (5 * 60);
	const int64_t maxAhead = 24 * 3600;
	int64_t now = PluginVerify_Now();
	if (expires - issued > maxLife || issued - now > maxAhead)
	{
		Warning(eDLL_T::ENGINE, "[PLUGIN] curated list refused: lifetime\n");
		RefuseEntry(out, CAFE_REF_OTHER);
		return CAFE_LIST_BAD;
	}

	if (!doc.HasMember("packages") || !doc["packages"].IsArray() || doc["packages"].Size() > 2048 || !doc.HasMember("revoked") || !doc["revoked"].IsArray() || doc["revoked"].Size() > 256)
	{
		Warning(eDLL_T::ENGINE, "[PLUGIN] curated list refused: payload\n");
		RefuseEntry(out, CAFE_REF_OTHER);
		return CAFE_LIST_BAD;
	}

	if (doc.HasMember("plugins"))
	{
		if (!doc["plugins"].IsArray() || doc["plugins"].Size() > 512)
		{
			Warning(eDLL_T::ENGINE, "[PLUGIN] curated list refused: plugins\n");
			RefuseEntry(out, CAFE_REF_OTHER);
			return CAFE_LIST_BAD;
		}
		int cap = (int)doc["plugins"].Size();
		CafeSignedPlugin* plugins = NULL;
		if (cap > 0)
		{
			plugins = (CafeSignedPlugin*)malloc(sizeof(CafeSignedPlugin) * (size_t)cap);
			if (!plugins)
			{
				RefuseEntry(out, CAFE_REF_OTHER);
				return CAFE_LIST_BAD;
			}
		}
		int accepted = 0;
		bool dup = false;
		for (rapidjson::SizeType i = 0; i < doc["plugins"].Size(); ++i)
		{
			const rapidjson::Value& e = doc["plugins"][i];
			if (!e.IsObject() || !e.HasMember("key_id") || !e["key_id"].IsString() || strcmp(e["key_id"].GetString(), "plg1") != 0 || !e.HasMember("statement") || !e["statement"].IsString() || !e.HasMember("sig") || !e["sig"].IsString() || !e.HasMember("artifact_url") || !e["artifact_url"].IsString())
			{
				Warning(eDLL_T::ENGINE, "[PLUGIN] refused plugin entry: bad_statement\n");
				RefuseEntry(out, CAFE_REF_OTHER);
				continue;
			}
			uint32_t stLen = (uint32_t)e["statement"].GetStringLength();
			uint32_t sgLen = (uint32_t)e["sig"].GetStringLength();
			uint32_t urlLen = (uint32_t)e["artifact_url"].GetStringLength();
			if (stLen == 0 || stLen > 8192 || sgLen == 0 || sgLen > 2048 || urlLen == 0 || urlLen > 2048)
			{
				Warning(eDLL_T::ENGINE, "[PLUGIN] refused plugin entry: bad_statement\n");
				RefuseEntry(out, CAFE_REF_OTHER);
				continue;
			}
			uint8_t* statement = NULL;
			uint32_t statementLen = 0;
			uint8_t* psig = NULL;
			uint32_t psigLen = 0;
			if (!B64(e["statement"].GetString(), &statement, &statementLen, 4096) || !B64(e["sig"].GetString(), &psig, &psigLen, 1024))
			{
				free(statement);
				free(psig);
				Warning(eDLL_T::ENGINE, "[PLUGIN] refused plugin entry: bad_statement\n");
				RefuseEntry(out, CAFE_REF_OTHER);
				continue;
			}
			CafeSignedPlugin info;
			memset(&info, 0, sizeof(info));
			if (!StatementOk(statement, statementLen, &info))
			{
				free(statement);
				free(psig);
				Warning(eDLL_T::ENGINE, "[PLUGIN] refused plugin entry: bad_statement\n");
				RefuseEntry(out, CAFE_REF_OTHER);
				continue;
			}
			bool pem = false;
			bool verified = VerifyKeyId("plg1", statement, statementLen, psig, psigLen, &pem);
			free(statement);
			free(psig);
			if (!verified)
			{
				if (!pem)
				{
					NoteEmptyPlg1();
					RefuseEntry(out, CAFE_REF_SIG);
				}
				else
				{
					Warning(eDLL_T::ENGINE, "[PLUGIN] refused %s@%s: bad_signature\n", info.id, info.version);
					RefuseEntry(out, CAFE_REF_SIG);
				}
				continue;
			}
			const char* artifactUrl = NULL;
			uint32_t artifactUrlN = 0;
			if (!WholeString(e["artifact_url"], &artifactUrl, &artifactUrlN) || artifactUrlN == 0 || artifactUrlN > 2048 || !PluginVerify_ArtifactUrl(artifactUrl, info.shaHex))
			{
				Warning(eDLL_T::ENGINE, "[PLUGIN] refused %s@%s: bad_url\n", info.id, info.version);
				RefuseEntry(out, CAFE_REF_OTHER);
				continue;
			}
			for (int j = 0; j < accepted; ++j)
			{
				if (strcmp(plugins[j].id, info.id) == 0 && strcmp(plugins[j].version, info.version) == 0)
				{
					dup = true;
					break;
				}
			}
			if (dup)
			{
				Warning(eDLL_T::ENGINE, "[PLUGIN] curated list refused: plugin listed twice\n");
				out->refuse[CAFE_REF_OTHER] += accepted + 1;
				accepted = 0;
				break;
			}
			plugins[accepted++] = info;
		}
		if (dup)
		{
			free(plugins);
			return CAFE_LIST_BAD;
		}
		out->plugins = plugins;
		out->nPlugins = accepted;
	}

	if (doc.HasMember("plugins_revoked"))
	{
		if (!doc["plugins_revoked"].IsArray())
		{
			Warning(eDLL_T::ENGINE, "[PLUGIN] curated list refused: plugins_revoked\n");
			RefuseEntry(out, CAFE_REF_OTHER);
			PluginVerify_FreeList(out);
			return CAFE_LIST_BAD;
		}
		const rapidjson::SizeType nAll = doc["plugins_revoked"].Size();
		rapidjson::SizeType begin = 0;
		if (nAll > 256)
			begin = nAll - 256;
		int cap = (int)(nAll - begin);
		CafePin* rows = NULL;
		if (cap > 0)
		{
			rows = (CafePin*)malloc(sizeof(CafePin) * (size_t)cap);
			if (!rows)
			{
				RefuseEntry(out, CAFE_REF_OTHER);
				PluginVerify_FreeList(out);
				return CAFE_LIST_BAD;
			}
		}
		for (rapidjson::SizeType i = begin; i < nAll; ++i)
		{
			const rapidjson::Value& row = doc["plugins_revoked"][i];
			const char* id = NULL;
			const char* ver = NULL;
			const char* reason = NULL;
			uint32_t idN = 0;
			uint32_t verN = 0;
			uint32_t reasonN = 0;
			const int dst = (int)(i - begin);
			if (!row.IsObject() || !row.HasMember("id") || !row.HasMember("version") || !row.HasMember("reason") || !WholeString(row["id"], &id, &idN) || !WholeString(row["version"], &ver, &verN) || !WholeString(row["reason"], &reason, &reasonN))
			{
				free(rows);
				Warning(eDLL_T::ENGINE, "[PLUGIN] curated list refused: plugins_revoked\n");
				RefuseEntry(out, CAFE_REF_OTHER);
				PluginVerify_FreeList(out);
				return CAFE_LIST_BAD;
			}
			if (!PluginVerify_IdOk(id, idN) || !PluginVerify_VersionOk(ver, verN) || !ReasonOk(reason, reasonN) || idN >= sizeof(rows[dst].id) || verN >= sizeof(rows[dst].version))
			{
				free(rows);
				Warning(eDLL_T::ENGINE, "[PLUGIN] curated list refused: plugins_revoked\n");
				RefuseEntry(out, CAFE_REF_OTHER);
				PluginVerify_FreeList(out);
				return CAFE_LIST_BAD;
			}
			memset(&rows[dst], 0, sizeof(rows[dst]));
			memcpy(rows[dst].id, id, idN);
			memcpy(rows[dst].version, ver, verN);
		}
		out->revoked = rows;
		out->nRevoked = cap;
	}

	int64_t floor = ReadSerial(serialPath);
	if (floor < 0)
	{
		Warning(eDLL_T::ENGINE, "[PLUGIN] curated list refused: serial floor\n");
		RefuseEntry(out, CAFE_REF_OTHER);
		PluginVerify_FreeList(out);
		return CAFE_LIST_BAD;
	}
	out->serial = doc["serial"].GetInt64();
	out->issued = issued;
	out->expires = expires;
	if (out->serial < floor)
	{
		Warning(eDLL_T::ENGINE, "[PLUGIN] curated list refused: serial rollback\n");
		RefuseEntry(out, CAFE_REF_OTHER);
		PluginVerify_FreeList(out);
		return CAFE_LIST_BAD;
	}
	EnsureParent(serialPath);
	if (!WriteSerial(serialPath, out->serial))
	{
		Warning(eDLL_T::ENGINE, "[PLUGIN] curated list refused: serial write\n");
		RefuseEntry(out, CAFE_REF_OTHER);
		PluginVerify_FreeList(out);
		return CAFE_LIST_BAD;
	}
	AppendRevokedFile(serialPath, out->revoked, out->nRevoked);
	return CAFE_LIST_OK;
}
