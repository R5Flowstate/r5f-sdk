//=============================================================================//
//
// Purpose: server grapple viewmodel-anim probe.
//
// The client draws the rope from the hand and swaps to the animated glove only
// while m_playAnimationType says grapple and the predicted first-person proxy
// is playing. Both are written by the server's grapple Play, which runs from
// the fire and from the detach reselect behind a short gate. This logs each
// gate term and whether Play ran. Patterns are pinned to the SERVER half; this
// binary carries a client-half twin of both functions.
//
//=============================================================================//
#include "core/stdafx.h"
#include "tier1/cvar.h"
#include "grapple_anim_probe.h"
#include "entitylist.h" // g_serverEntityList
#include "player.h"
#include "public/const.h"
#include "public/studio.h"

#include "game/server/game_globals.h"

static ConVar bridge_grapple_anim_probe("bridge_grapple_anim_probe", "1", FCVAR_DEVELOPMENTONLY,
	"[GRAPPLE-ANIM] log the server grapple viewmodel gate on every grapple fire and "
	"detach (rate-limited). 0 = off.");

static constexpr ptrdiff_t kPlayerGrappleActive  = 26552; // m_grappleActive
static constexpr ptrdiff_t kPlayerGrapplePoints  = 26492; // m_grapple.m_grapplePointCount
static constexpr ptrdiff_t kPlayerAnimGateBlock  = 26264; // byte that forces Stop in the reselect gate
static constexpr ptrdiff_t kPlayerPlayAnimType   = 26900; // m_playAnimationType (grapple = 5)
static constexpr ptrdiff_t kPlayerDetachOnAnimEnd = 26904; // m_detachGrappleOnPlayAnimationEnd
static constexpr ptrdiff_t kPlayerPlayAnimNext   = 26908; // m_playAnimationNext, written by Play
static constexpr ptrdiff_t kPlayerProxyHandle    = 25404; // m_predictedFirstPersonProxy

static constexpr ptrdiff_t kProxyStudioHdr       = 4056;  // CStudioHdr*; +8 is the studiohdr_t
static constexpr ptrdiff_t kProxyAnimSequence    = 4064;  // m_animSequence
static constexpr ptrdiff_t kProxySequenceRate    = 4068;  // sequence playback rate; 0 while a script anim plays
static constexpr ptrdiff_t kProxyAnimActive      = 3520;  // set by the anim play, tested by Stop

struct GrappleAnimState_t
{
	int nType;
	int nNext;
	uint32_t nProxyHandle;
	uint8_t* pProxy;
	int nSequence;
	float flRate;
	uint8_t nAnimActive;
	uint8_t nActive;
	uint8_t nBlock;
	uint8_t nDetach;
	int nPoints;
};

static uint8_t* GrappleAnim_ResolveProxy(const uint32_t nHandle)
{
	if (nHandle == INVALID_EHANDLE_INDEX || !g_serverEntityList)
		return nullptr;
	return reinterpret_cast<uint8_t*>(g_serverEntityList->LookupEntity(
		CBaseHandle::UnsafeFromIndex(static_cast<int>(nHandle))));
}

static void GrappleAnim_Capture(const uint8_t* const p, GrappleAnimState_t& s)
{
	s.nType        = *reinterpret_cast<const int*>(p + kPlayerPlayAnimType);
	s.nNext        = *reinterpret_cast<const int*>(p + kPlayerPlayAnimNext);
	s.nProxyHandle = *reinterpret_cast<const uint32_t*>(p + kPlayerProxyHandle);
	s.nActive      = p[kPlayerGrappleActive];
	s.nBlock       = p[kPlayerAnimGateBlock];
	s.nDetach      = p[kPlayerDetachOnAnimEnd];
	s.nPoints      = *reinterpret_cast<const int*>(p + kPlayerGrapplePoints);
	s.pProxy       = GrappleAnim_ResolveProxy(s.nProxyHandle);
	s.nSequence    = s.pProxy ? *reinterpret_cast<const int*>(s.pProxy + kProxyAnimSequence) : -1;
	s.flRate       = s.pProxy ? *reinterpret_cast<const float*>(s.pProxy + kProxySequenceRate) : 0.0f;
	s.nAnimActive  = s.pProxy ? s.pProxy[kProxyAnimActive] : 0;
}

static const char* GrappleAnim_ProxyModel(const uint8_t* const pProxy)
{
	if (!pProxy)
		return "-";
	const uintptr_t pStudioHdr = *reinterpret_cast<const uintptr_t*>(pProxy + kProxyStudioHdr);
	if (!pStudioHdr)
		return "?";
	const studiohdr_t* const pHdr = *reinterpret_cast<const studiohdr_t* const*>(pStudioHdr + 8);
	return pHdr ? pHdr->name : "?";
}

static bool GrappleAnim_ShouldLog(void)
{
	static int s_nLogs = 0;
	static float s_flLast = -1.0f;
	const float flNow = gpGlobals ? gpGlobals->curTime : 0.0f;
	if (s_nLogs >= 64 && flNow - s_flLast < 1.0f)
		return false;
	++s_nLogs;
	s_flLast = flNow;
	return true;
}

static void GrappleAnim_Log(const char* pszEvent, const char* pszVerdict,
	const GrappleAnimState_t& pre, const GrappleAnimState_t& post)
{
	if (!GrappleAnim_ShouldLog())
		return;
	Warning(eDLL_T::SERVER,
		"[GRAPPLE-ANIM] %s %s type %d->%d next %d proxy %08X model '%s' seq %d->%d "
		"animActive %u->%u rate %.3f->%.3f block %u detach %u pts %d\n",
		pszEvent, pszVerdict, pre.nType, post.nType, post.nNext, post.nProxyHandle,
		GrappleAnim_ProxyModel(post.pProxy), pre.nSequence, post.nSequence,
		static_cast<unsigned>(pre.nAnimActive), static_cast<unsigned>(post.nAnimActive),
		pre.flRate, post.flRate, static_cast<unsigned>(pre.nBlock),
		static_cast<unsigned>(pre.nDetach), post.nPoints);
}

static bool GrappleAnim_PlayRan(const GrappleAnimState_t& pre, const GrappleAnimState_t& post)
{
	return post.nType == 5 && (pre.nType != 5 || pre.nSequence != post.nSequence);
}

static char Hook_GrappleFire(void* pPlayer, float* pDir)
{
	uint8_t* const p = static_cast<uint8_t*>(pPlayer);
	if (!p || !bridge_grapple_anim_probe.GetBool())
		return CPlayer__GrappleFire(pPlayer, pDir);

	GrappleAnimState_t pre;
	GrappleAnim_Capture(p, pre);
	const char cResult = CPlayer__GrappleFire(pPlayer, pDir);
	GrappleAnimState_t post;
	GrappleAnim_Capture(p, post);

	if (pre.nActive || !post.nActive)
		return cResult;

	// Same term order as the fire's own gate; the last term left is the two
	// sequence lookups (grapple start, grapple idle) on the proxy's model.
	const char* pszVerdict = "no-sequence";
	if (GrappleAnim_PlayRan(pre, post))
		pszVerdict = "play";
	else if (pre.nBlock)
		pszVerdict = "block";
	else if (pre.nType != 0 && pre.nType != 5)
		pszVerdict = "type";
	else if (!post.pProxy)
		pszVerdict = "no-proxy";

	GrappleAnim_Log("fire", pszVerdict, pre, post);
	return cResult;
}

static void Hook_GrappleDetach(void* pPlayer, float* pVec, char bFlag)
{
	uint8_t* const p = static_cast<uint8_t*>(pPlayer);
	if (!p || !bridge_grapple_anim_probe.GetBool())
	{
		CPlayer__GrappleDetach(pPlayer, pVec, bFlag);
		return;
	}

	GrappleAnimState_t pre;
	GrappleAnim_Capture(p, pre);
	CPlayer__GrappleDetach(pPlayer, pVec, bFlag);

	if (!pre.nActive || !pre.nPoints)
		return;

	GrappleAnimState_t post;
	GrappleAnim_Capture(p, post);

	const char* pszVerdict = "stop";
	if (GrappleAnim_PlayRan(pre, post))
		pszVerdict = "play";
	else if (!post.nActive)
		pszVerdict = "stop:inactive";
	else if (pre.nBlock)
		pszVerdict = "stop:block";
	else if (pre.nType != 0 && pre.nType != 5)
		pszVerdict = "stop:type";
	else if (pre.nDetach)
		pszVerdict = "stop:detach";
	else if (!pre.pProxy)
		pszVerdict = "stop:no-proxy";
	else if (!(pre.flRate > 0.0f))
		pszVerdict = "stop:rate";

	GrappleAnim_Log("detach", pszVerdict, pre, post);
}

void VGrappleAnimProbe::GetFun(void) const
{
	// Server half: m_grappleActive at +0x67B8, player settings at +0x5F08.
	Module_FindPattern(g_GameDll,
		"40 55 53 56 57 48 8D 6C 24 ?? 48 81 EC ?? ?? ?? ?? 80 B9 B8 67 00 00 00 "
		"48 8B F2 48 8B 99 08 5F 00 00")
		.GetPtr(CPlayer__GrappleFire);

	// Server half: m_grappleActive at +0x67B8, then the point count at +0x677C.
	Module_FindPattern(g_GameDll,
		"48 8B C4 55 53 57 48 8D 68 ?? 48 81 EC ?? ?? ?? ?? 80 B9 B8 67 00 00 00 "
		"48 8B FA 48 8B D9 0F 84 ?? ?? ?? ?? 83 B9 7C 67 00 00 00")
		.GetPtr(CPlayer__GrappleDetach);

	if (!CPlayer__GrappleFire)
		Warning(eDLL_T::SERVER, "[GRAPPLE-ANIM] grapple fire pattern unresolved -- probe off\n");
	if (!CPlayer__GrappleDetach)
		Warning(eDLL_T::SERVER, "[GRAPPLE-ANIM] grapple detach pattern unresolved -- probe off\n");
}

void VGrappleAnimProbe::Detour(const bool bAttach) const
{
	if (CPlayer__GrappleFire)
		DetourSetup(&CPlayer__GrappleFire, &Hook_GrappleFire, bAttach);
	if (CPlayer__GrappleDetach)
		DetourSetup(&CPlayer__GrappleDetach, &Hook_GrappleDetach, bAttach);
}
