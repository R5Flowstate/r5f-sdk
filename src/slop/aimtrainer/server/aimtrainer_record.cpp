//=============================================================================//
//
// Purpose: DEDI aim trainer run record.
//
// The run is recorded from engine taps (usercmds after they run, bolts as
// they are made, frames) plus script hooks whose values the native reads from
// the engine objects itself. Script only marks where a run starts and ends.
// Ticketed runs are written to platform/aimtrainer/runs/<ticket>.rec.
//
//=============================================================================//
#include "core/stdafx.h"
#include "tier0/dbg.h"
#include "tier1/cvar.h"
#include "mathlib/vector.h"
#include "game/shared/usercmd.h"
#include "game/shared/vscript_gamedll_defs.h"
#include "game/shared/sdk_entity_state.h"
#include "game/server/game_globals.h"
#include "game/server/player.h"
#include "game/server/baseentity.h"
#include "game/server/entitylist.h"
#include "game/server/vscript_server.h"
#include "game/server/vscript_server_natives.h"
#include "vscript/vscript.h"
#include "vscript/languages/squirrel_re/include/sqvm.h"
#include "vscript/languages/squirrel_re/include/squirrel.h"
#include "vscript/languages/squirrel_re/include/sqstring.h"
#include "vscript/languages/squirrel_re/vsquirrel.h"
#include "public/vscript/ivscript.h"
#include "mbedtls/include/mbedtls/sha256.h"
#include "slop/aimtrainer/shared/aimtrainer_sim.h"
#include "slop/aimtrainer/shared/aimtrainer_record_format.h"
#include "aimtrainer_record.h"
#include "aimtrainer_strafe.h"

#if __has_include("aimtrainer_record_key.h")
#include "aimtrainer_record_key.h"
#define AIMTREC_HAS_KEY 1
#endif

#include <cmath>
#include <mutex>
#include <cstring>
#include <string>
#include <vector>

static ConVar aimt_rec_diag("aimt_rec_diag", "0", FCVAR_DEVELOPMENTONLY,
	"Logs aim trainer run record begin, end and section sizes.");

static constexpr size_t kMaxCmds = 48000;
static constexpr size_t kMaxBolts = 20000;
static constexpr size_t kMaxHits = 20000;
static constexpr size_t kMaxTargets = 4096;
static constexpr size_t kMaxSims = 40000;
static constexpr size_t kMaxClocks = 20000;
static constexpr size_t kMaxPosBytes = 1536 * 1024;
static constexpr size_t kMaxText = 16 * 1024;
static constexpr size_t kCanonicalMax = 64 * 1024;
static constexpr size_t kClaimsMax = 4096;
static constexpr float kPosInterval = 0.05f;
static constexpr char kRunDir[] = "platform/aimtrainer/runs";

struct AimTRun_s
{
	bool active;
	bool ticketed;
	bool truncated;
	SDKEntityHandle player;
	int playerSlot;
	uint8_t ticket[16];
	char ticketHex[33];
	uint64_t seed;
	uint32_t scenarioHash;
	float t0;
	double wall0;
	float lastPosT;
	int currentCmd;
	CAimTSim sim;
	std::vector<uint8_t> moving;
	std::vector<double> lead;
	std::vector<AimTRecCmd_s> cmds;
	std::vector<AimTRecBolt_s> bolts;
	std::vector<AimTRecHit_s> hits;
	std::vector<AimTRecTarget_s> targets;
	std::vector<uint8_t> pos;
	std::vector<AimTRecClock_s> clocks;
	std::vector<AimTRecSim_s> sims;
	std::string text;
};

static AimTRun_s s_Run;
// Movement steps can run on worker threads (sv_parallel_movement), so usercmd and bolt
// taps append while the frame thread samples targets.
static std::recursive_mutex s_RunLock;
static int s_nScriptCommands = 0;
static void* s_pDamageInfoClass[2] = { nullptr, nullptr };

//-----------------------------------------------------------------------------
// Helpers
//-----------------------------------------------------------------------------
static float RunTime(void)
{
	return gpGlobals ? gpGlobals->curTime - s_Run.t0 : 0.0f;
}

static uint32_t Fnv1a(const char* p, size_t n)
{
	uint32_t h = 0x811C9DC5u;
	for (size_t i = 0; i < n; ++i)
	{
		h ^= static_cast<uint8_t>(p[i]);
		h *= 0x01000193u;
	}
	return h;
}

static bool ParseHex(const char* psz, uint8_t* out, size_t nBytes)
{
	if (!psz || strlen(psz) != nBytes * 2)
		return false;
	for (size_t i = 0; i < nBytes * 2; ++i)
	{
		const char c = psz[i];
		int v;
		if (c >= '0' && c <= '9')
			v = c - '0';
		else if (c >= 'a' && c <= 'f')
			v = c - 'a' + 10;
		else
			return false;
		if (i % 2 == 0)
			out[i / 2] = static_cast<uint8_t>(v << 4);
		else
			out[i / 2] |= static_cast<uint8_t>(v);
	}
	return true;
}

static void TextAppend(const char* pszKey, const char* pszValue)
{
	if (s_Run.text.size() + strlen(pszKey) + strlen(pszValue) + 2 > kMaxText)
	{
		s_Run.truncated = true;
		return;
	}
	s_Run.text += pszKey;
	s_Run.text += '=';
	for (const char* c = pszValue; *c; ++c)
		s_Run.text += (*c >= 0x20 && *c <= 0x7E) ? *c : ' ';
	s_Run.text += '\n';
}

static void TextAppendF(const char* pszKey, const char* pszFmt, double v)
{
	char buf[64];
	V_snprintf(buf, sizeof(buf), pszFmt, v);
	TextAppend(pszKey, buf);
}

static AimTSimVec ToSim(const Vector3D& v)
{
	return AimTSimVec{ v.x, v.y, v.z };
}

static void PlayerView(CPlayer* pPlayer, Vector3D& eye, Vector3D& origin, QAngle& angles)
{
	CPlayer__EyePosition(pPlayer, &eye);
	CPlayer__EyeAngles(pPlayer, &angles);
	origin = pPlayer->Diag_AbsOrigin();
}

static CPlayer* RunPlayer(void)
{
	if (!s_Run.active || !s_Run.player.IsValid())
		return nullptr;
	void* const p = SDKEntityState_Resolve(s_Run.player, ESide::Server);
	if (!p || !ServerScript_EntityIsPlayer(p))
	{
		s_Run.player = SDKEntityHandle();
		s_Run.active = false;
		return nullptr;
	}
	return reinterpret_cast<CPlayer*>(p);
}

static bool IsRunPlayer(const void* p)
{
	CPlayer* const live = RunPlayer();
	return live && live == p;
}

// Script entity handles carry a 10-bit serial above a 14-bit index.
static CBaseEntity* ResolveEncoded(SQInteger nEncoded, uint32_t& outHandle)
{
	outHandle = INVALID_EHANDLE_INDEX;
	if (nEncoded < 0 || !g_serverEntityList)
		return nullptr;
	const int nIndex = static_cast<int>(nEncoded & 0x3FFF);
	const int nSerial = static_cast<int>((nEncoded >> 14) & 0x3FF);
	IHandleEntity* const pEnt = g_serverEntityList->LookupEntityByNetworkIndex(nIndex);
	if (!pEnt)
		return nullptr;
	const SDKEntityHandle h = SDKEntityState_GetHandle(pEnt);
	if (!h.IsValid() || (h.GetSerialNumber() & 0x3FF) != nSerial)
		return nullptr;
	outHandle = h.Raw();
	return reinterpret_cast<CBaseEntity*>(pEnt);
}

bool AimTRecord_ResolveScriptHandle(int64_t nEncoded, uint32_t& outHandle)
{
	return ResolveEncoded(static_cast<SQInteger>(nEncoded), outHandle) != nullptr;
}

// A ScriptDamageInfo instance: class at +0x48 whose type tag sits at +0xA8, user data at +0x50 holding the CTakeDamageInfo at +0x8.
static const CTakeDamageInfo* DamageInfoArg(HSQUIRRELVM v, SQInteger nIdx)
{
	if (sq_gettop(v) < nIdx)
		return nullptr;
	const SQObjectPtr& obj = stack_get(v, nIdx);
	if (sq_type(obj) != OT_INSTANCE || !obj._unVal.pInstance)
		return nullptr;
	const uintptr_t inst = reinterpret_cast<uintptr_t>(obj._unVal.pInstance);
	const uintptr_t cls = *reinterpret_cast<const uintptr_t*>(inst + 0x48);
	const uintptr_t user = *reinterpret_cast<const uintptr_t*>(inst + 0x50);
	if (!cls || !user)
		return nullptr;
	const void* const tag = *reinterpret_cast<void* const*>(cls + 0xA8);
	if (!tag || (tag != s_pDamageInfoClass[0] && tag != s_pDamageInfoClass[1]))
		return nullptr;
	return *reinterpret_cast<const CTakeDamageInfo* const*>(user + 0x8);
}

struct DamageView_s
{
	Vector3D pos;
	uint32_t inflictor, attacker, weapon;
	float damage;
	int hitGroup, scriptType;
};

static void ReadDamage(const CTakeDamageInfo* pInfo, DamageView_s& out)
{
	const uint8_t* const p = reinterpret_cast<const uint8_t*>(pInfo);
	out.pos = *reinterpret_cast<const Vector3D*>(p + 0x10);
	out.inflictor = *reinterpret_cast<const uint32_t*>(p + 0x28);
	out.attacker = *reinterpret_cast<const uint32_t*>(p + 0x2C);
	out.weapon = *reinterpret_cast<const uint32_t*>(p + 0x30);
	out.damage = *reinterpret_cast<const float*>(p + 0x38);
	out.hitGroup = *reinterpret_cast<const int*>(p + 0x54);
	out.scriptType = *reinterpret_cast<const int*>(p + 0x5C);
}

static CPlayer* ThisPlayer(HSQUIRRELVM v)
{
	void* pEntity = nullptr;
	if (!v_sq_getentity(v, reinterpret_cast<SQEntity*>(&pEntity)) || !pEntity)
		return nullptr;
	if (!ServerScript_EntityIsPlayer(pEntity))
		return nullptr;
	return reinterpret_cast<CPlayer*>(pEntity);
}

static bool ArgString(HSQUIRRELVM v, SQInteger nIdx, std::string& out, size_t nCap)
{
	if (sq_gettop(v) < nIdx)
		return false;
	const SQObjectPtr& obj = stack_get(v, nIdx);
	if (sq_type(obj) != OT_STRING || !obj._unVal.pString)
		return false;
	const size_t n = static_cast<size_t>(obj._unVal.pString->_len);
	if (n > nCap)
		return false;
	out.assign(obj._unVal.pString->_val, n);
	return out.find('\0') == std::string::npos;
}

static bool ArgInt(HSQUIRRELVM v, SQInteger nIdx, SQInteger& out)
{
	return SQ_SUCCEEDED(sq_getinteger(v, nIdx, &out));
}

static bool ArgVec(HSQUIRRELVM v, SQInteger nIdx, AimTSimVec& out)
{
	const SQVector3D* p = nullptr;
	if (SQ_FAILED(sq_getvector(v, nIdx, &p)) || !p)
		return false;
	if (!std::isfinite(p->x) || !std::isfinite(p->y) || !std::isfinite(p->z))
		return false;
	out = AimTSimVec{ p->x, p->y, p->z };
	return true;
}

static void PushVec(HSQUIRRELVM v, const AimTSimVec& p)
{
	const SQVector3D out(static_cast<float>(p.x), static_cast<float>(p.y), static_cast<float>(p.z));
	sq_pushvector(v, &out);
}

static void LogSim(uint8_t op, int nSlot, double t, const AimTSimVec& a, const AimTSimVec& b, double yaw, const AimTSimVec& out, double lead, bool ok)
{
	if (s_Run.sims.size() >= kMaxSims)
	{
		s_Run.truncated = true;
		return;
	}
	AimTRecSim_s e;
	memset(&e, 0, sizeof(e));
	e.t = t;
	e.op = op;
	e.slot = static_cast<uint8_t>(nSlot);
	e.ok = ok ? 1 : 0;
	e.a[0] = static_cast<float>(a.x); e.a[1] = static_cast<float>(a.y); e.a[2] = static_cast<float>(a.z);
	e.b[0] = static_cast<float>(b.x); e.b[1] = static_cast<float>(b.y); e.b[2] = static_cast<float>(b.z);
	e.yaw = static_cast<float>(yaw);
	e.out[0] = static_cast<float>(out.x); e.out[1] = static_cast<float>(out.y); e.out[2] = static_cast<float>(out.z);
	e.lead = static_cast<float>(lead);
	s_Run.sims.push_back(e);
}

// Sim time is the run clock in double, built from the same floats the log stores.
static double SimNow(void)
{
	return static_cast<double>(RunTime());
}

//-----------------------------------------------------------------------------
// Seal and file
//-----------------------------------------------------------------------------
#if defined(AIMTREC_HAS_KEY)
static void HmacSha256(const uint8_t* key, size_t keyLen, const uint8_t* data, size_t len, uint8_t out[32])
{
	uint8_t k[64];
	memset(k, 0, sizeof(k));
	if (keyLen > 64)
		mbedtls_sha256(key, keyLen, k, 0);
	else
		memcpy(k, key, keyLen);
	uint8_t ipad[64], opad[64];
	for (int i = 0; i < 64; ++i)
	{
		ipad[i] = k[i] ^ 0x36;
		opad[i] = k[i] ^ 0x5C;
	}
	uint8_t inner[32];
	mbedtls_sha256_context ctx;
	mbedtls_sha256_init(&ctx);
	mbedtls_sha256_starts(&ctx, 0);
	mbedtls_sha256_update(&ctx, ipad, 64);
	mbedtls_sha256_update(&ctx, data, len);
	mbedtls_sha256_finish(&ctx, inner);
	mbedtls_sha256_starts(&ctx, 0);
	mbedtls_sha256_update(&ctx, opad, 64);
	mbedtls_sha256_update(&ctx, inner, 32);
	mbedtls_sha256_finish(&ctx, out);
	mbedtls_sha256_free(&ctx);
}
#endif // AIMTREC_HAS_KEY

static void PutSection(std::vector<uint8_t>& buf, uint32_t tag, const void* p, size_t n, uint32_t& sections)
{
	const uint32_t len = static_cast<uint32_t>(n);
	buf.insert(buf.end(), reinterpret_cast<const uint8_t*>(&tag), reinterpret_cast<const uint8_t*>(&tag) + 4);
	buf.insert(buf.end(), reinterpret_cast<const uint8_t*>(&len), reinterpret_cast<const uint8_t*>(&len) + 4);
	if (n)
		buf.insert(buf.end(), reinterpret_cast<const uint8_t*>(p), reinterpret_cast<const uint8_t*>(p) + n);
	++sections;
}

template <typename T>
static void PutCounted(std::vector<uint8_t>& buf, uint32_t tag, const std::vector<T>& v, uint32_t& sections)
{
	std::vector<uint8_t> payload(4 + v.size() * sizeof(T));
	const uint32_t count = static_cast<uint32_t>(v.size());
	memcpy(payload.data(), &count, 4);
	if (!v.empty())
		memcpy(payload.data() + 4, v.data(), v.size() * sizeof(T));
	PutSection(buf, tag, payload.data(), payload.size(), sections);
}

// Records the client never posted (offline, crashed) are dropped after a few days.
static void PruneRunDir(void)
{
	static constexpr ULONGLONG kMaxAge = 3ull * 24 * 3600 * 10000000ull;
	char szGlob[MAX_PATH];
	V_snprintf(szGlob, sizeof(szGlob), "%s/*.rec", kRunDir);
	WIN32_FIND_DATAA fd;
	const HANDLE h = FindFirstFileA(szGlob, &fd);
	if (h == INVALID_HANDLE_VALUE)
		return;
	FILETIME now;
	GetSystemTimeAsFileTime(&now);
	const ULONGLONG tNow = (static_cast<ULONGLONG>(now.dwHighDateTime) << 32) | now.dwLowDateTime;
	int nChecked = 0;
	do
	{
		const ULONGLONG t = (static_cast<ULONGLONG>(fd.ftLastWriteTime.dwHighDateTime) << 32) | fd.ftLastWriteTime.dwLowDateTime;
		if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) && tNow > t && tNow - t > kMaxAge)
		{
			char szPath[MAX_PATH];
			V_snprintf(szPath, sizeof(szPath), "%s/%s", kRunDir, fd.cFileName);
			DeleteFileA(szPath);
		}
	} while (++nChecked < 512 && FindNextFileA(h, &fd));
	FindClose(h);
}

static bool WriteRecord(const std::vector<uint8_t>& buf)
{
	CreateDirectoryA("platform/aimtrainer", nullptr);
	CreateDirectoryA(kRunDir, nullptr);
	PruneRunDir();
	char szPath[MAX_PATH], szTmp[MAX_PATH];
	V_snprintf(szPath, sizeof(szPath), "%s/%s.rec", kRunDir, s_Run.ticketHex);
	V_snprintf(szTmp, sizeof(szTmp), "%s/%s.tmp", kRunDir, s_Run.ticketHex);
	FILE* f = nullptr;
	if (fopen_s(&f, szTmp, "wb") != 0 || !f)
		return false;
	const bool ok = fwrite(buf.data(), 1, buf.size(), f) == buf.size();
	fclose(f);
	if (!ok || !MoveFileExA(szTmp, szPath, MOVEFILE_REPLACE_EXISTING))
	{
		DeleteFileA(szTmp);
		return false;
	}
	return true;
}

static bool BuildAndWrite(void)
{
	std::vector<uint8_t> buf;
	buf.reserve(sizeof(AimTRecHeader_s) + s_Run.cmds.size() * sizeof(AimTRecCmd_s) + s_Run.pos.size() + 65536);
	AimTRecHeader_s hdr;
	memset(&hdr, 0, sizeof(hdr));
	memcpy(hdr.magic, AIMTREC_MAGIC, sizeof(hdr.magic));
	hdr.version = AIMTREC_VERSION;
	hdr.flags = 1u;
#if defined(AIMTREC_HAS_KEY)
	hdr.flags |= 2u;
#endif // AIMTREC_HAS_KEY
	memcpy(hdr.ticket, s_Run.ticket, 16);
	hdr.seed = s_Run.seed;
	hdr.scenarioHash = s_Run.scenarioHash;
	hdr.buildStamp = g_SDKDll.GetNTHeaders()->FileHeader.TimeDateStamp;
	hdr.tickInterval = gpGlobals ? gpGlobals->tickInterval : 0.0f;
	buf.insert(buf.end(), reinterpret_cast<const uint8_t*>(&hdr), reinterpret_cast<const uint8_t*>(&hdr) + sizeof(hdr));

	uint32_t sections = 0;
	PutCounted(buf, AIMTREC_TAG_CMDS, s_Run.cmds, sections);
	PutCounted(buf, AIMTREC_TAG_BOLT, s_Run.bolts, sections);
	PutCounted(buf, AIMTREC_TAG_HITS, s_Run.hits, sections);
	PutCounted(buf, AIMTREC_TAG_TGTS, s_Run.targets, sections);
	PutSection(buf, AIMTREC_TAG_TPOS, s_Run.pos.data(), s_Run.pos.size(), sections);
	PutCounted(buf, AIMTREC_TAG_CLOK, s_Run.clocks, sections);
	PutCounted(buf, AIMTREC_TAG_SIMC, s_Run.sims, sections);
	PutSection(buf, AIMTREC_TAG_TEXT, s_Run.text.data(), s_Run.text.size(), sections);

	uint8_t mac[32];
	memset(mac, 0, sizeof(mac));
	++sections;
	reinterpret_cast<AimTRecHeader_s*>(buf.data())->sectionCount = sections;
#if defined(AIMTREC_HAS_KEY)
	HmacSha256(s_AimTRecKey, sizeof(s_AimTRecKey), buf.data(), buf.size(), mac);
#else
	static bool s_bWarnedUnsealed = false;
	if (!s_bWarnedUnsealed)
	{
		s_bWarnedUnsealed = true;
		Warning(eDLL_T::SERVER, "[AIMT-REC] built without aimtrainer_record_key.h -- records are written unsealed\n");
	}
#endif // AIMTREC_HAS_KEY
	--sections;
	PutSection(buf, AIMTREC_TAG_SEAL, mac, sizeof(mac), sections);

	if (buf.size() > AIMTREC_MAX_BYTES)
	{
		Warning(eDLL_T::SERVER, "[AIMT-REC] record %zu bytes is over the cap, not written\n", buf.size());
		return false;
	}
	if (!WriteRecord(buf))
	{
		Warning(eDLL_T::SERVER, "[AIMT-REC] could not write %s/%s.rec\n", kRunDir, s_Run.ticketHex);
		return false;
	}
	if (aimt_rec_diag.GetBool())
		Msg(eDLL_T::SERVER, "[AIMT-REC] wrote %s: %zu bytes, cmds=%zu bolts=%zu hits=%zu targets=%zu sims=%zu\n",
			s_Run.ticketHex, buf.size(), s_Run.cmds.size(), s_Run.bolts.size(), s_Run.hits.size(), s_Run.targets.size(), s_Run.sims.size());
	return true;
}

static void ResetRun(void)
{
	s_Run.active = false;
	s_Run.ticketed = false;
	s_Run.truncated = false;
	s_Run.player = SDKEntityHandle();
	s_Run.playerSlot = -1;
	s_Run.currentCmd = -1;
	s_Run.moving.clear();
	s_Run.lead.clear();
	s_Run.cmds.clear();
	s_Run.cmds.shrink_to_fit();
	s_Run.bolts.clear();
	s_Run.hits.clear();
	s_Run.targets.clear();
	s_Run.pos.clear();
	s_Run.pos.shrink_to_fit();
	s_Run.clocks.clear();
	s_Run.sims.clear();
	s_Run.text.clear();
}

//-----------------------------------------------------------------------------
// Engine taps
//-----------------------------------------------------------------------------
void AimTRecord_PreRunCommand(CPlayer* pPlayer, const CUserCmd* pCmd)
{
	const std::lock_guard<std::recursive_mutex> lock(s_RunLock);
	if (!IsRunPlayer(pPlayer) || !pCmd)
		return;
	s_Run.currentCmd = static_cast<int>(s_Run.cmds.size());
}

void AimTRecord_PostRunCommand(CPlayer* pPlayer, const CUserCmd* pCmd)
{
	const std::lock_guard<std::recursive_mutex> lock(s_RunLock);
	if (!IsRunPlayer(pPlayer) || !pCmd)
		return;
	s_Run.currentCmd = -1;
	if (s_Run.cmds.size() >= kMaxCmds)
	{
		s_Run.truncated = true;
		return;
	}
	AimTRecCmd_s c;
	memset(&c, 0, sizeof(c));
	c.t = RunTime();
	c.cmdTime = pCmd->command_time;
	c.commandNumber = pCmd->command_number;
	c.tickCount = pCmd->tick_count;
	c.pitch = pCmd->viewangles.x;
	c.yaw = pCmd->viewangles.y;
	c.forwardMove = pCmd->forwardmove;
	c.sideMove = pCmd->sidemove;
	c.upMove = pCmd->upmove;
	c.buttons = static_cast<uint32_t>(pCmd->buttons);
	c.flags = pCmd->controllermode ? 1 : 0;
	c.impulse = pCmd->impulse;
	c.weaponSelect = pCmd->weaponselect;
	c.frameTime = pCmd->frametime;
	Vector3D eye;
	CPlayer__EyePosition(pPlayer, &eye);
	c.eye[0] = eye.x; c.eye[1] = eye.y; c.eye[2] = eye.z;
	s_Run.cmds.push_back(c);
}

void AimTRecord_OnBolt(int64_t owner, int64_t bolt, int64_t weapon, const float* pOrigin, const float* pDir,
	float flSpeed, float flHitSize, bool bGravity)
{
	const std::lock_guard<std::recursive_mutex> lock(s_RunLock);
	if (!IsRunPlayer(reinterpret_cast<void*>(owner)) || !bolt || !pOrigin || !pDir)
		return;
	if (s_Run.bolts.size() >= kMaxBolts)
	{
		s_Run.truncated = true;
		return;
	}
	AimTRecBolt_s b;
	memset(&b, 0, sizeof(b));
	b.t = RunTime();
	b.cmdIndex = s_Run.currentCmd;
	b.bolt = SDKEntityState_GetHandle(reinterpret_cast<void*>(bolt)).Raw();
	b.weapon = weapon ? SDKEntityState_GetHandle(reinterpret_cast<void*>(weapon)).Raw() : INVALID_EHANDLE_INDEX;
	memcpy(b.origin, pOrigin, sizeof(b.origin));
	memcpy(b.dir, pDir, sizeof(b.dir));
	b.speed = flSpeed;
	b.hitSize = flHitSize;
	b.gravity = bGravity ? 1 : 0;
	Vector3D eye, origin;
	QAngle ang;
	CPlayer* const pRun = RunPlayer();
	if (!pRun)
		return;
	PlayerView(pRun, eye, origin, ang);
	b.eyeAngles[0] = ang.x;
	b.eyeAngles[1] = ang.y;
	b.eye[0] = eye.x; b.eye[1] = eye.y; b.eye[2] = eye.z;
	s_Run.bolts.push_back(b);
}

void AimTRecord_Frame(void)
{
	const std::lock_guard<std::recursive_mutex> lock(s_RunLock);
	if (!s_Run.active || !gpGlobals)
		return;
	const float t = RunTime();
	if (s_Run.clocks.size() < kMaxClocks)
	{
		AimTRecClock_s c;
		c.t = t;
		ConVar* const pScale = g_pCVar ? g_pCVar->FindVar("host_timescale") : nullptr;
		c.worldScale = pScale ? pScale->GetFloat() : 1.0f;
		c.wall = Plat_FloatTime() - s_Run.wall0;
		s_Run.clocks.push_back(c);
	}
	else
		s_Run.truncated = true;

	// The strafe tracker classifies against every frame's sample, so the verifier needs them all.
	CPlayer* const pRun = RunPlayer();
	if (!pRun)
		return;
	const bool bEveryFrame = AimTStrafe_IsTracking(pRun);
	if ((!bEveryFrame && t - s_Run.lastPosT < kPosInterval) || s_Run.targets.empty())
		return;
	s_Run.lastPosT = t;

	const size_t start = s_Run.pos.size();
	const size_t head = 8;
	s_Run.pos.resize(start + head);
	uint16_t count = 0;
	for (size_t i = 0; i < s_Run.targets.size() && count < 64; ++i)
	{
		void* const pEnt = SDKEntityState_Resolve(SDKEntityHandle(s_Run.targets[i].handle), ESide::Server);
		if (!pEnt)
			continue;
		if (s_Run.pos.size() + sizeof(AimTRecPos_s) > kMaxPosBytes)
		{
			s_Run.truncated = true;
			break;
		}
		const Vector3D& o = reinterpret_cast<CBaseEntity*>(pEnt)->Diag_AbsOrigin();
		AimTRecPos_s p;
		p.target = static_cast<uint16_t>(i);
		p.pad = 0;
		p.pos[0] = o.x; p.pos[1] = o.y; p.pos[2] = o.z;
		const uint8_t* const raw = reinterpret_cast<const uint8_t*>(&p);
		s_Run.pos.insert(s_Run.pos.end(), raw, raw + sizeof(p));
		++count;
	}
	if (count == 0)
	{
		s_Run.pos.resize(start);
		return;
	}
	memcpy(s_Run.pos.data() + start, &t, 4);
	memcpy(s_Run.pos.data() + start + 4, &count, 2);
	const uint16_t nCmds = static_cast<uint16_t>(s_Run.cmds.size());
	memcpy(s_Run.pos.data() + start + 6, &nCmds, 2);
}

void AimTRecord_LevelShutdown(void)
{
	const std::lock_guard<std::recursive_mutex> lock(s_RunLock);
	ResetRun();
}

void AimTRecord_NoteScriptCommand(void)
{
	++s_nScriptCommands;
}

//-----------------------------------------------------------------------------
// Script: run lifecycle
//-----------------------------------------------------------------------------
static SQRESULT Script_AimT_RecBegin(HSQUIRRELVM v)
{
	const std::lock_guard<std::recursive_mutex> lock(s_RunLock);
	CPlayer* const pPlayer = ThisPlayer(v);
	std::string ticket, seed, canonical;
	AimTSimVec mins, maxs, center;
	bool ok = pPlayer && gpGlobals && ArgString(v, 2, ticket, 32) && ArgString(v, 3, seed, 16)
		&& ArgString(v, 4, canonical, kCanonicalMax) && ArgVec(v, 5, mins) && ArgVec(v, 6, maxs) && ArgVec(v, 7, center);
	AimTSimScenario sc;
	std::string err;
	if (ok && !AimTSim_ParseScenario(canonical.data(), canonical.size(), sc, err))
	{
		Warning(eDLL_T::SERVER, "[AIMT-REC] scenario refused: %s\n", err.c_str());
		ok = false;
	}
	ResetRun();
	if (!ok)
	{
		sq_pushbool(v, false);
		SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
	}

	s_Run.ticketed = !ticket.empty();
	memset(s_Run.ticket, 0, sizeof(s_Run.ticket));
	memset(s_Run.ticketHex, 0, sizeof(s_Run.ticketHex));
	uint8_t seedBytes[8];
	if (s_Run.ticketed)
	{
		if (!ParseHex(ticket.c_str(), s_Run.ticket, 16) || !ParseHex(seed.c_str(), seedBytes, 8))
		{
			Warning(eDLL_T::SERVER, "[AIMT-REC] ticket or seed is not lowercase hex, run is unranked\n");
			s_Run.ticketed = false;
		}
		else
		{
			V_strncpy(s_Run.ticketHex, ticket.c_str(), sizeof(s_Run.ticketHex));
			s_Run.seed = 0;
			for (int i = 0; i < 8; ++i)
				s_Run.seed = (s_Run.seed << 8) | seedBytes[i];
		}
	}
	if (!s_Run.ticketed)
	{
		LARGE_INTEGER qpc;
		QueryPerformanceCounter(&qpc);
		s_Run.seed = static_cast<uint64_t>(qpc.QuadPart) * 0x9E3779B97F4A7C15ull ^ static_cast<uint64_t>(GetCurrentProcessId());
	}

	s_Run.active = true;
	s_Run.player = SDKEntityState_GetHandle(pPlayer);
	s_Run.t0 = gpGlobals->curTime;
	s_Run.wall0 = Plat_FloatTime();
	s_Run.lastPosT = -1.0f;
	s_Run.scenarioHash = Fnv1a(canonical.data(), canonical.size());
	s_Run.sim.Init(s_Run.seed, sc, mins, maxs, center);
	s_Run.moving.assign(s_Run.sim.SlotCount(), 0);
	s_Run.lead.assign(s_Run.sim.SlotCount(), 0.1);
	s_Run.cmds.reserve(8192);

	char buf[64];
	TextAppendF("room.mins.x", "%.3f", mins.x); TextAppendF("room.mins.y", "%.3f", mins.y); TextAppendF("room.mins.z", "%.3f", mins.z);
	TextAppendF("room.maxs.x", "%.3f", maxs.x); TextAppendF("room.maxs.y", "%.3f", maxs.y); TextAppendF("room.maxs.z", "%.3f", maxs.z);
	TextAppendF("room.center.x", "%.3f", center.x); TextAppendF("room.center.y", "%.3f", center.y); TextAppendF("room.center.z", "%.3f", center.z);
	ConVar* const pCheats = g_pCVar ? g_pCVar->FindVar("sv_cheats") : nullptr;
	TextAppend("sv_cheats", pCheats ? pCheats->GetString() : "?");
	V_snprintf(buf, sizeof(buf), "%d", s_nScriptCommands);
	TextAppend("script_cmds.begin", buf);
	V_snprintf(buf, sizeof(buf), "%u", SDKEntityState_GetHandle(pPlayer).Raw());
	TextAppend("player", buf);

	if (aimt_rec_diag.GetBool())
		Msg(eDLL_T::SERVER, "[AIMT-REC] begin %s slots=%d hash=%08x\n", s_Run.ticketed ? s_Run.ticketHex : "(unranked)", s_Run.sim.SlotCount(), s_Run.scenarioHash);
	sq_pushbool(v, true);
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT Script_AimT_RecMark(HSQUIRRELVM v)
{
	const std::lock_guard<std::recursive_mutex> lock(s_RunLock);
	std::string key, value;
	if (IsRunPlayer(ThisPlayer(v)) && ArgString(v, 2, key, 48) && ArgString(v, 3, value, 256))
	{
		char t[32];
		V_snprintf(t, sizeof(t), "%.4f", static_cast<double>(RunTime()));
		TextAppend(("mark." + key).c_str(), value.c_str());
		TextAppend(("mark." + key + ".t").c_str(), t);
	}
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

// Returns the ticket id when a ticketed record was written, else "".
static SQRESULT Script_AimT_RecEnd(HSQUIRRELVM v)
{
	const std::lock_guard<std::recursive_mutex> lock(s_RunLock);
	std::string claims;
	std::string result;
	if (IsRunPlayer(ThisPlayer(v)) && ArgString(v, 2, claims, kClaimsMax))
	{
		char buf[64];
		V_snprintf(buf, sizeof(buf), "%d", s_nScriptCommands);
		TextAppend("script_cmds.end", buf);
		TextAppend("truncated", s_Run.truncated ? "1" : "0");
		size_t start = 0;
		while (start < claims.size())
		{
			size_t end = claims.find(';', start);
			if (end == std::string::npos)
				end = claims.size();
			const std::string pair = claims.substr(start, end - start);
			start = end + 1;
			const size_t eq = pair.find('=');
			if (eq == std::string::npos || eq == 0 || eq > 32)
				continue;
			TextAppend(("claim." + pair.substr(0, eq)).c_str(), pair.substr(eq + 1).c_str());
		}
		if (s_Run.ticketed && BuildAndWrite())
			result = s_Run.ticketHex;
	}
	ResetRun();
	sq_pushstring(v, result.c_str(), static_cast<SQInteger>(result.size()));
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT Script_AimT_RecAbort(HSQUIRRELVM v)
{
	const std::lock_guard<std::recursive_mutex> lock(s_RunLock);
	if (IsRunPlayer(ThisPlayer(v)))
		ResetRun();
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT Script_AimT_SimActive(HSQUIRRELVM v)
{
	const std::lock_guard<std::recursive_mutex> lock(s_RunLock);
	sq_pushbool(v, IsRunPlayer(ThisPlayer(v)));
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

//-----------------------------------------------------------------------------
// Script: seeded targets. Player inputs are read from the player, not passed in.
//-----------------------------------------------------------------------------
static SQRESULT Script_AimT_SimSpawn(HSQUIRRELVM v)
{
	const std::lock_guard<std::recursive_mutex> lock(s_RunLock);
	CPlayer* const pPlayer = ThisPlayer(v);
	SQInteger nSlot = -1;
	AimTSimVec out{ 0.0, 0.0, 0.0 };
	if (IsRunPlayer(pPlayer) && ArgInt(v, 2, nSlot) && nSlot >= 0 && nSlot < s_Run.sim.SlotCount())
	{
		Vector3D eye, origin;
		QAngle ang;
		PlayerView(pPlayer, eye, origin, ang);
		const double t = SimNow();
		const bool ok = s_Run.sim.SpawnCandidate(static_cast<int>(nSlot), ToSim(eye), ToSim(origin), ang.y, out);
		LogSim(AIMTREC_SIM_SPAWN, static_cast<int>(nSlot), t, ToSim(eye), ToSim(origin), ang.y, out, 0.0, ok);
	}
	PushVec(v, out);
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT Script_AimT_SimBegin(HSQUIRRELVM v)
{
	const std::lock_guard<std::recursive_mutex> lock(s_RunLock);
	CPlayer* const pPlayer = ThisPlayer(v);
	SQInteger nSlot = -1;
	AimTSimVec start{ 0.0, 0.0, 0.0 };
	AimTSimVec out{ 0.0, 0.0, 0.0 };
	if (IsRunPlayer(pPlayer) && ArgInt(v, 2, nSlot) && ArgVec(v, 3, start) && nSlot >= 0 && nSlot < s_Run.sim.SlotCount())
	{
		Vector3D eye, origin;
		QAngle ang;
		PlayerView(pPlayer, eye, origin, ang);
		const double t = SimNow();
		const bool moving = s_Run.sim.MotionBegin(static_cast<int>(nSlot), t, start, ToSim(origin), ang.y, out);
		s_Run.moving[nSlot] = moving ? 1 : 0;
		s_Run.lead[nSlot] = 0.1;
		LogSim(AIMTREC_SIM_BEGIN, static_cast<int>(nSlot), t, start, ToSim(origin), ang.y, out, 0.0, moving);
	}
	else
		out = start;
	PushVec(v, out);
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT Script_AimT_SimMoving(HSQUIRRELVM v)
{
	const std::lock_guard<std::recursive_mutex> lock(s_RunLock);
	SQInteger nSlot = -1;
	const bool moving = IsRunPlayer(ThisPlayer(v)) && ArgInt(v, 2, nSlot) && nSlot >= 0
		&& nSlot < static_cast<SQInteger>(s_Run.moving.size()) && s_Run.moving[nSlot];
	sq_pushbool(v, moving);
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT Script_AimT_SimAdvance(HSQUIRRELVM v)
{
	const std::lock_guard<std::recursive_mutex> lock(s_RunLock);
	CPlayer* const pPlayer = ThisPlayer(v);
	SQInteger nSlot = -1;
	AimTSimVec out{ 0.0, 0.0, 0.0 };
	if (IsRunPlayer(pPlayer) && ArgInt(v, 2, nSlot) && nSlot >= 0 && nSlot < s_Run.sim.SlotCount())
	{
		Vector3D eye, origin;
		QAngle ang;
		PlayerView(pPlayer, eye, origin, ang);
		const double t = SimNow();
		double lead = 0.1;
		const bool ok = s_Run.sim.Advance(static_cast<int>(nSlot), t, ToSim(origin), ang.y, out, lead);
		s_Run.lead[nSlot] = lead;
		LogSim(AIMTREC_SIM_ADVANCE, static_cast<int>(nSlot), t, AimTSimVec{ 0, 0, 0 }, ToSim(origin), ang.y, out, lead, ok);
	}
	PushVec(v, out);
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT Script_AimT_SimLead(HSQUIRRELVM v)
{
	const std::lock_guard<std::recursive_mutex> lock(s_RunLock);
	SQInteger nSlot = -1;
	float lead = 0.1f;
	if (IsRunPlayer(ThisPlayer(v)) && ArgInt(v, 2, nSlot) && nSlot >= 0 && nSlot < static_cast<SQInteger>(s_Run.lead.size()))
		lead = static_cast<float>(s_Run.lead[nSlot]);
	sq_pushfloat(v, lead);
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT Script_AimT_SimSpeedScale(HSQUIRRELVM v)
{
	const std::lock_guard<std::recursive_mutex> lock(s_RunLock);
	SQFloat flScale = 1.0f;
	if (IsRunPlayer(ThisPlayer(v)) && SQ_SUCCEEDED(sq_getfloat(v, 2, &flScale)) && std::isfinite(flScale))
	{
		s_Run.sim.SetSpeedScale(flScale);
		LogSim(AIMTREC_SIM_SPEEDSCALE, 0, SimNow(), AimTSimVec{ 0, 0, 0 }, AimTSimVec{ 0, 0, 0 }, flScale, AimTSimVec{ 0, 0, 0 }, 0.0, true);
	}
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

//-----------------------------------------------------------------------------
// Script: targets and damage. Values are read from the engine objects.
//-----------------------------------------------------------------------------
static SQRESULT Script_AimT_RecTarget(HSQUIRRELVM v)
{
	const std::lock_guard<std::recursive_mutex> lock(s_RunLock);
	SQInteger nSlot = -1, nSpawn = -1, nEncoded = -1;
	if (IsRunPlayer(ThisPlayer(v)) && ArgInt(v, 2, nSlot) && ArgInt(v, 3, nSpawn) && ArgInt(v, 4, nEncoded)
		&& nSlot >= 0 && nSlot < 0xFFFF && nSpawn >= 0 && nSpawn < 0xFFFF)
	{
		uint32_t handle = 0;
		CBaseEntity* const pEnt = ResolveEncoded(nEncoded, handle);
		if (!pEnt)
			Warning(eDLL_T::SERVER, "[AIMT-REC] target handle %lld did not resolve\n", static_cast<long long>(nEncoded));
		else if (s_Run.targets.size() >= kMaxTargets)
			s_Run.truncated = true;
		else
		{
			AimTRecTarget_s e;
			memset(&e, 0, sizeof(e));
			e.t = RunTime();
			e.handle = handle;
			e.slot = static_cast<uint16_t>(nSlot);
			e.spawnIndex = static_cast<uint16_t>(nSpawn);
			const Vector3D& mn = pEnt->Diag_CollMins();
			const Vector3D& mx = pEnt->Diag_CollMaxs();
			e.mins[0] = mn.x; e.mins[1] = mn.y; e.mins[2] = mn.z;
			e.maxs[0] = mx.x; e.maxs[1] = mx.y; e.maxs[2] = mx.z;
			e.modelScale = 1.0f;
			e.health = pEnt->Diag_Health();
			e.maxHealth = pEnt->Diag_MaxHealth();
			s_Run.targets.push_back(e);
		}
	}
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static void PushHit(uint8_t kind, uint32_t victim, int healthBefore, const CTakeDamageInfo* pInfo)
{
	if (s_Run.hits.size() >= kMaxHits)
	{
		s_Run.truncated = true;
		return;
	}
	AimTRecHit_s h;
	memset(&h, 0, sizeof(h));
	h.t = RunTime();
	h.victim = victim;
	h.kind = kind;
	h.healthBefore = healthBefore;
	h.inflictor = h.attacker = h.weapon = INVALID_EHANDLE_INDEX;
	if (pInfo)
	{
		DamageView_s d;
		ReadDamage(pInfo, d);
		h.inflictor = d.inflictor;
		h.attacker = d.attacker;
		h.weapon = d.weapon;
		h.damage = std::isfinite(d.damage) ? d.damage : 0.0f;
		h.pos[0] = d.pos.x; h.pos[1] = d.pos.y; h.pos[2] = d.pos.z;
		h.hitGroup = d.hitGroup;
		h.scriptDamageType = d.scriptType;
	}
	s_Run.hits.push_back(h);
}

static SQRESULT Script_AimT_RecHit(HSQUIRRELVM v)
{
	const std::lock_guard<std::recursive_mutex> lock(s_RunLock);
	SQInteger nEncoded = -1;
	if (IsRunPlayer(ThisPlayer(v)) && ArgInt(v, 2, nEncoded))
	{
		uint32_t handle = 0;
		CBaseEntity* const pEnt = ResolveEncoded(nEncoded, handle);
		const CTakeDamageInfo* const pInfo = DamageInfoArg(v, 3);
		if (pEnt && pInfo)
			PushHit(0, handle, pEnt->Diag_Health(), pInfo);
	}
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT Script_AimT_RecPlayerHit(HSQUIRRELVM v)
{
	const std::lock_guard<std::recursive_mutex> lock(s_RunLock);
	CPlayer* const pPlayer = ThisPlayer(v);
	if (IsRunPlayer(pPlayer))
	{
		const CTakeDamageInfo* const pInfo = DamageInfoArg(v, 2);
		if (pInfo)
			PushHit(1, SDKEntityState_GetHandle(pPlayer).Raw(), pPlayer->Diag_Health(), pInfo);
	}
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT Script_AimT_RecDeath(HSQUIRRELVM v)
{
	const std::lock_guard<std::recursive_mutex> lock(s_RunLock);
	CPlayer* const pPlayer = ThisPlayer(v);
	if (IsRunPlayer(pPlayer))
		PushHit(2, SDKEntityState_GetHandle(pPlayer).Raw(), pPlayer->Diag_Health(), nullptr);
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

//-----------------------------------------------------------------------------
// Registration
//-----------------------------------------------------------------------------
void AimTRecord_RegisterPlayerFuncs(ScriptClassDescriptor_t* pPlayerStruct)
{
	if (!pPlayerStruct)
		return;
	pPlayerStruct->AddFunction("AimT_RecBegin", "Script_AimT_RecBegin",
		"Starts a run record and the seeded target sim. Empty ticket = unranked.", "bool",
		"string ticket, string seed, string canonical, vector roomMins, vector roomMaxs, vector roomCenter", false, Script_AimT_RecBegin);
	pPlayerStruct->AddFunction("AimT_RecMark", "Script_AimT_RecMark", "Notes a run event.", "void", "string key, string value", false, Script_AimT_RecMark);
	pPlayerStruct->AddFunction("AimT_RecEnd", "Script_AimT_RecEnd",
		"Ends the record. Returns the ticket when a record file was written.", "string", "string claims", false, Script_AimT_RecEnd);
	pPlayerStruct->AddFunction("AimT_RecAbort", "Script_AimT_RecAbort", "Drops the run record.", "void", "", false, Script_AimT_RecAbort);
	pPlayerStruct->AddFunction("AimT_SimActive", "Script_AimT_SimActive", "True while this player has a run record.", "bool", "", false, Script_AimT_SimActive);
	pPlayerStruct->AddFunction("AimT_SimSpawn", "Script_AimT_SimSpawn", "Next seeded spawn candidate for a target slot.", "vector", "int slot", false, Script_AimT_SimSpawn);
	pPlayerStruct->AddFunction("AimT_SimBegin", "Script_AimT_SimBegin", "Starts a slot's motion from where it spawned.", "vector", "int slot, vector start", false, Script_AimT_SimBegin);
	pPlayerStruct->AddFunction("AimT_SimMoving", "Script_AimT_SimMoving", "True when the slot's last spawn moves.", "bool", "int slot", false, Script_AimT_SimMoving);
	pPlayerStruct->AddFunction("AimT_SimAdvance", "Script_AimT_SimAdvance", "Next position of a moving slot.", "vector", "int slot", false, Script_AimT_SimAdvance);
	pPlayerStruct->AddFunction("AimT_SimLead", "Script_AimT_SimLead", "Seconds the last advance looks ahead.", "float", "int slot", false, Script_AimT_SimLead);
	pPlayerStruct->AddFunction("AimT_SimSpeedScale", "Script_AimT_SimSpeedScale", "Scales every slot's speed.", "void", "float scale", false, Script_AimT_SimSpeedScale);
	pPlayerStruct->AddFunction("AimT_RecTarget", "Script_AimT_RecTarget", "Registers a spawned target entity.", "void", "int slot, int spawnIndex, int encodedHandle", false, Script_AimT_RecTarget);
	pPlayerStruct->AddFunction("AimT_RecHit", "Script_AimT_RecHit", "Records damage this player dealt to a target.", "void", "int encodedVictim, var damageInfo", false, Script_AimT_RecHit);
	pPlayerStruct->AddFunction("AimT_RecPlayerHit", "Script_AimT_RecPlayerHit", "Records damage this player took.", "void", "var damageInfo", false, Script_AimT_RecPlayerHit);
	pPlayerStruct->AddFunction("AimT_RecDeath", "Script_AimT_RecDeath", "Records this player's death.", "void", "", false, Script_AimT_RecDeath);
}

void AimTRecord_RegisterServerFunctions(CSquirrelVM* s)
{
	(void)s;
}

//-----------------------------------------------------------------------------
// The ScriptDamageInfo class tag. Both halves carry the reader; the server
// VM only ever builds instances of the server one, so either tag is accepted.
//-----------------------------------------------------------------------------
void VAimTRecord::GetAdr(void) const
{
	LogVarAdr("AimTRec_DamageInfoClass0", s_pDamageInfoClass[0]);
	LogVarAdr("AimTRec_DamageInfoClass1", s_pDamageInfoClass[1]);
}

void VAimTRecord::GetVar(void) const
{
	// DamageInfo_GetDamage: instance check against the class tag, then reads m_flDamage at +0x38.
	static constexpr auto sig = SigMaker_CreateCodeSignature(SigMaker_CaptureStrSignature(
		"3D 01 00 00 01 74 ?? 4C 8D 05 ?? ?? ?? ?? 48 8D 54 24 ?? E8 ?? ?? ?? ?? 48 85 C0 74 ?? 48 8B 40 08 F3 0F 10 40 38"));
	const CModule::ModuleSections_t& text = g_GameDll.GetSectionByName(".text");
	CModule::ModuleSections_t scan(text.m_pSectionBase, text.m_nSectionSize);
	for (size_t n = 0; n < 2 && scan.IsSectionValid(); ++n)
	{
		const CMemory hit = g_GameDll.FindPatternSIMD(sig.GetData(), sig.GetMask(), &scan);
		if (!hit)
			break;
		s_pDamageInfoClass[n] = hit.Offset(7).ResolveRelativeAddress(3, 7).RCast<void*>();
		const QWORD next = hit.GetPtr() + 1;
		const QWORD end = text.m_pSectionBase + text.m_nSectionSize;
		scan = CModule::ModuleSections_t(next, next < end ? static_cast<size_t>(end - next) : 0);
	}
	if (!s_pDamageInfoClass[0] && !s_pDamageInfoClass[1])
		Warning(eDLL_T::SERVER, "[AIMT-REC] ScriptDamageInfo class unresolved -- hits are not recorded\n");
}
