//=============================================================================//
//
// Purpose: server state edges for prediction error triage. See header.
//
//=============================================================================//
#include "core/stdafx.h"
#include "pred_watch.h"

#include "tier1/convar.h"
#include "game/server/player.h"

static ConVar bridge_pred_watch("bridge_pred_watch", "0", FCVAR_DEVELOPMENTONLY,
	"Log server state edges per executed command for prediction triage (rate-limited).");

// CPlayer (server half).
static constexpr ptrdiff_t PW_PLAYER_OFF_EDICT       = 0x58;
static constexpr ptrdiff_t PW_PLAYER_OFF_SELECTED    = 0x16D8; // m_selectedWeapons[2]
static constexpr ptrdiff_t PW_PLAYER_OFF_SWITCHEDOUT = 0x16F8; // m_weaponGettingSwitchedOut[2]
static constexpr ptrdiff_t PW_PLAYER_OFF_SHOW3P      = 0x1700; // m_showActiveWeapon3p[2]
static constexpr ptrdiff_t PW_PLAYER_OFF_DISABLED    = 0x170C; // m_weaponDisabledFlags
static constexpr ptrdiff_t PW_PLAYER_OFF_FORCESTANCE = 0x5AAC; // m_Local.m_forceStance
static constexpr ptrdiff_t PW_PLAYER_OFF_STEPSIZE    = 0x5B00; // m_Local.m_flStepSize
static constexpr ptrdiff_t PW_PLAYER_OFF_PFLAGS      = 0x5B0C; // m_Local.predictableFlags
static constexpr ptrdiff_t PW_PLAYER_OFF_CLASSMODS   = 0x5EF8; // m_classModsActive
static constexpr ptrdiff_t PW_PLAYER_OFF_DUCKSTATE   = 0x65F0; // m_duckState
static constexpr ptrdiff_t PW_PLAYER_OFF_HULLHEIGHT  = 0x6B10; // m_currentFramePlayer.m_flHullHeight
static constexpr ptrdiff_t PW_PLAYER_OFF_STEPSMOOTHZ = 0x6B70; // m_currentFrameLocalPlayer.m_stepSmoothingOffset.z
static constexpr ptrdiff_t PW_PLAYER_OFF_SPRINTING   = 0x6D24; // m_fIsSprinting

// CWeaponX (server half).
static constexpr ptrdiff_t PW_WEAPON_OFF_THINK      = 0xC4;   // m_nNextThinkTick
static constexpr ptrdiff_t PW_WEAPON_OFF_LASTATTACK = 0x11F4; // m_lastPrimaryAttack
static constexpr ptrdiff_t PW_WEAPON_OFF_ACTIVITY   = 0x1218; // m_idealActivity
static constexpr ptrdiff_t PW_WEAPON_OFF_ACTIVE     = 0x1220; // m_ActiveState
static constexpr ptrdiff_t PW_WEAPON_OFF_WEAPSTATE  = 0x1234; // m_weapState
static constexpr ptrdiff_t PW_WEAPON_OFF_MOVESPREAD = 0x1260; // m_playerData.m_moveSpread
static constexpr ptrdiff_t PW_WEAPON_OFF_KICKSPREAD = 0x1270; // m_playerData.m_kickSpreadHipfire
static constexpr ptrdiff_t PW_WEAPON_OFF_SCRIPTACT  = 0x1585; // m_scriptActivated
static constexpr ptrdiff_t PW_WEAPON_OFF_NAME       = 0x15B0; // m_weaponName

static constexpr int PW_MAX_PLAYERS = 128;
static constexpr int PW_MAX_HANDS = 3;
static constexpr int PW_LINES_PER_SECOND = 60;
static constexpr uint32_t PW_LINES_TOTAL = 20000;
static constexpr float PW_STEP_SEED = 0.25f;

struct PredWatchHand_t
{
	const void* pWeapon;
	int nThink;
	int nActivity;
	int nActive;
	int nWeapState;
	uint8_t nScriptActivated;
	float flNextSpreadLog;
};

struct PredWatchPlayer_t
{
	const void* pPlayer;
	int nStance;
	int nDuck;
	float flHull;
	float flStepZ;
	uint64_t nClassMods;
	uint32_t nSwitchedOut[2];
	uint16_t nDisabled;
	uint8_t nSelected[2];
	uint8_t nShow3p[2];
	uint8_t nPredictable;
	uint8_t nSprinting;
	PredWatchHand_t hands[PW_MAX_HANDS];
};

static PredWatchPlayer_t s_players[PW_MAX_PLAYERS];

template <typename T>
static T PredWatch_Read(const void* p, ptrdiff_t offset)
{
	return *reinterpret_cast<const T*>(static_cast<const uint8_t*>(p) + offset);
}

bool PredWatch_ShouldLog(void)
{
	if (!bridge_pred_watch.GetBool())
		return false;

	static uint64_t s_nWindowMs = 0;
	static int s_nWindowLines = 0;
	static uint32_t s_nTotal = 0;
	const uint64_t nNowMs = GetTickCount64();
	if (nNowMs - s_nWindowMs >= 1000)
	{
		s_nWindowMs = nNowMs;
		s_nWindowLines = 0;
	}
	if (s_nWindowLines >= PW_LINES_PER_SECOND || s_nTotal >= PW_LINES_TOTAL)
		return false;
	++s_nWindowLines;
	++s_nTotal;
	return true;
}

static void PredWatch_ReadPlayer(const void* p, PredWatchPlayer_t& s)
{
	s.nStance = PredWatch_Read<int>(p, PW_PLAYER_OFF_FORCESTANCE);
	s.nDuck = PredWatch_Read<int>(p, PW_PLAYER_OFF_DUCKSTATE);
	s.flHull = PredWatch_Read<float>(p, PW_PLAYER_OFF_HULLHEIGHT);
	s.flStepZ = PredWatch_Read<float>(p, PW_PLAYER_OFF_STEPSMOOTHZ);
	s.nClassMods = PredWatch_Read<uint64_t>(p, PW_PLAYER_OFF_CLASSMODS);
	s.nSwitchedOut[0] = PredWatch_Read<uint32_t>(p, PW_PLAYER_OFF_SWITCHEDOUT);
	s.nSwitchedOut[1] = PredWatch_Read<uint32_t>(p, PW_PLAYER_OFF_SWITCHEDOUT + 4);
	s.nDisabled = PredWatch_Read<uint16_t>(p, PW_PLAYER_OFF_DISABLED);
	s.nSelected[0] = PredWatch_Read<uint8_t>(p, PW_PLAYER_OFF_SELECTED);
	s.nSelected[1] = PredWatch_Read<uint8_t>(p, PW_PLAYER_OFF_SELECTED + 1);
	s.nShow3p[0] = PredWatch_Read<uint8_t>(p, PW_PLAYER_OFF_SHOW3P);
	s.nShow3p[1] = PredWatch_Read<uint8_t>(p, PW_PLAYER_OFF_SHOW3P + 1);
	s.nPredictable = PredWatch_Read<uint8_t>(p, PW_PLAYER_OFF_PFLAGS);
	s.nSprinting = PredWatch_Read<uint8_t>(p, PW_PLAYER_OFF_SPRINTING);
}

static void PredWatch_ReadHand(const void* w, PredWatchHand_t& h)
{
	h.nThink = PredWatch_Read<int>(w, PW_WEAPON_OFF_THINK);
	h.nActivity = PredWatch_Read<int>(w, PW_WEAPON_OFF_ACTIVITY);
	h.nActive = PredWatch_Read<int>(w, PW_WEAPON_OFF_ACTIVE);
	h.nWeapState = PredWatch_Read<int>(w, PW_WEAPON_OFF_WEAPSTATE);
	h.nScriptActivated = PredWatch_Read<uint8_t>(w, PW_WEAPON_OFF_SCRIPTACT);
}

static void PredWatch_CompareHand(PredWatchHand_t& h, const void* w, int nHand, uint32_t nCmd, float flCmdTime)
{
	if (h.pWeapon != w)
	{
		h.pWeapon = w;
		h.flNextSpreadLog = 0.0f;
		if (w)
			PredWatch_ReadHand(w, h);
		return;
	}
	if (!w)
		return;

	PredWatchHand_t n = h;
	PredWatch_ReadHand(w, n);
	const char* const pszName = static_cast<const char*>(w) + PW_WEAPON_OFF_NAME;

	if ((n.nActivity != h.nActivity || n.nWeapState != h.nWeapState) && PredWatch_ShouldLog())
		Warning(eDLL_T::SERVER, "[WEAP-ACT-PROBE] cmd=%u hand %d %.32s activity %d -> %d state %d -> %d\n",
			nCmd, nHand, pszName, h.nActivity, n.nActivity, h.nWeapState, n.nWeapState);
	if ((n.nActive != h.nActive || n.nScriptActivated != h.nScriptActivated) && PredWatch_ShouldLog())
		Warning(eDLL_T::SERVER, "[ACTIVE-EDGE] cmd=%u hand %d %.32s active %d -> %d scriptActivated %d -> %d\n",
			nCmd, nHand, pszName, h.nActive, n.nActive, h.nScriptActivated, n.nScriptActivated);
	if ((n.nThink < 0) != (h.nThink < 0) && PredWatch_ShouldLog())
		Warning(eDLL_T::SERVER, "[THINK-EDGE] cmd=%u hand %d %.32s think %d -> %d\n", nCmd, nHand, pszName, h.nThink, n.nThink);

	const float flKick = PredWatch_Read<float>(w, PW_WEAPON_OFF_KICKSPREAD);
	if (flKick > 0.0f && flCmdTime >= h.flNextSpreadLog && PredWatch_ShouldLog())
	{
		n.flNextSpreadLog = flCmdTime + 1.0f;
		Warning(eDLL_T::SERVER, "[KICK-SPREAD] cmd=%u %.32s kick %.4f move %.4f last %.4f now %.4f\n", nCmd, pszName, flKick,
			PredWatch_Read<float>(w, PW_WEAPON_OFF_MOVESPREAD), PredWatch_Read<float>(w, PW_WEAPON_OFF_LASTATTACK), flCmdTime);
	}
	h = n;
}

void PredWatch_OnPlayerCommand(void* pPlayer, void* const* ppWeapons, int nHands, uint32_t nCmd, float flCmdTime)
{
	if (!pPlayer || !nCmd || !bridge_pred_watch.GetBool() || static_cast<const CPlayer*>(pPlayer)->IsBot())
		return;

	const int nIndex = PredWatch_Read<uint16_t>(pPlayer, PW_PLAYER_OFF_EDICT);
	if (nIndex >= PW_MAX_PLAYERS)
		return;

	PredWatchPlayer_t& s = s_players[nIndex];
	if (s.pPlayer != pPlayer)
	{
		memset(&s, 0, sizeof(s));
		s.pPlayer = pPlayer;
		PredWatch_ReadPlayer(pPlayer, s);
	}
	else
	{
		PredWatchPlayer_t n = s;
		PredWatch_ReadPlayer(pPlayer, n);

		if (n.nStance != s.nStance && PredWatch_ShouldLog())
			Warning(eDLL_T::SERVER, "[STANCE-OP] cmd=%u stance %d -> %d\n", nCmd, s.nStance, n.nStance);
		if ((n.nDuck != s.nDuck || n.flHull != s.flHull) && PredWatch_ShouldLog())
			Warning(eDLL_T::SERVER, "[HULL-EDGE] cmd=%u duck %d -> %d hull %.2f -> %.2f\n", nCmd, s.nDuck, n.nDuck, s.flHull, n.flHull);
		if (n.nSprinting != s.nSprinting && PredWatch_ShouldLog())
			Warning(eDLL_T::SERVER, "[SPRINT-EDGE] cmd=%u sprinting %d -> %d\n", nCmd, s.nSprinting, n.nSprinting);
		if (n.nClassMods != s.nClassMods && PredWatch_ShouldLog())
			Warning(eDLL_T::SERVER, "[CLASSMOD-EDGE] cmd=%u old=%llX new=%llX step=%.1f\n", nCmd,
				static_cast<unsigned long long>(s.nClassMods), static_cast<unsigned long long>(n.nClassMods),
				PredWatch_Read<float>(pPlayer, PW_PLAYER_OFF_STEPSIZE));
		if (((n.nPredictable ^ s.nPredictable) & 0x80) && PredWatch_ShouldLog())
			Warning(eDLL_T::SERVER, "[PFLAG7] cmd=%u flags %02X -> %02X\n", nCmd, s.nPredictable, n.nPredictable);
		if ((memcmp(n.nSwitchedOut, s.nSwitchedOut, sizeof(n.nSwitchedOut)) || memcmp(n.nSelected, s.nSelected, sizeof(n.nSelected))
			|| memcmp(n.nShow3p, s.nShow3p, sizeof(n.nShow3p)) || n.nDisabled != s.nDisabled) && PredWatch_ShouldLog())
			Warning(eDLL_T::SERVER, "[WEAP-SLOTS] cmd=%u selected %02X %02X switchedOut %08X %08X show3p %02X %02X disabled %04X\n", nCmd,
				n.nSelected[0], n.nSelected[1], n.nSwitchedOut[0], n.nSwitchedOut[1], n.nShow3p[0], n.nShow3p[1], n.nDisabled);
		const float flDz = n.flStepZ - s.flStepZ;
		if ((flDz > PW_STEP_SEED || flDz < -PW_STEP_SEED) && PredWatch_ShouldLog())
			Warning(eDLL_T::SERVER, "[STEP-SMOOTH] cmd=%u z=%.4f dz=%.4f\n", nCmd, n.flStepZ, flDz);

		memcpy(n.hands, s.hands, sizeof(n.hands));
		s = n;
	}

	for (int h = 0; h < nHands && h < PW_MAX_HANDS; ++h)
		PredWatch_CompareHand(s.hands[h], ppWeapons[h], h, nCmd, flCmdTime);
}
