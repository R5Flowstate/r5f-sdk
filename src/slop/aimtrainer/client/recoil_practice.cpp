//=============================================================================//
//
// Purpose: recoil practice capture and script feed (see recoil_practice.h).
//
//=============================================================================//
#include "core/stdafx.h"
#include "tier0/memaddr.h"
#include "tier0/platform.h"
#include "tier1/cvar.h"
#include "vscript/vscript.h"
#include "vscript/languages/squirrel_re/include/sqvm.h"
#include "vscript/languages/squirrel_re/vsquirrel.h"
#include "vscript/vsquirrel_s21.h"
#include "engine/client/net_bridge_internal.h"
#include "slop/aimtrainer/client/recoil_practice.h"
#include "slop/aimtrainer/shared/recoil_practice_math.h"
#include "public/client_class.h"
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <unordered_map>

static ConVar cl_recoil_practice("cl_recoil_practice", "0", FCVAR_RELEASE | FCVAR_ARCHIVE,
	"Recoil practice HUD: the weapon's spray pattern with your pull over it, spray score and reset countdown.",
	true, 0.f, true, 1.f);

static ConVar cl_recoil_practice_hitbox_radius("cl_recoil_practice_hitbox_radius", "7", FCVAR_RELEASE | FCVAR_ARCHIVE,
	"Radius in inches of the target zone a shot must land in to count as on target.",
	true, 1.f, true, 48.f);

static ConVar cl_recoil_practice_scale("cl_recoil_practice_scale", "6", FCVAR_RELEASE | FCVAR_ARCHIVE,
	"Magnification of the impacts and hit zone around the crosshair; 1 is true scale.",
	true, 1.f, true, 30.f);

static ConVar cl_recoil_practice_deep("cl_recoil_practice_deep", "0", FCVAR_RELEASE,
	"Recoil practice spray report between sprays: pattern vs pull, per-shot misses, spray trend and tips.",
	true, 0.f, true, 1.f);

static ConVar cl_recoil_practice_log("cl_recoil_practice_log", "0", FCVAR_DEVELOPMENTONLY,
	"[RCL-SHOT] per captured shot and [RCL-SPRAY] per finished spray. 1 = sprays, 2 = shots too.");

// C_WeaponX (S21 client half).
static constexpr ptrdiff_t WEAP_OFF_OWNER_HANDLE   = 5472;
static constexpr ptrdiff_t WEAP_OFF_LAST_ATTACK    = 5476;   // stamp the decay delay counts from
static constexpr ptrdiff_t WEAP_OFF_WEAPON_CLOCK   = 5488;
static constexpr ptrdiff_t WEAP_OFF_ACCUM          = 5644;   // m_kickPatternScaleBase, before decay
static constexpr ptrdiff_t WEAP_OFF_BURST_COUNT    = 5880;
static constexpr ptrdiff_t WEAP_OFF_BURST_INDEX    = 5884;
static constexpr ptrdiff_t WEAP_OFF_ROW_OVERRIDE   = 5888;
static constexpr ptrdiff_t WEAP_OFF_CLOCK_SEL_A    = 6660;
static constexpr ptrdiff_t WEAP_OFF_CLOCK_SEL_B    = 11208;
static constexpr ptrdiff_t WEAP_OFF_CLOCK_SEL_C    = 7004;
static constexpr ptrdiff_t WEAP_OFF_CLOCK_SEL_D    = 11198;
static constexpr ptrdiff_t WEAP_OFF_CLOCK_SEL_E    = 12160;
static constexpr ptrdiff_t WEAP_OFF_PATTERN_INDEX  = 8484;
static constexpr ptrdiff_t WEAP_OFF_PITCH_BASE     = 8488;
static constexpr ptrdiff_t WEAP_OFF_PITCH_SOFT     = 8504;
static constexpr ptrdiff_t WEAP_OFF_YAW_BASE       = 8508;
static constexpr ptrdiff_t WEAP_OFF_YAW_SOFT       = 8524;
static constexpr ptrdiff_t WEAP_OFF_VALUE_PER_SHOT = 8592;
static constexpr ptrdiff_t WEAP_OFF_DECAY_DELAY    = 8612;
static constexpr ptrdiff_t WEAP_OFF_DECAY_RATE     = 8616;

// C_Player.
static constexpr ptrdiff_t PLAYER_OFF_PUNCH_ANGLE     = 9288;
static constexpr ptrdiff_t PLAYER_OFF_AIM_DRIFT       = 10732;   // second accumulator AddViewKick feeds
static constexpr ptrdiff_t PLAYER_OFF_CURRENT_COMMAND = 13496;
static constexpr ptrdiff_t CMD_OFF_VIEWANGLES         = 0x0C;
static constexpr ptrdiff_t OWNER_VTBL_OFF_PLAYER      = 0x588;
static constexpr ptrdiff_t CLOCK_OFF_CURTIME          = 0x28;

// C_BaseEntity world origin.
static constexpr ptrdiff_t ENT_OFF_ABS_ORIGIN = 0x188;

// viewkick_patterns.txt entry: name[32], bulletCount, loopOffset, startMax, rows[64] of 4 floats.
static constexpr size_t    PATTERN_STRIDE    = 1068;
static constexpr int       PATTERN_MAX       = 32;
static constexpr int       PATTERN_MAX_ROWS  = 64;
static constexpr ptrdiff_t PATTERN_OFF_COUNT = 32;
static constexpr ptrdiff_t PATTERN_OFF_LOOP  = 36;
static constexpr ptrdiff_t PATTERN_OFF_ROWS  = 44;

// Client entity list: 32-byte slots of { entity*, serial }.
static constexpr size_t ENTLIST_STRIDE  = 32;
static constexpr int    ENTLIST_MAX_IDX = 0x4000;

static constexpr int RP_HISTORY = 20;
static constexpr const char* RP_BEST_PATH = "platform\\recoil_practice_best.txt";

enum RpStat_t
{
	RP_STAT_CONTROL = 0,
	RP_STAT_CONTROL_PITCH,
	RP_STAT_CONTROL_YAW,
	RP_STAT_ON_TARGET,
	RP_STAT_BIAS_PITCH,
	RP_STAT_BIAS_YAW,
	RP_STAT_JITTER,
	RP_STAT_LAG,
	RP_STAT_RECOIL_PITCH,
	RP_STAT_RECOIL_YAW,
	RP_STAT_DISTANCE,
	RP_STAT_SHOTS,
	RP_STAT_START_ROW,
	RP_STAT_PULL_PITCH,
	RP_STAT_PULL_YAW,
	RP_STAT_COUNT
};

struct RpEntRef_t
{
	int m_nIndex;
	unsigned int m_nSerial;
};

struct RpSpray_t
{
	int        m_nId;
	bool       m_bOpen;
	int        m_nShots;          // captured, capped at RP_MAX_SHOTS
	int        m_nFired;          // fired, uncapped
	int        m_nStartRow;
	RpShot_t   m_shots[RP_MAX_SHOTS];
	RpAnchor_t m_anchor;
	RpEntRef_t m_anchorEnt;
	RpStats_t  m_stats;
	float      m_flResidual[RP_MAX_SHOTS][2];
	float      m_flRecoil[RP_MAX_SHOTS][2];
	bool       m_bStatsDirty;
	char       m_szPattern[33];
};

struct RpHistory_t
{
	float m_flStat[RP_STAT_COUNT];
};

struct RpBest_t
{
	float m_flControl;
	float m_flOnTarget;
	int   m_nShots;
};

static RpEntRef_t  s_bound = { -1, 0 };
static RpSpray_t   s_spray;
static float       s_ref[RP_MAX_SHOTS][2];
static int         s_nRef = 0;
static int         s_nNextSprayId = 1;
static RpHistory_t s_history[RP_HISTORY];
static int         s_nHistory = 0;
static bool        s_bAnnounced = false;
static bool        s_bBestLoaded = false;
static std::unordered_map<std::string, RpBest_t> s_best;

template <typename T>
static inline T Read(const void* pBase, ptrdiff_t nOff)
{
	return *reinterpret_cast<const T*>(reinterpret_cast<uintptr_t>(pBase) + nOff);
}

//-----------------------------------------------------------------------------
// Entity access
//-----------------------------------------------------------------------------
static bool EntRef_FromIndex(int nIndex, RpEntRef_t* pOut)
{
	if (!g_pRecoilEntList || nIndex < 0 || nIndex >= ENTLIST_MAX_IDX)
		return false;
	const unsigned char* const pSlot = g_pRecoilEntList + ENTLIST_STRIDE * nIndex;
	if (!*reinterpret_cast<void* const*>(pSlot))
		return false;
	pOut->m_nIndex = nIndex;
	pOut->m_nSerial = *reinterpret_cast<const unsigned int*>(pSlot + 8);
	return true;
}

static void* EntRef_Resolve(const RpEntRef_t& ref)
{
	if (!g_pRecoilEntList || ref.m_nIndex < 0 || ref.m_nIndex >= ENTLIST_MAX_IDX)
		return nullptr;
	const unsigned char* const pSlot = g_pRecoilEntList + ENTLIST_STRIDE * ref.m_nIndex;
	if (*reinterpret_cast<const unsigned int*>(pSlot + 8) != ref.m_nSerial)
		return nullptr;
	return *reinterpret_cast<void* const*>(pSlot);
}

static bool Recoil_IsWeaponX(const void* pEntity)
{
	if (!pEntity)
		return false;

	const char* const pNetworkable = static_cast<const char*>(pEntity) + 0x18;
	const uintptr_t* const pVt = *reinterpret_cast<const uintptr_t* const*>(pNetworkable);
	if (!pVt || !pVt[3])
		return false;

	typedef const ClientClass* (__fastcall* GetClientClassFn)(const void*);
	const ClientClass* const pClass = reinterpret_cast<GetClientClassFn>(pVt[3])(pNetworkable);
	return pClass && pClass->m_pNetworkName && strcmp(pClass->m_pNetworkName, "CWeaponX") == 0;
}

static void* BoundWeapon(void)
{
	void* const pEnt = EntRef_Resolve(s_bound);
	return (pEnt && Recoil_IsWeaponX(pEnt)) ? pEnt : nullptr;
}

static void* EntityFromHandle(unsigned int nHandle)
{
	if (nHandle == 0xFFFFFFFF || !g_pRecoilEntList)
		return nullptr;
	const RpEntRef_t ref = { static_cast<int>(nHandle & 0xFFFF), nHandle >> 16 };
	return EntRef_Resolve(ref);
}

static void* OwnerPlayer(void* pWeapon)
{
	void* const pOwner = EntityFromHandle(Read<unsigned int>(pWeapon, WEAP_OFF_OWNER_HANDLE));
	if (!pOwner)
		return nullptr;
	void** const pVtbl = *reinterpret_cast<void***>(pOwner);
	return reinterpret_cast<void* (*)(void*)>(pVtbl[OWNER_VTBL_OFF_PLAYER / sizeof(void*)])(pOwner);
}

static bool FirstTimePredicted(void)
{
	const uintptr_t pFlag = NetObs_Sym(NetObsSym_t::IsFirstTimePredicted);
	if (!pFlag)
	{
		static bool s_bWarned = false;
		if (!s_bWarned)
		{
			s_bWarned = true;
			Warning(eDLL_T::CLIENT, "[RCL] IsFirstTimePredicted unresolved -- capture disabled\n");
		}
		return false;
	}
	return *reinterpret_cast<const unsigned char*>(pFlag) != 0;
}

//-----------------------------------------------------------------------------
// Weapon pattern state
//-----------------------------------------------------------------------------
static const unsigned char* PatternEntry(const void* pWeapon)
{
	if (!pWeapon || !g_pRecoilPatterns || !g_pRecoilPatternCount)
		return nullptr;
	const int nIndex = Read<int>(pWeapon, WEAP_OFF_PATTERN_INDEX);
	if (nIndex < 0 || nIndex >= *g_pRecoilPatternCount || nIndex >= PATTERN_MAX)
		return nullptr;
	return g_pRecoilPatterns + PATTERN_STRIDE * nIndex;
}

static int PatternRowCount(const unsigned char* pEntry)
{
	if (!pEntry)
		return 0;
	const int n = *reinterpret_cast<const int*>(pEntry + PATTERN_OFF_COUNT);
	return n < 0 ? 0 : (n > PATTERN_MAX_ROWS ? PATTERN_MAX_ROWS : n);
}

static int PatternLoop(const unsigned char* pEntry)
{
	if (!pEntry)
		return 0;
	const int n = *reinterpret_cast<const int*>(pEntry + PATTERN_OFF_LOOP);
	return n < 0 ? 0 : n;
}

static int RowFromAccum(const void* pWeapon, const unsigned char* pEntry, float flAccum)
{
	const int nRows = PatternRowCount(pEntry);
	if (nRows <= 0)
		return 0;
	const float flPerShot = Read<float>(pWeapon, WEAP_OFF_VALUE_PER_SHOT);
	int nRow = flPerShot > 0.0f ? static_cast<int>(flAccum / flPerShot) : Read<int>(pWeapon, WEAP_OFF_ROW_OVERRIDE);
	if (nRow < 0)
		nRow = 0;
	if (nRow > nRows - 1)
		nRow = nRows - 1;
	return nRow;
}

// The clock the decay getter reads: curtime, or the weapon clock in the states it selects.
static bool WeaponNow(const void* pWeapon, float* pflNow)
{
	if (!g_ppRecoilClock || !*g_ppRecoilClock)
		return false;
	float flNow = *reinterpret_cast<const float*>(*g_ppRecoilClock + CLOCK_OFF_CURTIME);
	if ((Read<int>(pWeapon, WEAP_OFF_CLOCK_SEL_A) > 0
			|| (!Read<int>(pWeapon, WEAP_OFF_CLOCK_SEL_B) && !Read<unsigned char>(pWeapon, WEAP_OFF_CLOCK_SEL_C)
				&& !Read<unsigned char>(pWeapon, WEAP_OFF_CLOCK_SEL_D)))
		&& Read<unsigned char>(pWeapon, WEAP_OFF_CLOCK_SEL_E))
		flNow = Read<float>(pWeapon, WEAP_OFF_WEAPON_CLOCK);
	*pflNow = flNow;
	return true;
}

// Seconds until the pattern accumulator decays to zero; 0 once it has.
static float ResetIn(const void* pWeapon, float* pflTotal)
{
	*pflTotal = 0.0f;
	float flNow = 0.0f;
	if (!pWeapon || !WeaponNow(pWeapon, &flNow))
		return 0.0f;
	const float flRaw = Read<float>(pWeapon, WEAP_OFF_ACCUM);
	const float flDelay = Read<float>(pWeapon, WEAP_OFF_DECAY_DELAY);
	const float flRate = Read<float>(pWeapon, WEAP_OFF_DECAY_RATE);
	const float flLast = Read<float>(pWeapon, WEAP_OFF_LAST_ATTACK);
	if (flRaw <= 0.0f)
	{
		// No pattern: the kick is one spring transient, over once the delay passes.
		*pflTotal = flDelay > 0.0f ? flDelay : 0.0f;
		const float f = flLast + flDelay - flNow;
		return f > 0.0f ? f : 0.0f;
	}
	if (flRate <= 0.0f)
		return 0.0f;
	*pflTotal = flDelay + flRaw / flRate;
	const float f = flLast + *pflTotal - flNow;
	return f > 0.0f ? f : 0.0f;
}

//-----------------------------------------------------------------------------
// Personal bests, keyed by pattern name
//-----------------------------------------------------------------------------
static void SanitizeKey(const char* pszIn, char* pszOut, size_t nOut)
{
	size_t n = 0;
	for (; pszIn && *pszIn && n + 1 < nOut; pszIn++)
	{
		const char c = *pszIn;
		if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_')
			pszOut[n++] = c;
	}
	pszOut[n] = '\0';
}

static void Best_Load(void)
{
	if (s_bBestLoaded)
		return;
	s_bBestLoaded = true;

	FILE* pFile = nullptr;
	if (fopen_s(&pFile, RP_BEST_PATH, "rb") != 0 || !pFile)
		return;
	char szLine[128];
	int nLines = 0;
	while (fgets(szLine, sizeof(szLine), pFile) && nLines++ < 256)
	{
		char szName[40] = { 0 };
		RpBest_t b = {};
		if (sscanf_s(szLine, "%39s %f %f %d", szName, static_cast<unsigned>(sizeof(szName)),
				&b.m_flControl, &b.m_flOnTarget, &b.m_nShots) != 4)
			continue;
		char szKey[33];
		SanitizeKey(szName, szKey, sizeof(szKey));
		if (!szKey[0] || !std::isfinite(b.m_flControl) || !std::isfinite(b.m_flOnTarget))
			continue;
		b.m_flControl = RP_Clamp01(b.m_flControl);
		b.m_flOnTarget = RP_Clamp01(b.m_flOnTarget);
		s_best[szKey] = b;
	}
	fclose(pFile);
}

static void Best_Save(void)
{
	char szTmp[MAX_PATH];
	_snprintf_s(szTmp, _TRUNCATE, "%s.tmp", RP_BEST_PATH);
	FILE* pFile = nullptr;
	if (fopen_s(&pFile, szTmp, "wb") != 0 || !pFile)
		return;
	for (const auto& kv : s_best)
		fprintf(pFile, "%s %.4f %.4f %d\n", kv.first.c_str(), kv.second.m_flControl, kv.second.m_flOnTarget, kv.second.m_nShots);
	fclose(pFile);
	if (!MoveFileExA(szTmp, RP_BEST_PATH, MOVEFILE_REPLACE_EXISTING))
		DeleteFileA(szTmp);
}

// A best needs a full string of fire: ten scored shots or the whole pattern.
static void Best_Submit(const RpSpray_t& spray)
{
	if (!spray.m_szPattern[0] || spray.m_stats.m_nShots < 10)
		return;
	Best_Load();
	char szKey[33];
	SanitizeKey(spray.m_szPattern, szKey, sizeof(szKey));
	if (!szKey[0])
		return;
	RpBest_t& b = s_best[szKey];
	if (spray.m_stats.m_flControl <= b.m_flControl)
		return;
	b.m_flControl = spray.m_stats.m_flControl;
	b.m_flOnTarget = spray.m_stats.m_flOnTarget;
	b.m_nShots = spray.m_stats.m_nShots;
	Best_Save();
}

//-----------------------------------------------------------------------------
// Spray lifecycle
//-----------------------------------------------------------------------------
static const RpStats_t& Spray_Stats(void)
{
	if (s_spray.m_bStatsDirty)
	{
		RP_Evaluate(s_spray.m_shots, s_spray.m_nShots, s_spray.m_anchor,
			cl_recoil_practice_hitbox_radius.GetFloat(), &s_spray.m_stats);
		RP_Decompose(s_spray.m_shots, s_spray.m_nShots, s_spray.m_anchor, s_spray.m_flResidual, s_spray.m_flRecoil);
		s_spray.m_bStatsDirty = false;
	}
	return s_spray.m_stats;
}

static float Stat_Value(const RpStats_t& st, const RpSpray_t& spray, int nStat)
{
	switch (nStat)
	{
	case RP_STAT_CONTROL:       return st.m_flControl;
	case RP_STAT_CONTROL_PITCH: return st.m_flControlPitch;
	case RP_STAT_CONTROL_YAW:   return st.m_flControlYaw;
	case RP_STAT_ON_TARGET:     return st.m_flOnTarget;
	case RP_STAT_BIAS_PITCH:    return st.m_flBiasPitch;
	case RP_STAT_BIAS_YAW:      return st.m_flBiasYaw;
	case RP_STAT_JITTER:        return st.m_flJitter;
	case RP_STAT_LAG:           return static_cast<float>(st.m_nLagShots);
	case RP_STAT_RECOIL_PITCH:  return st.m_flRecoilPitch;
	case RP_STAT_RECOIL_YAW:    return st.m_flRecoilYaw;
	case RP_STAT_DISTANCE:      return st.m_flDistance;
	case RP_STAT_SHOTS:         return static_cast<float>(st.m_nShots);
	case RP_STAT_START_ROW:     return static_cast<float>(spray.m_nStartRow);
	case RP_STAT_PULL_PITCH:    return st.m_flPullPitch;
	case RP_STAT_PULL_YAW:      return st.m_flPullYaw;
	default:                    return 0.0f;
	}
}

static void Spray_Close(void)
{
	if (!s_spray.m_bOpen)
		return;
	s_spray.m_bOpen = false;
	s_spray.m_bStatsDirty = true;
	const RpStats_t& st = Spray_Stats();
	if (st.m_nShots < RP_MIN_SCORED_SHOTS)
		return;

	// Too little kick to score (a tap, a low-recoil gun): nothing to rank.
	if (st.m_flControl >= 0.0f)
	{
		for (int i = (s_nHistory < RP_HISTORY ? s_nHistory : RP_HISTORY - 1); i > 0; i--)
			s_history[i] = s_history[i - 1];
		for (int k = 0; k < RP_STAT_COUNT; k++)
			s_history[0].m_flStat[k] = Stat_Value(st, s_spray, k);
		if (s_nHistory < RP_HISTORY)
			s_nHistory++;
		Best_Submit(s_spray);
	}

	if (cl_recoil_practice_log.GetInt() >= 1)
	{
		Msg(eDLL_T::CLIENT, "[RCL-SPRAY] id=%d pattern=%s n=%d start=%d ctrl=%.3f v=%.3f h=%.3f pullV=%.3f pullH=%.3f on=%.3f biasV=%.3f biasH=%.3f lag=%d jit=%.3f recV=%.2f recH=%.2f dist=%.0f\n",
			s_spray.m_nId, s_spray.m_szPattern, st.m_nShots, s_spray.m_nStartRow, st.m_flControl, st.m_flControlPitch,
			st.m_flControlYaw, st.m_flPullPitch, st.m_flPullYaw, st.m_flOnTarget, st.m_flBiasPitch, st.m_flBiasYaw, st.m_nLagShots, st.m_flJitter,
			st.m_flRecoilPitch, st.m_flRecoilYaw, st.m_flDistance);
	}
}

static void Spray_Open(const unsigned char* pEntry, int nStartRow)
{
	Spray_Close();
	memset(&s_spray, 0, sizeof(s_spray));
	s_spray.m_nId = s_nNextSprayId++;
	s_spray.m_bOpen = true;
	s_spray.m_nStartRow = nStartRow;
	s_spray.m_anchorEnt.m_nIndex = -1;
	s_spray.m_bStatsDirty = true;
	if (pEntry)
		memcpy(s_spray.m_szPattern, pEntry, 32);
}

static void Spray_Reset(void)
{
	Spray_Close();
	memset(&s_spray, 0, sizeof(s_spray));
	s_spray.m_anchorEnt.m_nIndex = -1;
}

//-----------------------------------------------------------------------------
// The hook
//-----------------------------------------------------------------------------
static void Hook_AddViewKick(void* pWeapon, float flKickScale, float flRollScale)
{
	// The bind is the gate: script binds only while the card shows, whether the
	// player's setting or a scenario's coach mode turned it on.
	if (!pWeapon || pWeapon != BoundWeapon()
		|| !v_RecoilPractice_AttackPosAngles || !FirstTimePredicted())
	{
		v_RecoilPractice_AddViewKick(pWeapon, flKickScale, flRollScale);
		return;
	}

	void* const pPlayer = OwnerPlayer(pWeapon);
	if (!pPlayer || !Read<void*>(pPlayer, PLAYER_OFF_CURRENT_COMMAND))
	{
		v_RecoilPractice_AddViewKick(pWeapon, flKickScale, flRollScale);
		return;
	}

	const unsigned char* const pEntry = PatternEntry(pWeapon);
	const float flRaw = Read<float>(pWeapon, WEAP_OFF_ACCUM);
	const float flDecayed = v_RecoilPractice_DecayedAccum ? v_RecoilPractice_DecayedAccum(pWeapon) : flRaw;
	const int nRowRaw = RowFromAccum(pWeapon, pEntry, flRaw);
	const int nRowDec = RowFromAccum(pWeapon, pEntry, flDecayed);

	RpShot_t shot = {};
	float flAngles[3] = { 0.0f, 0.0f, 0.0f };
	v_RecoilPractice_AttackPosAngles(pWeapon, pPlayer, shot.m_flOrigin, flAngles);
	shot.m_flAim[0] = flAngles[0];
	shot.m_flAim[1] = flAngles[1];
	const void* const pCmd = Read<void*>(pPlayer, PLAYER_OFF_CURRENT_COMMAND);
	shot.m_flCmd[0] = Read<float>(pCmd, CMD_OFF_VIEWANGLES);
	shot.m_flCmd[1] = Read<float>(pCmd, CMD_OFF_VIEWANGLES + 4);
	const float flPunch[2] = { Read<float>(pPlayer, PLAYER_OFF_PUNCH_ANGLE), Read<float>(pPlayer, PLAYER_OFF_PUNCH_ANGLE + 4) };
	const float flDrift[2] = { Read<float>(pPlayer, PLAYER_OFF_AIM_DRIFT), Read<float>(pPlayer, PLAYER_OFF_AIM_DRIFT + 4) };
	shot.m_nRow = nRowDec;

	v_RecoilPractice_AddViewKick(pWeapon, flKickScale, flRollScale);

	shot.m_flSoft[0] = Read<float>(pPlayer, PLAYER_OFF_PUNCH_ANGLE) - flPunch[0];
	shot.m_flSoft[1] = Read<float>(pPlayer, PLAYER_OFF_PUNCH_ANGLE + 4) - flPunch[1];
	shot.m_flPerm[0] = Read<float>(pPlayer, PLAYER_OFF_AIM_DRIFT) - flDrift[0];
	shot.m_flPerm[1] = Read<float>(pPlayer, PLAYER_OFF_AIM_DRIFT + 4) - flDrift[1];
	const float flSnapped = Read<float>(pWeapon, WEAP_OFF_ACCUM);
	if (flSnapped != flRaw)
	{
		shot.m_nFlags |= RP_SHOT_ACCUM_SNAP;
		shot.m_nRow = RowFromAccum(pWeapon, pEntry, flSnapped);
	}
	if (!pEntry)
		shot.m_nFlags |= RP_SHOT_NO_PATTERN;

	// A spray ends when the engine's own pattern position fell back: the decayed
	// accumulator selects an earlier row than the stored one would continue to.
	// Pattern-less weapons have no accumulator; their kick settles once the
	// decay delay has passed since the previous shot.
	bool bNewSpray = !s_spray.m_bOpen;
	if (!bNewSpray && pEntry)
		bNewSpray = nRowDec < nRowRaw || (flDecayed <= 0.0f && flRaw > 0.0f);
	else if (!bNewSpray)
	{
		float flNow = 0.0f;
		bNewSpray = WeaponNow(pWeapon, &flNow)
			&& flNow - Read<float>(pWeapon, WEAP_OFF_LAST_ATTACK) > Read<float>(pWeapon, WEAP_OFF_DECAY_DELAY);
	}
	if (s_spray.m_bOpen && pEntry && strncmp(s_spray.m_szPattern, reinterpret_cast<const char*>(pEntry), 32) != 0)
		bNewSpray = true;

	if (bNewSpray)
	{
		Spray_Open(pEntry, nRowDec);
		if (nRowDec > 0)
			shot.m_nFlags |= RP_SHOT_PARTIAL_RESET;
	}

	if (s_spray.m_anchorEnt.m_nIndex >= 0)
	{
		const void* const pTarget = EntRef_Resolve(s_spray.m_anchorEnt);
		if (pTarget)
		{
			for (int k = 0; k < 3; k++)
				shot.m_flTarget[k] = Read<float>(pTarget, ENT_OFF_ABS_ORIGIN + 4 * k);
			shot.m_nFlags |= RP_SHOT_HAS_TARGET;
		}
	}

	s_spray.m_nFired++;
	if (s_spray.m_nShots < RP_MAX_SHOTS)
		s_spray.m_shots[s_spray.m_nShots++] = shot;
	s_spray.m_bStatsDirty = true;

	if (!s_bAnnounced)
	{
		s_bAnnounced = true;
		Msg(eDLL_T::CLIENT, "[RCL] capture live (pattern=%s)\n", s_spray.m_szPattern[0] ? s_spray.m_szPattern : "none");
	}
	if (cl_recoil_practice_log.GetInt() >= 2)
	{
		Msg(eDLL_T::CLIENT, "[RCL-SHOT] spray=%d i=%d row=%d raw=%.3f dec=%.3f rowRaw=%d flags=%d aim=%.3f %.3f cmd=%.3f %.3f punch=%.3f %.3f extra=%.3f %.3f soft=%.3f %.3f drift=%.3f %.3f\n",
			s_spray.m_nId, s_spray.m_nFired - 1, nRowDec, flRaw, flDecayed, nRowRaw, shot.m_nFlags,
			shot.m_flAim[0], shot.m_flAim[1], shot.m_flCmd[0], shot.m_flCmd[1], flPunch[0], flPunch[1],
			RP_AngleDiff(shot.m_flAim[0], shot.m_flCmd[0] + flPunch[0]), RP_AngleDiff(shot.m_flAim[1], shot.m_flCmd[1] + flPunch[1]),
			shot.m_flSoft[0], shot.m_flSoft[1], shot.m_flPerm[0], shot.m_flPerm[1]);
	}
}

//-----------------------------------------------------------------------------
// Reference path: the pattern rows this spray walks, scaled to aim degrees by
// the ratio between the measured recoil and the soft impulses so far.
//-----------------------------------------------------------------------------
static int Reference_Walk(void* pWeapon, float (*pOut)[2], int nMax)
{
	const unsigned char* const pEntry = PatternEntry(pWeapon);
	const int nRows = PatternRowCount(pEntry);
	if (!pEntry || nRows <= 0 || !v_RecoilPractice_ViewKickScale)
		return 0;

	const int nLoop = PatternLoop(pEntry);
	const float flGain[2] = {
		Read<float>(pWeapon, WEAP_OFF_PITCH_BASE) * Read<float>(pWeapon, WEAP_OFF_PITCH_SOFT) * v_RecoilPractice_ViewKickScale(pWeapon, 0),
		Read<float>(pWeapon, WEAP_OFF_YAW_BASE) * Read<float>(pWeapon, WEAP_OFF_YAW_SOFT) * v_RecoilPractice_ViewKickScale(pWeapon, 1) };

	// Soft impulses land in the punch, which the aim reads at a scale and the
	// spring smooths; fit one factor per axis from the shots already measured.
	float flScale[2] = { 1.0f, 1.0f };
	if (s_spray.m_nShots >= 3)
	{
		Spray_Stats();
		const float (*r)[2] = s_spray.m_flRecoil;
		for (int a = 0; a < 2; a++)
		{
			float flSoftSum = 0.0f, flNum = 0.0f, flDen = 0.0f;
			for (int i = 1; i < s_spray.m_nShots; i++)
			{
				flSoftSum += s_spray.m_shots[i - 1].m_flSoft[a];
				flNum += r[i][a] * flSoftSum;
				flDen += flSoftSum * flSoftSum;
			}
			if (flDen > 1e-4f)
				flScale[a] = flNum / flDen;
		}
	}

	int nRow = s_spray.m_bOpen || s_spray.m_nShots ? s_spray.m_nStartRow : 0;
	float flSum[2] = { 0.0f, 0.0f };
	int n = 0;
	pOut[n][0] = 0.0f;
	pOut[n][1] = 0.0f;
	n++;
	while (n < nMax)
	{
		const int nClamped = nRow < nRows ? nRow : nRows - 1;
		const float* const pRow = reinterpret_cast<const float*>(pEntry + PATTERN_OFF_ROWS + 16 * nClamped);
		flSum[0] += pRow[1] * flGain[0];
		flSum[1] += pRow[0] * flGain[1];
		pOut[n][0] = flSum[0] * flScale[0];
		pOut[n][1] = flSum[1] * flScale[1];
		n++;
		nRow++;
		if (nRow >= nRows)
			nRow = nLoop > 0 ? nRows - nLoop : nRows - 1;
	}
	return n;
}

//-----------------------------------------------------------------------------
// Script natives (CLIENT VM)
//-----------------------------------------------------------------------------
static int ArgInt(HSQUIRRELVM v, SQInteger nIdx, int nDefault)
{
	SQInteger n = nDefault;
	if (SQ_FAILED(sq_getinteger(v, nIdx, &n)))
		return nDefault;
	return static_cast<int>(n);
}

static SQRESULT ClientScript_RP_Bind(HSQUIRRELVM v)
{
	const int nIndex = ArgInt(v, 2, -1);
	RpEntRef_t ref = { -1, 0 };
	bool bOk = EntRef_FromIndex(nIndex, &ref);
	if (bOk && !Recoil_IsWeaponX(EntRef_Resolve(ref)))
		bOk = false;
	if (!bOk || ref.m_nIndex != s_bound.m_nIndex || ref.m_nSerial != s_bound.m_nSerial)
	{
		Spray_Reset();
		s_bound = bOk ? ref : RpEntRef_t{ -1, 0 };
	}
	sq_pushbool(v, bOk ? SQTrue : SQFalse);
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT ClientScript_RP_Update(HSQUIRRELVM v)
{
	// The spray is over once the pattern has fully decayed; scoring it here
	// rather than at the next shot keeps the summary on screen during the pause.
	void* const pWeapon = BoundWeapon();
	if (s_spray.m_bOpen)
	{
		float flTotal = 0.0f;
		if (!pWeapon || ResetIn(pWeapon, &flTotal) <= 0.0f)
			Spray_Close();
	}
	// ADS and movement change the kick gains live, so the reference is rebuilt every frame.
	s_nRef = pWeapon ? Reference_Walk(pWeapon, s_ref, RP_MAX_SHOTS) : 0;
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT ClientScript_RP_GetSprayId(HSQUIRRELVM v)
{
	sq_pushinteger(v, s_spray.m_nId);
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT ClientScript_RP_IsSprayOpen(HSQUIRRELVM v)
{
	sq_pushbool(v, s_spray.m_bOpen ? SQTrue : SQFalse);
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT ClientScript_RP_GetShotCount(HSQUIRRELVM v)
{
	sq_pushinteger(v, s_spray.m_nShots);
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT ClientScript_RP_GetFiredCount(HSQUIRRELVM v)
{
	sq_pushinteger(v, s_spray.m_nFired);
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static void ShotPair(HSQUIRRELVM v, bool bResidual)
{
	const int nShot = ArgInt(v, 2, -1);
	const int nAxis = ArgInt(v, 3, 0);
	float flOut = 0.0f;
	if (nShot >= 0 && nShot < s_spray.m_nShots && (nAxis == 0 || nAxis == 1))
	{
		Spray_Stats();
		flOut = bResidual ? s_spray.m_flResidual[nShot][nAxis] : s_spray.m_flRecoil[nShot][nAxis];
	}
	sq_pushfloat(v, flOut);
}

static SQRESULT ClientScript_RP_GetResidual(HSQUIRRELVM v)
{
	ShotPair(v, true);
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT ClientScript_RP_GetRecoil(HSQUIRRELVM v)
{
	ShotPair(v, false);
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT ClientScript_RP_GetShotFlags(HSQUIRRELVM v)
{
	const int nShot = ArgInt(v, 2, -1);
	sq_pushinteger(v, (nShot >= 0 && nShot < s_spray.m_nShots) ? s_spray.m_shots[nShot].m_nFlags : 0);
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

// k 0..2 origin, 3 pitch, 4 yaw of the spray's first shot -- the anchor ray.
static SQRESULT ClientScript_RP_GetFirstShot(HSQUIRRELVM v)
{
	const int k = ArgInt(v, 2, -1);
	float flOut = 0.0f;
	if (s_spray.m_nShots > 0)
	{
		const RpShot_t& s = s_spray.m_shots[0];
		if (k >= 0 && k <= 2)
			flOut = s.m_flOrigin[k];
		else if (k == 3 || k == 4)
			flOut = s.m_flAim[k - 3];
	}
	sq_pushfloat(v, flOut);
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT ClientScript_RP_NeedsAnchor(HSQUIRRELVM v)
{
	sq_pushbool(v, (s_spray.m_bOpen && s_spray.m_nShots > 0 && !s_spray.m_anchor.m_bValid) ? SQTrue : SQFalse);
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

// RP_SetAnchor( int sprayId, vector point, int entIndex ): entIndex -1 anchors
// to the world point; otherwise the point follows that entity.
static SQRESULT ClientScript_RP_SetAnchor(HSQUIRRELVM v)
{
	const int nSprayId = ArgInt(v, 2, 0);
	const SQVector3D* pPoint = nullptr;
	const int nEnt = ArgInt(v, 4, -1);
	bool bOk = false;
	if (nSprayId == s_spray.m_nId && s_spray.m_nShots > 0 && SQ_SUCCEEDED(sq_getvector(v, 3, &pPoint)) && pPoint
		&& std::isfinite(pPoint->x) && std::isfinite(pPoint->y) && std::isfinite(pPoint->z))
	{
		const float flPoint[3] = { pPoint->x, pPoint->y, pPoint->z };
		RpAnchor_t& a = s_spray.m_anchor;
		a = RpAnchor_t{};
		a.m_bValid = true;
		RpEntRef_t ref = { -1, 0 };
		const void* const pEnt = (nEnt >= 0 && EntRef_FromIndex(nEnt, &ref)) ? EntRef_Resolve(ref) : nullptr;
		if (pEnt)
		{
			a.m_bEntity = true;
			s_spray.m_anchorEnt = ref;
			float flOrigin[3];
			for (int k = 0; k < 3; k++)
			{
				flOrigin[k] = Read<float>(pEnt, ENT_OFF_ABS_ORIGIN + 4 * k);
				a.m_flPoint[k] = flPoint[k] - flOrigin[k];
			}
			// Shots fired before the anchor existed take the entity where it is now.
			for (int i = 0; i < s_spray.m_nShots; i++)
			{
				if (s_spray.m_shots[i].m_nFlags & RP_SHOT_HAS_TARGET)
					continue;
				for (int k = 0; k < 3; k++)
					s_spray.m_shots[i].m_flTarget[k] = flOrigin[k];
				s_spray.m_shots[i].m_nFlags |= RP_SHOT_HAS_TARGET;
			}
		}
		else
		{
			for (int k = 0; k < 3; k++)
				a.m_flPoint[k] = flPoint[k];
		}
		s_spray.m_bStatsDirty = true;
		bOk = true;
	}
	sq_pushbool(v, bOk ? SQTrue : SQFalse);
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT ClientScript_RP_GetStat(HSQUIRRELVM v)
{
	const int nStat = ArgInt(v, 2, -1);
	sq_pushfloat(v, (nStat >= 0 && nStat < RP_STAT_COUNT) ? Stat_Value(Spray_Stats(), s_spray, nStat) : 0.0f);
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT ClientScript_RP_GetHistoryCount(HSQUIRRELVM v)
{
	sq_pushinteger(v, s_nHistory);
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT ClientScript_RP_GetHistory(HSQUIRRELVM v)
{
	const int nIdx = ArgInt(v, 2, -1);
	const int nStat = ArgInt(v, 3, -1);
	sq_pushfloat(v, (nIdx >= 0 && nIdx < s_nHistory && nStat >= 0 && nStat < RP_STAT_COUNT)
		? s_history[nIdx].m_flStat[nStat] : 0.0f);
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

// RP_GetBest( int stat ): 0 control, 1 on target, 2 shots; -1 when no best yet.
static SQRESULT ClientScript_RP_GetBest(HSQUIRRELVM v)
{
	const int nStat = ArgInt(v, 2, 0);
	float flOut = -1.0f;
	const unsigned char* const pEntry = PatternEntry(BoundWeapon());
	if (pEntry)
	{
		Best_Load();
		char szName[33] = { 0 };
		memcpy(szName, pEntry, 32);
		char szKey[33];
		SanitizeKey(szName, szKey, sizeof(szKey));
		const auto it = s_best.find(szKey);
		if (it != s_best.end())
		{
			if (nStat == 0)
				flOut = it->second.m_flControl;
			else if (nStat == 1)
				flOut = it->second.m_flOnTarget;
			else if (nStat == 2)
				flOut = static_cast<float>(it->second.m_nShots);
		}
	}
	sq_pushfloat(v, flOut);
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT ClientScript_RP_GetPatternRows(HSQUIRRELVM v)
{
	sq_pushinteger(v, PatternRowCount(PatternEntry(BoundWeapon())));
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT ClientScript_RP_GetResetIn(HSQUIRRELVM v)
{
	float flTotal = 0.0f;
	void* const pWeapon = BoundWeapon();
	sq_pushfloat(v, pWeapon ? ResetIn(pWeapon, &flTotal) : 0.0f);
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT ClientScript_RP_GetResetTotal(HSQUIRRELVM v)
{
	float flTotal = 0.0f;
	void* const pWeapon = BoundWeapon();
	if (pWeapon)
		ResetIn(pWeapon, &flTotal);
	sq_pushfloat(v, flTotal);
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT ClientScript_RP_GetReference(HSQUIRRELVM v)
{
	const int nIdx = ArgInt(v, 2, -1);
	const int nAxis = ArgInt(v, 3, 0);
	sq_pushfloat(v, (nIdx >= 0 && nIdx < s_nRef && (nAxis == 0 || nAxis == 1)) ? s_ref[nIdx][nAxis] : 0.0f);
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

void RecoilPractice_RegisterClientFunctions(CSquirrelVM* s)
{
	if (!s)
	{
		Warning(eDLL_T::CLIENT, "[RCL] null CLIENT VM\n");
		return;
	}

	// A new CLIENT VM is a new map: nothing bound survives it.
	Spray_Reset();
	s_bound = RpEntRef_t{ -1, 0 };

	struct Binding_s
	{
		const char* pszName;
		void* pFunc;
		const char* pszReturn;
		const char* pszParams;
	};

	const Binding_s bindings[] = {
		{ "RP_Bind",            reinterpret_cast<void*>(ClientScript_RP_Bind),            "bool",   "int weaponIndex" },
		{ "RP_Update",          reinterpret_cast<void*>(ClientScript_RP_Update),          "void",   "" },
		{ "RP_GetSprayId",      reinterpret_cast<void*>(ClientScript_RP_GetSprayId),      "int",    "" },
		{ "RP_IsSprayOpen",     reinterpret_cast<void*>(ClientScript_RP_IsSprayOpen),     "bool",   "" },
		{ "RP_GetShotCount",    reinterpret_cast<void*>(ClientScript_RP_GetShotCount),    "int",    "" },
		{ "RP_GetFiredCount",   reinterpret_cast<void*>(ClientScript_RP_GetFiredCount),   "int",    "" },
		{ "RP_GetResidual",     reinterpret_cast<void*>(ClientScript_RP_GetResidual),     "float",  "int shot, int axis" },
		{ "RP_GetRecoil",       reinterpret_cast<void*>(ClientScript_RP_GetRecoil),       "float",  "int shot, int axis" },
		{ "RP_GetShotFlags",    reinterpret_cast<void*>(ClientScript_RP_GetShotFlags),    "int",    "int shot" },
		{ "RP_GetFirstShot",    reinterpret_cast<void*>(ClientScript_RP_GetFirstShot),    "float",  "int component" },
		{ "RP_NeedsAnchor",     reinterpret_cast<void*>(ClientScript_RP_NeedsAnchor),     "bool",   "" },
		{ "RP_SetAnchor",       reinterpret_cast<void*>(ClientScript_RP_SetAnchor),       "bool",   "int sprayId, vector point, int entIndex" },
		{ "RP_GetStat",         reinterpret_cast<void*>(ClientScript_RP_GetStat),         "float",  "int stat" },
		{ "RP_GetHistoryCount", reinterpret_cast<void*>(ClientScript_RP_GetHistoryCount), "int",    "" },
		{ "RP_GetHistory",      reinterpret_cast<void*>(ClientScript_RP_GetHistory),      "float",  "int index, int stat" },
		{ "RP_GetBest",         reinterpret_cast<void*>(ClientScript_RP_GetBest),         "float",  "int stat" },
		{ "RP_GetPatternRows",  reinterpret_cast<void*>(ClientScript_RP_GetPatternRows),  "int",    "" },
		{ "RP_GetResetIn",      reinterpret_cast<void*>(ClientScript_RP_GetResetIn),      "float",  "" },
		{ "RP_GetResetTotal",   reinterpret_cast<void*>(ClientScript_RP_GetResetTotal),   "float",  "" },
		{ "RP_GetReference",    reinterpret_cast<void*>(ClientScript_RP_GetReference),    "float",  "int index, int axis" },
	};

	for (const Binding_s& b : bindings)
	{
		if (Script_RegisterFuncTC_S21(s, b.pszName, b.pFunc, b.pszReturn, b.pszParams) == SQ_ERROR)
			Warning(eDLL_T::CLIENT, "[RCL] %s registration FAILED\n", b.pszName);
	}
}

//-----------------------------------------------------------------------------
// Detour
//-----------------------------------------------------------------------------
void VRecoilPractice::GetFun(void) const
{
	Module_FindPattern(g_GameDll,
		"F3 0F 11 54 24 18 4C 8B DC 55 48 81 EC F0 00 00 00 48 8B E9 41 0F 29 73 C8 "
		"8B 89 60 15 00 00 0F 28 F1 83 F9 FF")
		.GetPtr(v_RecoilPractice_AddViewKick);

	Module_FindPattern(g_GameDll,
		"48 8B C4 48 89 58 08 48 89 70 10 48 89 78 18 4C 89 70 20 55 48 8D 68 E8 48 81 EC 10 01 00 00 "
		"0F 29 70 E8 49 8B F0 0F 29 78 D8 4C 8B C1 4C 8B F1")
		.GetPtr(v_RecoilPractice_AttackPosAngles);

	Module_FindPattern(g_GameDll,
		"48 89 5C 24 08 48 89 6C 24 10 48 89 74 24 18 57 48 83 EC 70 44 8B 81 60 15 00 00 "
		"8B F2 48 8B F9 41 83 F8 FF")
		.GetPtr(v_RecoilPractice_ViewKickScale);

	Module_FindPattern(g_GameDll,
		"F3 0F 10 89 0C 16 00 00 0F 57 D2 F3 0F 10 05 ?? ?? ?? ?? 0F 2F C1 77 6B "
		"83 B9 04 1A 00 00 00")
		.GetPtr(v_RecoilPractice_DecayedAccum);

	if (!v_RecoilPractice_AddViewKick || !v_RecoilPractice_AttackPosAngles
		|| !v_RecoilPractice_ViewKickScale || !v_RecoilPractice_DecayedAccum)
		Warning(eDLL_T::CLIENT, "[RCL] a recoil practice pattern is unresolved; the trainer is disabled\n");
}

void VRecoilPractice::GetVar(void) const
{
	// Pattern row getter: the count compare and the table lea sit at fixed
	// offsets inside this unique prologue.
	const CMemory getter = Module_FindPattern(g_GameDll,
		"48 83 EC 38 48 63 81 24 21 00 00 44 8B CA 83 F8 FF 0F 84 ?? ?? ?? ?? 85 C0 79 05 "
		"45 33 C0 EB 1E 3B 05 ?? ?? ?? ?? 7C 05 45 33 C0 EB 11 4C 69 C0 2C 04 00 00 48 8D 05");
	if (getter)
	{
		g_pRecoilPatternCount = getter.Offset(32).ResolveRelativeAddress(2, 6).RCast<int*>();
		g_pRecoilPatterns = getter.Offset(52).ResolveRelativeAddress(3, 7).RCast<unsigned char*>();
	}

	// AddViewKick +0x2E: lea rdx, entity list.
	if (v_RecoilPractice_AddViewKick)
	{
		g_pRecoilEntList = CMemory(reinterpret_cast<const void*>(v_RecoilPractice_AddViewKick)).Offset(0x2E)
			.ResolveRelativeAddress(3, 7).RCast<unsigned char*>();
	}

	// Decay getter +0x1F: mov rax, [globals pointer] -- the clock it decays against.
	if (v_RecoilPractice_DecayedAccum)
	{
		g_ppRecoilClock = CMemory(reinterpret_cast<const void*>(v_RecoilPractice_DecayedAccum)).Offset(0x1F)
			.ResolveRelativeAddress(3, 7).RCast<unsigned char**>();
	}

	if (!g_pRecoilPatterns || !g_pRecoilPatternCount || !g_pRecoilEntList || !g_ppRecoilClock)
		Warning(eDLL_T::CLIENT, "[RCL] viewkick table / entity list / clock unresolved\n");
}

void VRecoilPractice::Detour(const bool bAttach) const
{
	if (v_RecoilPractice_AddViewKick && g_pRecoilEntList)
		DetourSetup(&v_RecoilPractice_AddViewKick, &Hook_AddViewKick, bAttach);
}
