//=============================================================================//
//
// Purpose: the dedi's airborne dodge rules, predicted on S30.
//
// The dedi applies four rules around its Jump for every dodge class: once per
// airtime, dash along horizontal velocity without input, full keep when
// dashing against velocity, and a vertical floor of dodgeVerticalHeight; and
// it allows a ducked dodge. S30's Jump already has all of these, gated by
// three settings: dodgeOnlyOnceInAir, dodgeClearsZVelocity (the floor; off
// adds the height instead) and dodgeOnlyWhenStanding. For the length of each
// Jump this sets them to the dedi's values (1, 1, 0) in the command's settings
// block and restores them after. Titans keep their own.
//
//=============================================================================//
#include <windows.h>
#include <cstdint>
#include "thirdparty/detours/include/detours.h"
#include "dodge_rules.h"
#include "concommand.h"
#include "s30_log.h"
#include "s30_pattern.h"

static const char* const s_pszPatternJump =
	"48 8B C4 55 53 56 57 41 54 41 55 41 56 41 57 48 8D A8 28 FE FF FF 48 81 EC 98 02 00 00 4C 8B 41 08 48 8B F9";
// Dodge branch: standing-only field (+0x04), class dodge field (+0x37), once-in-air field (+0x47).
static const char* const s_pszPatternGates =
	"48 8B 57 18 8B 05 ?? ?? ?? ?? 80 3C 10 00 74 0E 41 83 BA F8 2A 00 00 00 0F 85 ?? ?? ?? ?? 41 8B 82 AC 33 00 00 "
	"C1 E8 04 A8 01 0F 85 ?? ?? ?? ?? 49 8B 82 80 26 00 00 8B 0D ?? ?? ?? ?? 80 3C 01 00 0F 84 ?? ?? ?? ?? 8B 05";
// Dodge vertical: height field (+0x04), clears-z field (+0x0F).
static const char* const s_pszPatternVertical =
	"48 8B 4F 18 8B 05 ?? ?? ?? ?? F3 0F 10 0C 08 8B 05 ?? ?? ?? ?? 44 38 2C 08";
// Titan test in Jump: general class field (+0x07).
static const char* const s_pszPatternTitan =
	"49 8B 80 80 26 00 00 8B 0D ?? ?? ?? ?? 8B 0C 01 48 8B 05 ?? ?? ?? ?? FF C9 F7 C1 FD FF FF FF";

static const ptrdiff_t CTX_PLAYER = 0x08;
static const ptrdiff_t CTX_SETTINGS = 0x18;
static const ptrdiff_t PL_CLASS_SETTINGS = 0x2680;
static const uint32_t kSettingsCap = 0x100000u;

typedef int64_t (*Jump_t)(void* ctx);
static Jump_t v_Jump = nullptr;

static const uint32_t* s_pnFieldStanding = nullptr;
static const uint32_t* s_pnFieldDodge = nullptr;
static const uint32_t* s_pnFieldOnceInAir = nullptr;
static const uint32_t* s_pnFieldClearsZ = nullptr;
static const uint32_t* s_pnFieldGeneralClass = nullptr;
static const float* s_pflEnabled = nullptr;
static volatile LONG s_bAnnounced = 0;

static const uint32_t* Dodge_Rip(const uint8_t* pInsn)
{
	return reinterpret_cast<const uint32_t*>(pInsn + 6 + *reinterpret_cast<const int32_t*>(pInsn + 2));
}

static bool Dodge_IsTitan(const uint8_t* pClass)
{
	const uint32_t nField = *s_pnFieldGeneralClass;
	if (nField >= kSettingsCap)
		return false;
	return ((*reinterpret_cast<const uint32_t*>(pClass + nField) - 1u) & ~2u) == 0;
}

static int64_t h_Jump(void* ctx)
{
	if (!ctx || (s_pflEnabled && *s_pflEnabled == 0.0f))
		return v_Jump(ctx);

	const uint8_t* const pPlayer = *reinterpret_cast<const uint8_t* const*>(static_cast<uint8_t*>(ctx) + CTX_PLAYER);
	uint8_t* const pSettings = *reinterpret_cast<uint8_t* const*>(static_cast<uint8_t*>(ctx) + CTX_SETTINGS);
	if (!pPlayer || !pSettings)
		return v_Jump(ctx);
	const uint8_t* const pClass = *reinterpret_cast<const uint8_t* const*>(pPlayer + PL_CLASS_SETTINGS);
	const uint32_t nDodge = *s_pnFieldDodge, nStanding = *s_pnFieldStanding, nOnce = *s_pnFieldOnceInAir, nClearsZ = *s_pnFieldClearsZ;
	if (!pClass || nDodge >= kSettingsCap || nStanding >= kSettingsCap || nOnce >= kSettingsCap || nClearsZ >= kSettingsCap
		|| !pClass[nDodge] || Dodge_IsTitan(pClass))
		return v_Jump(ctx);

	if (!InterlockedExchange(&s_bAnnounced, 1))
		S30Log("[DODGE] rules live (standing %X once %X clearsZ %X)\n", nStanding, nOnce, nClearsZ);

	const uint8_t bStanding = pSettings[nStanding], bOnce = pSettings[nOnce], bClearsZ = pSettings[nClearsZ];
	pSettings[nStanding] = 0;
	pSettings[nOnce] = 1;
	pSettings[nClearsZ] = 1;
	const int64_t nResult = v_Jump(ctx);
	pSettings[nStanding] = bStanding;
	pSettings[nOnce] = bOnce;
	pSettings[nClearsZ] = bClearsZ;
	return nResult;
}

void S30DodgeRules_RegisterConVars(void)
{
	if (S30ConCommand_RegisterConVar("bridge_dodge_rules", "1",
		"Airborne dodge rules: once per airtime, velocity direction without input, full keep against velocity, "
		"dodgeVerticalHeight floor, ducked dodge. Must match the server."))
		s_pflEnabled = S30ConCommand_GetFloatSlot("bridge_dodge_rules");
}

bool S30DodgeRules_Install(void)
{
	int nJump = 0, nGates = 0, nVert = 0, nTitan = 0;
	v_Jump = reinterpret_cast<Jump_t>(S30Pattern_FindUnique(s_pszPatternJump, &nJump));
	const uint8_t* const pGates = S30Pattern_FindUnique(s_pszPatternGates, &nGates);
	const uint8_t* const pVert = S30Pattern_FindUnique(s_pszPatternVertical, &nVert);
	const uint8_t* const pTitan = S30Pattern_FindUnique(s_pszPatternTitan, &nTitan);
	if (!v_Jump || !pGates || !pVert || !pTitan)
	{
		S30Log("[DODGE] unresolved (jump %d, gates %d, vertical %d, titan %d matches) -- dodge rules not predicted\n",
			nJump, nGates, nVert, nTitan);
		v_Jump = nullptr;
		return false;
	}
	s_pnFieldStanding = Dodge_Rip(pGates + 0x04);
	s_pnFieldDodge = Dodge_Rip(pGates + 0x37);
	s_pnFieldOnceInAir = Dodge_Rip(pGates + 0x47);
	s_pnFieldClearsZ = Dodge_Rip(pVert + 0x0F);
	s_pnFieldGeneralClass = Dodge_Rip(pTitan + 0x07);

	DetourTransactionBegin();
	DetourUpdateThread(GetCurrentThread());
	DetourAttach(&reinterpret_cast<PVOID&>(v_Jump), h_Jump);
	const LONG nError = DetourTransactionCommit();
	S30Log("[DODGE] Jump %s\n", nError == NO_ERROR ? "hooked" : "FAILED");
	return nError == NO_ERROR;
}
