//=============================================================================//
//
// Purpose: sv_entity_census -- edict usage and the classes holding the slots.
//
//=============================================================================//
#include "core/stdafx.h"
#include "tier0/dbg.h"
#include "tier1/cvar.h"
#include "public/const.h"
#include "public/edict.h"
#include "game/server/baseentity.h"
#include "game/shared/sdk_entity_state.h"
#include "engine/server/server_bench.h"
#include "entity_census.h"

#include <algorithm>
#include <cstring>
#include <vector>

// Entity pointer per edict in the edict table.
static constexpr int CENSUS_EDICT_ENT_PTR_BASE = 0x7808;
static constexpr int CENSUS_MAX_CLASSES = 512;
static constexpr ptrdiff_t CENSUS_OFF_NEXTTHINK_TICK = 196; // -1 = no think scheduled
// important_on_ent_sound: sound id, lifetime (removal is scheduled only when > 0), owner handle.
static constexpr ptrdiff_t CENSUS_SOUND_OFF_ID    = 0xB10;
static constexpr ptrdiff_t CENSUS_SOUND_OFF_LIFE  = 0xB1C;
static constexpr ptrdiff_t CENSUS_SOUND_OFF_OWNER = 0xB30;

class CCensusClassnameAccess : public CBaseEntity
{
public:
	using CBaseEntity::m_iClassname;
};

struct CensusClass_s
{
	const char* m_pszName;
	int         m_nCount;
};

void EntityCensus_LogClasses(const int nTop)
{
	if (!gpGlobals || !gpGlobals->m_pEdicts)
	{
		Warning(eDLL_T::SERVER, "[ENT-CENSUS] no edict table\n");
		return;
	}

	static CensusClass_s s_classes[CENSUS_MAX_CLASSES];
	int nClasses = 0;
	int nUsed = 0;
	int nHighest = -1;
	for (int idx = 0; idx < MAX_EDICTS; ++idx)
	{
		const uintptr_t ent = static_cast<uintptr_t>(gpGlobals->m_pEdicts[idx + CENSUS_EDICT_ENT_PTR_BASE]);
		if (!ent)
			continue;
		++nUsed;
		nHighest = idx;

		const CCensusClassnameAccess* const pAccess = reinterpret_cast<const CCensusClassnameAccess*>(ent);
		const char* pszClass = STRING(pAccess->m_iClassname);
		if (!pszClass)
			pszClass = "(null)";

		int c = 0;
		while (c < nClasses && strcmp(s_classes[c].m_pszName, pszClass) != 0)
			++c;
		if (c == nClasses)
		{
			if (nClasses == CENSUS_MAX_CLASSES)
				continue;
			s_classes[nClasses++] = { pszClass, 0 };
		}
		++s_classes[c].m_nCount;
	}

	std::sort(s_classes, s_classes + nClasses,
		[](const CensusClass_s& a, const CensusClass_s& b) { return a.m_nCount > b.m_nCount; });

	char szTop[1536];
	int nLen = 0;
	szTop[0] = '\0';
	for (int c = 0; c < Min(nTop, nClasses) && nLen < static_cast<int>(sizeof(szTop)) - 64; ++c)
		nLen += V_snprintf(szTop + nLen, sizeof(szTop) - nLen, "%s%s %d", c ? ", " : "", s_classes[c].m_pszName,
			s_classes[c].m_nCount);

	Msg(eDLL_T::SERVER, "[ENT-CENSUS] tick %d: %d of %d edicts used, highest %d, %d classes | %s\n",
		gpGlobals->tickCount, nUsed, MAX_EDICTS, nHighest, nClasses, szTop);
}

static void CC_EntityCensus_f(const CCommand& args)
{
	EntityCensus_LogClasses(args.ArgC() > 1 ? Max(1, atoi(args.Arg(1))) : 20);

	if (args.ArgC() < 3 || !gpGlobals || !gpGlobals->m_pEdicts)
		return;

	// Think state of one class: never scheduled, overdue, or still pending. For
	// important_on_ent_sound the stuck ones are broken down by owner and sound.
	const char* const pszWant = args.Arg(2);
	const bool bSound = strcmp(pszWant, "important_on_ent_sound") == 0;
	int nNoThink = 0, nOverdue = 0, nPending = 0, nOldestOverdue = 0;
	static CensusClass_s s_owners[64];
	static CensusClass_s s_sounds[64];
	static char s_soundNames[64][32];
	int nOwners = 0, nSounds = 0;
	for (int idx = 0; idx < MAX_EDICTS; ++idx)
	{
		const uintptr_t ent = static_cast<uintptr_t>(gpGlobals->m_pEdicts[idx + CENSUS_EDICT_ENT_PTR_BASE]);
		if (!ent)
			continue;
		const char* const pszClass = STRING(reinterpret_cast<const CCensusClassnameAccess*>(ent)->m_iClassname);
		if (!pszClass || strcmp(pszClass, pszWant) != 0)
			continue;
		const int nNextThink = *reinterpret_cast<const int*>(ent + CENSUS_OFF_NEXTTHINK_TICK);
		if (nNextThink > gpGlobals->tickCount)
		{
			++nPending;
			continue;
		}
		if (nNextThink < 0)
			++nNoThink;
		else
		{
			++nOverdue;
			nOldestOverdue = Max(nOldestOverdue, gpGlobals->tickCount - nNextThink);
		}
		if (!bSound)
			continue;

		const void* const pOwner = SDKEntityState_Resolve(
			SDKEntityHandle(*reinterpret_cast<const uint32_t*>(ent + CENSUS_SOUND_OFF_OWNER)), ESide::Server);
		const char* pszOwner = pOwner ? STRING(reinterpret_cast<const CCensusClassnameAccess*>(pOwner)->m_iClassname) : "(gone)";
		if (!pszOwner)
			pszOwner = "(null)";
		int o = 0;
		while (o < nOwners && strcmp(s_owners[o].m_pszName, pszOwner) != 0)
			++o;
		if (o == nOwners && nOwners < 64)
			s_owners[nOwners++] = { pszOwner, 0 };
		if (o < nOwners)
			++s_owners[o].m_nCount;

		char szSound[32];
		V_snprintf(szSound, sizeof(szSound), "%08x/%.1f", *reinterpret_cast<const uint32_t*>(ent + CENSUS_SOUND_OFF_ID),
			*reinterpret_cast<const float*>(ent + CENSUS_SOUND_OFF_LIFE));
		int k = 0;
		while (k < nSounds && strcmp(s_soundNames[k], szSound) != 0)
			++k;
		if (k == nSounds && nSounds < 64)
		{
			V_strncpy(s_soundNames[nSounds], szSound, sizeof(s_soundNames[0]));
			s_sounds[nSounds++] = { s_soundNames[k], 0 };
		}
		if (k < nSounds)
			++s_sounds[k].m_nCount;
	}
	Msg(eDLL_T::SERVER, "[ENT-CENSUS] %s: no think %d, overdue %d (oldest %d ticks), pending %d\n",
		pszWant, nNoThink, nOverdue, nOldestOverdue, nPending);
	if (!bSound)
		return;

	const auto byCount = [](const CensusClass_s& a, const CensusClass_s& b) { return a.m_nCount > b.m_nCount; };
	std::sort(s_owners, s_owners + nOwners, byCount);
	std::sort(s_sounds, s_sounds + nSounds, byCount);
	char szOwners[512], szSounds[512];
	int nO = 0, nS = 0;
	szOwners[0] = szSounds[0] = '\0';
	for (int i = 0; i < Min(nOwners, 8); ++i)
		nO += V_snprintf(szOwners + nO, sizeof(szOwners) - nO, "%s%s %d", i ? ", " : "", s_owners[i].m_pszName, s_owners[i].m_nCount);
	for (int i = 0; i < Min(nSounds, 8); ++i)
		nS += V_snprintf(szSounds + nS, sizeof(szSounds) - nS, "%s%s %d", i ? ", " : "", s_sounds[i].m_pszName, s_sounds[i].m_nCount);
	Msg(eDLL_T::SERVER, "[ENT-CENSUS] stuck sounds by owner: %s | by sound id/life: %s\n", szOwners, szSounds);
}

static ConCommand sv_entity_census("sv_entity_census", CC_EntityCensus_f,
	"Logs [ENT-CENSUS]: edicts in use, the highest used slot and the top N classes by count; with a classname, "
	"that class's think state. Usage: sv_entity_census [N] [classname]",
	FCVAR_DEVELOPMENTONLY);

//-----------------------------------------------------------------------------
// Network split per class: networked (has a ServerClass), sent in the last
// snapshot pack, think scheduled, and the commonest edict state flags.
//-----------------------------------------------------------------------------
struct CensusNetClass_s
{
	const char* m_pszName;
	const char* m_pszServerClass;
	int         m_nCount;
	int         m_nNetworked;
	int         m_nPacked;
	int         m_nThinking;
	uint16_t    m_nFlags[3];
	int         m_nFlagCounts[3];
};

static void CC_EntityCensusNet_f(const CCommand& args)
{
	if (!gpGlobals || !gpGlobals->m_pEdicts)
	{
		Warning(eDLL_T::SERVER, "[ENT-NET] no edict table\n");
		return;
	}
	const int nTop = args.ArgC() > 1 ? Max(1, atoi(args.Arg(1))) : 40;

	static uint8_t s_packed[MAX_EDICTS];
	memset(s_packed, 0, sizeof(s_packed));
	const uint16_t* pList = nullptr;
	const int nList = BenchProfile_LastPackList(&pList);
	for (int i = 0; i < nList; ++i)
		if (pList[i] < MAX_EDICTS)
			s_packed[pList[i]] = 1;

	static CensusNetClass_s s_classes[CENSUS_MAX_CLASSES];
	int nClasses = 0;
	int nUsed = 0, nNetworked = 0, nPacked = 0, nHighestNet = -1, nHighestLocal = -1;
	for (int idx = 0; idx < MAX_EDICTS; ++idx)
	{
		const uintptr_t ent = static_cast<uintptr_t>(gpGlobals->m_pEdicts[idx + CENSUS_EDICT_ENT_PTR_BASE]);
		if (!ent)
			continue;
		++nUsed;

		const char* pszClass = STRING(reinterpret_cast<const CCensusClassnameAccess*>(ent)->m_iClassname);
		if (!pszClass)
			pszClass = "(null)";
		const char* pszServerClass = nullptr;
		uint16_t nFlags = 0;
		BenchProfile_EdictNet(idx, &pszServerClass, &nFlags);

		int c = 0;
		while (c < nClasses && strcmp(s_classes[c].m_pszName, pszClass) != 0)
			++c;
		if (c == nClasses)
		{
			if (nClasses == CENSUS_MAX_CLASSES)
				continue;
			s_classes[nClasses] = {};
			s_classes[nClasses++].m_pszName = pszClass;
		}
		CensusNetClass_s& k = s_classes[c];
		++k.m_nCount;
		if (pszServerClass)
		{
			++k.m_nNetworked;
			++nNetworked;
			k.m_pszServerClass = pszServerClass;
			nHighestNet = idx;
		}
		else
			nHighestLocal = idx;
		if (s_packed[idx])
		{
			++k.m_nPacked;
			++nPacked;
		}
		if (*reinterpret_cast<const int*>(ent + CENSUS_OFF_NEXTTHINK_TICK) >= gpGlobals->tickCount)
			++k.m_nThinking;

		int f = 0;
		while (f < 3 && k.m_nFlagCounts[f] && k.m_nFlags[f] != nFlags)
			++f;
		if (f < 3)
		{
			k.m_nFlags[f] = nFlags;
			++k.m_nFlagCounts[f];
		}
	}

	std::sort(s_classes, s_classes + nClasses,
		[](const CensusNetClass_s& a, const CensusNetClass_s& b) { return a.m_nCount > b.m_nCount; });

	Msg(eDLL_T::SERVER, "[ENT-NET] tick %d: %d of %d edicts used, networked %d (highest %d), server-only %d (highest %d), "
		"in last pack %d, %d classes\n", gpGlobals->tickCount, nUsed, MAX_EDICTS, nNetworked, nHighestNet,
		nUsed - nNetworked, nHighestLocal, nPacked, nClasses);
	for (int c = 0; c < Min(nTop, nClasses); ++c)
	{
		const CensusNetClass_s& k = s_classes[c];
		Msg(eDLL_T::SERVER, "[ENT-NET]   %-36s n %d net %d packed %d think %d sc %s flags %04x:%d %04x:%d %04x:%d\n",
			k.m_pszName, k.m_nCount, k.m_nNetworked, k.m_nPacked, k.m_nThinking,
			k.m_pszServerClass ? k.m_pszServerClass : "-",
			k.m_nFlags[0], k.m_nFlagCounts[0], k.m_nFlags[1], k.m_nFlagCounts[1], k.m_nFlags[2], k.m_nFlagCounts[2]);
	}
}

static ConCommand sv_entity_census_net("sv_entity_census_net", CC_EntityCensusNet_f,
	"Logs [ENT-NET]: per class edicts held, how many are networked, sent in the last snapshot and thinking, "
	"and their edict state flags. Usage: sv_entity_census_net [N]",
	FCVAR_DEVELOPMENTONLY);

///////////////////////////////////////////////////////////////////////////////
void VEntityCensus::GetCon(void) const
{
	LogConAdr("sv_entity_census", &sv_entity_census);
	LogConAdr("sv_entity_census_net", &sv_entity_census_net);
}
