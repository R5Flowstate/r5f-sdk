//=============================================================================//
//
// Purpose: recoil practice capture and RP_* natives on the S30 client. See
// recoil_practice_s30.h.
//
//=============================================================================//
#include <windows.h>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <unordered_map>
#include "bridge_usercmd.h"
#include "thirdparty/detours/include/detours.h"
#include "recoil_practice.h"
#include "s30_image.h"
#include "s30_log.h"
#include "s30_pattern.h"
#include "script_natives.h"
#include "slop/aimtrainer/shared/recoil_practice_math.h"

// Image globals, as RVAs of the one supported S30 build.
static const uintptr_t kRvaPatternTable = 0x75B44C0; // viewkick patterns, 1068-byte entries
static const uintptr_t kRvaPatternCount = 0x406E518; // entries in use
static const uintptr_t kRvaEntityTable  = 0x58D4A18; // 32-byte slots: entity at +0, serial at +8
static const int kEntityMax  = 0x4000;
static const int kEntitySlot = 32;

static const ptrdiff_t WEAP_OFF_LAST_ATTACK       = 0x1604; // attack stamp the decay delay counts from
static const ptrdiff_t WEAP_OFF_ACCUM             = 0x16AC; // raw pattern accumulator, before decay
static const ptrdiff_t WEAP_OFF_ROW_OVERRIDE      = 0x17B8; // row used while the value per shot is unset
static const ptrdiff_t WEAP_OFF_PATTERN_INDEX     = 0x2260;
static const ptrdiff_t WEAP_OFF_VALUE_PER_SHOT    = 0x2264;
static const ptrdiff_t WEAP_OFF_DECAY_DELAY       = 0x230C;
static const ptrdiff_t WEAP_OFF_DECAY_RATE        = 0x2310;
// Kick gain terms the apply multiplies per axis: row scale and angle scale, pitch then yaw.
static const ptrdiff_t WEAP_OFF_PITCH_ROW_SCALE   = 0x22AC;
static const ptrdiff_t WEAP_OFF_PITCH_ANGLE_SCALE = 0x22BC;
static const ptrdiff_t WEAP_OFF_YAW_ROW_SCALE     = 0x2334;
static const ptrdiff_t WEAP_OFF_YAW_ANGLE_SCALE   = 0x2344;
// Punch angle (pitch, yaw) and aim drift (pitch, yaw) on the owning player.
static const ptrdiff_t PLAYER_OFF_PUNCH_ANGLE     = 0x2528;
static const ptrdiff_t PLAYER_OFF_AIM_DRIFT       = 0x2A74;
// World origin of an entity (abs origin).
static const ptrdiff_t ENT_OFF_ABS_ORIGIN         = 0x16C;
static const float kStandingEyeHeight = 64.0f;
static const float kMaxEyeOffset = 128.0f;
// A stamp this far behind the last shot is a new time base, not a prediction replay.
static const float kStampRewindSeconds = 2.0f;

static const size_t kPatternStride      = 1068;
static const int kPatternMaxEntries     = 64;
static const int kPatternMaxRows        = 64;
static const ptrdiff_t PATTERN_OFF_COUNT = 32;
static const ptrdiff_t PATTERN_OFF_LOOP  = 36;
static const ptrdiff_t PATTERN_OFF_ROWS  = 44;
static const int kPatternNameLen        = 32;
static const int RP_HISTORY             = 20;
static const float kHitboxRadiusInches  = 7.0f;
static const char kBestPath[]           = "platform\\recoil_practice_best.txt";

static const char* const s_pszPatternApply =
	"F3 0F 11 54 24 18 55 41 56 48 81 EC E8 00 00 00 0F 29 B4 24 D0 00 00 00 48 8B E9 0F 28 F1 E8 ?? ?? ?? ?? "
	"4C 8B F0 48 85";
static const char* const s_pszPatternDecay =
	"48 83 EC 28 F3 0F 10 89 AC 16 00 00 0F 57 D2 F3 0F 10 05 ?? ?? ?? ?? 0F 2F C1 77 33 E8";
static const char* const s_pszPatternClock =
	"83 B9 F0 2B 00 00 00 48 8B 05 ?? ?? ?? ?? 7F 1B 83 B9 D0 2B 00 00 00 75 40";
static const char* const s_pszPatternKickScale =
	"48 89 5C 24 08 48 89 74 24 10 57 48 83 EC 70 8B 81 00 16 00 00 8B F2 48 8B F9 83 F8 FF 0F 84 B0 01 00 00 "
	"0F B7 C8 4C 8D";
static const char* const s_pszPatternViewAngles =
	"40 53 48 83 EC 20 48 8B 05 ?? ?? ?? ?? 48 8D 0D ?? ?? ?? ?? 48 8B DA FF 50 28 48 63 C8 "
	"48 8D 05 ?? ?? ?? ?? 4C 69 C1 ?? ?? ?? ?? 4C 03 C0 41 8B 00 89 03 41 8B 40 04 89 43 04";
// The apply calls the owner-player getter at this offset (E8 rel32).
static const ptrdiff_t kApplyOwnerCallOffset = 30;
static const uint8_t kOwnerPrefix[15] =
	{ 0x48, 0x83, 0xEC, 0x28, 0x8B, 0x81, 0x00, 0x16, 0x00, 0x00, 0x83, 0xF8, 0xFF, 0x74, 0x49 };

typedef void (*ViewKick_t)(void* pWeapon, float flKickScale, float flRollScale);
typedef float (*DecayedAccum_t)(void* pWeapon);
typedef float (*Clock_t)(const void* pWeapon);
typedef void* (*OwnerPlayer_t)(void* pWeapon);
typedef float (*KickScale_t)(void* pWeapon, unsigned int nAxis);
typedef void (*ViewAngles_t)(void* pUnused, float* pAngles);

static ViewAngles_t v_ViewAngles = nullptr;
static ViewKick_t v_ViewKick = nullptr;
static DecayedAccum_t v_DecayedAccum = nullptr;
static Clock_t v_Now = nullptr;
static OwnerPlayer_t v_OwnerPlayer = nullptr;
static KickScale_t v_KickScale = nullptr;

static const uint8_t* s_pPatternTable = nullptr;
static const int32_t* s_pPatternCount = nullptr;
static const uint8_t* s_pEntityTable = nullptr;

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
	int      nIndex;
	uint32_t nSerial;
};

struct RpSpray_t
{
	int         nId;
	bool        bOpen;
	int         nShots;
	int         nFired;
	int         nStartRow;
	RpShot_t    shots[RP_MAX_SHOTS];
	RpAnchor_t  anchor;
	RpEntRef_t  anchorEnt;
	RpStats_t   stats;
	bool        bStatsDirty;
	float       flResidual[RP_MAX_SHOTS][2];
	float       flRecoil[RP_MAX_SHOTS][2];
	float       flGain[2];
	char        szPattern[kPatternNameLen + 1];
};

// The kick path sprays of one pattern and gain measured, shot by shot from row 0.
struct RpLearned_t
{
	int   nShots;
	float flPath[RP_MAX_SHOTS][2];
};

struct RpReference_t
{
	int   nFrame;
	int   nCount;
	float flPath[RP_MAX_SHOTS][2];
};

struct RpHistory_t
{
	float flStat[RP_STAT_COUNT];
};

struct RpBest_t
{
	float flControl;
	float flOnTarget;
	int   nShots;
};

static RpEntRef_t s_bound = { -1, 0 };
static RpSpray_t s_spray = {};
static int s_nNextSprayId = 1;
static bool s_bHaveStamp = false;
static float s_flLastStamp = 0.0f;
static bool s_bCaptureAnnounced = false;
static RpHistory_t s_history[RP_HISTORY];
static int s_nHistory = 0;
static bool s_bBestLoaded = false;
static std::unordered_map<std::string, RpBest_t> s_best;
static std::unordered_map<std::string, RpLearned_t> s_learned;
static RpReference_t s_reference = { -1, 0, {} };
static int s_nFrame = 0;
static float s_flEyeOffset[3] = { 0.0f, 0.0f, kStandingEyeHeight };

template <typename T>
static inline T Read(const void* pBase, ptrdiff_t nOff)
{
	return *reinterpret_cast<const T*>(reinterpret_cast<uintptr_t>(pBase) + nOff);
}

static bool EntRef_FromIndex(int nIndex, RpEntRef_t* pOut)
{
	if (!s_pEntityTable || nIndex < 0 || nIndex >= kEntityMax)
		return false;
	const uint8_t* const pSlot = s_pEntityTable + kEntitySlot * nIndex;
	if (!*reinterpret_cast<void* const*>(pSlot))
		return false;
	pOut->nIndex = nIndex;
	pOut->nSerial = *reinterpret_cast<const uint32_t*>(pSlot + 8);
	return true;
}

static void* EntRef_Resolve(const RpEntRef_t& ref)
{
	if (!s_pEntityTable || ref.nIndex < 0 || ref.nIndex >= kEntityMax)
		return nullptr;
	const uint8_t* const pSlot = s_pEntityTable + kEntitySlot * ref.nIndex;
	if (*reinterpret_cast<const uint32_t*>(pSlot + 8) != ref.nSerial)
		return nullptr;
	return *reinterpret_cast<void* const*>(pSlot);
}

static void* BoundWeapon(void)
{
	return EntRef_Resolve(s_bound);
}

static const uint8_t* PatternEntry(const void* pWeapon)
{
	if (!pWeapon || !s_pPatternTable || !s_pPatternCount)
		return nullptr;
	const int32_t nIndex = Read<int32_t>(pWeapon, WEAP_OFF_PATTERN_INDEX);
	const int32_t nCount = *s_pPatternCount;
	if (nIndex < 0 || nIndex >= nCount || nIndex >= kPatternMaxEntries)
		return nullptr;
	return s_pPatternTable + kPatternStride * static_cast<size_t>(nIndex);
}

static int PatternRowCount(const uint8_t* pEntry)
{
	if (!pEntry)
		return 0;
	const int32_t nRows = *reinterpret_cast<const int32_t*>(pEntry + PATTERN_OFF_COUNT);
	return nRows < 0 ? 0 : (nRows > kPatternMaxRows ? kPatternMaxRows : nRows);
}

static int RowFromAccum(const void* pWeapon, const uint8_t* pEntry, float flAccum)
{
	const int nRows = PatternRowCount(pEntry);
	if (nRows <= 0)
		return 0;
	const float flPerShot = Read<float>(pWeapon, WEAP_OFF_VALUE_PER_SHOT);
	if (flPerShot <= 0.0f)
	{
		const int32_t nOverride = Read<int32_t>(pWeapon, WEAP_OFF_ROW_OVERRIDE);
		return nOverride < 0 ? 0 : (nOverride > nRows - 1 ? nRows - 1 : nOverride);
	}
	const float flSteps = flAccum / flPerShot;
	if (!(flSteps >= 0.0f))
		return 0;
	if (flSteps >= static_cast<float>(nRows))
		return nRows - 1;
	return static_cast<int>(flSteps);
}

// View angles of the command the shot is predicted for: the engine's own, which the
// command was built from this frame. The last sent command can be several frames older.
static bool FireViewAngles(float* pOut)
{
	if (!v_ViewAngles)
		return S30Usercmd_RecentViewAngles(pOut);
	v_ViewAngles(nullptr, pOut);
	return std::isfinite(pOut[0]) && std::isfinite(pOut[1]);
}

// Degrees one pattern unit kicks the aim, pitch then yaw.
static void KickGain(void* pWeapon, float flGain[2])
{
	flGain[0] = flGain[1] = 0.0f;
	if (!pWeapon || !v_KickScale)
		return;
	flGain[0] = Read<float>(pWeapon, WEAP_OFF_PITCH_ROW_SCALE) * Read<float>(pWeapon, WEAP_OFF_PITCH_ANGLE_SCALE) * v_KickScale(pWeapon, 0);
	flGain[1] = Read<float>(pWeapon, WEAP_OFF_YAW_ROW_SCALE) * Read<float>(pWeapon, WEAP_OFF_YAW_ANGLE_SCALE) * v_KickScale(pWeapon, 1);
}

static void LearnedKey(const char* pszPattern, const float flGain[2], char* pszOut, size_t nOut)
{
	snprintf(pszOut, nOut, "%.*s|%ld|%ld", kPatternNameLen, pszPattern, lroundf(flGain[0] * 100.0f), lroundf(flGain[1] * 100.0f));
}

// Seconds until the accumulator decays to zero, and the span that countdown started from.
static float ResetIn(const void* pWeapon, float* pflTotal)
{
	*pflTotal = 0.0f;
	const float flNow = v_Now(pWeapon);
	const float flRaw = Read<float>(pWeapon, WEAP_OFF_ACCUM);
	const float flDelay = Read<float>(pWeapon, WEAP_OFF_DECAY_DELAY);
	const float flRate = Read<float>(pWeapon, WEAP_OFF_DECAY_RATE);
	const float flLast = Read<float>(pWeapon, WEAP_OFF_LAST_ATTACK);
	if (flRaw <= 0.0f)
	{
		*pflTotal = flDelay > 0.0f ? flDelay : 0.0f;
		const float flLeft = flLast + flDelay - flNow;
		return flLeft > 0.0f ? flLeft : 0.0f;
	}
	if (flRate <= 0.0f)
		return 0.0f;
	*pflTotal = flDelay + flRaw / flRate;
	const float flLeft = flLast + *pflTotal - flNow;
	return flLeft > 0.0f ? flLeft : 0.0f;
}

// Best-file keys keep letters, digits and underscores of the pattern name.
static void SanitizeKey(const char* pszIn, char* pszOut, size_t nOut)
{
	size_t n = 0;
	for (; pszIn && *pszIn && n + 1 < nOut; ++pszIn)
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
	if (fopen_s(&pFile, kBestPath, "rb") != 0 || !pFile)
		return;
	char szLine[128];
	int nLines = 0;
	while (fgets(szLine, sizeof(szLine), pFile) && nLines++ < 256)
	{
		char szName[40] = {};
		RpBest_t b = {};
		if (sscanf_s(szLine, "%39s %f %f %d", szName, static_cast<unsigned>(sizeof(szName)),
				&b.flControl, &b.flOnTarget, &b.nShots) != 4)
			continue;
		char szKey[33];
		SanitizeKey(szName, szKey, sizeof(szKey));
		if (!szKey[0] || !std::isfinite(b.flControl) || !std::isfinite(b.flOnTarget))
			continue;
		b.flControl = b.flControl < 0.0f ? 0.0f : (b.flControl > 1.0f ? 1.0f : b.flControl);
		b.flOnTarget = b.flOnTarget < 0.0f ? 0.0f : (b.flOnTarget > 1.0f ? 1.0f : b.flOnTarget);
		s_best[szKey] = b;
	}
	fclose(pFile);
}

static void Best_Save(void)
{
	char szTmp[MAX_PATH];
	snprintf(szTmp, sizeof(szTmp), "%s.tmp", kBestPath);
	FILE* pFile = nullptr;
	if (fopen_s(&pFile, szTmp, "wb") != 0 || !pFile)
		return;
	for (const auto& kv : s_best)
		fprintf(pFile, "%s %.4f %.4f %d\n", kv.first.c_str(), kv.second.flControl, kv.second.flOnTarget, kv.second.nShots);
	fclose(pFile);
	if (!MoveFileExA(szTmp, kBestPath, MOVEFILE_REPLACE_EXISTING))
		DeleteFileA(szTmp);
}

// A best needs a full string of fire: ten scored shots.
static void Best_Submit(const RpSpray_t& spray)
{
	if (!spray.szPattern[0] || spray.stats.m_nShots < 10)
		return;
	Best_Load();
	char szKey[33];
	SanitizeKey(spray.szPattern, szKey, sizeof(szKey));
	if (!szKey[0])
		return;
	RpBest_t& b = s_best[szKey];
	if (spray.stats.m_flControl <= b.flControl)
		return;
	b.flControl = spray.stats.m_flControl;
	b.flOnTarget = spray.stats.m_flOnTarget;
	b.nShots = spray.stats.m_nShots;
	Best_Save();
}

static const RpStats_t& Spray_Stats(void)
{
	if (s_spray.bStatsDirty)
	{
		RP_Evaluate(s_spray.shots, s_spray.nShots, s_spray.anchor, kHitboxRadiusInches, &s_spray.stats);
		RP_Decompose(s_spray.shots, s_spray.nShots, s_spray.anchor, s_spray.flResidual, s_spray.flRecoil);
		s_spray.bStatsDirty = false;
	}
	return s_spray.stats;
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
	case RP_STAT_START_ROW:     return static_cast<float>(spray.nStartRow);
	case RP_STAT_PULL_PITCH:    return st.m_flPullPitch;
	case RP_STAT_PULL_YAW:      return st.m_flPullYaw;
	default:                    return 0.0f;
	}
}

// The punch a spray measured is the pattern as the gun really walked it, spring and
// random terms included. Later sprays of the same pattern preview with it.
static void Learned_Submit(const RpSpray_t& spray)
{
	if (!spray.szPattern[0] || spray.nStartRow != 0 || spray.nShots <= RP_MIN_SCORED_SHOTS)
		return;
	char szKey[80];
	LearnedKey(spray.szPattern, spray.flGain, szKey, sizeof(szKey));
	RpLearned_t& learned = s_learned[szKey];
	for (int i = 0; i < spray.nShots; ++i)
	{
		for (int a = 0; a < 2; ++a)
		{
			const float flNew = spray.flRecoil[i][a];
			learned.flPath[i][a] = i < learned.nShots ? 0.5f * (learned.flPath[i][a] + flNew) : flNew;
		}
	}
	if (spray.nShots > learned.nShots)
		learned.nShots = spray.nShots;
}

static void Spray_Reset(void)
{
	s_spray.bOpen = false;
	memset(&s_spray, 0, sizeof(s_spray));
}

static void Spray_Close(void)
{
	if (!s_spray.bOpen)
		return;
	s_spray.bOpen = false;
	s_spray.bStatsDirty = true;
	const RpStats_t& st = Spray_Stats();
	Learned_Submit(s_spray);
	const int nLast = s_spray.nShots - 1;
	S30Log("[RCL] spray %d closed: %d shots, kick end %.2f %.2f, anchor %s at %.0f, control %.2f\n", s_spray.nId,
		s_spray.nShots, nLast >= 0 ? s_spray.flRecoil[nLast][0] : 0.0f, nLast >= 0 ? s_spray.flRecoil[nLast][1] : 0.0f,
		!s_spray.anchor.m_bValid ? "none" : (s_spray.anchor.m_bEntity ? "entity" : "world"), st.m_flDistance, st.m_flControl);
	if (st.m_nShots < RP_MIN_SCORED_SHOTS || st.m_flControl < 0.0f)
		return;
	for (int i = (s_nHistory < RP_HISTORY ? s_nHistory : RP_HISTORY - 1); i > 0; --i)
		s_history[i] = s_history[i - 1];
	for (int k = 0; k < RP_STAT_COUNT; ++k)
		s_history[0].flStat[k] = Stat_Value(st, s_spray, k);
	if (s_nHistory < RP_HISTORY)
		++s_nHistory;
	Best_Submit(s_spray);
}

static void Spray_Open(const uint8_t* pEntry, int nStartRow)
{
	Spray_Reset();
	s_spray.nId = s_nNextSprayId++;
	s_spray.bOpen = true;
	s_spray.nStartRow = nStartRow;
	s_spray.anchorEnt = RpEntRef_t{ -1, 0 };
	if (pEntry)
		memcpy(s_spray.szPattern, pEntry, kPatternNameLen);
}

static void h_ViewKick(void* pWeapon, float flKickScale, float flRollScale)
{
	void* const pBound = BoundWeapon();
	if (!pWeapon || pWeapon != pBound)
	{
		v_ViewKick(pWeapon, flKickScale, flRollScale);
		return;
	}

	// Prediction runs a shot again whenever the server corrects the client. The attack
	// stamp only moves forward between real shots, so a replay never passes this test.
	void* const pPlayer = v_OwnerPlayer(pWeapon);
	const float flStamp = Read<float>(pWeapon, WEAP_OFF_LAST_ATTACK);
	const bool bReplay = s_bHaveStamp && flStamp <= s_flLastStamp && s_flLastStamp - flStamp < kStampRewindSeconds;
	float flView[3] = {};
	if (!pPlayer || bReplay || !FireViewAngles(flView))
	{
		v_ViewKick(pWeapon, flKickScale, flRollScale);
		return;
	}

	const uint8_t* const pEntry = PatternEntry(pWeapon);
	const float flRaw = Read<float>(pWeapon, WEAP_OFF_ACCUM);
	const float flDecayed = v_DecayedAccum(pWeapon);
	const int nRowRaw = RowFromAccum(pWeapon, pEntry, flRaw);
	const int nRowDec = RowFromAccum(pWeapon, pEntry, flDecayed);
	const float flPunch[2] = { Read<float>(pPlayer, PLAYER_OFF_PUNCH_ANGLE), Read<float>(pPlayer, PLAYER_OFF_PUNCH_ANGLE + 4) };
	const float flDrift[2] = { Read<float>(pPlayer, PLAYER_OFF_AIM_DRIFT), Read<float>(pPlayer, PLAYER_OFF_AIM_DRIFT + 4) };

	// The bullet leaves along the view plus the punch it had before this kick.
	RpShot_t shot = {};
	shot.m_nRow = nRowDec;
	for (int k = 0; k < 3; ++k)
		shot.m_flOrigin[k] = Read<float>(pPlayer, ENT_OFF_ABS_ORIGIN + 4 * k) + s_flEyeOffset[k];
	shot.m_flCmd[0] = flView[0];
	shot.m_flCmd[1] = flView[1];
	shot.m_flAim[0] = flView[0] + flPunch[0];
	shot.m_flAim[1] = flView[1] + flPunch[1];

	v_ViewKick(pWeapon, flKickScale, flRollScale);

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

	bool bNewSpray = !s_spray.bOpen;
	if (!bNewSpray && pEntry)
		bNewSpray = nRowDec < nRowRaw || (flDecayed <= 0.0f && flRaw > 0.0f);
	else if (!bNewSpray)
		bNewSpray = v_Now(pWeapon) - Read<float>(pWeapon, WEAP_OFF_LAST_ATTACK) > Read<float>(pWeapon, WEAP_OFF_DECAY_DELAY);
	if (s_spray.bOpen && pEntry && strncmp(s_spray.szPattern, reinterpret_cast<const char*>(pEntry), kPatternNameLen) != 0)
		bNewSpray = true;

	if (bNewSpray)
	{
		Spray_Close();
		Spray_Open(pEntry, nRowDec);
		KickGain(pWeapon, s_spray.flGain);
		if (nRowDec > 0)
			shot.m_nFlags |= RP_SHOT_PARTIAL_RESET;
		S30Log("[RCL] spray %d opened (pattern=%s start_row=%d)\n", s_spray.nId,
			pEntry ? s_spray.szPattern : "none", nRowDec);
	}

	if (s_spray.anchor.m_bEntity)
	{
		const void* const pTarget = EntRef_Resolve(s_spray.anchorEnt);
		if (pTarget)
		{
			for (int k = 0; k < 3; ++k)
				shot.m_flTarget[k] = Read<float>(pTarget, ENT_OFF_ABS_ORIGIN + 4 * k);
			shot.m_nFlags |= RP_SHOT_HAS_TARGET;
		}
	}

	++s_spray.nFired;
	if (s_spray.nShots < RP_MAX_SHOTS)
	{
		s_spray.shots[s_spray.nShots++] = shot;
		s_spray.bStatsDirty = true;
	}
	s_bHaveStamp = true;
	s_flLastStamp = flStamp;

	if (!s_bCaptureAnnounced)
	{
		s_bCaptureAnnounced = true;
		S30Log("[RCL] capture live (pattern=%s)\n", pEntry ? s_spray.szPattern : "none");
	}
}

bool S30Recoil_Install(void)
{
	int nApply = 0, nDecay = 0, nClock = 0;
	uint8_t* const pApply = S30Pattern_FindUnique(s_pszPatternApply, &nApply);
	uint8_t* const pDecay = S30Pattern_FindUnique(s_pszPatternDecay, &nDecay);
	uint8_t* const pClock = S30Pattern_FindUnique(s_pszPatternClock, &nClock);
	if (!pApply || !pDecay || !pClock)
	{
		S30Log("[RCL] viewkick unresolved (apply %d decay %d clock %d matches) -- recoil practice off\n",
			nApply, nDecay, nClock);
		return false;
	}

	const int32_t nRel = *reinterpret_cast<const int32_t*>(pApply + kApplyOwnerCallOffset + 1);
	uint8_t* const pOwner = pApply + kApplyOwnerCallOffset + 5 + nRel;
	if (memcmp(pOwner, kOwnerPrefix, sizeof(kOwnerPrefix)) != 0)
	{
		S30Log("[RCL] owner player getter not where the viewkick apply calls it -- recoil practice off\n");
		return false;
	}

	const uintptr_t base = S30Image_Base();
	s_pPatternTable = reinterpret_cast<const uint8_t*>(base + kRvaPatternTable);
	s_pPatternCount = reinterpret_cast<const int32_t*>(base + kRvaPatternCount);
	s_pEntityTable = reinterpret_cast<const uint8_t*>(base + kRvaEntityTable);
	v_OwnerPlayer = reinterpret_cast<OwnerPlayer_t>(pOwner);
	v_DecayedAccum = reinterpret_cast<DecayedAccum_t>(pDecay);
	v_Now = reinterpret_cast<Clock_t>(pClock);
	v_ViewKick = reinterpret_cast<ViewKick_t>(pApply);

	int nKick = 0, nView = 0;
	uint8_t* const pKick = S30Pattern_FindUnique(s_pszPatternKickScale, &nKick);
	v_KickScale = reinterpret_cast<KickScale_t>(pKick);
	if (!pKick)
		S30Log("[RCL] kick scale unresolved (%d matches) -- the pattern preview reads zero\n", nKick);
	v_ViewAngles = reinterpret_cast<ViewAngles_t>(S30Pattern_FindUnique(s_pszPatternViewAngles, &nView));
	if (!v_ViewAngles)
		S30Log("[RCL] engine view angles unresolved (%d matches) -- shots use the last sent command's angles\n", nView);

	DetourTransactionBegin();
	DetourUpdateThread(GetCurrentThread());
	DetourAttach(&reinterpret_cast<PVOID&>(v_ViewKick), h_ViewKick);
	const LONG nError = DetourTransactionCommit();
	S30Log("[RCL] viewkick apply hook %s\n", nError == NO_ERROR ? "attached" : "FAILED");
	return nError == NO_ERROR;
}

//-----------------------------------------------------------------------------
// Reference path: the kick the pattern adds to the aim, shot by shot.
//-----------------------------------------------------------------------------
// Each row adds row.y to pitch and row.x to yaw, scaled as the apply scales them.
// Entry 0 is the origin.
static int TableWalk(void* pWeapon, const float flGain[2], int nStartRow, float (*pOut)[2], int nMax)
{
	const uint8_t* const pEntry = PatternEntry(pWeapon);
	const int nRows = PatternRowCount(pEntry);
	if (!pEntry || nRows <= 0 || !v_KickScale || nMax <= 0)
		return 0;
	const int32_t nLoop = *reinterpret_cast<const int32_t*>(pEntry + PATTERN_OFF_LOOP);
	int nRow = nStartRow;
	float flSum[2] = { 0.0f, 0.0f };
	int n = 0;
	pOut[n][0] = 0.0f;
	pOut[n][1] = 0.0f;
	++n;
	while (n < nMax)
	{
		const int nClamped = nRow < nRows ? nRow : nRows - 1;
		const float* const pRow = reinterpret_cast<const float*>(pEntry + PATTERN_OFF_ROWS + 16 * nClamped);
		flSum[0] += pRow[1] * flGain[0];
		flSum[1] += pRow[0] * flGain[1];
		pOut[n][0] = flSum[0];
		pOut[n][1] = flSum[1];
		++n;
		++nRow;
		if (nRow >= nRows)
			nRow = (nLoop > 0 && nLoop < nRows) ? nRows - nLoop : nRows - 1;
	}
	return n;
}

// The pattern as drawn. Shots already fired sit where their punch was measured, so a
// spray held on one spot traces them exactly. Shots still to come continue from there
// along the path earlier sprays measured, or along the table.
static const RpReference_t& ReferencePath(void)
{
	RpReference_t& ref = s_reference;
	if (ref.nFrame == s_nFrame)
		return ref;
	ref.nFrame = s_nFrame;
	ref.nCount = 0;
	void* const pWeapon = BoundWeapon();
	const uint8_t* const pEntry = PatternEntry(pWeapon);
	if (!pEntry)
		return ref;

	const bool bSpray = s_spray.nShots > 0;
	const int nStartRow = bSpray ? s_spray.nStartRow : 0;
	float flGain[2];
	KickGain(pWeapon, flGain);
	if (bSpray)
		memcpy(flGain, s_spray.flGain, sizeof(flGain));
	float flAhead[RP_MAX_SHOTS][2];
	const int nCount = TableWalk(pWeapon, flGain, nStartRow, flAhead, RP_MAX_SHOTS);
	if (nCount <= 0)
		return ref;

	char szKey[80];
	LearnedKey(reinterpret_cast<const char*>(pEntry), flGain, szKey, sizeof(szKey));
	const auto it = nStartRow == 0 ? s_learned.find(szKey) : s_learned.end();
	if (it != s_learned.end() && it->second.nShots > 0)
	{
		const RpLearned_t& learned = it->second;
		const int nKnown = learned.nShots < nCount ? learned.nShots : nCount;
		for (int a = 0; a < 2; ++a)
		{
			const float flStep = learned.flPath[nKnown - 1][a] - flAhead[nKnown - 1][a];
			for (int i = 0; i < nCount; ++i)
				flAhead[i][a] = i < nKnown ? learned.flPath[i][a] : flAhead[i][a] + flStep;
		}
	}

	Spray_Stats();
	const int nFired = s_spray.nShots < nCount ? s_spray.nShots : nCount;
	for (int a = 0; a < 2; ++a)
	{
		const float flStep = nFired > 0 ? s_spray.flRecoil[nFired - 1][a] - flAhead[nFired - 1][a] : 0.0f;
		for (int i = 0; i < nCount; ++i)
			ref.flPath[i][a] = i < nFired ? s_spray.flRecoil[i][a] : flAhead[i][a] + flStep;
	}
	ref.nCount = nCount;
	return ref;
}

static float ShotPairValue(bool bResidual, int nShot, int nAxis)
{
	if (nShot < 0 || nShot >= s_spray.nShots || (nAxis != 0 && nAxis != 1))
		return 0.0f;
	Spray_Stats();
	return bResidual ? s_spray.flResidual[nShot][nAxis] : s_spray.flRecoil[nShot][nAxis];
}

//-----------------------------------------------------------------------------
// CLIENT VM natives
//-----------------------------------------------------------------------------
static int64_t RP_Bind(HSQUIRRELVM_S30 v)
{
	RpEntRef_t ref = {};
	if (!EntRef_FromIndex(S30Sq_GetInt(v, 1), &ref))
		return S30Sq_ReturnBool(v, false);
	if (ref.nIndex != s_bound.nIndex || ref.nSerial != s_bound.nSerial)
	{
		Spray_Reset();
		s_bound = ref;
		s_bHaveStamp = false;
		s_reference.nFrame = -1;
	}
	return S30Sq_ReturnBool(v, true);
}

// Once a frame, before the frame's reads.
static int64_t RP_Update(HSQUIRRELVM_S30 v)
{
	++s_nFrame;
	void* const pWeapon = BoundWeapon();
	if (s_spray.bOpen && pWeapon)
	{
		float flTotal = 0.0f;
		if (ResetIn(pWeapon, &flTotal) <= 0.0f)
			Spray_Close();
	}
	return S30Sq_ReturnVoid(v);
}

static int64_t RP_GetSprayId(HSQUIRRELVM_S30 v)
{
	return S30Sq_ReturnInt(v, s_spray.nId);
}

static int64_t RP_IsSprayOpen(HSQUIRRELVM_S30 v)
{
	return S30Sq_ReturnBool(v, s_spray.bOpen);
}

static int64_t RP_GetShotCount(HSQUIRRELVM_S30 v)
{
	return S30Sq_ReturnInt(v, s_spray.nShots);
}

static int64_t RP_GetFiredCount(HSQUIRRELVM_S30 v)
{
	return S30Sq_ReturnInt(v, s_spray.nFired);
}

static int64_t RP_GetResidual(HSQUIRRELVM_S30 v)
{
	return S30Sq_ReturnFloat(v, ShotPairValue(true, S30Sq_GetInt(v, 1), S30Sq_GetInt(v, 2)));
}

static int64_t RP_GetRecoil(HSQUIRRELVM_S30 v)
{
	return S30Sq_ReturnFloat(v, ShotPairValue(false, S30Sq_GetInt(v, 1), S30Sq_GetInt(v, 2)));
}

static int64_t RP_GetShotFlags(HSQUIRRELVM_S30 v)
{
	const int nShot = S30Sq_GetInt(v, 1);
	return S30Sq_ReturnInt(v, (nShot >= 0 && nShot < s_spray.nShots) ? s_spray.shots[nShot].m_nFlags : 0);
}

// k 0..2 origin, 3 pitch, 4 yaw of the spray's first shot -- the anchor ray.
static int64_t RP_GetFirstShot(HSQUIRRELVM_S30 v)
{
	const int k = S30Sq_GetInt(v, 1);
	float flOut = 0.0f;
	if (s_spray.nShots > 0)
	{
		const RpShot_t& s = s_spray.shots[0];
		if (k >= 0 && k <= 2)
			flOut = s.m_flOrigin[k];
		else if (k == 3 || k == 4)
			flOut = s.m_flAim[k - 3];
	}
	return S30Sq_ReturnFloat(v, flOut);
}

static int64_t RP_NeedsAnchor(HSQUIRRELVM_S30 v)
{
	return S30Sq_ReturnBool(v, s_spray.bOpen && s_spray.nShots > 0 && !s_spray.anchor.m_bValid);
}

// The anchor point is world space, or relative to the anchor entity's abs origin when
// entIndex names an entity; the entity's origin is then read on every shot. Shots taken
// before the anchor arrived get the entity's origin as it is now.
static int64_t RP_SetAnchor(HSQUIRRELVM_S30 v)
{
	const int nSprayId = S30Sq_GetInt(v, 1);
	float flPoint[3] = { S30Sq_GetFloat(v, 2), S30Sq_GetFloat(v, 3), S30Sq_GetFloat(v, 4) };
	const int nEnt = S30Sq_GetInt(v, 5);
	if (nSprayId != s_spray.nId || s_spray.nShots <= 0
		|| !std::isfinite(flPoint[0]) || !std::isfinite(flPoint[1]) || !std::isfinite(flPoint[2]))
		return S30Sq_ReturnBool(v, false);
	RpAnchor_t anchor = {};
	anchor.m_bValid = true;
	if (nEnt >= 0)
	{
		RpEntRef_t ref = {};
		const void* pEnt = nullptr;
		if (!EntRef_FromIndex(nEnt, &ref) || !(pEnt = EntRef_Resolve(ref)))
			return S30Sq_ReturnBool(v, false);
		anchor.m_bEntity = true;
		float flEntOrigin[3];
		for (int k = 0; k < 3; ++k)
		{
			flEntOrigin[k] = Read<float>(pEnt, ENT_OFF_ABS_ORIGIN + 4 * k);
			flPoint[k] -= flEntOrigin[k];
		}
		for (int i = 0; i < s_spray.nShots; ++i)
		{
			RpShot_t& shot = s_spray.shots[i];
			if (shot.m_nFlags & RP_SHOT_HAS_TARGET)
				continue;
			memcpy(shot.m_flTarget, flEntOrigin, sizeof(flEntOrigin));
			shot.m_nFlags |= RP_SHOT_HAS_TARGET;
		}
		s_spray.anchorEnt = ref;
	}
	memcpy(anchor.m_flPoint, flPoint, sizeof(flPoint));
	s_spray.anchor = anchor;
	s_spray.bStatsDirty = true;
	return S30Sq_ReturnBool(v, true);
}

// Eye position minus the player's origin, so a shot is measured from the eye it left
// through a crouch or a slide.
static int64_t RP_SetEyeOffset(HSQUIRRELVM_S30 v)
{
	const float flOffset[3] = { S30Sq_GetFloat(v, 1), S30Sq_GetFloat(v, 2), S30Sq_GetFloat(v, 3) };
	for (int k = 0; k < 3; ++k)
	{
		if (!std::isfinite(flOffset[k]) || fabsf(flOffset[k]) > kMaxEyeOffset)
			return S30Sq_ReturnVoid(v);
	}
	memcpy(s_flEyeOffset, flOffset, sizeof(flOffset));
	return S30Sq_ReturnVoid(v);
}

static int64_t RP_GetStat(HSQUIRRELVM_S30 v)
{
	const int nStat = S30Sq_GetInt(v, 1);
	if (nStat < 0 || nStat >= RP_STAT_COUNT)
		return S30Sq_ReturnFloat(v, -1.0f);
	return S30Sq_ReturnFloat(v, Stat_Value(Spray_Stats(), s_spray, nStat));
}

static int64_t RP_GetHistoryCount(HSQUIRRELVM_S30 v)
{
	return S30Sq_ReturnInt(v, s_nHistory);
}

static int64_t RP_GetHistory(HSQUIRRELVM_S30 v)
{
	const int nIdx = S30Sq_GetInt(v, 1);
	const int nStat = S30Sq_GetInt(v, 2);
	const bool bOk = nIdx >= 0 && nIdx < s_nHistory && nStat >= 0 && nStat < RP_STAT_COUNT;
	return S30Sq_ReturnFloat(v, bOk ? s_history[nIdx].flStat[nStat] : 0.0f);
}

// 0 control, 1 on target, 2 shots; -1 when there is no best for the bound pattern yet.
static int64_t RP_GetBest(HSQUIRRELVM_S30 v)
{
	const int nStat = S30Sq_GetInt(v, 1);
	float flOut = -1.0f;
	const uint8_t* const pEntry = PatternEntry(BoundWeapon());
	if (pEntry)
	{
		Best_Load();
		char szName[kPatternNameLen + 1] = {};
		memcpy(szName, pEntry, kPatternNameLen);
		char szKey[33];
		SanitizeKey(szName, szKey, sizeof(szKey));
		const auto it = s_best.find(szKey);
		if (it != s_best.end())
		{
			if (nStat == 0)
				flOut = it->second.flControl;
			else if (nStat == 1)
				flOut = it->second.flOnTarget;
			else if (nStat == 2)
				flOut = static_cast<float>(it->second.nShots);
		}
	}
	return S30Sq_ReturnFloat(v, flOut);
}

static int64_t RP_GetPatternRows(HSQUIRRELVM_S30 v)
{
	return S30Sq_ReturnInt(v, PatternRowCount(PatternEntry(BoundWeapon())));
}

static int64_t RP_GetResetIn(HSQUIRRELVM_S30 v)
{
	float flTotal = 0.0f;
	void* const pWeapon = BoundWeapon();
	return S30Sq_ReturnFloat(v, pWeapon ? ResetIn(pWeapon, &flTotal) : 0.0f);
}

static int64_t RP_GetResetTotal(HSQUIRRELVM_S30 v)
{
	float flTotal = 0.0f;
	void* const pWeapon = BoundWeapon();
	if (pWeapon)
		ResetIn(pWeapon, &flTotal);
	return S30Sq_ReturnFloat(v, flTotal);
}

static int64_t RP_GetReference(HSQUIRRELVM_S30 v)
{
	const int nIndex = S30Sq_GetInt(v, 1);
	const int nAxis = S30Sq_GetInt(v, 2);
	const RpReference_t& ref = ReferencePath();
	const bool bOk = nIndex >= 0 && nIndex < ref.nCount && (nAxis == 0 || nAxis == 1);
	return S30Sq_ReturnFloat(v, bOk ? ref.flPath[nIndex][nAxis] : 0.0f);
}

void S30Recoil_RegisterNatives(void)
{
	S30Natives_Add(S30_VM_CLIENT, "RP_Bind", "bool", "int weaponIndex", RP_Bind);
	S30Natives_Add(S30_VM_CLIENT, "RP_Update", "void", "", RP_Update);
	S30Natives_Add(S30_VM_CLIENT, "RP_GetSprayId", "int", "", RP_GetSprayId);
	S30Natives_Add(S30_VM_CLIENT, "RP_IsSprayOpen", "bool", "", RP_IsSprayOpen);
	S30Natives_Add(S30_VM_CLIENT, "RP_GetShotCount", "int", "", RP_GetShotCount);
	S30Natives_Add(S30_VM_CLIENT, "RP_GetFiredCount", "int", "", RP_GetFiredCount);
	S30Natives_Add(S30_VM_CLIENT, "RP_GetResidual", "float", "int shot, int axis", RP_GetResidual);
	S30Natives_Add(S30_VM_CLIENT, "RP_GetRecoil", "float", "int shot, int axis", RP_GetRecoil);
	S30Natives_Add(S30_VM_CLIENT, "RP_GetShotFlags", "int", "int shot", RP_GetShotFlags);
	S30Natives_Add(S30_VM_CLIENT, "RP_GetFirstShot", "float", "int component", RP_GetFirstShot);
	S30Natives_Add(S30_VM_CLIENT, "RP_NeedsAnchor", "bool", "", RP_NeedsAnchor);
	S30Natives_Add(S30_VM_CLIENT, "RP_SetAnchor", "bool", "int sprayId, float x, float y, float z, int entIndex", RP_SetAnchor);
	S30Natives_Add(S30_VM_CLIENT, "RP_SetEyeOffset", "void", "float x, float y, float z", RP_SetEyeOffset);
	S30Natives_Add(S30_VM_CLIENT, "RP_GetStat", "float", "int stat", RP_GetStat);
	S30Natives_Add(S30_VM_CLIENT, "RP_GetHistoryCount", "int", "", RP_GetHistoryCount);
	S30Natives_Add(S30_VM_CLIENT, "RP_GetHistory", "float", "int index, int stat", RP_GetHistory);
	S30Natives_Add(S30_VM_CLIENT, "RP_GetBest", "float", "int stat", RP_GetBest);
	S30Natives_Add(S30_VM_CLIENT, "RP_GetPatternRows", "int", "", RP_GetPatternRows);
	S30Natives_Add(S30_VM_CLIENT, "RP_GetResetIn", "float", "", RP_GetResetIn);
	S30Natives_Add(S30_VM_CLIENT, "RP_GetResetTotal", "float", "", RP_GetResetTotal);
	S30Natives_Add(S30_VM_CLIENT, "RP_GetReference", "float", "int index, int axis", RP_GetReference);
}
