//=============================================================================//
//
// Purpose: the dedi's svc_UserMessage (S3 37) on the S30 client.
//
// S30.1 facts:
//   The user message list (CUserMessages::Register 0xBA5A50, in order at
//   0x61DE00) is S21's: the dedi's (S3) list without AchievementEvent,
//   UpdateJalopyRadar, CurrentTimescale and DesiredTimescale (S3 21..24), so an
//   S3 index from 25 on is 4 lower, except the remote function family (S3 52..54).
//   CUserMessages::HookMessage 0xBA5BE0 (this, name, handler); a handler takes the
//   payload's bf_read. Hooks at 0x8A9680: SayText 0x9A16E0, PlayerNotifyDidDamage
//   0x66C3C0, RemoteBulletFired 0x722BB0, RemoteWeaponReload 0x7249E0,
//   WeapProjFireCB 0x720960.
// The S21 bridge runs exactly these five through their handlers and no other.
//
// PredSVEvent: the dedi writes [type 2 bits][payload] and counts events per
// life (reset on spawn); its PlayerRunCommand applies event n once the usercmd
// ack exceeds n. S30 reads [id 32][type 3 bits][payload] (handler thunk
// 0x8A9660 -> 0x9DE860), keeps count | maxId << 32 at 0x24D78B8 (reset on local
// player spawn), sends maxId as the usercmd ack and applies ids in
// (prev ack, ack] in PlayerRunCommand_Prediction. So id = count + 1 matches the
// dedi's sequence. Types: dedi 0 view punch = S30 0, dedi 1 velocity push = S30 3,
// dedi 2 timed status effect = S30 4; payload bits are identical. Dedi 3 is the
// dedi's own script punch, [kind 1][pitch 32][yaw 32]: kind 0 = S30 1 (raw punch
// angle), kind 1 = S30 2 (raw punch angle velocity), the floats copy unchanged.
//
//=============================================================================//
#include <windows.h>
#include <cstdint>
#include <cstring>
#include "thirdparty/detours/include/detours.h"
#include "bridge_usermessage.h"
#include "bridge_hud.h"
#include "bridge_chat.h"
#include "pluginsystem/chat_ui_api.h"
#include "bridge_bits.h"
#include "bridge_netchan.h"
#include "natives.h"
#include "s30_log.h"
#include "s30_pattern.h"

static const char* const s_pszPatternHookMessage =
	"40 56 48 83 EC 20 49 8B F0 E8 ?? ?? ?? ?? 83 F8 FF 0F 84 ?? ?? ?? ?? 48 63 C8 48 8B 05";

typedef void (*HookMessage_t)(void* pThis, const char* pszName, void* pfnHandler);
typedef __int64 (*UserMessageHandler_t)(void* pBf);

static HookMessage_t v_HookMessage = nullptr;

// The dedi's (S3) user messages, in its registration order (UserMessages_t).
static const char* const s_pszS3Names[] =
{
	"Geiger", "Train", "HudText", "SayText", "AnnounceText", "TextMsg", "HudMsg", "ResetHUD", "ItemPickup",
	"ShowMenu", "Shake", "Fade", "VGUIMenu", "Rumble", "Damage", "VoiceMask", "RequestState", "WeapProjFireCB",
	"PredSVEvent", "CreditsMsg", "LogoTimeMsg", "AchievementEvent", "UpdateJalopyRadar", "CurrentTimescale",
	"DesiredTimescale", "CreditsPortalMsg", "InventoryFlash", "IndicatorFlash", "ControlHelperAnimate", "TakePhoto",
	"Flash", "HudPingIndicator", "OpenRadialMenu", "AddLocator", "MPMapCompleted", "MPMapIncomplete",
	"MPMapCompletedData", "MPTauntEarned", "MPTauntUnlocked", "MPTauntLocked", "MPAllTauntsLocked",
	"PortalFX_Surface", "ChangePaintColor", "StartSurvey", "ApplyHitBoxDamageEffect", "SetMixLayerTriggerFactor",
	"TransitionFade", "HudElemSetVisibility", "HudElemLabelSetText", "HudElemImageSet", "HudElemSetColor",
	"HudElemSetColorBG", "RemoteUntypedFunctionCall", "RemoteFunctionCall", "RemoteFunctionCallsChecksum",
	"PlayerNotifyDidDamage", "RemoteBulletFired", "RemoteWeaponReload",
};
static const int kS3Count = static_cast<int>(sizeof(s_pszS3Names) / sizeof(s_pszS3Names[0]));

// Rumble: index, data, flags (one byte each). The client indexes its waveform
// table with the index unchecked; it holds 29 entries (0 stops all).
static bool UserMessage_RumbleOk(const uint8_t* pPayload, int nBytes)
{
	return nBytes >= 3 && pPayload[0] < 29;
}

// SayText: the first byte is the sender slot. Dropping here keeps a mute working
// for senders this client holds no entity for.
static bool UserMessage_SayTextOk(const uint8_t* pPayload, int nBytes)
{
	return nBytes >= 1 && S30Hud_AllowsPlayerChat() && !S30ChatMute_IsSlotMuted(pPayload[0]);
}

//-----------------------------------------------------------------------------
// PredSVEvent
//-----------------------------------------------------------------------------
static const int kPredEventS3TypeBits = 2;
static const int kPredEventS30TypeBits = 3;

struct PredEventType_t
{
	uint32_t nS30Type;
	int nPayloadBits;
	bool bKindSelectsType; // a leading kind bit, not sent: S30 type = nS30Type + kind
};
// Indexed by the dedi's type.
static const PredEventType_t s_predEventTypes[] =
{
	{ 0, 8 + 7 },             // view punch: pitch, yaw
	{ 3, 3 + 10 + 10 + 12 },  // velocity push: normal (axis code, 2 x 10), magnitude
	{ 4, 8 + 8 + 12 + 12 },   // timed status effect: type, severity, duration, fade out
	{ 1, 32 + 32, true },     // script punch: raw pitch, yaw; angle or angle velocity
};

static volatile const uint32_t* s_pPredEventCount = nullptr; // S30 0x24D78B8 low dword

// The handler is a thunk (mov r8, rcx; xor edx, edx; lea rcx, prediction; jmp)
// into the reader, whose first load after the prologue is the event counter.
static void PredEvent_ResolveCounter(void* pfnHandler)
{
	static const uint8_t s_thunk[] = { 0x4C, 0x8B, 0xC1, 0x33, 0xD2, 0x48, 0x8D, 0x0D };
	static const uint8_t s_prologue[] = { 0x48, 0x89, 0x5C, 0x24, 0x18, 0x89, 0x54, 0x24, 0x10 };
	const uint8_t* const pThunk = static_cast<const uint8_t*>(pfnHandler);
	if (memcmp(pThunk, s_thunk, sizeof(s_thunk)) || pThunk[0x0C] != 0xE9)
	{
		S30Log("[PREDSV] handler 0x%llX is not the expected thunk -- PredSVEvent dropped\n",
			static_cast<unsigned long long>(S30Pattern_Rva(pfnHandler)));
		return;
	}
	const uint8_t* const pReader = pThunk + 0x11 + *reinterpret_cast<const int32_t*>(pThunk + 0x0D);
	if (memcmp(pReader, s_prologue, sizeof(s_prologue)) || pReader[0x1D] != 0x48 || pReader[0x1E] != 0x8B || pReader[0x1F] != 0x0D)
	{
		S30Log("[PREDSV] reader 0x%llX has an unexpected prologue -- PredSVEvent dropped\n",
			static_cast<unsigned long long>(S30Pattern_Rva(pReader)));
		return;
	}
	s_pPredEventCount = reinterpret_cast<const uint32_t*>(pReader + 0x24 + *reinterpret_cast<const int32_t*>(pReader + 0x20));
	S30Log("[PREDSV] reader 0x%llX, event counter 0x%llX\n", static_cast<unsigned long long>(S30Pattern_Rva(pReader)),
		static_cast<unsigned long long>(S30Pattern_Rva(const_cast<const uint32_t*>(s_pPredEventCount))));
}

// Rewrites the dedi's event into S30's layout. Returns the S30 bit count, or 0 to drop.
static int PredEvent_Translate(const uint8_t* pPayload, int nBits, uint8_t* pOut, int nOutBytes)
{
	if (!s_pPredEventCount)
		return 0;
	S30BitReader_t r(pPayload, (nBits + 7) / 8);
	const uint32_t nType = r.Read(kPredEventS3TypeBits);
	if (nType >= sizeof(s_predEventTypes) / sizeof(s_predEventTypes[0]))
		return 0;
	const PredEventType_t& t = s_predEventTypes[nType];
	if (nBits < kPredEventS3TypeBits + (t.bKindSelectsType ? 1 : 0) + t.nPayloadBits)
		return 0;
	const uint32_t nS30Type = t.nS30Type + (t.bKindSelectsType ? r.Read(1) : 0);

	const uint32_t nId = *s_pPredEventCount + 1;
	S30BitWriter_t w(pOut, nOutBytes);
	w.Write(nId, 32);
	w.Write(nS30Type, kPredEventS30TypeBits);
	for (int nLeft = t.nPayloadBits; nLeft > 0; nLeft -= 16)
	{
		const int nChunk = nLeft < 16 ? nLeft : 16;
		w.Write(r.Read(nChunk), nChunk);
	}
	if (w.m_bOverflow || r.m_bOverflow)
		return 0;

	static volatile LONG s_nLog = 0;
	const LONG n = InterlockedIncrement(&s_nLog);
	if (n <= 16 || n % 500 == 0)
		S30LogFile("[PREDSV] #%ld dedi type %u -> S30 type %u, id %u\n", n, nType, nS30Type, nId);
	return w.m_nPos;
}

// The messages that run, and the handler S30 hooked for each.
struct Direct_t
{
	const char* pszName;      // the dedi's name for the slot
	const char* pszS30Name;   // S30's message, when it differs
	bool bNoPayload;          // the S30 handler reads nothing; runs on an empty message too
	UserMessageHandler_t pfnHandler;
	bool (*pfnAccept)(const uint8_t* pPayload, int nBytes);
	int (*pfnTranslate)(const uint8_t* pPayload, int nBits, uint8_t* pOut, int nOutBytes);
	void (*pfnOnHooked)(void* pfnHandler);
};
static Direct_t s_direct[] =
{
	{ "SayText", nullptr, false, nullptr, UserMessage_SayTextOk },
	{ "WeapProjFireCB", nullptr, false, nullptr },
	{ "PlayerNotifyDidDamage", nullptr, false, nullptr },
	{ "RemoteBulletFired", nullptr, false, nullptr },
	{ "RemoteWeaponReload", nullptr, false, nullptr },
	{ "ResetHUD", nullptr, true, nullptr },
	{ "RequestState", nullptr, true, nullptr },
	// The dedi sends ClientInitComplete in this slot (the S21 client's index for
	// it) at activation; it never sends a real checksum here.
	{ "RemoteFunctionCallsChecksum", "ClientInitComplete", true, nullptr },
	{ "Rumble", nullptr, false, nullptr, UserMessage_RumbleOk },
	{ "PredSVEvent", nullptr, false, nullptr, nullptr, PredEvent_Translate, PredEvent_ResolveCounter },
};

// The registrations call this back to back without reloading rcx (this): the
// original must be the last call, so rcx is what it leaves.
static void h_HookMessage(void* pThis, const char* pszName, void* pfnHandler)
{
	for (Direct_t& d : s_direct)
	{
		if (pszName && !d.pfnHandler && !strcmp(d.pszS30Name ? d.pszS30Name : d.pszName, pszName))
		{
			d.pfnHandler = reinterpret_cast<UserMessageHandler_t>(pfnHandler);
			S30Log("[USERMSG] %s handler 0x%llX\n", pszName, static_cast<unsigned long long>(S30Pattern_Rva(pfnHandler)));
			if (d.pfnOnHooked)
				d.pfnOnHooked(pfnHandler);
		}
	}
	v_HookMessage(pThis, pszName, pfnHandler);
}

static bool UserMessage_Call(UserMessageHandler_t pfn, const uint8_t* pPayload, int nBytes)
{
	alignas(16) uint8_t bf[S30BfRead::SIZE];
	S30Netchan_BfInit(bf, pPayload, nBytes);
	__try
	{
		pfn(bf);
		return true;
	}
	__except (EXCEPTION_EXECUTE_HANDLER)
	{
		return false;
	}
}

bool S30UserMessage_OnS3(S30BitReader_t& r)
{
	const uint32_t nType = r.Read(8);
	const uint32_t nBits = r.Read(12);
	if (r.m_bOverflow || static_cast<int>(nBits) > r.BitsLeft())
	{
		S30Log("[USERMSG] S3 type %u: %u bits, %d left -- stop\n", nType, nBits, r.BitsLeft());
		return false;
	}
	uint8_t payload[520] = {}; // 12-bit length: at most 512 bytes
	const int nBytes = static_cast<int>((nBits + 7) / 8);
	for (int i = 0; i < nBytes; ++i)
	{
		const uint32_t nLeft = nBits - 8u * i;
		payload[i] = static_cast<uint8_t>(r.Read(nLeft >= 8 ? 8 : static_cast<int>(nLeft)));
	}
	const char* const pszName = nType < static_cast<uint32_t>(kS3Count) ? s_pszS3Names[nType] : nullptr;
	const Direct_t* pDirect = nullptr;
	for (const Direct_t& d : s_direct)
	{
		if (pszName && !strcmp(d.pszName, pszName))
			pDirect = &d;
	}
	if (!pDirect || !pDirect->pfnHandler || (!nBytes && !pDirect->bNoPayload))
	{
		static bool s_bSeen[256];
		if (!s_bSeen[nType])
		{
			s_bSeen[nType] = true;
			S30Log("[USERMSG] S3 type %u (%s, %u bits): %s -- consumed\n", nType, pszName ? pszName : "?", nBits,
				!pDirect ? "not one the bridge runs" : !pDirect->pfnHandler ? "no S30 handler hooked" : "empty");
		}
		return true;
	}
	if (pDirect->pfnAccept && !pDirect->pfnAccept(payload, nBytes))
	{
		static volatile LONG s_nReject = 0;
		if (InterlockedIncrement(&s_nReject) <= 8)
			S30Log("[USERMSG] %s (%d bytes, first byte %u) rejected\n", pszName, nBytes, payload[0]);
		return true;
	}
	const uint8_t* pRun = payload;
	int nRunBytes = nBytes ? nBytes : 4;
	uint8_t translated[64];
	if (pDirect->pfnTranslate)
	{
		const int nOutBits = pDirect->pfnTranslate(payload, static_cast<int>(nBits), translated, sizeof(translated));
		if (!nOutBits)
		{
			static volatile LONG s_nDrop = 0;
			if (InterlockedIncrement(&s_nDrop) <= 8)
				S30Log("[USERMSG] %s (%u bits, first byte %u) not translated -- dropped\n", pszName, nBits, payload[0]);
			return true;
		}
		pRun = translated;
		nRunBytes = (nOutBits + 7) / 8;
	}
	if (pszName && !strcmp(pszName, "SayText") && S30Chat_HasHook())
	{
		ChatUiSayTextMsg say;
		if (ChatUi_ParseSayText(pRun, nRunBytes, say) && S30Chat_QueueSayText(say, pRun, nRunBytes))
		{
			static volatile LONG s_nQueued = 0;
			const LONG n = InterlockedIncrement(&s_nQueued);
			if (n <= 16 || (n % 500) == 0)
				S30LogFile("[USERMSG] #%ld SayText queued (%d bytes)\n", n, nBytes);
			return true;
		}
	}
	const bool bOk = UserMessage_Call(pDirect->pfnHandler, pRun, nRunBytes);
	static volatile LONG s_nLog = 0;
	const LONG n = InterlockedIncrement(&s_nLog);
	if (!bOk || n <= 16 || n % 500 == 0)
		S30LogFile("[USERMSG] #%ld %s (%d bytes)%s\n", n, pDirect->pszS30Name ? pDirect->pszS30Name : pszName, nBytes, bOk ? "" : " FAULT");
	return true;
}

void S30UserMessage_RunSayText(const uint8_t* pPayload, int nBytes)
{
	for (const Direct_t& d : s_direct)
	{
		if (!strcmp(d.pszName, "SayText") && d.pfnHandler && pPayload && nBytes > 0)
		{
			UserMessage_Call(d.pfnHandler, pPayload, nBytes);
			return;
		}
	}
}

bool S30UserMessage_Install(void)
{
	int nMatches = 0;
	v_HookMessage = reinterpret_cast<HookMessage_t>(S30Pattern_FindUnique(s_pszPatternHookMessage, &nMatches));
	if (!v_HookMessage)
	{
		S30Log("[USERMSG] HookMessage unresolved (%d matches) -- user messages consumed only\n", nMatches);
		return false;
	}
	const uintptr_t nRva = S30Pattern_Rva(reinterpret_cast<void*>(v_HookMessage));
	DetourTransactionBegin();
	DetourUpdateThread(GetCurrentThread());
	DetourAttach(&reinterpret_cast<PVOID&>(v_HookMessage), h_HookMessage);
	const LONG nError = DetourTransactionCommit();
	S30Log("[USERMSG] HookMessage 0x%llX %s\n", static_cast<unsigned long long>(nRva), nError == NO_ERROR ? "hooked" : "FAILED");
	return nError == NO_ERROR;
}
