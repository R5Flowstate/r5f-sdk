//=============================================================================//
//
// Purpose: Client aim-assist retail parity -- playlist PLV input filters, L2
// magnet input gate, 0.30 magnet playlist-miss, and the playlist-gated player
// strength sliders.
//
//=============================================================================//
#include "core/stdafx.h"
#include "tier0/module.h"
#include "tier0/memory_patch.h"
#include "tier1/cvar.h"
#include "game/client/aimassist.h"

//-----------------------------------------------------------------------------
static ConVar bridge_aimassist("bridge_aimassist", "1", FCVAR_RELEASE,
	"Master enable for client aim-assist parity.");
static ConVar bridge_aimassist_magnet("bridge_aimassist_magnet", "1", FCVAR_RELEASE | FCVAR_CHEAT,
	"Magnet playlist-miss 0.30 (0 = stock 0.40).");
static ConVar bridge_aimassist_plv("bridge_aimassist_plv", "1", FCVAR_RELEASE | FCVAR_CHEAT,
	"Playlist PLV input filters and L2 magnet input gate (0 = stock per-axis gate, no filters).");

static ConVar gamepad_custom_assist_strength("gamepad_custom_assist_strength", "1.0",
	FCVAR_RELEASE | FCVAR_ARCHIVE,
	"Hip-fire aim assist strength multiplier. Applied only where the playlist "
	"sets aimassist_player_tune_allowed 1, clamped to its min/max.", true, 0.0f, true, 2.0f);
static ConVar gamepad_custom_assist_strength_ads("gamepad_custom_assist_strength_ads", "1.0",
	FCVAR_RELEASE | FCVAR_ARCHIVE,
	"ADS aim assist strength multiplier. Same playlist gate as the hip value.",
	true, 0.0f, true, 2.0f);

static ConVar sdk_aimassist_diag("sdk_aimassist_diag", "0", FCVAR_DEVELOPMENTONLY,
	"[AA] log PLV params, filter state and gate decisions. 0=off.");

//-----------------------------------------------------------------------------
static constexpr ptrdiff_t kAAMoveX = 0x184; // move axes read by the magnet input gate
static constexpr ptrdiff_t kAAMoveY = 0x188;
static constexpr ptrdiff_t kPlayerAds = 0x1BE1;

// Compose tail: `mulss xmm8, xmm15` / `mulss xmm10, xmm15` scale the curved
// pitch/yaw stick by the dampen factor. rbx = aim-assist state, xmm9 =
// frametime; xmm0/xmm1 are live across the site.
static constexpr ptrdiff_t kComposeSiteOff = 0x19;
static constexpr size_t kComposeSiteLen = 10;
static const uint8_t s_composeSiteBytes[kComposeSiteLen] =
	{ 0xF3, 0x45, 0x0F, 0x59, 0xC7, 0xF3, 0x45, 0x0F, 0x59, 0xD7 };

// `cvtsd2ss xmm1, xmm0; jmp +8; movss xmm1, [rip+miss]` inside the magnet scale.
static const uint8_t s_missSeq[] =
	{ 0x0F, 0x57, 0xC9, 0xF2, 0x0F, 0x5A, 0xC8, 0xEB, 0x08, 0xF3, 0x0F, 0x10, 0x0D };
static constexpr size_t kMissMovssOff = 9;
static constexpr size_t kMissScanLen = 0x253;
static constexpr int kMissSites = 2;
static constexpr float kMissStock = 0.40f;
static constexpr float kMissRetail = 0.30f;

// Playlist-miss defaults for the PLV keys.
static constexpr bool kPlvEnabledMiss = false;
static constexpr bool kPlvAimMiss = true;
static constexpr float kPlvAimCoeffMiss = 0.08f;
static constexpr bool kPlvMoveMiss = false;
static constexpr float kPlvMoveCoeffMiss = 0.1f;
static constexpr bool kPlvFinalMiss = false;
static constexpr float kPlvFinalCoeffMiss = 0.02f;
static constexpr bool kPlvThreshAimMiss = true;
static constexpr float kPlvThreshAimCoeffMiss = 0.05f;
static constexpr bool kPlvThreshMoveMiss = false;
static constexpr float kPlvThreshMoveCoeffMiss = 0.05f;
static constexpr float kInputThreshLookMiss = 0.03f;
static constexpr float kInputThreshMoveMiss = 0.10f;

//-----------------------------------------------------------------------------
typedef float (*AimAssist_GetRawMagnetScaleFn)(void* player, float k);
typedef float* (*AimAssist_ApplyFn)(void* aa, void* player, float* target,
	float* a3, float lookPitch, float lookYaw, float frametime, float coincidence, float* out);
typedef char (*PlaylistVarOnFn)(const char* name, char miss);
typedef __int64 (*PlaylistGetCurrentVarFn)(__int64 thisptr, const char* name);

static AimAssist_GetRawMagnetScaleFn v_AimAssist_GetRawMagnetScale = nullptr;
static AimAssist_ApplyFn v_AimAssist_Apply = nullptr;
static PlaylistVarOnFn v_PlaylistVarOn = nullptr;
static PlaylistGetCurrentVarFn v_PlaylistGetCurrentVar = nullptr;

static uint8_t* s_pScaleFn = nullptr;
static uint8_t* s_pComposeSite = nullptr;
static uint8_t* s_pComposeStub = nullptr;
static uint8_t* s_pMissDisp[kMissSites] = {};
static int32_t s_nMissDispOrig[kMissSites] = {};
static float* s_pMissValue = nullptr;

static bool s_bInApply = false;

//-----------------------------------------------------------------------------
// Single-pole RC low-pass. The first sample starts from zero; state is never
// reset, matching the engine filter it replaces.
//-----------------------------------------------------------------------------
struct AimAssistRC_t
{
	float m_flOut;
	bool m_bPrimed;
};

static float AimAssistRC_Step(AimAssistRC_t& rc, const float flIn, const float flDt, const float flRC)
{
	const float flDenom = flDt + flRC;
	const float flAlpha = flDenom > 0.0f ? flDt / flDenom : 1.0f;
	if (rc.m_bPrimed)
		rc.m_flOut = (1.0f - flAlpha) * rc.m_flOut + flIn * flAlpha;
	else
		rc.m_flOut = flIn * flAlpha;
	rc.m_bPrimed = true;
	return rc.m_flOut;
}

struct AimAssistPlv_t
{
	bool m_bEnabled;
	bool m_bAim;
	float m_flAimCoeff;
	bool m_bMove;
	float m_flMoveCoeff;
	bool m_bFinal;
	float m_flFinalCoeff;
	bool m_bThreshAim;
	float m_flThreshAimCoeff;
	bool m_bThreshMove;
	float m_flThreshMoveCoeff;
	float m_flInputLook;
	float m_flInputMove;
};

static AimAssistPlv_t s_plv = {};
static bool s_bPlvLoaded = false;
static unsigned int s_nPlvCache = 0;
static bool s_bPlvAnnounced = false;

static AimAssistRC_t s_rcAimYaw = {}, s_rcAimPitch = {};
static AimAssistRC_t s_rcFinalYaw = {}, s_rcFinalPitch = {};
static AimAssistRC_t s_rcThreshYaw = {}, s_rcThreshPitch = {};
static AimAssistRC_t s_rcThreshMoveY = {}, s_rcThreshMoveX = {};
static AimAssistRC_t s_rcMoveYaw = {}, s_rcMovePitch = {};

// Gate inputs produced by this frame's compose for the magnet call that follows.
static bool s_bComposeValid = false;
static float s_flGateLookYaw = 0.0f;
static float s_flGateLookPitch = 0.0f;
static bool s_bGateMoveFiltered = false;
static float s_flGateMoveX = 0.0f;
static float s_flGateMoveY = 0.0f;
static float s_flComposeDt = 0.0f;
static bool s_bMagnetRan = false;

static bool s_bTuneAllowed = false;
static float s_flTuneMin = 0.5f;
static float s_flTuneMax = 1.0f;
static unsigned int s_nTuneCache = 0;
static bool s_bTuneLogged = false;

static int s_nDiag = 0;

//-----------------------------------------------------------------------------
static bool AimAssistOn(void)
{
	return bridge_aimassist.GetBool();
}

static bool AimAssistPlvOn(void)
{
	return AimAssistOn() && bridge_aimassist_plv.GetBool() && s_bPlvLoaded;
}

static const char* PlaylistVarString(const char* const pszName)
{
	if (!v_PlaylistGetCurrentVar || !pszName)
		return nullptr;
	return reinterpret_cast<const char*>(v_PlaylistGetCurrentVar(0, pszName));
}

static bool PlaylistVarBool(const char* const pszName, const bool bMiss)
{
	if (v_PlaylistVarOn)
		return v_PlaylistVarOn(pszName, bMiss ? 1 : 0) != 0;
	const char* const psz = PlaylistVarString(pszName);
	if (!psz || !psz[0])
		return bMiss;
	return atof(psz) != 0.0 || _stricmp(psz, "true") == 0;
}

static float PlaylistVarFloat(const char* const pszName, const float flMiss)
{
	const char* const psz = PlaylistVarString(pszName);
	if (!psz || !psz[0])
		return flMiss;
	return static_cast<float>(atof(psz));
}

static bool DiagSample(void)
{
	if (!sdk_aimassist_diag.GetBool())
		return false;
	++s_nDiag;
	return s_nDiag <= 8 || (s_nDiag & 127) == 0;
}

static void AimAssistMiss_Update(void)
{
	if (s_pMissValue)
		*s_pMissValue = (AimAssistOn() && bridge_aimassist_magnet.GetBool()) ? kMissRetail : kMissStock;
}

static void AimAssistPlv_Refresh(void)
{
	if ((s_nPlvCache++ & 31) != 0)
		return;

	AimAssistPlv_t& p = s_plv;
	p.m_bEnabled = PlaylistVarBool("aimassist_filter_plv_enabled", kPlvEnabledMiss);
	p.m_bAim = PlaylistVarBool("aimassist_filter_plv_aim_enabled", kPlvAimMiss);
	p.m_flAimCoeff = PlaylistVarFloat("aimassist_filter_plv_aim_coefficient", kPlvAimCoeffMiss);
	p.m_bMove = PlaylistVarBool("aimassist_filter_plv_movement_enabled", kPlvMoveMiss);
	p.m_flMoveCoeff = PlaylistVarFloat("aimassist_filter_plv_movement_coefficient", kPlvMoveCoeffMiss);
	p.m_bFinal = PlaylistVarBool("aimassist_filter_plv_final_enabled", kPlvFinalMiss);
	p.m_flFinalCoeff = PlaylistVarFloat("aimassist_filter_plv_final_coefficient", kPlvFinalCoeffMiss);
	p.m_bThreshAim = PlaylistVarBool("aimassist_filter_plv_threshold_aim_enabled", kPlvThreshAimMiss);
	p.m_flThreshAimCoeff = PlaylistVarFloat("aimassist_filter_plv_threshold_aim_coefficient", kPlvThreshAimCoeffMiss);
	p.m_bThreshMove = PlaylistVarBool("aimassist_filter_plv_threshold_movement_enabled", kPlvThreshMoveMiss);
	p.m_flThreshMoveCoeff = PlaylistVarFloat("aimassist_filter_plv_threshold_movement_coefficient", kPlvThreshMoveCoeffMiss);
	p.m_flInputLook = PlaylistVarFloat("aimassist_magnet_plv_inputThresholdLook", kInputThreshLookMiss);
	p.m_flInputMove = PlaylistVarFloat("aimassist_magnet_plv_inputThresholdMove", kInputThreshMoveMiss);
	s_bPlvLoaded = true;

	if (!s_bPlvAnnounced || sdk_aimassist_diag.GetBool())
	{
		if (!s_bPlvAnnounced || DiagSample())
			Msg(eDLL_T::CLIENT, "[AA] plv on=%d aim=%d/%.3f final=%d/%.3f thrAim=%d/%.3f "
				"thrMove=%d/%.3f move=%d/%.3f gate=%.3f/%.3f miss=%.2f\n",
				p.m_bEnabled, p.m_bAim, p.m_flAimCoeff, p.m_bFinal, p.m_flFinalCoeff,
				p.m_bThreshAim, p.m_flThreshAimCoeff, p.m_bThreshMove, p.m_flThreshMoveCoeff,
				p.m_bMove, p.m_flMoveCoeff, p.m_flInputLook, p.m_flInputMove,
				s_pMissValue ? *s_pMissValue : -1.0f);
		s_bPlvAnnounced = true;
	}
}

static void AimAssistTune_Refresh(void)
{
	if ((s_nTuneCache++ & 31) != 0)
		return;

	const bool bWas = s_bTuneAllowed;
	s_bTuneAllowed = PlaylistVarBool("aimassist_player_tune_allowed", false);
	s_flTuneMin = PlaylistVarFloat("aimassist_player_tune_min", 0.5f);
	s_flTuneMax = PlaylistVarFloat("aimassist_player_tune_max", 1.0f);
	if (s_flTuneMin < 0.0f)
		s_flTuneMin = 0.0f;
	if (s_flTuneMax > 2.0f)
		s_flTuneMax = 2.0f;
	if (s_flTuneMax < s_flTuneMin)
		s_flTuneMax = s_flTuneMin;

	if (sdk_aimassist_diag.GetBool() && (!s_bTuneLogged || bWas != s_bTuneAllowed))
	{
		s_bTuneLogged = true;
		Warning(eDLL_T::CLIENT, "[AA] tune allowed=%d min=%.2f max=%.2f user=%.2f/%.2f\n",
			s_bTuneAllowed ? 1 : 0, s_flTuneMin, s_flTuneMax,
			gamepad_custom_assist_strength.GetFloat(),
			gamepad_custom_assist_strength_ads.GetFloat());
	}
}

static float AimAssistTune_Scale(const bool bAds)
{
	if (!s_bTuneAllowed)
		return 1.0f;
	float f = bAds ? gamepad_custom_assist_strength_ads.GetFloat()
		: gamepad_custom_assist_strength.GetFloat();
	if (f < s_flTuneMin)
		f = s_flTuneMin;
	if (f > s_flTuneMax)
		f = s_flTuneMax;
	return f;
}

static bool PlayerAds(void* const pPlayer)
{
	if (!pPlayer)
		return false;
	return static_cast<uint8_t*>(pPlayer)[kPlayerAds] != 0;
}

//-----------------------------------------------------------------------------
// Purpose: called from the compose-site stub once per look compose.
// io = { yaw, pitch, dampen, frametime } on entry; { yaw, pitch } on exit.
//-----------------------------------------------------------------------------
static void AimAssist_ComposeSite(float* const io, void* const pAA)
{
	const float flDt = io[3];

	// The previous compose skipped the magnet: the output filter still advances on zero.
	if (s_bComposeValid && !s_bMagnetRan && AimAssistPlvOn() && s_plv.m_bEnabled && s_plv.m_bMove)
	{
		AimAssistRC_Step(s_rcMoveYaw, 0.0f, s_flComposeDt, s_plv.m_flMoveCoeff);
		AimAssistRC_Step(s_rcMovePitch, 0.0f, s_flComposeDt, s_plv.m_flMoveCoeff);
	}

	AimAssistMiss_Update();
	if (AimAssistOn())
	{
		AimAssistPlv_Refresh();
		AimAssistTune_Refresh();
	}

	s_bComposeValid = false;
	s_bMagnetRan = false;
	s_flComposeDt = flDt;

	if (!AimAssistPlvOn())
	{
		io[0] *= io[2];
		io[1] *= io[2];
		return;
	}

	const AimAssistPlv_t& p = s_plv;
	const float flRemove = 1.0f - io[2];
	float flYawRemoved = flRemove * io[0];
	float flPitchRemoved = flRemove * io[1];
	if (!p.m_bEnabled)
	{
		io[0] -= flYawRemoved;
		io[1] -= flPitchRemoved;
		return;
	}

	if (p.m_bAim)
	{
		flYawRemoved = AimAssistRC_Step(s_rcAimYaw, flYawRemoved, flDt, p.m_flAimCoeff);
		flPitchRemoved = AimAssistRC_Step(s_rcAimPitch, flPitchRemoved, flDt, p.m_flAimCoeff);
	}
	const float flYaw = io[0] - flYawRemoved;
	const float flPitch = io[1] - flPitchRemoved;

	io[0] = flYaw;
	io[1] = flPitch;
	if (p.m_bFinal)
	{
		io[0] = AimAssistRC_Step(s_rcFinalYaw, flYaw, flDt, p.m_flFinalCoeff);
		io[1] = AimAssistRC_Step(s_rcFinalPitch, flPitch, flDt, p.m_flFinalCoeff);
	}

	s_bComposeValid = true;
	s_flGateLookYaw = 0.0f;
	s_flGateLookPitch = 0.0f;
	if (p.m_bThreshAim)
	{
		s_flGateLookYaw = AimAssistRC_Step(s_rcThreshYaw, flYaw, flDt, p.m_flThreshAimCoeff);
		s_flGateLookPitch = AimAssistRC_Step(s_rcThreshPitch, flPitch, flDt, p.m_flThreshAimCoeff);
	}

	s_bGateMoveFiltered = false;
	if (p.m_bThreshMove && pAA)
	{
		const uint8_t* const aa = static_cast<const uint8_t*>(pAA);
		s_flGateMoveY = AimAssistRC_Step(s_rcThreshMoveY,
			*reinterpret_cast<const float*>(aa + kAAMoveY), flDt, p.m_flThreshMoveCoeff);
		s_flGateMoveX = AimAssistRC_Step(s_rcThreshMoveX,
			*reinterpret_cast<const float*>(aa + kAAMoveX), flDt, p.m_flThreshMoveCoeff);
		s_bGateMoveFiltered = true;
	}
}

//-----------------------------------------------------------------------------
static float Hook_GetRawMagnetScale(void* pPlayer, float k)
{
	const float v = v_AimAssist_GetRawMagnetScale(pPlayer, k);
	if (!AimAssistOn() || !s_bInApply || !pPlayer)
		return v;
	return v * AimAssistTune_Scale(PlayerAds(pPlayer));
}

static float* Hook_Apply(void* pAA, void* pPlayer, float* pTarget, float* a3,
	float lookPitch, float lookYaw, float frametime, float coincidence, float* pOut)
{
	s_bInApply = true;
	s_bMagnetRan = true;
	if (!s_pComposeStub && AimAssistOn())
	{
		AimAssistMiss_Update();
		AimAssistPlv_Refresh();
		AimAssistTune_Refresh();
	}

	float saveMX = 0.0f;
	float saveMY = 0.0f;
	bool bMoveZeroed = false;
	const bool bPlv = AimAssistPlvOn() && pAA;
	if (bPlv)
	{
		const AimAssistPlv_t& p = s_plv;
		const bool bFiltered = p.m_bEnabled && s_bComposeValid;
		const float gp = (bFiltered && p.m_bThreshAim) ? s_flGateLookPitch : lookPitch;
		const float gy = (bFiltered && p.m_bThreshAim) ? s_flGateLookYaw : lookYaw;

		uint8_t* const aa = static_cast<uint8_t*>(pAA);
		saveMX = *reinterpret_cast<float*>(aa + kAAMoveX);
		saveMY = *reinterpret_cast<float*>(aa + kAAMoveY);
		const float mx = (bFiltered && s_bGateMoveFiltered) ? s_flGateMoveX : saveMX;
		const float my = (bFiltered && s_bGateMoveFiltered) ? s_flGateMoveY : saveMY;

		const bool bLookQuiet = (gp * gp + gy * gy) <= (p.m_flInputLook * p.m_flInputLook);
		const bool bMoveQuiet = (mx * mx + my * my) <= (p.m_flInputMove * p.m_flInputMove);

		// The engine gate only reads these as a per-axis box; feed it values that
		// reproduce the L2 decision and leave its other conditions untouched.
		if (bLookQuiet && bMoveQuiet)
		{
			lookPitch = 0.0f;
			lookYaw = 0.0f;
			*reinterpret_cast<float*>(aa + kAAMoveX) = 0.0f;
			*reinterpret_cast<float*>(aa + kAAMoveY) = 0.0f;
			bMoveZeroed = true;
		}
		else
		{
			lookPitch = 1.0f;
			lookYaw = 0.0f;
		}

		if (DiagSample())
			Warning(eDLL_T::CLIENT, "[AA] gate look=%.4f,%.4f move=%.3f,%.3f quiet=%d/%d\n",
				gp, gy, mx, my, bLookQuiet ? 1 : 0, bMoveQuiet ? 1 : 0);
	}

	float* const pRet = v_AimAssist_Apply(pAA, pPlayer, pTarget, a3,
		lookPitch, lookYaw, frametime, coincidence, pOut);

	if (bMoveZeroed)
	{
		uint8_t* const aa = static_cast<uint8_t*>(pAA);
		*reinterpret_cast<float*>(aa + kAAMoveX) = saveMX;
		*reinterpret_cast<float*>(aa + kAAMoveY) = saveMY;
	}

	if (bPlv && s_plv.m_bEnabled && s_plv.m_bMove && pOut)
	{
		pOut[0] = AimAssistRC_Step(s_rcMoveYaw, pOut[0], frametime, s_plv.m_flMoveCoeff);
		pOut[1] = AimAssistRC_Step(s_rcMovePitch, pOut[1], frametime, s_plv.m_flMoveCoeff);
	}

	s_bInApply = false;
	return pRet;
}

//-----------------------------------------------------------------------------
// Purpose: emit the compose-site stub. Saves xmm0/xmm1, passes
// { xmm10, xmm8, xmm15, xmm9 } by pointer with rbx, reloads xmm10/xmm8.
//-----------------------------------------------------------------------------
static uint8_t* EmitBytes(uint8_t* p, const void* const pSrc, const size_t n)
{
	memcpy(p, pSrc, n);
	return p + n;
}

static bool AimAssist_InstallComposeSite(void)
{
	if (!s_pComposeSite || s_pComposeStub)
		return s_pComposeStub != nullptr;
	if (memcmp(s_pComposeSite, s_composeSiteBytes, kComposeSiteLen) != 0)
	{
		Warning(eDLL_T::CLIENT, "[AA] compose site bytes differ -- PLV filters off\n");
		return false;
	}

	uint8_t* const pStub = Mem_AllocNearModule(g_GameDll, 128);
	if (!pStub)
	{
		Warning(eDLL_T::CLIENT, "[AA] compose stub alloc failed -- PLV filters off\n");
		return false;
	}

	static const uint8_t s_head[] =
	{
		0x48, 0x83, 0xEC, 0x70,                         // sub rsp, 70h
		0xF3, 0x44, 0x0F, 0x11, 0x54, 0x24, 0x20,       // movss [rsp+20h], xmm10
		0xF3, 0x44, 0x0F, 0x11, 0x44, 0x24, 0x24,       // movss [rsp+24h], xmm8
		0xF3, 0x44, 0x0F, 0x11, 0x7C, 0x24, 0x28,       // movss [rsp+28h], xmm15
		0xF3, 0x44, 0x0F, 0x11, 0x4C, 0x24, 0x2C,       // movss [rsp+2Ch], xmm9
		0x0F, 0x11, 0x44, 0x24, 0x30,                   // movups [rsp+30h], xmm0
		0x0F, 0x11, 0x4C, 0x24, 0x40,                   // movups [rsp+40h], xmm1
		0x48, 0x8D, 0x4C, 0x24, 0x20,                   // lea rcx, [rsp+20h]
		0x48, 0x89, 0xDA,                               // mov rdx, rbx
		0x48, 0xB8,                                     // mov rax, imm64
	};
	static const uint8_t s_tail[] =
	{
		0xFF, 0xD0,                                     // call rax
		0xF3, 0x44, 0x0F, 0x10, 0x54, 0x24, 0x20,       // movss xmm10, [rsp+20h]
		0xF3, 0x44, 0x0F, 0x10, 0x44, 0x24, 0x24,       // movss xmm8, [rsp+24h]
		0x0F, 0x10, 0x44, 0x24, 0x30,                   // movups xmm0, [rsp+30h]
		0x0F, 0x10, 0x4C, 0x24, 0x40,                   // movups xmm1, [rsp+40h]
		0x48, 0x83, 0xC4, 0x70,                         // add rsp, 70h
		0xE9,                                           // jmp rel32
	};

	uint8_t* p = pStub;
	p = EmitBytes(p, s_head, sizeof(s_head));
	const uint64_t fn = reinterpret_cast<uint64_t>(&AimAssist_ComposeSite);
	p = EmitBytes(p, &fn, sizeof(fn));
	p = EmitBytes(p, s_tail, sizeof(s_tail));
	const int32_t back = static_cast<int32_t>((s_pComposeSite + kComposeSiteLen) - (p + 4));
	p = EmitBytes(p, &back, sizeof(back));
	DWORD oldProt = 0;
	if (!VirtualProtect(pStub, 128, PAGE_EXECUTE_READ, &oldProt))
	{
		VirtualFree(pStub, 0, MEM_RELEASE);
		Warning(eDLL_T::CLIENT, "[AA] compose stub protect failed -- PLV filters off\n");
		return false;
	}
	FlushInstructionCache(GetCurrentProcess(), pStub, static_cast<size_t>(p - pStub));

	uint8_t patch[kComposeSiteLen];
	memset(patch, 0x90, sizeof(patch));
	patch[0] = 0xE9;
	const int32_t to = static_cast<int32_t>(pStub - (s_pComposeSite + 5));
	memcpy(patch + 1, &to, sizeof(to));
	if (!Mem_PatchCode(s_pComposeSite, patch, sizeof(patch)))
	{
		VirtualFree(pStub, 0, MEM_RELEASE);
		Warning(eDLL_T::CLIENT, "[AA] compose site patch failed -- PLV filters off\n");
		return false;
	}

	s_pComposeStub = pStub;
	return true;
}

static void AimAssist_RemoveComposeSite(void)
{
	if (!s_pComposeStub || !s_pComposeSite)
		return;
	Mem_PatchCode(s_pComposeSite, s_composeSiteBytes, kComposeSiteLen);
	VirtualFree(s_pComposeStub, 0, MEM_RELEASE);
	s_pComposeStub = nullptr;
}

//-----------------------------------------------------------------------------
// Purpose: point the magnet scale's playlist-miss loads at our own float.
//-----------------------------------------------------------------------------
static bool AimAssist_InstallMiss(void)
{
	if (!s_pScaleFn || s_pMissValue)
		return s_pMissValue != nullptr;

	uint8_t* sites[kMissSites] = {};
	int nSites = 0;
	for (size_t i = 0; i + sizeof(s_missSeq) + 4 <= kMissScanLen; ++i)
	{
		if (memcmp(s_pScaleFn + i, s_missSeq, sizeof(s_missSeq)) != 0)
			continue;
		uint8_t* const pMovss = s_pScaleFn + i + kMissMovssOff;
		int32_t disp = 0;
		memcpy(&disp, pMovss + 4, sizeof(disp));
		const float* const pConst = reinterpret_cast<const float*>(pMovss + 8 + disp);
		if (*pConst != kMissStock)
			continue;
		if (nSites < kMissSites)
			sites[nSites] = pMovss + 4;
		++nSites;
	}
	if (nSites != kMissSites)
	{
		Warning(eDLL_T::CLIENT, "[AA] magnet miss sites=%d (want %d) -- miss stays 0.40\n",
			nSites, kMissSites);
		return false;
	}

	float* const pValue = reinterpret_cast<float*>(Mem_AllocNearModule(g_GameDll, 16));
	if (!pValue)
	{
		Warning(eDLL_T::CLIENT, "[AA] magnet miss alloc failed -- miss stays 0.40\n");
		return false;
	}
	*pValue = kMissRetail;

	for (int i = 0; i < kMissSites; ++i)
	{
		memcpy(&s_nMissDispOrig[i], sites[i], sizeof(int32_t));
		const int32_t disp = static_cast<int32_t>(reinterpret_cast<uint8_t*>(pValue) - (sites[i] + 4));
		if (!Mem_PatchCode(sites[i], &disp, sizeof(disp)))
		{
			for (int j = 0; j < i; ++j)
				Mem_PatchCode(s_pMissDisp[j], &s_nMissDispOrig[j], sizeof(int32_t));
			VirtualFree(pValue, 0, MEM_RELEASE);
			Warning(eDLL_T::CLIENT, "[AA] magnet miss patch failed -- miss stays 0.40\n");
			return false;
		}
		s_pMissDisp[i] = sites[i];
	}

	s_pMissValue = pValue;
	AimAssistMiss_Update();
	return true;
}

static void AimAssist_RemoveMiss(void)
{
	if (!s_pMissValue)
		return;
	for (int i = 0; i < kMissSites; ++i)
	{
		if (s_pMissDisp[i])
			Mem_PatchCode(s_pMissDisp[i], &s_nMissDispOrig[i], sizeof(int32_t));
		s_pMissDisp[i] = nullptr;
	}
	VirtualFree(s_pMissValue, 0, MEM_RELEASE);
	s_pMissValue = nullptr;
}

//-----------------------------------------------------------------------------
void VAimAssist::GetAdr(void) const
{
	LogFunAdr("AimAssist_GetRawMagnetScale", v_AimAssist_GetRawMagnetScale);
	LogFunAdr("AimAssist_Apply", v_AimAssist_Apply);
	LogFunAdr("AimAssist_ComposeSite", s_pComposeSite);
	LogFunAdr("PlaylistVarOn", v_PlaylistVarOn);
	LogFunAdr("PlaylistGetCurrentVar", v_PlaylistGetCurrentVar);
}

void VAimAssist::GetFun(void) const
{
	Module_FindPattern(g_GameDll,
		"40 57 48 83 EC ?? 0F 29 74 24 ?? 48 8B F9 0F 29 7C 24 ?? "
		"44 0F 29 44 24")
		.GetPtr(v_AimAssist_GetRawMagnetScale);
	s_pScaleFn = reinterpret_cast<uint8_t*>(v_AimAssist_GetRawMagnetScale);

	Module_FindPattern(g_GameDll,
		"40 55 53 56 57 48 8D AC 24 ?? ?? ?? ?? B8")
		.GetPtr(v_AimAssist_Apply);

	CMemory site = Module_FindPattern(g_GameDll,
		"48 8B CF E8 ?? ?? ?? ?? 48 8B B4 24 ?? ?? ?? ?? F3 0F 10 8C 24 ?? ?? ?? ?? "
		"F3 45 0F 59 C7 F3 45 0F 59 D7");
	if (site)
		s_pComposeSite = site.Offset(kComposeSiteOff).RCast<uint8_t*>();

	Module_FindPattern(g_GameDll,
		"40 53 48 83 EC ?? 4C 8B C9 0F B6 DA")
		.GetPtr(v_PlaylistVarOn);

	Module_FindPattern(g_GameDll,
		"48 8B 0D ?? ?? ?? ?? 48 85 C9 75 03 33 C0 C3 4C 8B 05 ?? ?? ?? ?? "
		"4C 8B CA 48 8B 15 ?? ?? ?? ?? E9")
		.GetPtr(v_PlaylistGetCurrentVar);

	if (!v_AimAssist_GetRawMagnetScale)
		Warning(eDLL_T::CLIENT, "[AA] magnet scale pattern unresolved\n");
	if (!v_AimAssist_Apply)
		Warning(eDLL_T::CLIENT, "[AA] magnet apply pattern unresolved\n");
	if (!s_pComposeSite)
		Warning(eDLL_T::CLIENT, "[AA] compose site pattern unresolved -- PLV filters off\n");
	if (!v_PlaylistVarOn)
		Warning(eDLL_T::CLIENT, "[AA] playlist var helper unresolved\n");
	if (!v_PlaylistGetCurrentVar)
		Warning(eDLL_T::CLIENT, "[AA] playlist current-var getter unresolved -- PLV uses miss defaults\n");
}

void VAimAssist::Detour(const bool bAttach) const
{
	if (!bAttach)
	{
		AimAssist_RemoveComposeSite();
		AimAssist_RemoveMiss();
	}

	if (v_AimAssist_GetRawMagnetScale)
		DetourSetup(&v_AimAssist_GetRawMagnetScale, &Hook_GetRawMagnetScale, bAttach);
	if (v_AimAssist_Apply)
		DetourSetup(&v_AimAssist_Apply, &Hook_Apply, bAttach);

	if (!bAttach)
		return;

	const bool bMiss = AimAssist_InstallMiss();
	const bool bSite = v_AimAssist_Apply && AimAssist_InstallComposeSite();
	Msg(eDLL_T::CLIENT, "[AA] aim assist attached (scale=%d apply=%d compose=%d miss=%d)\n",
		v_AimAssist_GetRawMagnetScale ? 1 : 0, v_AimAssist_Apply ? 1 : 0,
		bSite ? 1 : 0, bMiss ? 1 : 0);
}
