//=============================================================================//
//
// Purpose: client-owned predicted fields ([PRED-UNFED]/[PRED-FED]).
//
// Every server-fed field is compared at its native tolerance: the S3 dedi is
// responsible for producing the same value the S30 client predicts. Only
// fields the client itself authors (presentation, client-local clocks/dedup
// state, S30-only props the dedi never writes) are taken from the client
// before the error check.
//
// S30.1 layout (live memory, local player):
//   datamap +0x38            optimized map; per-copy blocks of 0x68 bytes:
//                            fields +0x00, count +0x18
//   typedescription          0x88 bytes: type +0, name +0x08, flags +0x18,
//                            bytes +0x50, flat offset table +0x70
//
//=============================================================================//
#include <windows.h>
#include <cstdint>
#include <cstring>
#include "bridge_predtol.h"
#include "s30_image.h"
#include "s30_log.h"

static const int DMAP_CLASSNAME = 0x10;
static const int DMAP_OPTIMIZED = 0x38;
static const int OPT_BLOCK_STRIDE = 0x68;
static const int OPT_BLOCK_FIELDS = 0x00;
static const int OPT_BLOCK_COUNT = 0x18;
static const int TD_STRIDE = 0x88;
static const int TD_NAME = 0x08;

//-----------------------------------------------------------------------------
// Client-owned values ([PRED-UNFED] shape)
//
// Predicted fields the dedi never authors for S30. The error check compares the
// predicted record (ctx +0x10) with the server record (ctx +0x18, the one a
// restore installs); a received value cannot fix these, the server record only
// refreshes when the dedi resends the field. So, as the S21 bridge does, the
// predicted value is copied into the server record just before the check:
//   predictableFlags (C_Player): a per-slot bit field. The dedi's copy is widened
//     to 8 bits with 8-slot masks for the S21 client ([PFLAGS8] in its
//     server.dll), but nothing on it sets slot 7 for S30 (client 0xF6, dedi 0x76):
//     the first failing field of 54 % of all errors. Only bit 7 is taken, and only
//     when it is the whole difference.
//   m_flTimeWeaponIdle (CWeaponX): the dedi acks 0 against the client's live
//     value. Taken only while the server's value is 0.
//   S30-only fields: predicted fields whose name exists nowhere in the dedi
//     (r5apex_ds.exe + server.dll; listed from the error-check blocks of
//     C_Player, CWeaponX and CBaseViewModel). The dedi does not send them, so
//     the server record keeps its default and every predicted change would be
//     an error. Always the client's value. The CBaseViewModel timers are
//     client-authored; the rest are gaps in what the dedi publishes.
//   m_lastUCmdSimulationTicks: the tick half of the timeBase pair; one tick
//     apart when the remainder wraps.
//-----------------------------------------------------------------------------
static const int CTX_RECORD0 = 0x10;
static const int CTX_RECORD1 = 0x18;
static const int CTX_INDEX0 = 0x20;
static const int CTX_INDEX1 = 0x24;
static const int TD_FLAT = 0x70;
static const int TD_BYTES = 0x50; // the whole field

enum ClientValueRule_t
{
	RULE_BIT7,        // predictableFlags: the client's bit 7 when it is the only difference
	RULE_SERVER_ZERO, // the client's value while the server's is 0
	RULE_CLIENT,      // always the client's value (S30-only fields)
	RULE_ONE_TICK,    // the client's value when one apart
	RULE_PARENTED,    // the client's value while the player rides a parent
	RULE_SERVER,      // the server's value, carried into every newer predicted record
	RULE_CLIMBING,    // the client's value, except shown while the server has the player off any mantle or climb
};
struct ClientValue_t
{
	const char* pszClass;
	const char* pszField;
	ClientValueRule_t eRule;
	int nBytes;
};
static const ClientValue_t s_clientValues[] =
{
	{ "C_Player", "predictableFlags", RULE_BIT7, 4 },
	{ "CWeaponX", "m_flTimeWeaponIdle", RULE_SERVER_ZERO, 4 },
	// Status-effect slots are server-authored (script WaitFrame threads
	// Stop+AddEndless per tick); the client never predicts the write, so
	// the server value is the truth and is adopted before the compare. A clean
	// check restores the player from the newest predicted record, so the acked
	// record alone is not enough: the change would never reach the player.
	{ "C_Player", "seComboVars", RULE_SERVER, 0 },
	{ "C_Player", "seTimeEnd", RULE_SERVER, 0 },
	{ "C_Player", "seEaseOut", RULE_SERVER, 0 },
	// Client-owned timing and presentation: the S21 parity layer masks the
	// same fields (CLIENT_TIMING / CLIENT_TIMING_COMPARE_ONLY there). Viewkick
	// RNG jitter, render-frame easing and the predicted anim-event dedup slots
	// (S30 and S3 ids are different namespaces) cannot equal the dedi's copy by
	// construction. The S3 dedi never authors the regen stamp (its regen FSM is
	// off on a dedicated server). Model indices and m_nBody are server-fed: kept
	// from the client, a missed deploy or bodygroup event leaves the viewmodel hidden.
	{ "C_Player", "m_prevMantleAngleOffset", RULE_CLIENT, 0 }, // client's per-climb-tick camera delta; dedi mirror lags
	{ "C_Player", "m_lastUCmdSimulationTicks", RULE_CLIENT, 0 },
	// Client-scheduled weapon think tick and predicted-anim-event fire stamp.
	{ "CWeaponX", "m_nNextThinkTick", RULE_CLIENT, 0 },
	{ "CWeaponX", "m_predictedAnimEventsReadyToFireTime", RULE_CLIENT, 0 },
	{ "C_Player", "m_currentFrameLocalPlayer.m_vecPunchBase_Angle", RULE_CLIENT, 0 },
	{ "C_Player", "m_currentFrameLocalPlayer.m_vecPunchBase_AngleVel", RULE_CLIENT, 0 },
	{ "C_Player", "m_currentFrameLocalPlayer.m_vecPunchWeapon_Angle", RULE_CLIENT, 0 },
	{ "C_Player", "m_currentFrameLocalPlayer.m_vecPunchWeapon_AngleVel.x", RULE_CLIENT, 0 },
	{ "C_Player", "m_currentFrameLocalPlayer.m_vecPunchWeapon_AngleVel.y", RULE_CLIENT, 0 },
	{ "C_Player", "m_currentFrameLocalPlayer.m_vecPunchWeapon_AngleVel.z", RULE_CLIENT, 0 },
	{ "C_Player", "m_currentFrameLocalPlayer.m_stepSmoothingOffset", RULE_CLIENT, 0 },
	{ "C_Player", "m_predictedAnimEventTimes", RULE_CLIENT, 0 },
	{ "C_Player", "m_predictedAnimEventIndices", RULE_CLIENT, 0 },
	{ "C_Player", "m_predictedAnimEventCount", RULE_CLIENT, 0 },
	{ "C_Player", "m_predictedAnimEventTarget", RULE_CLIENT, 0 },
	{ "C_Player", "m_predictedAnimEventSequence", RULE_CLIENT, 0 },
	{ "C_Player", "m_predictedAnimEventModel", RULE_CLIENT, 0 },
	{ "C_Player", "m_predictedAnimEventsReadyToFireTime", RULE_CLIENT, 0 },
	{ "CWeaponX", "m_predictedAnimEventTimes", RULE_CLIENT, 0 },
	{ "CWeaponX", "m_predictedAnimEventIndices", RULE_CLIENT, 0 },
	{ "CWeaponX", "m_predictedAnimEventCount", RULE_CLIENT, 0 },
	{ "CWeaponX", "m_predictedAnimEventTarget", RULE_CLIENT, 0 },
	{ "CWeaponX", "m_predictedAnimEventSequence", RULE_CLIENT, 0 },
	{ "CWeaponX", "m_predictedAnimEventModel", RULE_CLIENT, 0 },
	{ "CWeaponX", "m_lastRegenTime", RULE_CLIENT, 0 },
	// Follows the origin once per rendered frame on the client and once per tick on
	// the dedi, so the two disagree whenever a vehicle carries the player up or down.
	{ "C_Player", "m_wallrunLatestFloorHeight", RULE_PARENTED, 0 },
	// The rider's velocity is the parent's, taken a command apart on the two sides.
	{ "C_Player", "m_vecAbsVelocity", RULE_PARENTED, 0 },
	// S30-only (absent from the dedi); size 0 = the field's own size (td +0x50).
	{ "C_Player", "m_animAutoPlayBeginTime", RULE_CLIENT, 0 },
	{ "C_Player", "m_wasClimbingIntoMantle", RULE_CLIENT, 0 },
	{ "C_Player", "m_fastFalling", RULE_CLIENT, 0 },
	{ "C_Player", "m_resetDuckToggle", RULE_CLIENT, 0 },
	{ "C_Player", "m_movementDisabledCount", RULE_CLIENT, 0 },
	{ "C_Player", "m_lerpToStartPos", RULE_CLIENT, 0 },
	{ "C_Player", "m_lerpToEndPos", RULE_CLIENT, 0 },
	{ "C_Player", "m_lerpToStartTime", RULE_CLIENT, 0 },
	{ "C_Player", "m_lerpToEndTime", RULE_CLIENT, 0 },
	{ "C_Player", "m_jetDriveTargetEntZOffset", RULE_CLIENT, 0 },
	{ "C_Player", "m_playerLaunchHangTimeEnd", RULE_CLIENT, 0 },
	{ "C_Player", "m_playerLaunchHangTimeRequested", RULE_CLIENT, 0 },
	{ "C_Player", "m_pilotModeActive", RULE_CLIENT, 0 },
	{ "C_Player", "m_isHoverStrafed", RULE_CLIENT, 0 },
	{ "C_Player", "m_hoverMeter", RULE_CLIENT, 0 },
	{ "C_Player", "m_hoverRechargeDelayAccumulator", RULE_CLIENT, 0 },
	{ "C_Player", "m_chargeJumpStartTime", RULE_CLIENT, 0 },
	{ "C_Player", "m_deviceForm", RULE_CLIENT, 0 },
	{ "C_Player", "m_skywardWeaponsEnabled", RULE_CLIENT, 0 },
	{ "CWeaponX", "m_animAutoPlayBeginTime", RULE_CLIENT, 0 },
	{ "CWeaponX", "m_lastEnergizeState", RULE_CLIENT, 0 },
	{ "CWeaponX", "m_fastHolsterScale", RULE_CLIENT, 0 },
	{ "CWeaponX", "m_secondaryAttackRequested", RULE_CLIENT, 0 },
	{ "CWeaponX", "m_chargeDebounce", RULE_CLIENT, 0 },
	{ "CWeaponX", "m_chargeWithoutManualInputCancelled", RULE_CLIENT, 0 },
	{ "CWeaponX", "m_lastEnergizeFrac", RULE_CLIENT, 0 },
	{ "CWeaponX", "m_lastFullyCharged", RULE_CLIENT, 0 },
	{ "CWeaponX", "m_scriptControlledModValues", RULE_CLIENT, 0 },
	{ "CWeaponX", "m_scriptControlledModValuesMap", RULE_CLIENT, 0 },
	{ "CWeaponX", "m_pendingModIndex", RULE_CLIENT, 0 },
	{ "CWeaponX", "m_hasPendingMod", RULE_CLIENT, 0 },
	{ "CWeaponX", "m_shouldPlaySprintAnims", RULE_CLIENT, 0 },
	{ "CBaseViewModel", "m_projectileIsVisible", RULE_CLIENT, 0 },
	// The dedi's proxy can stay hidden during a mantle. A proxy left shown after a mantle
	// the server refused holds the camera at that ledge whenever the player is on the ground.
	{ "CPredictedFirstPersonProxy", "m_visibilityFlags", RULE_CLIMBING, 0 },
	{ "CPredictedFirstPersonProxy", "m_bRenderWithViewModels", RULE_CLIMBING, 0 },
	{ "CBaseViewModel", "m_attackEventStartTime", RULE_CLIENT, 0 },
	{ "CBaseViewModel", "m_eventSoundFadeStart", RULE_CLIENT, 0 },
	{ "CBaseViewModel", "m_nextFidgetTime", RULE_CLIENT, 0 },
	// Set by the driver while predicting; the dedi's 1 has been seen not to arrive.
	{ "C_PlayerVehicle", "m_bIsSoundCodeControllerValueSet", RULE_CLIENT, 0 },
};
static const int kClientValues = sizeof(s_clientValues) / sizeof(s_clientValues[0]);
static const int kClientValueRefs = 256;
static const uint32_t kPredictableFlagsClientBits = 0x80;
static const uint8_t MOVETYPE_TRAVERSE_S30 = 12;

// A flattened predictable list repeats an array-embedded field name once per
// slot (seComboVars sits in every status-effect slot), so one rule must bind
// every occurrence, not just the first.
struct ClientValueRef_t
{
	const uint8_t* pTd;
	uint8_t nRule;
};
struct ClientValueCache_t
{
	uintptr_t pMap;
	int nBlock;
	const uint8_t* pFields; // field array the cached pTd pointers belong to
	int nCount;
	const uint8_t* pTdMoveParent;
	const uint8_t* pTdMoveType;       // C_Player only
	const uint8_t* pTdWallClimbSetUp; // C_Player only
	int nRefs;
	ClientValueRef_t refs[kClientValueRefs];
};
static const int kClientValueCache = 64;
static ClientValueCache_t s_cache[kClientValueCache];
static int s_nCache = 0;
static int s_nCacheNext = 0;
static volatile LONG s_nTaken[kClientValues];

static void PredTol_CacheFill(ClientValueCache_t& c, uint8_t* pMap, int nBlock, const char* pszClass)
{
	c.pTdMoveParent = nullptr;
	c.pTdMoveType = nullptr;
	c.pTdWallClimbSetUp = nullptr;
	c.nRefs = 0;
	const bool bPlayer = !strcmp(pszClass, "C_Player");
	const uint8_t* const pOpt = *reinterpret_cast<uint8_t* const*>(pMap + DMAP_OPTIMIZED);
	c.pFields = nullptr;
	c.nCount = 0;
	if (!pOpt || nBlock < 0 || nBlock > 3)
		return;
	const uint8_t* const pBlock = pOpt + nBlock * OPT_BLOCK_STRIDE;
	const uint8_t* const pFields = *reinterpret_cast<uint8_t* const*>(pBlock + OPT_BLOCK_FIELDS);
	const int nCount = *reinterpret_cast<const int*>(pBlock + OPT_BLOCK_COUNT);
	c.pFields = pFields;
	c.nCount = nCount;
	for (int i = 0; pFields && i < nCount && i < 8192; ++i)
	{
		const uint8_t* const pTd = pFields + static_cast<size_t>(i) * TD_STRIDE;
		const char* const pszName = *reinterpret_cast<const char* const*>(pTd + TD_NAME);
		if (!pszName)
			continue;
		if (!strcmp(pszName, "m_pMoveParent"))
			c.pTdMoveParent = pTd;
		else if (bPlayer && !strcmp(pszName, "m_MoveType"))
			c.pTdMoveType = pTd;
		else if (bPlayer && !strcmp(pszName, "m_wallClimbSetUp"))
			c.pTdWallClimbSetUp = pTd;
		for (int k = 0; k < kClientValues; ++k)
		{
			if (strcmp(s_clientValues[k].pszClass, pszClass) || strcmp(pszName, s_clientValues[k].pszField))
				continue;
			if (c.nRefs >= kClientValueRefs)
			{
				static volatile LONG s_nOverflow = 0;
				if (InterlockedIncrement(&s_nOverflow) <= 3)
					S30Log("[PRED-UNFED] %s.%s: ref table full (%d), remaining occurrences unmasked\n",
						pszClass, pszName, kClientValueRefs);
				break;
			}
			c.refs[c.nRefs].pTd = pTd;
			c.refs[c.nRefs].nRule = static_cast<uint8_t>(k);
			++c.nRefs;
		}
	}
}

static const ClientValueCache_t* PredTol_Lookup(uint8_t* pMap, int nBlock, const char* pszClass)
{
	// The field array can be rebuilt when a datamap gains fields; key on it so
	// the cached typedescription pointers never go stale.
	const uint8_t* pFieldsNow = nullptr;
	int nCountNow = 0;
	const uint8_t* const pOpt = *reinterpret_cast<uint8_t* const*>(pMap + DMAP_OPTIMIZED);
	if (pOpt && nBlock >= 0 && nBlock <= 3)
	{
		const uint8_t* const pBlock = pOpt + nBlock * OPT_BLOCK_STRIDE;
		pFieldsNow = *reinterpret_cast<uint8_t* const*>(pBlock + OPT_BLOCK_FIELDS);
		nCountNow = *reinterpret_cast<const int*>(pBlock + OPT_BLOCK_COUNT);
	}
	for (int i = 0; i < s_nCache; ++i)
	{
		if (s_cache[i].pMap != reinterpret_cast<uintptr_t>(pMap) || s_cache[i].nBlock != nBlock)
			continue;
		if (s_cache[i].pFields != pFieldsNow || s_cache[i].nCount != nCountNow)
			PredTol_CacheFill(s_cache[i], pMap, nBlock, pszClass);
		return &s_cache[i];
	}
	ClientValueCache_t* pc;
	if (s_nCache < kClientValueCache)
		pc = &s_cache[s_nCache++];
	else
	{
		pc = &s_cache[s_nCacheNext];
		s_nCacheNext = (s_nCacheNext + 1) % kClientValueCache;
	}
	pc->pMap = reinterpret_cast<uintptr_t>(pMap);
	pc->nBlock = nBlock;
	PredTol_CacheFill(*pc, pMap, nBlock, pszClass);
	return pc;
}

//-----------------------------------------------------------------------------
// Predicted records newer than the acked one, oldest first. Returns -1 when the
// acked record is not in the entity's ring.
//-----------------------------------------------------------------------------
static const int CTX_ENTINDEX = 0x2C;
static const uintptr_t kEntityTable = 0x58D4A18; // 32-byte slots, entity at +0
static const int ENT_HAS_STATES = 0x800;         // byte
static const int ENT_STATES = 0x808;
static const int STATES_START = 0x2EF0;
static const int STATES_COUNT = 0x2EF4;
static const int STATES_CAP = 750;
static const int STATE_STRIDE = 0x10;            // valid +0, command +4, record +8
static const int STATE_RECORD = 0x08;

static int PredTol_NewerRecords(const uint8_t* pCtx, const uint8_t* pAcked, uint8_t** ppOut)
{
	const int nEnt = *reinterpret_cast<const int*>(pCtx + CTX_ENTINDEX);
	if (nEnt <= 0 || nEnt >= 0x10000)
		return -1;
	const uint8_t* const pEnt = *reinterpret_cast<const uint8_t* const*>(S30Image_Base() + kEntityTable + 0x20 * static_cast<size_t>(nEnt));
	if (!pEnt || !pEnt[ENT_HAS_STATES])
		return -1;
	const uint8_t* const pStates = *reinterpret_cast<const uint8_t* const*>(pEnt + ENT_STATES);
	if (!pStates)
		return -1;
	const int nStart = *reinterpret_cast<const int*>(pStates + STATES_START);
	const int nCount = *reinterpret_cast<const int*>(pStates + STATES_COUNT);
	if (nStart < 0 || nStart >= STATES_CAP || nCount <= 0 || nCount > STATES_CAP)
		return -1;
	int nNewer = -1;
	for (int i = 0; i < nCount; ++i)
	{
		const uint8_t* const pState = pStates + STATE_STRIDE * ((nStart + i) % STATES_CAP);
		uint8_t* const pRecord = *reinterpret_cast<uint8_t* const*>(pState + STATE_RECORD);
		if (nNewer < 0)
		{
			if (pRecord == pAcked)
				nNewer = 0;
		}
		else if (pState[0] && pRecord)
			ppOut[nNewer++] = pRecord;
	}
	return nNewer;
}

void S30PredTol_BeforeErrorCheck(uint8_t* pCtx, uint8_t* pMap, int nBlock)
{
	const char* const pszClass = *reinterpret_cast<const char* const*>(pMap + DMAP_CLASSNAME);
	if (!pszClass)
		return;
	const ClientValueCache_t* const pCache = PredTol_Lookup(pMap, nBlock, pszClass);
	uint8_t* const pPredicted = *reinterpret_cast<uint8_t**>(pCtx + CTX_RECORD0);
	uint8_t* const pServer = *reinterpret_cast<uint8_t**>(pCtx + CTX_RECORD1);
	const int nIdx0 = *reinterpret_cast<const int*>(pCtx + CTX_INDEX0);
	const int nIdx1 = *reinterpret_cast<const int*>(pCtx + CTX_INDEX1);
	if (!pCache || !pPredicted || !pServer || nIdx0 < 0 || nIdx0 > 3 || nIdx1 < 0 || nIdx1 > 3)
		return;
	// The player is entity-indexed below its proxy, so its record of the same ack is read first.
	static bool s_bServerTraversing = false;
	static bool s_bServerWallClimb = false;
	if (pCache->pTdMoveType)
		s_bServerTraversing = pServer[*reinterpret_cast<const int*>(pCache->pTdMoveType + TD_FLAT + 4 * nIdx1)] == MOVETYPE_TRAVERSE_S30;
	if (pCache->pTdWallClimbSetUp)
		s_bServerWallClimb = pServer[*reinterpret_cast<const int*>(pCache->pTdWallClimbSetUp + TD_FLAT + 4 * nIdx1)] != 0;
	static uint8_t* s_pNewer[STATES_CAP];
	int nNewer = -2; // not looked up yet
	for (int r = 0; r < pCache->nRefs; ++r)
	{
		const uint8_t* const pTd = pCache->refs[r].pTd;
		const int k = pCache->refs[r].nRule;
		uint32_t* const pA = reinterpret_cast<uint32_t*>(pPredicted + *reinterpret_cast<const int*>(pTd + TD_FLAT + 4 * nIdx0));
		uint32_t* const pB = reinterpret_cast<uint32_t*>(pServer + *reinterpret_cast<const int*>(pTd + TD_FLAT + 4 * nIdx1));
		bool bTaken = false;
		if (s_clientValues[k].eRule == RULE_CLIENT)
		{
			const int nBytes = *reinterpret_cast<const int*>(pTd + TD_BYTES);
			if (nBytes > 0 && nBytes <= 256 && memcmp(pA, pB, nBytes))
			{
				memcpy(pB, pA, nBytes);
				bTaken = true;
			}
		}
		else if (s_clientValues[k].eRule == RULE_CLIMBING)
		{
			const int nBytes = *reinterpret_cast<const int*>(pTd + TD_BYTES);
			if (nBytes > 0 && nBytes <= 4 && memcmp(pA, pB, nBytes))
			{
				uint32_t nClient = 0, nServer = 0;
				memcpy(&nClient, pA, nBytes);
				memcpy(&nServer, pB, nBytes);
				if (nClient && !nServer && !s_bServerTraversing && !s_bServerWallClimb)
				{
					static LONG s_nHidden = 0;
					if (++s_nHidden <= 16 || s_nHidden % 256 == 0)
						S30LogFile("[PRED-PROXY] %s.%s: shown by a mantle the server does not have, hidden again (#%ld)\n",
							pszClass, s_clientValues[k].pszField, s_nHidden);
					continue;
				}
				memcpy(pB, pA, nBytes);
				bTaken = true;
			}
		}
		else if (s_clientValues[k].eRule == RULE_PARENTED)
		{
			const uint8_t* const pTdParent = pCache->pTdMoveParent;
			const int nBytes = *reinterpret_cast<const int*>(pTd + TD_BYTES);
			if (pTdParent && nBytes > 0 && nBytes <= 16 && memcmp(pA, pB, nBytes)
				&& *reinterpret_cast<const uint32_t*>(pPredicted + *reinterpret_cast<const int*>(pTdParent + TD_FLAT + 4 * nIdx0)) != 0xFFFFFFFF)
			{
				memcpy(pB, pA, nBytes);
				bTaken = true;
			}
		}
		else if (s_clientValues[k].eRule == RULE_SERVER)
		{
			const int nBytes = *reinterpret_cast<const int*>(pTd + TD_BYTES);
			if (nBytes > 0 && nBytes <= 256 && memcmp(pA, pB, nBytes))
			{
				if (nNewer == -2)
					nNewer = PredTol_NewerRecords(pCtx, pPredicted, s_pNewer);
				// No ring: leave the difference, the native check rebases on it.
				if (nNewer < 0)
					continue;
				// A slot the client changed itself since the ack keeps its value.
				const int nOff = *reinterpret_cast<const int*>(pTd + TD_FLAT + 4 * nIdx0);
				for (int n = 0; n < nNewer; ++n)
				{
					if (!memcmp(s_pNewer[n] + nOff, pA, nBytes))
						memcpy(s_pNewer[n] + nOff, pB, nBytes);
				}
				memcpy(pA, pB, nBytes);
				bTaken = true;
			}
		}
		else if (s_clientValues[k].eRule == RULE_ONE_TICK)
		{
			const int nDelta = static_cast<int>(*pA) - static_cast<int>(*pB);
			if (nDelta == 1 || nDelta == -1)
			{
				*pB = *pA;
				bTaken = true;
			}
		}
		else if (s_clientValues[k].eRule == RULE_BIT7)
		{
			if ((*pA ^ *pB) == kPredictableFlagsClientBits)
			{
				*pA |= kPredictableFlagsClientBits;
				*pB |= kPredictableFlagsClientBits;
				bTaken = true;
			}
		}
		else if (!*pB && *pA)
		{
			*pB = *pA;
			bTaken = true;
		}
		if (bTaken)
		{
			const LONG nTaken = InterlockedIncrement(&s_nTaken[k]);
			if (nTaken == 1 || nTaken % 1000 == 0)
			{
				if (s_clientValues[k].eRule == RULE_SERVER)
					S30LogFile("[PRED-FED] %s.%s: server value adopted on the acked and %d newer records (#%ld)\n", pszClass,
						s_clientValues[k].pszField, nNewer, nTaken);
				else
					S30LogFile("[PRED-UNFED] %s.%s: client value kept on the server record (#%ld)\n", pszClass,
						s_clientValues[k].pszField, nTaken);
			}
		}
	}
}

void S30PredTol_OnSnapshot(void)
{
	// No tolerance raising: server-fed fields compare at their native tolerance.
}
