//=============================================================================//
//
// Purpose: touch-link lookup resumes where the entity's last lookup ended.
//
// Marking an entity as touching another first looks for an existing link by
// walking the entity's circular link list from its head. Marks come in the
// same order every tick, so a player inside N triggers walks N^2/2 links per
// tick. A pair has at most one link, so starting the walk at the link found
// last finds the same link; that start is trusted only while no link has been
// freed since it was taken (the two link-freeing functions bump an epoch).
// A miss falls through to the engine, which appends the new link.
//
//=============================================================================//
#include "core/stdafx.h"
#include "tier0/dbg.h"
#include "tier1/cvar.h"
#include "public/tier0/memaddr.h"
#include "engine/server/netmode.h"
#include "touchlink_search.h"

static ConVar sv_touchlink_cursor("sv_touchlink_cursor", "-1", FCVAR_RELEASE,
	"Touch-link lookups resume from the entity's last found link while no link has been freed since. "
	"-1 = auto (on in the 120 Hz netmode, else off); 0 = every lookup walks the list from its head; 1 = on.");
static ConVar sv_touchlink_cursor_verify("sv_touchlink_cursor_verify", "0", FCVAR_DEVELOPMENTONLY,
	"Also walk from the head at every resumed lookup and count different results (any is a bug); logs "
	"[TOUCHLINK-CURSOR] every 5 s.");

static constexpr ptrdiff_t ENT_OFF_EDICT       = 0x58;
static constexpr ptrdiff_t ENT_OFF_TOUCH_FLAGS = 0x22C;  // bit 1: the entity owns a touch-link list
static constexpr uint32_t  TOUCH_FLAG_HASLIST  = 2;
static constexpr ptrdiff_t LINK_OFF_NEXT       = 0x10;  // links: +0 entity handle, +0x10 next, +0x18 prev
static constexpr size_t    ENTLIST_STRIDE      = 0x30;  // entity list entry: pointer, then serial at +8
static constexpr int       ROOTS_SLOT_FIND     = 1;
static constexpr int       MAX_EDICTS          = 0x4000;

typedef uint8_t* (__fastcall* FindTouchLink_t)(uint8_t* pEntity, const void* pOther);
typedef void     (__fastcall* FreeTouchLink_t)(void* a1);
typedef uint8_t* (__fastcall* RootsFind_t)(void* pRoots, const void* pEntity);

static FindTouchLink_t v_FindTouchLink = nullptr;
static FreeTouchLink_t v_FreeTouchLink = nullptr;     // one link
static FreeTouchLink_t v_FreeTouchLinks = nullptr;    // every link of an entity
static void**          s_ppTouchRoots = nullptr;      // per-entity list heads
static const uint8_t*  s_pEntityList = nullptr;

// Link frees run on the frame thread or under the movement world lock, like
// every other touch-link operation (the engine's own list iterators are global).
static uint64_t s_nFreeEpoch = 1;

struct TouchCursor_s
{
	const uint8_t* m_pEntity;
	const uint8_t* m_pRoot;
	uint8_t*       m_pLink;
	uint64_t       m_nEpoch;
};
static TouchCursor_s s_cursors[MAX_EDICTS];
static uint64_t s_nResumed = 0, s_nVerified = 0, s_nMismatch = 0;

static void __fastcall Hook_FreeTouchLink(void* a1)
{
	++s_nFreeEpoch;
	v_FreeTouchLink(a1);
}

static void __fastcall Hook_FreeTouchLinks(void* a1)
{
	++s_nFreeEpoch;
	v_FreeTouchLinks(a1);
}

static inline const void* TL_LinkEntity(const uint8_t* const pLink)
{
	const uint32_t nHandle = *reinterpret_cast<const uint32_t*>(pLink);
	if (nHandle == 0xFFFFFFFF)
		return nullptr;
	const uint8_t* const pEntry = s_pEntityList + (nHandle & 0xFFFF) * ENTLIST_STRIDE;
	if (*reinterpret_cast<const uint32_t*>(pEntry + 8) != (nHandle >> 16))
		return nullptr;
	return *reinterpret_cast<void* const*>(pEntry);
}

static inline uint8_t* TL_Next(const uint8_t* const pLink)
{
	return *reinterpret_cast<uint8_t* const*>(pLink + LINK_OFF_NEXT);
}

static void TL_ReportStats(void)
{
	static uint64_t s_nNextMs = 0;
	const uint64_t nNow = GetTickCount64();
	if (nNow < s_nNextMs)
		return;
	s_nNextMs = nNow + 5000;
	Warning(eDLL_T::SERVER, "[TOUCHLINK-CURSOR] 5 s: resumed %llu, verified %llu, MISMATCH %llu\n",
		static_cast<unsigned long long>(s_nResumed), static_cast<unsigned long long>(s_nVerified),
		static_cast<unsigned long long>(s_nMismatch));
	s_nResumed = s_nVerified = s_nMismatch = 0;
}

static uint8_t* __fastcall Hook_FindTouchLink(uint8_t* const pEntity, const void* const pOther)
{
	if (!NetMode_LeverOn(sv_touchlink_cursor.GetInt()) || !(*reinterpret_cast<const uint32_t*>(pEntity + ENT_OFF_TOUCH_FLAGS) & TOUCH_FLAG_HASLIST))
		return v_FindTouchLink(pEntity, pOther);

	const uint16_t nEdict = *reinterpret_cast<const uint16_t*>(pEntity + ENT_OFF_EDICT);
	if (nEdict >= MAX_EDICTS)
		return v_FindTouchLink(pEntity, pOther);

	TouchCursor_s& c = s_cursors[nEdict];
	const bool bVerify = sv_touchlink_cursor_verify.GetBool();
	if (c.m_pEntity == pEntity && c.m_nEpoch == s_nFreeEpoch && c.m_pLink)
	{
		uint8_t* pLink = c.m_pLink;
		int nSafety = 0;
		do
		{
			if (pLink != c.m_pRoot && TL_LinkEntity(pLink) == pOther)
			{
				c.m_pLink = pLink;
				++s_nResumed;
				if (bVerify)
				{
					uint8_t* pHead = TL_Next(c.m_pRoot);
					int nHeadSafety = 0;
					while (pHead && pHead != c.m_pRoot && TL_LinkEntity(pHead) != pOther && ++nHeadSafety < 0x20000)
						pHead = TL_Next(pHead);
					++(pHead == pLink ? s_nVerified : s_nMismatch);
					TL_ReportStats();
				}
				return pLink;
			}
			pLink = TL_Next(pLink);
		} while (pLink != c.m_pLink && pLink && ++nSafety < 0x20000);
	}

	uint8_t* const pFound = v_FindTouchLink(pEntity, pOther);
	void* const pRoots = *s_ppTouchRoots;
	if (pFound && pRoots)
	{
		const RootsFind_t pfnFind = (*reinterpret_cast<RootsFind_t**>(pRoots))[ROOTS_SLOT_FIND];
		c.m_pEntity = pEntity;
		c.m_pRoot = pfnFind(pRoots, pEntity);
		c.m_pLink = c.m_pRoot ? pFound : nullptr;
		c.m_nEpoch = s_nFreeEpoch;
	}
	return pFound;
}

//-----------------------------------------------------------------------------
void VTouchLinkSearch::GetAdr(void) const
{
	LogFunAdr("TouchLink_Find", v_FindTouchLink);
	LogFunAdr("TouchLink_Free", v_FreeTouchLink);
	LogFunAdr("TouchLink_FreeAll", v_FreeTouchLinks);
	LogVarAdr("g_pTouchLinkRoots", s_ppTouchRoots);
}

void VTouchLinkSearch::GetFun(void) const
{
	Module_FindPattern(g_GameDll,
		"48 89 5C 24 08 48 89 6C 24 10 48 89 74 24 18 57 48 83 EC 20 8B 81 2C 02 00 00 48 8B F2 D1 E8")
		.GetPtr(v_FindTouchLink);
	Module_FindPattern(g_GameDll,
		"40 56 57 48 83 EC 38 8B 81 2C 02 00 00 48 8B F1 D1 E8 A8 01 0F 84")
		.GetPtr(v_FreeTouchLinks);
	// The client half carries a byte-identical copy; the server's is the one followed by 'push rsi'.
	Module_FindPattern(g_GameDll,
		"48 85 C9 74 58 8B 05 ?? ?? ?? ?? 85 C0 7E 27 48 8D 15 ?? ?? ?? ?? 44 8B C0 0F 1F 80 00 00 00 00 "
		"48 3B 0A 75 07 48 8B 41 10 48 89 02 48 83 C2 08 49 83 E8 01 75 EA FF 0D ?? ?? ?? ?? 33 C0 "
		"48 89 41 10 48 89 41 18 48 8B 05 ?? ?? ?? ?? FF 0D ?? ?? ?? ?? 48 89 01 48 89 0D ?? ?? ?? ?? C3 CC CC 40 56")
		.GetPtr(v_FreeTouchLink);
}

void VTouchLinkSearch::GetVar(void) const
{
	if (!v_FindTouchLink || !v_FreeTouchLink)
		return;

	const CMemory find(reinterpret_cast<uintptr_t>(v_FindTouchLink));
	const CMemory roots = find.Offset(0x2B);
	const CMemory list = find.Offset(0x51);
	const CMemory head = find.Offset(0xCE);
	const CMemory freeHead = CMemory(reinterpret_cast<uintptr_t>(v_FreeTouchLink)).Offset(0x46);
	if (!roots.CheckOpCodes({ 0x48, 0x8B, 0x0D }) || !list.CheckOpCodes({ 0x4C, 0x8D, 0x05 })
		|| !head.CheckOpCodes({ 0x48, 0x8B, 0x15 }) || !freeHead.CheckOpCodes({ 0x48, 0x8B, 0x05 })
		|| head.ResolveRelativeAddress(3, 7).GetPtr() != freeHead.ResolveRelativeAddress(3, 7).GetPtr())
	{
		Warning(eDLL_T::SERVER, "[TOUCHLINK-CURSOR] link functions do not share one pool -- off\n");
		v_FindTouchLink = nullptr;
		return;
	}
	s_ppTouchRoots = roots.ResolveRelativeAddress(3, 7).RCast<void**>();
	s_pEntityList = list.ResolveRelativeAddress(3, 7).RCast<const uint8_t*>();
}

void VTouchLinkSearch::Detour(const bool bAttach) const
{
	if (!v_FindTouchLink || !v_FreeTouchLink || !v_FreeTouchLinks || !s_ppTouchRoots || !s_pEntityList)
	{
		if (bAttach)
			Warning(eDLL_T::SERVER, "[TOUCHLINK-CURSOR] anchors not found -- lookups walk from the head\n");
		return;
	}
	DetourSetup(&v_FindTouchLink, &Hook_FindTouchLink, bAttach);
	DetourSetup(&v_FreeTouchLink, &Hook_FreeTouchLink, bAttach);
	DetourSetup(&v_FreeTouchLinks, &Hook_FreeTouchLinks, bAttach);
}
