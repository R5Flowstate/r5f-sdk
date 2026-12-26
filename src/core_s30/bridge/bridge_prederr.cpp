//=============================================================================//
//
// Purpose: prediction error report (diagnostic).
//
// S30.1 0xA95A70 is the prediction copy's error check, ErrorCheck(ctx, datamap,
// block): it walks the optimized map's block (datamap +0x38, 0x68-byte blocks:
// fields +0x00, count +0x18) and compares each 0x88-byte typedescription's value
// in two records -- ctx +0x10 and +0x18 are the records, ctx +0x20 / +0x24 the
// flat-offset index each one uses (td +0x70 + 4 * index), ctx +0x28 the error
// flag. Fields with FTYPEDESC_SKIP (0x400) are not compared, floats use the
// tolerance at td +0x6C, and the walk stops at the first field that differs.
// Fields flagged 0x4000 / 0x10000 are compared only while the local player grapples / is in shoulder third person.
//
// The check itself is left alone. When it flags an error, this walks the same
// fields again with the same rules to name the first one that differs, and
// every 5 s logs the fields with the most errors and their last two values.
//
// [PRED-EVENT]: one line per flagged check with EVERY field of the block that
// differs past its tolerance (values and delta) and the newest command sent
// with its buttons. [PRED-HIST]: for every check, flagged or not, the |delta|
// of each float field that differs at all, binned per field, so a tolerance can
// be judged against what the two simulations actually produce.
//
//=============================================================================//
#include <windows.h>
#include <cstdint>
#include <cstring>
#include <cstdio>
#include <cstdlib>
#include <cmath>
#include "thirdparty/detours/include/detours.h"
#include "bridge_prederr.h"
#include "bridge_predtol.h"
#include "bridge_usercmd.h"
#include "sdk_commands.h"
#include "concommand.h"
#include "s30_image.h"
#include "s30_entity.h"
#include "s30_log.h"
#include "s30_pattern.h"

static const char* const s_pszPatternErrorCheck =
	"40 55 41 55 41 56 48 83 EC 70 49 63 C0 4C 8D 1D ?? ?? ?? ?? 4C 6B C0 68 8B 05 ?? ?? ?? ?? 48 8B E9 4C 03 42 38 4D 8B 28";

static const int CTX_RECORD0 = 0x10;
static const int CTX_RECORD1 = 0x18;
static const int CTX_INDEX0 = 0x20;
static const int CTX_INDEX1 = 0x24;
static const int CTX_ERRORS = 0x28;
static const int DMAP_CLASSNAME = 0x10;
static const int DMAP_OPTIMIZED = 0x38;
static const int OPT_BLOCK_STRIDE = 0x68;
static const int OPT_BLOCK_COUNT = 0x18;
static const int TD_STRIDE = 0x88;
static const int TD_TYPE = 0x00;
static const int TD_NAME = 0x08;
static const int TD_COUNT = 0x14;
static const int TD_FLAGS = 0x18;
static const int TD_BYTES = 0x50; // total size (weapons: 12 x 4 = 48)
static const int TD_TOLERANCE = 0x6C;
static const int TD_FLAT = 0x70;
static const int FTYPEDESC_SKIP = 0x400;
static const int FTYPEDESC_GATE_GRAPPLE = 0x4000;    // checked only while the local player grapples
static const int FTYPEDESC_GATE_SHOULDER = 0x10000;  // checked only in shoulder third person
static const int PLAYER_OFF_GRAPPLEACTIVE = 0x2E18;  // m_grappleActive (u8)
static const int PLAYER_OFF_SHOULDERVIEW = 0x38DC;   // m_thirdPersonShoulderView (u8)

typedef uint64_t (*ErrorCheck_t)(uint8_t* pCtx, uint8_t* pMap, int nBlock);
static ErrorCheck_t v_ErrorCheck = nullptr;
static const uint32_t* s_pLocalHandle = nullptr;
static const uint8_t* s_pEntityList = nullptr;

struct ErrField_t
{
	const uint8_t* pTd;
	const char* pszClass;
	LONG nErrors;
	uint8_t a[16], b[16];
	int nBytes;
	int nElement; // first differing array element, -1 for a scalar
};
static ErrField_t s_fields[256];
static int s_nFields = 0;
static volatile LONG s_nChecks = 0, s_nErrorChecks = 0, s_nUnnamed = 0, s_nEvents = 0;
static volatile LONG s_bEnabled = 1;
static ULONGLONG s_nNextReportMs = 0;
static SRWLOCK s_lock = SRWLOCK_INIT;
static thread_local bool s_bWalkHoldsLock = false;

// S30 field types holding 4-byte floats (float, vector, quaternion-ish, time).
static bool PredErr_IsFloatType(int nType)
{
	return nType == 1 || nType == 2 || nType == 3 || nType == 4 || nType == 16;
}

//-----------------------------------------------------------------------------
// Per-field |delta| histograms ([PRED-HIST])
//-----------------------------------------------------------------------------
static const float s_flHistEdges[] = { 1e-5f, 1e-4f, 1e-3f, 0.01f, 0.03f, 0.1f, 0.3f, 1.0f, 3.0f, 10.0f, 100.0f };
static const int kHistBins = sizeof(s_flHistEdges) / sizeof(s_flHistEdges[0]) + 1;
static const int kHistSlots = 1024; // open addressing on the typedescription pointer

struct FieldHist_t
{
	const uint8_t* pTd;
	const char* pszClass;
	uint32_t nSamples;   // compares where the two values differ at all
	uint32_t nOver;      // ... past the field's tolerance
	uint32_t bins[kHistBins];
	float flMax;
};
static FieldHist_t s_hist[kHistSlots];
static int s_nHist = 0;

static FieldHist_t* PredHist_Slot(const uint8_t* pTd, const char* pszClass)
{
	uint32_t h = static_cast<uint32_t>((reinterpret_cast<uintptr_t>(pTd) >> 3) * 2654435761u) % kHistSlots;
	for (int probe = 0; probe < kHistSlots; ++probe, h = (h + 1) % kHistSlots)
	{
		if (s_hist[h].pTd == pTd)
			return &s_hist[h];
		if (!s_hist[h].pTd)
		{
			if (s_nHist >= kHistSlots / 2)
				return nullptr;
			++s_nHist;
			s_hist[h].pTd = pTd;
			s_hist[h].pszClass = pszClass;
			return &s_hist[h];
		}
	}
	return nullptr;
}

static void PredHist_Add(FieldHist_t* pH, float flDelta, bool bOver)
{
	int b = 0;
	while (b < kHistBins - 1 && flDelta > s_flHistEdges[b])
		++b;
	++pH->bins[b];
	++pH->nSamples;
	if (bOver)
		++pH->nOver;
	if (flDelta > pH->flMax)
		pH->flMax = flDelta;
}

// Upper edge of the bin holding the given fraction of the samples.
static float PredHist_Quantile(const FieldHist_t& h, float flFrac)
{
	const uint32_t nWant = static_cast<uint32_t>(flFrac * h.nSamples + 0.5f);
	uint32_t nAcc = 0;
	for (int b = 0; b < kHistBins - 1; ++b)
	{
		nAcc += h.bins[b];
		if (nAcc >= nWant)
			return s_flHistEdges[b];
	}
	return h.flMax;
}

static void PredHist_Report(int nMax)
{
	const FieldHist_t* order[kHistSlots];
	int n = 0;
	for (int i = 0; i < kHistSlots; ++i)
	{
		if (s_hist[i].pTd && s_hist[i].nSamples)
			order[n++] = &s_hist[i];
	}
	for (int i = 1; i < n; ++i)
	{
		const FieldHist_t* const v = order[i];
		int j = i - 1;
		while (j >= 0 && (order[j]->nOver < v->nOver || (order[j]->nOver == v->nOver && order[j]->nSamples < v->nSamples)))
		{
			order[j + 1] = order[j];
			--j;
		}
		order[j + 1] = v;
	}
	for (int k = 0; k < n && k < nMax; ++k)
	{
		const FieldHist_t& h = *order[k];
		const int nType = *reinterpret_cast<const int*>(h.pTd + TD_TYPE);
		S30LogFile("[PRED-HIST]   %s.%s (type %d, tol %g): %u differ, %u over tol | p50 <=%g p90 <=%g p99 <=%g max %g\n",
			h.pszClass, *reinterpret_cast<const char* const*>(h.pTd + TD_NAME), nType,
			*reinterpret_cast<const float*>(h.pTd + TD_TOLERANCE), h.nSamples, h.nOver,
			PredHist_Quantile(h, 0.5f), PredHist_Quantile(h, 0.9f), PredHist_Quantile(h, 0.99f), h.flMax);
	}
}

static void PredErr_Report(void)
{
	AcquireSRWLockExclusive(&s_lock);
	int order[256];
	for (int i = 0; i < s_nFields; ++i)
		order[i] = i;
	for (int i = 1; i < s_nFields; ++i)
	{
		const int v = order[i];
		int j = i - 1;
		while (j >= 0 && s_fields[order[j]].nErrors < s_fields[v].nErrors)
		{
			order[j + 1] = order[j];
			--j;
		}
		order[j + 1] = v;
	}
	S30LogFile("[PREDERR] %ld checks, %ld with an error (%ld unnamed); first failing field:\n", s_nChecks, s_nErrorChecks, s_nUnnamed);
	for (int k = 0; k < s_nFields && k < 20; ++k)
	{
		const ErrField_t& f = s_fields[order[k]];
		const int nType = *reinterpret_cast<const int*>(f.pTd + TD_TYPE);
		char szA[96] = "", szB[96] = "";
		if (PredErr_IsFloatType(nType))
		{
			for (int o = 0; o + 4 <= f.nBytes && o < 12; o += 4)
			{
				float x, y;
				memcpy(&x, f.a + o, 4);
				memcpy(&y, f.b + o, 4);
				char t[32];
				snprintf(t, sizeof(t), "%s%.4f", o ? " " : "", x);
				strncat_s(szA, t, _TRUNCATE);
				snprintf(t, sizeof(t), "%s%.4f", o ? " " : "", y);
				strncat_s(szB, t, _TRUNCATE);
			}
		}
		else
		{
			for (int o = 0; o < f.nBytes && o < 16; ++o)
			{
				char t[8];
				snprintf(t, sizeof(t), "%02X", f.a[o]);
				strncat_s(szA, t, _TRUNCATE);
				snprintf(t, sizeof(t), "%02X", f.b[o]);
				strncat_s(szB, t, _TRUNCATE);
			}
		}
		S30LogFile("[PREDERR]   %ld x %s.%s[%d] (type %d, tol %g): %s | %s\n", f.nErrors, f.pszClass,
			*reinterpret_cast<const char* const*>(f.pTd + TD_NAME), f.nElement, nType,
			*reinterpret_cast<const float*>(f.pTd + TD_TOLERANCE), szA, szB);
	}
	ReleaseSRWLockExclusive(&s_lock);
}

static bool PredErr_Differs(const uint8_t* pTd, const uint8_t* pA, const uint8_t* pB, int nBytes)
{
	if (!memcmp(pA, pB, nBytes))
		return false;
	const int nType = *reinterpret_cast<const int*>(pTd + TD_TYPE);
	if (!PredErr_IsFloatType(nType))
		return true;
	float flTol = *reinterpret_cast<const float*>(pTd + TD_TOLERANCE);
	if (nType == 16 && flTol < 0.025f)
		flTol = 0.025f; // FIELD_TIME: half a tick
	for (int o = 0; o + 4 <= nBytes; o += 4)
	{
		float x, y;
		memcpy(&x, pA + o, 4);
		memcpy(&y, pB + o, 4);
		if (x != y && !(fabsf(x - y) <= flTol))
			return true;
	}
	return false;
}

// Same gates as the check itself, read off the local player.
static bool PredErr_GatedOff(const uint8_t* pTd)
{
	const int nFlags = *reinterpret_cast<const int*>(pTd + TD_FLAGS);
	if (!(nFlags & (FTYPEDESC_GATE_GRAPPLE | FTYPEDESC_GATE_SHOULDER)))
		return false;
	if (!s_pLocalHandle || !s_pEntityList)
		return false;
	const uint32_t nHandle = *s_pLocalHandle;
	if (nHandle == 0xFFFFFFFF)
		return false;
	const uint8_t* const pSlot = s_pEntityList + 32 * static_cast<size_t>(nHandle & 0xFFFF);
	if (*reinterpret_cast<const uint32_t*>(pSlot + 8) != (nHandle >> 16))
		return false;
	const uint8_t* const pEnt = *reinterpret_cast<const uint8_t* const*>(pSlot);
	if (!pEnt)
		return false;
	if ((nFlags & FTYPEDESC_GATE_GRAPPLE) && !pEnt[PLAYER_OFF_GRAPPLEACTIVE])
		return true;
	if ((nFlags & FTYPEDESC_GATE_SHOULDER) && !pEnt[PLAYER_OFF_SHOULDERVIEW])
		return true;
	return false;
}

static void PredErr_Name(uint8_t* pCtx, uint8_t* pMap, int nBlock)
{
	uint8_t* const pOpt = *reinterpret_cast<uint8_t**>(pMap + DMAP_OPTIMIZED);
	if (!pOpt)
		return;
	uint8_t* const pBlock = pOpt + nBlock * OPT_BLOCK_STRIDE;
	const uint8_t* const pFields = *reinterpret_cast<uint8_t* const*>(pBlock);
	const int nCount = *reinterpret_cast<const int*>(pBlock + OPT_BLOCK_COUNT);
	const uint8_t* const pRec0 = *reinterpret_cast<uint8_t* const*>(pCtx + CTX_RECORD0);
	const uint8_t* const pRec1 = *reinterpret_cast<uint8_t* const*>(pCtx + CTX_RECORD1);
	const int nIdx0 = *reinterpret_cast<const int*>(pCtx + CTX_INDEX0);
	const int nIdx1 = *reinterpret_cast<const int*>(pCtx + CTX_INDEX1);
	if (!pFields || nCount <= 0 || nCount > 8192 || !pRec0 || !pRec1 || nIdx0 < 0 || nIdx0 > 3 || nIdx1 < 0 || nIdx1 > 3)
		return;
	for (int i = 0; i < nCount; ++i)
	{
		const uint8_t* const pTd = pFields + static_cast<size_t>(i) * TD_STRIDE;
		if (*reinterpret_cast<const int*>(pTd + TD_FLAGS) & FTYPEDESC_SKIP)
			continue;
		if (PredErr_GatedOff(pTd))
			continue;
		if (*reinterpret_cast<const int*>(pTd + TD_TYPE) == 0x21)
			continue; // embedded pointer: not followed here
		const int nBytes = *reinterpret_cast<const int*>(pTd + TD_BYTES); // the whole field, all elements
		const int nN = *reinterpret_cast<const uint16_t*>(pTd + TD_COUNT);
		const int nElem = nN > 1 ? nBytes / nN : nBytes;
		if (nBytes <= 0 || nBytes > 4096 || nElem <= 0)
			continue;
		const uint8_t* pA = pRec0 + *reinterpret_cast<const int*>(pTd + TD_FLAT + 4 * nIdx0);
		const uint8_t* pB = pRec1 + *reinterpret_cast<const int*>(pTd + TD_FLAT + 4 * nIdx1);
		if (!PredErr_Differs(pTd, pA, pB, nBytes))
			continue;
		// Arrays: keep the first differing element (the report shows 16 bytes).
		int nShown = nBytes;
		int nElement = -1;
		if (nN > 1)
		{
			for (int e = 0; e < nN; ++e)
			{
				if (PredErr_Differs(pTd, pA + e * nElem, pB + e * nElem, nElem))
				{
					nElement = e;
					break;
				}
			}
			if (nElement >= 0)
			{
				pA += nElement * nElem;
				pB += nElement * nElem;
				nShown = nElem;
			}
		}
		AcquireSRWLockExclusive(&s_lock);
		ErrField_t* pF = nullptr;
		for (int k = 0; k < s_nFields; ++k)
		{
			if (s_fields[k].pTd == pTd)
				pF = &s_fields[k];
		}
		if (!pF && s_nFields < 256)
		{
			pF = &s_fields[s_nFields++];
			memset(pF, 0, sizeof(*pF));
			pF->pTd = pTd;
			pF->pszClass = *reinterpret_cast<const char* const*>(pMap + DMAP_CLASSNAME);
		}
		if (pF)
		{
			++pF->nErrors;
			pF->nElement = nElement;
			pF->nBytes = nShown < 16 ? nShown : 16;
			memcpy(pF->a, pA, pF->nBytes);
			memcpy(pF->b, pB, pF->nBytes);
		}
		ReleaseSRWLockExclusive(&s_lock);
		return;
	}
	InterlockedIncrement(&s_nUnnamed);
}

static float PredErr_Tolerance(const uint8_t* pTd, int nType)
{
	float flTol = *reinterpret_cast<const float*>(pTd + TD_TOLERANCE);
	if (nType == 16 && flTol < 0.025f)
		flTol = 0.025f; // FIELD_TIME: half a tick
	return flTol;
}

// The checked entity: its index sits in the context (the caller stores the
// entity's +0x38 there); weapons also get their class name.
static const int CTX_ENTINDEX = 0x2C;
static const uintptr_t kEntityTable = 0x58D4A18; // 32-byte slots, entity at +0
static const int WEAPON_CLASSNAME = 6368;

static void PredErr_Who(const uint8_t* pCtx, const char* pszClass, char* pszOut, size_t nOut)
{
	pszOut[0] = '\0';
	const int nEnt = *reinterpret_cast<const int*>(pCtx + CTX_ENTINDEX);
	if (nEnt <= 0 || nEnt >= 0x10000)
		return;
	const uint8_t* const pEnt = *reinterpret_cast<const uint8_t* const*>(S30Image_Base() + kEntityTable + 0x20 * static_cast<size_t>(nEnt));
	const char* pszName = "";
	char szName[48] = {};
	if (pEnt && pszClass && strstr(pszClass, "WeaponX"))
	{
		memcpy(szName, pEnt + WEAPON_CLASSNAME, sizeof(szName) - 1);
		pszName = szName;
	}
	snprintf(pszOut, nOut, " ent %d%s%s", nEnt, pszName[0] ? " " : "", pszName);
}

// Every field of the block: histogram sample per differing float field, and on a
// flagged check one [PRED-EVENT] line listing all fields past tolerance.
static void PredErr_Walk(uint8_t* pCtx, uint8_t* pMap, int nBlock, bool bEvent)
{
	uint8_t* const pOpt = *reinterpret_cast<uint8_t**>(pMap + DMAP_OPTIMIZED);
	if (!pOpt || nBlock < 0 || nBlock > 3)
		return;
	uint8_t* const pBlock = pOpt + nBlock * OPT_BLOCK_STRIDE;
	const uint8_t* const pFields = *reinterpret_cast<uint8_t* const*>(pBlock);
	const int nCount = *reinterpret_cast<const int*>(pBlock + OPT_BLOCK_COUNT);
	const uint8_t* const pRec0 = *reinterpret_cast<uint8_t* const*>(pCtx + CTX_RECORD0);
	const uint8_t* const pRec1 = *reinterpret_cast<uint8_t* const*>(pCtx + CTX_RECORD1);
	const int nIdx0 = *reinterpret_cast<const int*>(pCtx + CTX_INDEX0);
	const int nIdx1 = *reinterpret_cast<const int*>(pCtx + CTX_INDEX1);
	if (!pFields || nCount <= 0 || nCount > 8192 || !pRec0 || !pRec1 || nIdx0 < 0 || nIdx0 > 3 || nIdx1 < 0 || nIdx1 > 3)
		return;
	const char* const pszClass = *reinterpret_cast<const char* const*>(pMap + DMAP_CLASSNAME);

	const bool bVehicle = pszClass && !strcmp(pszClass, "C_PlayerVehicle");
	char szLine[1024];
	int nLen = 0, nListed = 0, nOverTotal = 0;
	if (!TryAcquireSRWLockExclusive(&s_lock))
		return;
	s_bWalkHoldsLock = true;
	for (int i = 0; i < nCount; ++i)
	{
		const uint8_t* const pTd = pFields + static_cast<size_t>(i) * TD_STRIDE;
		if (*reinterpret_cast<const int*>(pTd + TD_FLAGS) & FTYPEDESC_SKIP)
			continue;
		if (PredErr_GatedOff(pTd))
			continue;
		const int nType = *reinterpret_cast<const int*>(pTd + TD_TYPE);
		if (nType == 0x21)
			continue;
		const int nBytes = *reinterpret_cast<const int*>(pTd + TD_BYTES);
		if (nBytes <= 0 || nBytes > 4096)
			continue;
		const uint8_t* const pA = pRec0 + *reinterpret_cast<const int*>(pTd + TD_FLAT + 4 * nIdx0);
		const uint8_t* const pB = pRec1 + *reinterpret_cast<const int*>(pTd + TD_FLAT + 4 * nIdx1);
		if (!memcmp(pA, pB, nBytes))
			continue;
		const bool bFloat = PredErr_IsFloatType(nType);
		float flDelta = 0.0f;
		int nWorst = 0;
		if (bFloat)
		{
			for (int o = 0; o + 4 <= nBytes; o += 4)
			{
				float x, y;
				memcpy(&x, pA + o, 4);
				memcpy(&y, pB + o, 4);
				const float d = fabsf(x - y);
				if (d > flDelta || d != d)
				{
					flDelta = d != d ? 1e30f : d;
					nWorst = o;
				}
			}
		}
		const bool bOver = PredErr_Differs(pTd, pA, pB, nBytes);
		if (bFloat)
		{
			FieldHist_t* const pH = PredHist_Slot(pTd, pszClass);
			if (pH)
				PredHist_Add(pH, flDelta, bOver);
		}
		if (!bEvent || !bOver)
			continue;
		++nOverTotal;
		if (nListed >= 12 || nLen >= static_cast<int>(sizeof(szLine)) - 160)
			continue;
		const char* const pszField = *reinterpret_cast<const char* const*>(pTd + TD_NAME);
		int w;
		if (bFloat && bVehicle && nBytes > 4 && nBytes <= 16)
		{
			// Whole small arrays, so an element order mismatch shows.
			float a[4] = {}, b[4] = {};
			memcpy(a, pA, nBytes);
			memcpy(b, pB, nBytes);
			const int n = nBytes / 4;
			w = snprintf(szLine + nLen, sizeof(szLine) - nLen, " %s=%.3f %.3f%s%.3f%s%.3f|%.3f %.3f%s%.3f%s%.3f", pszField,
				a[0], a[1], n > 2 ? " " : "", n > 2 ? a[2] : 0.0f, n > 3 ? " " : "", n > 3 ? a[3] : 0.0f,
				b[0], b[1], n > 2 ? " " : "", n > 2 ? b[2] : 0.0f, n > 3 ? " " : "", n > 3 ? b[3] : 0.0f);
		}
		else if (bFloat)
		{
			float x, y;
			memcpy(&x, pA + nWorst, 4);
			memcpy(&y, pB + nWorst, 4);
			w = snprintf(szLine + nLen, sizeof(szLine) - nLen, " %s[%d]=%.4f|%.4f(d %.4f, tol %g)",
				pszField, nWorst / 4, x, y, flDelta, PredErr_Tolerance(pTd, nType));
		}
		else
		{
			uint32_t a = 0, b = 0;
			memcpy(&a, pA, nBytes < 4 ? nBytes : 4);
			memcpy(&b, pB, nBytes < 4 ? nBytes : 4);
			w = snprintf(szLine + nLen, sizeof(szLine) - nLen, " %s=%X|%X(xor %X)", pszField, a, b, a ^ b);
		}
		if (w > 0)
			nLen += w < static_cast<int>(sizeof(szLine)) - nLen ? w : static_cast<int>(sizeof(szLine)) - nLen - 1;
		++nListed;
	}
	s_bWalkHoldsLock = false;
	ReleaseSRWLockExclusive(&s_lock);
	if (!bEvent)
		return;
	const LONG nEvent = InterlockedIncrement(&s_nEvents);
	// Player and vehicle events (movement, jump pads, driving) always log, up to 20 a second;
	// the rest are sampled.
	static ULONGLONG s_nPlayerWindowMs = 0;
	static LONG s_nPlayerInWindow = 0;
	bool bLog = nEvent <= 300 || !(nEvent % 25);
	if (!bLog && pszClass && (bVehicle || !strcmp(pszClass, "C_Player")))
	{
		const ULONGLONG nNow = GetTickCount64();
		if (nNow - s_nPlayerWindowMs >= 1000)
		{
			s_nPlayerWindowMs = nNow;
			s_nPlayerInWindow = 0;
		}
		bLog = ++s_nPlayerInWindow <= 20;
	}
	if (!bLog)
		return;
	uint32_t nCmd = 0, nButtons = 0, nSeen = 0;
	S30Usercmd_Recent(&nCmd, &nButtons, &nSeen);
	char szWho[96];
	PredErr_Who(pCtx, pszClass, szWho, sizeof(szWho));
	S30LogFile("[PRED-EVENT] #%ld %s%s block %d cmd %u buttons 0x%X (last 16: 0x%X): %d over tol%s%s\n", nEvent, pszClass,
		szWho, nBlock, nCmd, nButtons, nSeen, nOverTotal, nLen ? " --" : "", szLine);
}

//-----------------------------------------------------------------------------
// S21 pred_diag parity: sdk_pred_diag / sdk_pred_verdict / sdk_pred_diff.
//
// S30's own error check is already observed on every call; these convars layer
// the S21 suite's full-field diff and verdict reports on the same context:
//   sdk_pred_diag     master switch for this suite (0 default)
//   sdk_pred_verdict  one [PRED-VERDICT] line per flagged check naming every
//                     differing field (not only those over tolerance), plus a
//                     windowed check/error rate every 512 checks
//   sdk_pred_diff     0 off, 1 every check, -N only entity N: per-field
//                     [PRED-DIFF] lines for every field that differs at all
//   sdk_pred_diff_file 1 = platform\pred_diff.log (deduplicated), 0 = client log
//   sdk_pred_diff_repeat heartbeat for unchanged diverging fields
//-----------------------------------------------------------------------------
static const int kPredDiagSeen = 8192;
struct PredDiagSeen_t
{
	uint64_t key;
	uint64_t valueHash;
	uint32_t repeats;
};
static PredDiagSeen_t s_predSeen[kPredDiagSeen];
static int s_nPredSeen = 0;
static bool s_bPredFileOpen = false;
static volatile LONG s_nVerdictChecks = 0;
static volatile LONG s_nVerdictErrs = 0;
static volatile LONG s_nVerdictLines = 0;

static int PredDiag_ConVarInt(const char* pszName, int nDefault)
{
	const char* const psz = S30ConCommand_GetString(pszName);
	return psz && psz[0] ? atoi(psz) : nDefault;
}

static bool PredDiag_MasterOn(void)
{
	return PredDiag_ConVarInt("sdk_pred_diag", 0) != 0;
}

static uint64_t PredDiag_Fnv(uint64_t h, const char* psz)
{
	for (const unsigned char* p = reinterpret_cast<const unsigned char*>(psz); p && *p; ++p)
	{
		h ^= *p;
		h *= 1099511628211ull;
	}
	return h;
}

static void PredDiag_WriteLine(const char* pszLine, const bool bToFile)
{
	if (bToFile && s_bPredFileOpen)
	{
		S30LogSink_Write(S30LogSink_t::PRED_DIFF, pszLine);
		return;
	}
	S30LogFile("%s", pszLine);
}

static void PredDiag_OpenFile(void)
{
	if (!s_bPredFileOpen)
		s_bPredFileOpen = S30LogSink_Open(S30LogSink_t::PRED_DIFF, "platform\\pred_diff.log");
	if (s_bPredFileOpen)
		S30Log("[PRED-DIAG] diff output -> platform\\pred_diff.log\n");
}

static bool PredDiag_SeenEmit(const int nEnt, const char* pszClass, const char* pszField, const char* pszValue, const int nRepeat)
{
	const uint64_t key = PredDiag_Fnv(PredDiag_Fnv(PredDiag_Fnv(1469598103934665603ull ^ static_cast<uint32_t>(nEnt), pszClass), pszField), "");
	const uint64_t vh = PredDiag_Fnv(1469598103934665603ull, pszValue);
	PredDiagSeen_t* pSlot = nullptr;
	uint64_t h = key & (kPredDiagSeen - 1);
	for (int i = 0; i < kPredDiagSeen; ++i, h = (h + 1) & (kPredDiagSeen - 1))
	{
		PredDiagSeen_t& e = s_predSeen[h];
		if (e.key == key)
		{
			pSlot = &e;
			break;
		}
		if (!e.key)
		{
			e.key = key;
			e.valueHash = vh;
			e.repeats = 0;
			++s_nPredSeen;
			return true;
		}
	}
	if (!pSlot)
		return true; // table full: keep reporting rather than silence
	if (pSlot->valueHash == vh)
	{
		if (nRepeat <= 0 || (++pSlot->repeats % static_cast<uint32_t>(nRepeat)) != 0)
			return false;
	}
	else
	{
		pSlot->valueHash = vh;
		pSlot->repeats = 0;
	}
	return true;
}

static bool PredDiag_Differs(const uint8_t* pTd, const uint8_t* pA, const uint8_t* pB, const int nBytes)
{
	if (!memcmp(pA, pB, nBytes))
		return false;
	const int nType = *reinterpret_cast<const int*>(pTd + TD_TYPE);
	if (!PredErr_IsFloatType(nType))
		return true;
	const float flTol = PredErr_Tolerance(pTd, nType);
	for (int o = 0; o + 4 <= nBytes; o += 4)
	{
		float x, y;
		memcpy(&x, pA + o, 4);
		memcpy(&y, pB + o, 4);
		if (x != y && !(fabsf(x - y) <= flTol))
			return true;
	}
	return false;
}

// Format one field's values into pszOut; returns true when the field differs
// past its tolerance (the same predicate the native check uses).
static bool PredDiag_FormatField(const uint8_t* pTd, const uint8_t* pA, const uint8_t* pB, const int nBytes, char* pszOut, const size_t nOut)
{
	pszOut[0] = '\0';
	if (!memcmp(pA, pB, nBytes))
		return false;
	const int nType = *reinterpret_cast<const int*>(pTd + TD_TYPE);
	const bool bFloat = PredErr_IsFloatType(nType);
	const int nWorstBytes = nBytes < 4 ? nBytes : 4;
	if (bFloat)
	{
		float flDelta = 0.0f;
		int nWorst = 0;
		for (int o = 0; o + 4 <= nBytes; o += 4)
		{
			float x, y;
			memcpy(&x, pA + o, 4);
			memcpy(&y, pB + o, 4);
			const float d = fabsf(x - y);
			if (d > flDelta || d != d)
			{
				flDelta = d != d ? 1e30f : d;
				nWorst = o;
			}
		}
		float x, y;
		memcpy(&x, pA + nWorst, 4);
		memcpy(&y, pB + nWorst, 4);
		snprintf(pszOut, nOut, "[%d]=%.4f|%.4f(d %.4f, tol %g)", nWorst / 4, x, y, flDelta, PredErr_Tolerance(pTd, nType));
	}
	else
	{
		uint32_t a = 0, b = 0;
		memcpy(&a, pA, nWorstBytes);
		memcpy(&b, pB, nWorstBytes);
		snprintf(pszOut, nOut, "=%X|%X(xor %X)", a, b, a ^ b);
	}
	return PredDiag_Differs(pTd, pA, pB, nBytes);
}

static void PredDiag_OnErrorCheck(uint8_t* pCtx, uint8_t* pMap, const int nBlock, const bool bFlagged)
{
	if (!PredDiag_MasterOn())
		return;
	const char* const pszClass = *reinterpret_cast<const char* const*>(pMap + DMAP_CLASSNAME);
	if (!pszClass)
		return;
	const int nEnt = *reinterpret_cast<const int*>(pCtx + CTX_ENTINDEX);
	const int nDiffMode = PredDiag_ConVarInt("sdk_pred_diff", 0);
	if (nDiffMode != 0 && (nDiffMode > 0 || nEnt == -nDiffMode))
	{
		uint8_t* const pOpt = *reinterpret_cast<uint8_t**>(pMap + DMAP_OPTIMIZED);
		if (!pOpt)
			return;
		uint8_t* const pBlock = pOpt + nBlock * OPT_BLOCK_STRIDE;
		const uint8_t* const pFields = *reinterpret_cast<uint8_t* const*>(pBlock);
		const int nCount = *reinterpret_cast<const int*>(pBlock + OPT_BLOCK_COUNT);
		const uint8_t* const pRec0 = *reinterpret_cast<uint8_t* const*>(pCtx + CTX_RECORD0);
		const uint8_t* const pRec1 = *reinterpret_cast<uint8_t* const*>(pCtx + CTX_RECORD1);
		const int nIdx0 = *reinterpret_cast<const int*>(pCtx + CTX_INDEX0);
		const int nIdx1 = *reinterpret_cast<const int*>(pCtx + CTX_INDEX1);
		if (!pFields || nCount <= 0 || nCount > 8192 || !pRec0 || !pRec1 || nIdx0 < 0 || nIdx0 > 3 || nIdx1 < 0 || nIdx1 > 3)
			return;
		const bool bToFile = PredDiag_ConVarInt("sdk_pred_diff_file", 1) != 0;
		const int nRepeat = PredDiag_ConVarInt("sdk_pred_diff_repeat", 256);
		for (int i = 0; i < nCount; ++i)
		{
			const uint8_t* const pTd = pFields + static_cast<size_t>(i) * TD_STRIDE;
			if (*reinterpret_cast<const int*>(pTd + TD_FLAGS) & FTYPEDESC_SKIP)
				continue;
			if (PredErr_GatedOff(pTd))
				continue;
			const int nType = *reinterpret_cast<const int*>(pTd + TD_TYPE);
			if (nType == 0x21)
				continue;
			const int nBytes = *reinterpret_cast<const int*>(pTd + TD_BYTES);
			if (nBytes <= 0 || nBytes > 4096)
				continue;
			const uint8_t* const pA = pRec0 + *reinterpret_cast<const int*>(pTd + TD_FLAT + 4 * nIdx0);
			const uint8_t* const pB = pRec1 + *reinterpret_cast<const int*>(pTd + TD_FLAT + 4 * nIdx1);
			char szVal[160];
			if (!memcmp(pA, pB, nBytes))
				continue;
			PredDiag_FormatField(pTd, pA, pB, nBytes, szVal, sizeof(szVal));
			const char* const pszName = *reinterpret_cast<const char* const*>(pTd + TD_NAME);
			if (!PredDiag_SeenEmit(nEnt, pszClass, pszName ? pszName : "?", szVal, nRepeat))
				continue;
			char szLine[384];
			snprintf(szLine, sizeof(szLine), "[PRED-DIFF] (%d) %s.%s%s\n", nEnt, pszClass, pszName ? pszName : "?", szVal);
			PredDiag_WriteLine(szLine, bToFile);
		}
	}

	InterlockedIncrement(&s_nVerdictChecks);
	const int nVerdict = PredDiag_ConVarInt("sdk_pred_verdict", 0);
	if (!bFlagged)
	{
		if (nVerdict != 0 && (s_nVerdictChecks % 512) == 0)
		{
			const LONG nErrs = s_nVerdictErrs;
			S30LogFile("[PRED-VERDICT] window: checks=%ld errChecks=%ld (%.1f%%)\n", s_nVerdictChecks, nErrs,
				s_nVerdictChecks ? 100.0 * static_cast<double>(nErrs) / static_cast<double>(s_nVerdictChecks) : 0.0);
		}
		return;
	}
	InterlockedIncrement(&s_nVerdictErrs);
	if (nVerdict == 0 || s_nVerdictLines >= 240)
		return;
	++s_nVerdictLines;
	uint8_t* const pOpt = *reinterpret_cast<uint8_t**>(pMap + DMAP_OPTIMIZED);
	if (!pOpt)
		return;
	uint8_t* const pBlock = pOpt + nBlock * OPT_BLOCK_STRIDE;
	const uint8_t* const pFields = *reinterpret_cast<uint8_t* const*>(pBlock);
	const int nCount = *reinterpret_cast<const int*>(pBlock + OPT_BLOCK_COUNT);
	const uint8_t* const pRec0 = *reinterpret_cast<uint8_t* const*>(pCtx + CTX_RECORD0);
	const uint8_t* const pRec1 = *reinterpret_cast<uint8_t* const*>(pCtx + CTX_RECORD1);
	const int nIdx0 = *reinterpret_cast<const int*>(pCtx + CTX_INDEX0);
	const int nIdx1 = *reinterpret_cast<const int*>(pCtx + CTX_INDEX1);
	if (!pFields || nCount <= 0 || nCount > 8192 || !pRec0 || !pRec1 || nIdx0 < 0 || nIdx0 > 3 || nIdx1 < 0 || nIdx1 > 3)
		return;
	uint32_t nCmd = 0, nButtons = 0, nSeen = 0;
	S30Usercmd_Recent(&nCmd, &nButtons, &nSeen);
	char szFields[1024] = {};
	int nLen = 0, nDiff = 0, nListed = 0;
	const char* pszFirst = "?";
	for (int i = 0; i < nCount; ++i)
	{
		const uint8_t* const pTd = pFields + static_cast<size_t>(i) * TD_STRIDE;
		if (*reinterpret_cast<const int*>(pTd + TD_FLAGS) & FTYPEDESC_SKIP)
			continue;
		if (PredErr_GatedOff(pTd))
			continue;
		const int nType = *reinterpret_cast<const int*>(pTd + TD_TYPE);
		if (nType == 0x21)
			continue;
		const int nBytes = *reinterpret_cast<const int*>(pTd + TD_BYTES);
		if (nBytes <= 0 || nBytes > 4096)
			continue;
		const uint8_t* const pA = pRec0 + *reinterpret_cast<const int*>(pTd + TD_FLAT + 4 * nIdx0);
		const uint8_t* const pB = pRec1 + *reinterpret_cast<const int*>(pTd + TD_FLAT + 4 * nIdx1);
		char szVal[160];
		if (!PredDiag_FormatField(pTd, pA, pB, nBytes, szVal, sizeof(szVal)))
			continue;
		++nDiff;
		const char* pszName = *reinterpret_cast<const char* const*>(pTd + TD_NAME);
		if (!pszName)
			pszName = "?";
		if (nListed == 0)
			pszFirst = pszName;
		if (nListed < 8 && nLen < static_cast<int>(sizeof(szFields)) - 200)
		{
			const int w = snprintf(szFields + nLen, sizeof(szFields) - nLen, "%s%s%s", nListed ? " " : "", pszName, szVal);
			if (w > 0)
				nLen += w < static_cast<int>(sizeof(szFields)) - nLen ? w : static_cast<int>(sizeof(szFields)) - nLen - 1;
			++nListed;
		}
	}
	S30LogFile("[PRED-VERDICT] ERR #%ld ent=%d %s block=%d cmd=%u buttons=0x%X nDiff=%d first='%s' fields{%s}\n",
		s_nVerdictLines, nEnt, pszClass, nBlock, nCmd, nButtons, nDiff, pszFirst, szFields);
}

//-----------------------------------------------------------------------------
// [LUNGE-CONTACT]: player and last lunge target after each command as first predicted,
// while the two are close. The dedi logs the same command under the same tag.
//-----------------------------------------------------------------------------
static const int PL_OFF_GROUND_ENT = 0x320;
static const int PL_OFF_LUNGE_TARGET = 0x427C;
static const int PL_OFF_PUSH_AWAY = 0x490C;
static const int ENT_OFF_ABS_ORIGIN = 364;
static const int ENT_OFF_LOCAL_ORIGIN = 376;
static const int ENT_OFF_MINS = 968; // maxs follow
static const LONG CONTACT_LINES_MAX = 6000;
static const float CONTACT_RANGE = 100.0f;

// Same fields, same order as the dedi's line.
static void MoveBits_OnCommandPredicted(const uint8_t* const p, const uint8_t* const pCmd, const uint32_t nCmd)
{
	static LONG s_nLines = 0;
	if (s_nLines >= 30000 || !PredDiag_ConVarInt("sdk_move_bits", 0))
		return;
	++s_nLines;

	const uint32_t* const pIn = reinterpret_cast<const uint32_t*>(pCmd + 0xC);     // view angles
	const uint32_t* const pMove = reinterpret_cast<const uint32_t*>(pCmd + 0x20);  // forward, side
	const uint32_t* const pOrg = reinterpret_cast<const uint32_t*>(p + ENT_OFF_LOCAL_ORIGIN);
	const uint32_t* const pVel = reinterpret_cast<const uint32_t*>(p + 0x160);     // m_vecAbsVelocity
	const uint32_t* const pFwd = reinterpret_cast<const uint32_t*>(p + 11252);     // m_traversalForwardDir
	const uint32_t* const pRef = reinterpret_cast<const uint32_t*>(p + 11264);     // m_traversalRefPos
	const uint32_t* const pBlend = reinterpret_cast<const uint32_t*>(p + 11296);   // m_traversalBlendOutStartOffset
	S30LogFile("[MOVE-BITS] cmd=%u btn=%08X ang=%08X %08X mv=%08X %08X org=%08X %08X %08X vel=%08X %08X %08X "
		"gnd=%08X scale=%08X trav=%d fwd=%08X %08X %08X ref=%08X %08X %08X prog=%08X blend=%08X %08X %08X\n",
		nCmd, *reinterpret_cast<const uint32_t*>(pCmd + 0x34), pIn[0], pIn[1], pMove[0], pMove[1],
		pOrg[0], pOrg[1], pOrg[2], pVel[0], pVel[1], pVel[2],
		*reinterpret_cast<const uint32_t*>(p + PL_OFF_GROUND_ENT), *reinterpret_cast<const uint32_t*>(p + 13244), *reinterpret_cast<const int*>(p + 11204),
		pFwd[0], pFwd[1], pFwd[2], pRef[0], pRef[1], pRef[2], *reinterpret_cast<const uint32_t*>(p + 11276), pBlend[0], pBlend[1], pBlend[2]);
}

void S30PredErr_OnCommandPredicted(const uint8_t* pPlayer, const uint8_t* pCmd)
{
	const uint32_t nCmd = *reinterpret_cast<const uint32_t*>(pCmd);
	static uint32_t s_hTarget = 0xFFFFFFFFu;
	static uint32_t s_nLastCmd = 0;
	static LONG s_nLines = 0;
	if (nCmd + 1024u < s_nLastCmd)
		s_nLastCmd = 0;
	if (nCmd <= s_nLastCmd)
		return;
	s_nLastCmd = nCmd;
	MoveBits_OnCommandPredicted(pPlayer, pCmd, nCmd);

	const uint32_t hLunge = *reinterpret_cast<const uint32_t*>(pPlayer + PL_OFF_LUNGE_TARGET);
	if (hLunge != 0xFFFFFFFFu)
		s_hTarget = hLunge;
	const uint8_t* const pTarget = S30Entity_FromHandle(s_hTarget);
	if (!pTarget || s_nLines >= CONTACT_LINES_MAX)
		return;

	const float* const pOrg = reinterpret_cast<const float*>(pPlayer + ENT_OFF_LOCAL_ORIGIN);
	const float* const pAbs = reinterpret_cast<const float*>(pTarget + ENT_OFF_ABS_ORIGIN);
	if (fabsf(pAbs[0] - pOrg[0]) > CONTACT_RANGE || fabsf(pAbs[1] - pOrg[1]) > CONTACT_RANGE)
		return;
	++s_nLines;

	const float* const pLocal = reinterpret_cast<const float*>(pTarget + ENT_OFF_LOCAL_ORIGIN);
	const float* const pMins = reinterpret_cast<const float*>(pTarget + ENT_OFF_MINS);
	const float* const pPush = reinterpret_cast<const float*>(pPlayer + PL_OFF_PUSH_AWAY);
	S30LogFile("[LUNGE-CONTACT] cmd=%u org=(%.4f %.4f %.4f) ground=%08X push=(%.2f %.2f) target=%u at=(%.4f %.4f %.4f) "
		"local=(%.4f %.4f %.4f) hull=(%.3f %.3f %.3f)(%.3f %.3f %.3f) lunging=%d\n",
		nCmd, pOrg[0], pOrg[1], pOrg[2], *reinterpret_cast<const uint32_t*>(pPlayer + PL_OFF_GROUND_ENT), pPush[0], pPush[1],
		s_hTarget & 0xFFFF, pAbs[0], pAbs[1], pAbs[2], pLocal[0], pLocal[1], pLocal[2],
		pMins[0], pMins[1], pMins[2], pMins[3], pMins[4], pMins[5], hLunge != 0xFFFFFFFFu ? 1 : 0);
}

static uint64_t h_ErrorCheck(uint8_t* pCtx, uint8_t* pMap, int nBlock)
{
	const int nBefore = pCtx ? *reinterpret_cast<const int*>(pCtx + CTX_ERRORS) : 0;
	if (pCtx && pMap)
	{
		// Not diagnostic: the client-owned bits the dedi never sets (bridge_predtol).
		__try
		{
			S30PredTol_BeforeErrorCheck(pCtx, pMap, nBlock);
		}
		__except (EXCEPTION_EXECUTE_HANDLER)
		{
		}
	}
	const uint64_t nResult = v_ErrorCheck(pCtx, pMap, nBlock);
	const bool bFlagged = pCtx && !nBefore && *reinterpret_cast<const int*>(pCtx + CTX_ERRORS);
	if (pCtx && pMap)
	{
		// S21 pred_diag parity (sdk_pred_diag / sdk_pred_verdict / sdk_pred_diff).
		__try
		{
			PredDiag_OnErrorCheck(pCtx, pMap, nBlock, bFlagged);
		}
		__except (EXCEPTION_EXECUTE_HANDLER)
		{
			static volatile LONG s_nDiagFaults = 0;
			if (InterlockedIncrement(&s_nDiagFaults) <= 3)
				S30Log("[PRED-DIAG] walk faulted (0x%08lX)\n", GetExceptionCode());
		}
	}
	if (!s_bEnabled || !pCtx || !pMap)
		return nResult;
	InterlockedIncrement(&s_nChecks);
	if (bFlagged)
	{
		InterlockedIncrement(&s_nErrorChecks);
		__try
		{
			PredErr_Name(pCtx, pMap, nBlock);
		}
		__except (EXCEPTION_EXECUTE_HANDLER)
		{
		}
	}
	__try
	{
		PredErr_Walk(pCtx, pMap, nBlock, bFlagged);
	}
	__except (EXCEPTION_EXECUTE_HANDLER)
	{
		if (s_bWalkHoldsLock)
		{
			s_bWalkHoldsLock = false;
			ReleaseSRWLockExclusive(&s_lock);
		}
		static volatile LONG s_nFaults = 0;
		if (InterlockedIncrement(&s_nFaults) <= 3)
			S30Log("[PRED-EVENT] field walk faulted (0x%08lX)\n", GetExceptionCode());
	}
	const ULONGLONG nNow = GetTickCount64();
	if (nNow >= s_nNextReportMs)
	{
		const bool bFirst = !s_nNextReportMs;
		s_nNextReportMs = nNow + 5000;
		if (!bFirst && s_nErrorChecks)
			PredErr_Report();
	}
	return nResult;
}

//-----------------------------------------------------------------------------
// [VEH-STEP]: the hover vehicle's body step as the client first predicts each command:
// state before, state after and the contacts the step solved. The dedi logs the same
// command as [HOVER-STEP].
//-----------------------------------------------------------------------------
static const uintptr_t kRvaHoverMove = 0xBB3320;
static const uintptr_t kRvaHoverBodyStep = 0xBB1BD0;
static const uintptr_t kRvaBodyContacts = 0xC97710;
static const int VEH_OFF_ORIGIN = 376;
static const int VEH_OFF_ANGLES = 388;
static const int VEH_OFF_VELOCITY = 7504;
static const int VEH_OFF_YAW_RATE = 7952;
static const int CONTACT_STRIDE = 48; // depth, normal, position, pad, other geom (null for the world)
static const int CONTACT_OFF_OTHER = 32;
static const int STEP_MAX_CONTACTS = 12;

typedef uint64_t (*HoverMove_t)(uint8_t* pVehicle, void* pHandle, const uint8_t* pCmd);
typedef void* (*HoverBodyStep_t)(uint8_t* pVehicle, void* pFilter, const float* pStartAngles, const float* pForward, float flDt);
typedef int64_t (*BodyContacts_t)(void* pGeom, uint8_t* pOut);
static HoverMove_t v_HoverMove = nullptr;
static HoverBodyStep_t v_HoverBodyStep = nullptr;
static BodyContacts_t v_BodyContacts = nullptr;

// [VEH-STAGE]: the velocity after each stage ahead of the body step, every command as
// first predicted. The dedi logs the same command as [HOVER-STAGE].
static const uintptr_t kRvaHoverProbes = 0xBB0640;
static const uintptr_t kRvaHoverSteer = 0xBAE330;
static const int VEH_OFF_GROUND_ENT = 7516;
static const int VEH_OFF_GROUND_NORMAL = 7520;
static const int VEH_OFF_GROUND_DIST = 7532;

typedef void (*HoverProbes_t)(uint8_t* pVehicle, void* pBasis, float flDt, float* pVel);
typedef float* (*HoverSteer_t)(float* pOut, uint8_t* pVehicle, float flFwd, float flSide, void* pCmd, float* pBasis,
	float flRate, float* pVel, float flUnused, float flGroundDist, float* pGroundNormal, float flDt);
static HoverProbes_t v_HoverProbes = nullptr;
static HoverSteer_t v_HoverSteer = nullptr;

struct VehStage_t
{
	float in[3];
	int groundEnt;
	float groundNormal[3];
	float groundDist;
	float probe[3];
	float fwd;
	float side;
	float steerGroundDist;
	float steerNormalZ;
	float steerIn[3];
	float steerOut[3];
	float basis[6];
	float angles[3];
	float tilt[3];
	bool bProbe;
	bool bSteer;
};
static thread_local VehStage_t s_stage;

static thread_local int s_nStepCmd = 0;
static thread_local bool s_bInStep = false;
static thread_local int s_nStepContacts = 0;
static thread_local float s_stepContacts[STEP_MAX_CONTACTS][7];
static thread_local bool s_stepContactEntity[STEP_MAX_CONTACTS];
static int s_nStepLastCmd = 0;

static uint64_t h_HoverMove(uint8_t* pVehicle, void* pHandle, const uint8_t* pCmd)
{
	s_nStepCmd = pCmd ? *reinterpret_cast<const int*>(pCmd) : 0;
	memset(&s_stage, 0, sizeof(s_stage));
	if (pVehicle)
	{
		memcpy(s_stage.in, pVehicle + VEH_OFF_VELOCITY, 12);
		memcpy(s_stage.angles, pVehicle + VEH_OFF_ANGLES, 12);
		s_stage.groundEnt = *reinterpret_cast<const int*>(pVehicle + VEH_OFF_GROUND_ENT);
		memcpy(s_stage.groundNormal, pVehicle + VEH_OFF_GROUND_NORMAL, 12);
		s_stage.groundDist = *reinterpret_cast<const float*>(pVehicle + VEH_OFF_GROUND_DIST);
	}
	const uint64_t nResult = v_HoverMove(pVehicle, pHandle, pCmd);
	s_nStepCmd = 0;
	return nResult;
}

static void h_HoverProbes(uint8_t* pVehicle, void* pBasis, float flDt, float* pVel)
{
	v_HoverProbes(pVehicle, pBasis, flDt, pVel);
	if (s_nStepCmd && pVel)
	{
		memcpy(s_stage.probe, pVel, 12);
		s_stage.bProbe = true;
	}
}

static float* h_HoverSteer(float* pOut, uint8_t* pVehicle, float flFwd, float flSide, void* pCmd, float* pBasis,
	float flRate, float* pVel, float flUnused, float flGroundDist, float* pGroundNormal, float flDt)
{
	const bool bLog = s_nStepCmd != 0 && pVel && pGroundNormal;
	if (bLog)
	{
		s_stage.fwd = flFwd;
		s_stage.side = flSide;
		s_stage.steerGroundDist = flGroundDist;
		s_stage.steerNormalZ = pGroundNormal[2];
		memcpy(s_stage.steerIn, pVel, 12);
		if (pBasis)
		{
			s_stage.basis[0] = pBasis[0];
			s_stage.basis[1] = pBasis[4];
			s_stage.basis[2] = pBasis[8];
			s_stage.basis[3] = pBasis[1];
			s_stage.basis[4] = pBasis[5];
			s_stage.basis[5] = pBasis[9];
		}
		memcpy(s_stage.tilt, pVehicle + 7552, 12);
	}
	float* const pResult = v_HoverSteer(pOut, pVehicle, flFwd, flSide, pCmd, pBasis, flRate, pVel, flUnused, flGroundDist, pGroundNormal, flDt);
	if (bLog && pResult)
	{
		memcpy(s_stage.steerOut, pResult, 12);
		s_stage.bSteer = true;
	}
	return pResult;
}

static int64_t h_BodyContacts(void* pGeom, uint8_t* pOut)
{
	const int64_t nCount = v_BodyContacts(pGeom, pOut);
	if (s_bInStep && pOut && nCount > 0)
	{
		for (int i = 0; i < nCount && s_nStepContacts < STEP_MAX_CONTACTS; ++i, ++s_nStepContacts)
		{
			const uint8_t* const pContact = pOut + i * CONTACT_STRIDE;
			memcpy(s_stepContacts[s_nStepContacts], pContact, sizeof(s_stepContacts[0]));
			s_stepContactEntity[s_nStepContacts] = *reinterpret_cast<const void* const*>(pContact + CONTACT_OFF_OTHER) != nullptr;
		}
	}
	return nCount;
}

static void* h_HoverBodyStep(uint8_t* pVehicle, void* pFilter, const float* pStartAngles, const float* pForward, float flDt)
{
	const int nCmd = s_nStepCmd;
	const bool bFirst = nCmd > s_nStepLastCmd;
	float pre[10] = {};
	if (bFirst && pVehicle && pStartAngles)
	{
		memcpy(pre, pVehicle + VEH_OFF_ORIGIN, 12);
		memcpy(pre + 3, pStartAngles, 12);
		memcpy(pre + 6, pVehicle + VEH_OFF_VELOCITY, 12);
		pre[9] = *reinterpret_cast<const float*>(pVehicle + VEH_OFF_YAW_RATE);
	}
	s_nStepContacts = 0;
	s_bInStep = bFirst;
	void* const pResult = v_HoverBodyStep(pVehicle, pFilter, pStartAngles, pForward, flDt);
	s_bInStep = false;
	if (!bFirst || !pVehicle)
		return pResult;
	s_nStepLastCmd = nCmd;
	{
		const VehStage_t& st = s_stage;
		S30LogFile("[VEH-STAGE] %d dt %.5f in %.3f %.3f %.3f ge %d gn %.3f %.3f %.3f gd %.3f probe %d %.3f %.3f %.3f"
			" steer %d f %.3f s %.3f gd %.3f nz %.3f in %.3f %.3f %.3f out %.3f %.3f %.3f pre %.3f %.3f %.3f"
			" bf %.4f %.4f %.4f bl %.4f %.4f %.4f ang %.3f %.3f %.3f tilt %.3f %.3f fx %d la %.1f %.1f %.1f\n",
			nCmd, flDt, st.in[0], st.in[1], st.in[2], st.groundEnt == -1 ? 0 : 1, st.groundNormal[0], st.groundNormal[1], st.groundNormal[2],
			st.groundDist, st.bProbe ? 1 : 0, st.probe[0], st.probe[1], st.probe[2],
			st.bSteer ? 1 : 0, st.fwd, st.side, st.steerGroundDist, st.steerNormalZ, st.steerIn[0], st.steerIn[1], st.steerIn[2],
			st.steerOut[0], st.steerOut[1], st.steerOut[2], pre[6], pre[7], pre[8],
			st.basis[0], st.basis[1], st.basis[2], st.basis[3], st.basis[4], st.basis[5], st.angles[0], st.angles[1], st.angles[2],
			st.tilt[0], st.tilt[2], pVehicle[7456],
			*reinterpret_cast<const float*>(pVehicle + 7960), *reinterpret_cast<const float*>(pVehicle + 7964),
			*reinterpret_cast<const float*>(pVehicle + 7968));
	}
	const int nContacts = s_nStepContacts;
	if (!nContacts && (nCmd & 7))
		return pResult;

	float post[10];
	memcpy(post, pVehicle + VEH_OFF_ORIGIN, 12);
	memcpy(post + 3, pVehicle + VEH_OFF_ANGLES, 12);
	memcpy(post + 6, pVehicle + VEH_OFF_VELOCITY, 12);
	post[9] = *reinterpret_cast<const float*>(pVehicle + VEH_OFF_YAW_RATE);
	char szContacts[720];
	int nLen = 0;
	szContacts[0] = '\0';
	for (int i = 0; i < nContacts && i < 8; ++i)
	{
		const float* const c = s_stepContacts[i];
		const int w = snprintf(szContacts + nLen, sizeof(szContacts) - nLen, " [%sd %.2f n %.3f %.3f %.3f p %.1f %.1f %.1f]",
			s_stepContactEntity[i] ? "e " : "", c[0], c[1], c[2], c[3], c[4], c[5], c[6]);
		if (w > 0)
			nLen += w < static_cast<int>(sizeof(szContacts)) - nLen ? w : static_cast<int>(sizeof(szContacts)) - nLen - 1;
	}
	S30LogFile("[VEH-STEP] %d dt %.4f pre org %.2f %.2f %.2f ang %.2f %.2f %.2f vel %.1f %.1f %.1f yaw %.1f"
		" post org %.2f %.2f %.2f ang %.2f %.2f %.2f vel %.1f %.1f %.1f yaw %.1f contacts %d%s\n",
		nCmd, flDt, pre[0], pre[1], pre[2], pre[3], pre[4], pre[5], pre[6], pre[7], pre[8], pre[9],
		post[0], post[1], post[2], post[3], post[4], post[5], post[6], post[7], post[8], post[9], nContacts, szContacts);
	return pResult;
}

static void VehStep_Install(void)
{
	uint8_t* const pBase = reinterpret_cast<uint8_t*>(S30Image_Base());
	static const uint8_t kMove[] = { 0x40, 0x55, 0x53, 0x56, 0x57, 0x41, 0x54, 0x48, 0x8D, 0xAC, 0x24 };
	static const uint8_t kStep[] = { 0x48, 0x8B, 0xC4, 0x57, 0x41, 0x56, 0x41, 0x57, 0x48, 0x81, 0xEC };
	static const uint8_t kContacts[] = { 0x48, 0x89, 0x5C, 0x24, 0x08, 0x48, 0x89, 0x74, 0x24, 0x10, 0x48, 0x89, 0x7C, 0x24, 0x18, 0x55 };
	static const uint8_t kProbes[] = { 0x40, 0x55, 0x56, 0x41, 0x56, 0x41, 0x57, 0x48, 0x8D, 0xAC, 0x24, 0x98, 0xFC, 0xFF, 0xFF };
	static const uint8_t kSteer[] = { 0x48, 0x8B, 0xC4, 0xF3, 0x0F, 0x11, 0x50, 0x18, 0x55, 0x53, 0x56, 0x57, 0x41, 0x54, 0x41, 0x56 };
	if (!pBase || memcmp(pBase + kRvaHoverMove, kMove, sizeof(kMove)) || memcmp(pBase + kRvaHoverBodyStep, kStep, sizeof(kStep))
		|| memcmp(pBase + kRvaBodyContacts, kContacts, sizeof(kContacts))
		|| memcmp(pBase + kRvaHoverProbes, kProbes, sizeof(kProbes)) || memcmp(pBase + kRvaHoverSteer, kSteer, sizeof(kSteer)))
	{
		S30Log("[VEH-STEP] hover move not at the expected addresses -- no body step trace\n");
		return;
	}
	v_HoverMove = reinterpret_cast<HoverMove_t>(pBase + kRvaHoverMove);
	v_HoverBodyStep = reinterpret_cast<HoverBodyStep_t>(pBase + kRvaHoverBodyStep);
	v_BodyContacts = reinterpret_cast<BodyContacts_t>(pBase + kRvaBodyContacts);
	v_HoverProbes = reinterpret_cast<HoverProbes_t>(pBase + kRvaHoverProbes);
	v_HoverSteer = reinterpret_cast<HoverSteer_t>(pBase + kRvaHoverSteer);
	DetourTransactionBegin();
	DetourUpdateThread(GetCurrentThread());
	DetourAttach(&reinterpret_cast<PVOID&>(v_HoverMove), h_HoverMove);
	DetourAttach(&reinterpret_cast<PVOID&>(v_HoverBodyStep), h_HoverBodyStep);
	DetourAttach(&reinterpret_cast<PVOID&>(v_BodyContacts), h_BodyContacts);
	DetourAttach(&reinterpret_cast<PVOID&>(v_HoverProbes), h_HoverProbes);
	DetourAttach(&reinterpret_cast<PVOID&>(v_HoverSteer), h_HoverSteer);
	const LONG nError = DetourTransactionCommit();
	S30Log("[VEH-STEP] body step trace %s\n", nError == NO_ERROR ? "hooked" : "FAILED");
}

bool S30PredErr_Install(void)
{
	VehStep_Install();
	int nMatches = 0;
	v_ErrorCheck = reinterpret_cast<ErrorCheck_t>(S30Pattern_FindUnique(s_pszPatternErrorCheck, &nMatches));
	if (!v_ErrorCheck)
	{
		S30Log("[PREDERR] error check unresolved (%d matches) -- no prediction error report\n", nMatches);
		return false;
	}
	const uintptr_t nRva = S30Pattern_Rva(reinterpret_cast<void*>(v_ErrorCheck));
	const uint8_t* const fn = reinterpret_cast<const uint8_t*>(v_ErrorCheck);
	if (fn[0x0D] == 0x4C && fn[0x0E] == 0x8D && fn[0x0F] == 0x1D)
		s_pEntityList = fn + 0x14 + *reinterpret_cast<const int32_t*>(fn + 0x10);
	if (fn[0x18] == 0x8B && fn[0x19] == 0x05)
		s_pLocalHandle = reinterpret_cast<const uint32_t*>(fn + 0x1E + *reinterpret_cast<const int32_t*>(fn + 0x1A));
	if (s_pEntityList && S30Pattern_Rva(const_cast<uint8_t*>(s_pEntityList)) != kEntityTable)
	{
		S30Log("[PREDERR] WARNING: entity list RVA 0x%llX != 0x%llX, field gates off\n",
			static_cast<unsigned long long>(S30Pattern_Rva(const_cast<uint8_t*>(s_pEntityList))), static_cast<unsigned long long>(kEntityTable));
		s_pLocalHandle = nullptr;
		s_pEntityList = nullptr;
	}
	if (s_pLocalHandle && s_pEntityList)
	{
		S30Log("[PREDERR] field gates: local handle 0x%llX, entity list 0x%llX\n",
			static_cast<unsigned long long>(S30Pattern_Rva(const_cast<uint32_t*>(s_pLocalHandle))),
			static_cast<unsigned long long>(S30Pattern_Rva(const_cast<uint8_t*>(s_pEntityList))));
	}
	else
	{
		S30Log("[PREDERR] field gates unresolved -- gated fields are reported\n");
	}
	DetourTransactionBegin();
	DetourUpdateThread(GetCurrentThread());
	DetourAttach(&reinterpret_cast<PVOID&>(v_ErrorCheck), h_ErrorCheck);
	const LONG nError = DetourTransactionCommit();
	S30Log("[PREDERR] error check 0x%llX %s\n", static_cast<unsigned long long>(nRva), nError == NO_ERROR ? "hooked" : "FAILED");
	return nError == NO_ERROR;
}

void S30PredErr_RegisterConVars(void)
{
	// Registered in the engine-ready pass; g_pCVar is still null during early init.
	const int nDiagFlags = S30_FCVAR_RELEASE | S30_FCVAR_CLIENTDLL;
	int nDiagVars = 0;
	S30ConCommand_RegisterConVar("sdk_move_bits", "0", "Log every predicted command's movement state as [MOVE-BITS]. The server has the same ConVar.");
	nDiagVars += S30ConCommand_RegisterConVarEx("sdk_pred_diag", "0",
		"Master enable for the S30 prediction diagnostics (sdk_pred_verdict / sdk_pred_diff). 0=off.", nDiagFlags, false, 0.f, false, 0.f) ? 1 : 0;
	nDiagVars += S30ConCommand_RegisterConVarEx("sdk_pred_verdict", "0",
		"Log [PRED-VERDICT]: every differing field on each flagged error check + a windowed check/error rate. 1=on.", nDiagFlags, false, 0.f, false, 0.f) ? 1 : 0;
	nDiagVars += S30ConCommand_RegisterConVarEx("sdk_pred_diff", "0",
		"Spew per-field [PRED-DIFF] lines for all differing predicted fields: 0=off, 1=all entities, -N=entity N only.", nDiagFlags, false, 0.f, false, 0.f) ? 1 : 0;
	nDiagVars += S30ConCommand_RegisterConVarEx("sdk_pred_diff_file", "1",
		"Route [PRED-DIFF] to platform\\pred_diff.log (deduplicated); 0=client log.", nDiagFlags, false, 0.f, false, 0.f) ? 1 : 0;
	nDiagVars += S30ConCommand_RegisterConVarEx("sdk_pred_diff_repeat", "256",
		"Re-log an unchanged still-differing field once per N checks.", nDiagFlags, false, 0.f, false, 0.f) ? 1 : 0;
	S30Log("[PRED-DIAG] registered %d of 5 convars (sdk_pred_diag / sdk_pred_verdict / sdk_pred_diff / _file / _repeat)\n", nDiagVars);
	int nDiagFlags2 = S30ConCommand_GetFlags("sdk_pred_diag");
	S30Log("[PRED-DIAG] sdk_pred_diag flags 0x%X, value '%s'\n", nDiagFlags2,
		S30ConCommand_GetString("sdk_pred_diag") ? S30ConCommand_GetString("sdk_pred_diag") : "(missing)");
	PredDiag_OpenFile();
}

static void Cmd_PredErr(int nArgs, const char* const* ppszArgs)
{
	if (nArgs >= 2 && !strcmp(ppszArgs[1], "reset"))
	{
		AcquireSRWLockExclusive(&s_lock);
		s_nFields = 0;
		s_nChecks = s_nErrorChecks = s_nUnnamed = s_nEvents = 0;
		memset(s_hist, 0, sizeof(s_hist));
		s_nHist = 0;
		ReleaseSRWLockExclusive(&s_lock);
	}
	else if (nArgs >= 2 && !strcmp(ppszArgs[1], "hist"))
	{
		AcquireSRWLockExclusive(&s_lock);
		S30LogFile("[PRED-HIST] %ld checks, %ld events; |delta| per field (fields that differed at all):\n", s_nChecks, s_nEvents);
		PredHist_Report(kHistSlots);
		ReleaseSRWLockExclusive(&s_lock);
		return;
	}
	else if (nArgs >= 2)
		InterlockedExchange(&s_bEnabled, atoi(ppszArgs[1]) != 0);
	PredErr_Report();
}

void S30PredErr_RegisterCommands(void)
{
	S30Commands_Register("sdk_prederr", "sdk_prederr [0|1|reset|hist] -- which predicted fields fail the error check; hist dumps every field's delta histogram", Cmd_PredErr);
}
