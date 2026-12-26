//=============================================================================//
//
// Purpose: the engine's clc_Move to the S3 dedi.
//
// S30.1 facts:
//   0x2F5320  ClWriteMoveCmds (the S21 SDK's signature): builds a clc_Move on
//             its stack (vtable from the lea at +0x5D: 0x17F0430) -- backup
//             count +0x20 (<= 7), new count +0x24 (<= 15), bf_write at +0x70
//             (data +0x70, current bit +0x80) -- fills it through the client's
//             usercmd delta writer, the first command against a reset command,
//             and sends it with CNetChan::SendNetMsg 0x2A03D0 (chan, msg, reliable, voice).
//   0xB9E820  WriteUsercmd(buf, to, from): S21's field order (the S21 bridge's
//             S21Bridge_ParseS21Cmd) except: no view spring roll after the two
//             spring floats, no impulse before weaponSelect, weaponCustomActivity
//             12 bits (S21 11), the two vector groups after the camera override
//             are nested (the second only written when the first is), a third
//             vector group follows them, and a bit sits between the bullet-trace
//             placeholder and frametime. 0xB9DD00 is S21's normalized-float delta,
//             0xB9DC80 S21's signed delta (N-bit two's complement), 0xB9E560 the
//             reset command (S21's ResetToNullCmd values).
// The dedi side is S21Bridge_EmitS3Cmd with the S21 bridge's default levers.
//
//=============================================================================//
#include <windows.h>
#include <cstdint>
#include <cstring>
#include <cstdio>
#include <cmath>
#include "thirdparty/detours/include/detours.h"
#include "bridge_usercmd.h"
#include "concommand.h"
#include "bridge_c2s.h"
#include "bridge_netchan.h"
#include "bridge_bits.h"
#include "bridge_worldextent.h"
#include "bridge_noclip.h"
#include "s30_entity.h"
#include "s30_log.h"
#include "s30_pattern.h"

static const char* const s_pszPatternWriteMoveCmds = "48 89 5C 24 ?? 48 89 6C 24 ?? 56 41 56 41 57 B8";
static const char* const s_pszPatternSendNetMsg =
	"48 89 54 24 10 55 53 56 57 41 55 41 56 41 57 48 8D AC 24 ?? ?? ?? ?? B8 ?? ?? ?? ?? E8 ?? ?? ?? ?? 48 2B E0 83 B9 ?? ?? ?? ?? 00";
// FireWeaponBolt: mov eax, [command seed]; lea rdx, [spread seed key]; the MD5 setup.
static const char* const s_pszPatternSpreadSeedKey =
	"8B 05 ?? ?? ?? ?? 48 8D 15 ?? ?? ?? ?? 41 B8 08 00 00 00 89 45 78 48 8D 4D 80 C7 45 80 01 23 45 67";
static uint64_t* s_pSpreadSeedKey = nullptr;
static const int s_nMoveVtableLea = 0x5D; // lea rax, [rip+vtable] in ClWriteMoveCmds (7 bytes)

// clc_Move (S30.1)
static const int MOVE_BACKUP = 0x20;
static const int MOVE_NEW = 0x24;
static const int MOVE_DATA = 0x70;
static const int MOVE_CURBIT = 0x80;

static const int kS3ClcMove = 46;

// WriteUsercmd(buf, to, from).
static const char* const s_pszPatternWriteUsercmd =
	"48 89 5C 24 08 4C 89 44 24 18 55 56 57 41 54 41 55 41 56 41 57 48 8B EC 48 83 EC 40 41 8B 00 4D 8B F8 44 8B 1A FF C0";

typedef bool (*SendNetMsg_t)(void* pChan, void* pMsg, bool bReliable, bool bVoice);
static SendNetMsg_t v_SendNetMsg = nullptr;
static const void* s_pMoveVtable = nullptr;

//-----------------------------------------------------------------------------
// User command state (the S21 bridge's S21BridgeCmd::State)
//-----------------------------------------------------------------------------
struct UserCmd_t
{
	uint32_t commandNumber;
	float snapshotInterpAcc;
	float commandTime;
	float viewAngles[3];
	float viewSpringCorr[2];
	float forwardmove, sidemove, upmove;
	float leftTrigger, rightTrigger;
	uint32_t buttons;
	int32_t weaponSelect;
	int32_t weaponSelectType;
	uint32_t realtimeWeaponMod;
	uint8_t weaponToggleAkimbo;
	int32_t weaponCustomActivity;
	uint32_t meleetarget;
	uint8_t controllerMode, vehicleCameraControls, updateCycleWeapon;
	uint8_t hasWrittenAngle[3];
	uint8_t startEnergize;
	bool oplValid;       // holding an object-placement weapon this command
	uint32_t oplWeapon;  // its handle
	bool ziplinePresent;
	uint32_t ziplineHandle;
	uint32_t ziplineFloats[13];
	struct Ping_t
	{
		bool bPresent;
		uint32_t nType;
		uint32_t longs[4];
		int nCoordBit, nCoordBits; // BitVec3Coord, copied as is from the source batch
	} pings[4];
	uint8_t respawnInputDebounce, queuePrimaryAttack;
	bool useCameraOverride;
	float cameraFloats[6];
	bool hasThirdPersonAttackFocus;
	float thirdPersonFocus[3];
	bool hasKnockBack;
	float knockBackPos[3];
	bool hasExtraVector; // S30's third vector group: no S3 field
	float extraVector[3];
	uint8_t skydiveUnfollow;
	uint32_t baseSnapshotTickCount;
	uint32_t predictedServerEventAck;
	uint8_t extraFlag; // S30's bit before frametime: no S3 field
	float frametime;
};

//-----------------------------------------------------------------------------
// Object placement pose trailer
//-----------------------------------------------------------------------------
// The dedi's converted collision can disagree with this client's, so the held
// hologram's entrance and exit ride each command after its body. The pose is
// captured the first time a command number is seen, so backup copies resend it.
// C_WeaponX object-placement block.
static constexpr uintptr_t kWeapOplHasValidSpot = 0x2FF8;
static constexpr uintptr_t kWeapOplOrigin = 0x2FFC;
static constexpr uintptr_t kWeapOplAngles = 0x3008;
static constexpr uintptr_t kWeapOplSpecialOrigin = 0x3038;
static constexpr uintptr_t kWeapOplSpecialAngles = 0x3044;
static constexpr uintptr_t kWeapOplSpecialResult = 0x3050;

struct OplCmdPose_t
{
	uint32_t commandNumber;
	bool present;
	float pose[12]; // entrance origin, entrance angles, exit origin, exit angles
};

static OplCmdPose_t s_oplCmdPose[128];
static uint32_t s_nOplMaxCmd = 0;
static volatile bool s_bOplPoseWire = false;
static bool s_bOplTrailerThisMove = false;
static float* s_pflOplProbe = nullptr;
static int s_nOplProbeLines = 0;

void S30Usercmd_SetOplPoseWire(bool bOn)
{
	if (s_bOplPoseWire != bOn)
		S30Log("[OPL-WIRE] server placement pose wire = %d\n", bOn ? 1 : 0);
	s_bOplPoseWire = bOn;
}

void S30Usercmd_RegisterConVars(void)
{
	if (!S30ConCommand_RegisterConVarEx("bridge_usercmd_opl_log", "0",
		"Logs the placement hologram each command carries while holding a placement weapon.",
		S30_FCVAR_DEVELOPMENTONLY, false, 0.0f, true, 1.0f))
	{
		S30Log("[OPL-PROBE] bridge_usercmd_opl_log not registered\n");
		return;
	}
	s_pflOplProbe = S30ConCommand_GetFloatSlot("bridge_usercmd_opl_log");
}

static void Usercmd_LogOplProbe(const uint32_t nCmd, const uint32_t nWeapon, const uint8_t* const p, const bool bSent)
{
	if (s_nOplProbeLines >= 200)
		return;
	++s_nOplProbeLines;
	if (!p)
	{
		S30Log("[OPL-PROBE] cmd=%u handle=0x%08X entity not resolved\n", nCmd, nWeapon);
		return;
	}
	const float* const pEntrance = reinterpret_cast<const float*>(p + kWeapOplOrigin);
	const float* const pExit = reinterpret_cast<const float*>(p + kWeapOplSpecialOrigin);
	S30Log("[OPL-PROBE] cmd=%u handle=0x%08X valid=%u result=%d entrance=(%.2f %.2f %.2f) exit=(%.2f %.2f %.2f) sent=%d\n",
		nCmd, nWeapon, p[kWeapOplHasValidSpot] ? 1u : 0u,
		*reinterpret_cast<const int32_t*>(p + kWeapOplSpecialResult),
		pEntrance[0], pEntrance[1], pEntrance[2], pExit[0], pExit[1], pExit[2], bSent ? 1 : 0);
}

static const OplCmdPose_t& Usercmd_OplPoseForCmd(const uint32_t nCmd, const bool bValid, const uint32_t nWeapon)
{
	// Command numbers restart on reconnect.
	if (nCmd + 1024u < s_nOplMaxCmd)
	{
		for (OplCmdPose_t& rec : s_oplCmdPose)
			rec.commandNumber = 0;
		s_nOplMaxCmd = 0;
	}
	if (nCmd > s_nOplMaxCmd)
		s_nOplMaxCmd = nCmd;

	OplCmdPose_t& rec = s_oplCmdPose[nCmd & 127u];
	if (rec.commandNumber == nCmd)
		return rec;
	rec.commandNumber = nCmd;
	rec.present = false;
	const uint8_t* const p = bValid ? S30Entity_FromHandle(nWeapon) : nullptr;
	if (p && p[kWeapOplHasValidSpot])
	{
		memcpy(&rec.pose[0], p + kWeapOplOrigin, 12);
		memcpy(&rec.pose[3], p + kWeapOplAngles, 12);
		memcpy(&rec.pose[6], p + kWeapOplSpecialOrigin, 12);
		memcpy(&rec.pose[9], p + kWeapOplSpecialAngles, 12);
		rec.present = true;
		for (int k = 0; k < 12 && rec.present; ++k)
			rec.present = std::isfinite(rec.pose[k]);
	}
	if (bValid && s_pflOplProbe && *s_pflOplProbe >= 0.5f)
		Usercmd_LogOplProbe(nCmd, nWeapon, p, rec.present);
	return rec;
}

static void Usercmd_EmitOplPoseTrailer(S30BitWriter_t& w, const UserCmd_t& cur)
{
	const OplCmdPose_t& rec = Usercmd_OplPoseForCmd(cur.commandNumber, cur.oplValid, cur.oplWeapon);
	w.Write(rec.present ? 1 : 0, 1);
	if (!rec.present)
		return;
	for (int k = 0; k < 12; ++k)
	{
		uint32_t nBits;
		memcpy(&nBits, &rec.pose[k], 4);
		w.Write(nBits, 32);
	}
}

// CUserCmd::Reset (S30 0xB9E560 == the S21 bridge's ResetToNullCmd).
static void UserCmd_Reset(UserCmd_t& s)
{
	memset(&s, 0, sizeof(s));
	s.commandNumber = 0xFFFFFFFFu;
	s.weaponSelect = -1;
	s.weaponSelectType = -1;
	s.realtimeWeaponMod = 0xFF00u;
	s.weaponCustomActivity = -1;
	s.meleetarget = 0xFFFFFFFFu;
}

static int32_t SignExtend(uint32_t v, int nBits)
{
	return static_cast<int32_t>(v << (32 - nBits)) >> (32 - nBits);
}

static float AsFloat(uint32_t v)
{
	float f;
	memcpy(&f, &v, sizeof(f));
	return f;
}

static uint32_t AsBits(float f)
{
	uint32_t v;
	memcpy(&v, &f, sizeof(v));
	return v;
}

static uint32_t ParseDeltaU(S30BitReader_t& r, int nBits, uint32_t prev) { return r.Read(1) ? r.Read(nBits) : prev; }
static int32_t ParseDeltaS(S30BitReader_t& r, int nBits, int32_t prev) { return r.Read(1) ? SignExtend(r.Read(nBits), nBits) : prev; }
static float ParseDeltaFloat(S30BitReader_t& r, float prev) { return r.Read(1) ? AsFloat(r.Read(32)) : prev; }
static uint32_t ParseDeltaU32Inc(S30BitReader_t& r, uint32_t prev) { return r.Read(1) ? r.Read(32) : prev + 1; }

static float ParseDeltaNormalizedFloat(S30BitReader_t& r, float prev)
{
	if (!r.Read(1))
		return prev;
	if (r.Read(1))
	{
		if (!r.Read(1))
			return 0.0f;
		return r.Read(1) ? -1.0f : 1.0f;
	}
	return AsFloat(r.Read(32));
}

static uint32_t ParseTernaryU32(S30BitReader_t& r, uint32_t prev)
{
	if (!r.Read(1))
		return prev;
	if (!r.Read(1))
		return prev + 1;
	return r.Read(32);
}

static void SkipBitCoord(S30BitReader_t& r)
{
	const uint32_t bInt = r.Read(1), bFract = r.Read(1);
	if (!bInt && !bFract)
		return;
	r.Skip(1 + (bInt ? S30WorldExtent_CoordIntegerBits() : 0) + (bFract ? 5 : 0)); // sign, integer, COORD_FRACTIONAL_BITS
}

static void ParseDeltaVec3(S30BitReader_t& r, float* pCur, const float* pPrev)
{
	for (int k = 0; k < 3; ++k)
		pCur[k] = ParseDeltaFloat(r, pPrev[k]);
}

// One command in S30's WriteUsercmd order (0xB9E820).
static bool UserCmd_ParseS30(S30BitReader_t& r, UserCmd_t& cur, const UserCmd_t& prev)
{
	cur = prev;
	cur.commandNumber = ParseDeltaU32Inc(r, prev.commandNumber);
	cur.snapshotInterpAcc = ParseDeltaFloat(r, prev.snapshotInterpAcc);
	ParseDeltaVec3(r, cur.viewAngles, prev.viewAngles);
	cur.viewSpringCorr[0] = ParseDeltaFloat(r, prev.viewSpringCorr[0]);
	cur.viewSpringCorr[1] = ParseDeltaFloat(r, prev.viewSpringCorr[1]);
	cur.forwardmove = ParseDeltaNormalizedFloat(r, prev.forwardmove);
	cur.sidemove = ParseDeltaNormalizedFloat(r, prev.sidemove);
	cur.upmove = ParseDeltaFloat(r, prev.upmove);
	cur.leftTrigger = ParseDeltaNormalizedFloat(r, prev.leftTrigger);
	cur.rightTrigger = ParseDeltaNormalizedFloat(r, prev.rightTrigger);
	cur.buttons = ParseDeltaU(r, 32, prev.buttons);
	cur.weaponSelect = ParseDeltaS(r, 5, prev.weaponSelect);
	cur.weaponSelectType = ParseDeltaS(r, 3, prev.weaponSelectType);
	cur.realtimeWeaponMod = ParseDeltaU(r, 16, prev.realtimeWeaponMod);
	cur.weaponToggleAkimbo = static_cast<uint8_t>(r.Read(1));
	cur.weaponCustomActivity = ParseDeltaS(r, 12, prev.weaponCustomActivity);
	cur.meleetarget = ParseDeltaU(r, 32, prev.meleetarget);
	cur.controllerMode = static_cast<uint8_t>(r.Read(1));
	cur.vehicleCameraControls = static_cast<uint8_t>(r.Read(1));
	cur.updateCycleWeapon = static_cast<uint8_t>(r.Read(1));
	for (int i = 0; i < 3; ++i)
		cur.hasWrittenAngle[i] = static_cast<uint8_t>(ParseDeltaU(r, 8, prev.hasWrittenAngle[i]));
	cur.startEnergize = static_cast<uint8_t>(r.Read(1));
	cur.ziplinePresent = r.Read(1) != 0;
	if (cur.ziplinePresent)
	{
		cur.ziplineHandle = r.Read(32);
		for (int k = 0; k < 13; ++k)
			cur.ziplineFloats[k] = r.Read(32);
	}
	cur.oplValid = r.Read(1) != 0;
	cur.oplWeapon = 0xFFFFFFFFu;
	if (cur.oplValid) // object placement: the weapon, then the engine's last-known-good pose (not sent)
	{
		cur.oplWeapon = r.Read(32);
		if (r.Read(1))
			r.Skip(6 * 32 + 32);
	}
	for (int j = 0; j < 4; ++j)
	{
		UserCmd_t::Ping_t& p = cur.pings[j];
		p.bPresent = r.Read(1) != 0;
		if (!p.bPresent)
			continue;
		p.nType = r.Read(3);
		for (int k = 0; k < 4; ++k)
			p.longs[k] = r.Read(32); // 31 bits + sign: the raw 32-bit pattern
		p.nCoordBit = r.m_nPos;
		const uint32_t bX = r.Read(1), bY = r.Read(1), bZ = r.Read(1);
		if (bX)
			SkipBitCoord(r);
		if (bY)
			SkipBitCoord(r);
		if (bZ)
			SkipBitCoord(r);
		p.nCoordBits = r.m_nPos - p.nCoordBit;
	}
	cur.respawnInputDebounce = static_cast<uint8_t>(r.Read(1));
	cur.queuePrimaryAttack = static_cast<uint8_t>(r.Read(1));
	cur.useCameraOverride = r.Read(1) != 0;
	if (cur.useCameraOverride)
	{
		for (int k = 0; k < 6; ++k)
			cur.cameraFloats[k] = ParseDeltaFloat(r, prev.cameraFloats[k]);
	}
	cur.hasThirdPersonAttackFocus = r.Read(1) != 0;
	cur.hasKnockBack = false;
	if (cur.hasThirdPersonAttackFocus)
	{
		ParseDeltaVec3(r, cur.thirdPersonFocus, prev.thirdPersonFocus);
		cur.hasKnockBack = r.Read(1) != 0;
		if (cur.hasKnockBack)
			ParseDeltaVec3(r, cur.knockBackPos, prev.knockBackPos);
	}
	cur.hasExtraVector = r.Read(1) != 0;
	if (cur.hasExtraVector)
		ParseDeltaVec3(r, cur.extraVector, prev.extraVector);
	cur.skydiveUnfollow = static_cast<uint8_t>(r.Read(1));
	cur.baseSnapshotTickCount = ParseTernaryU32(r, prev.baseSnapshotTickCount);
	cur.predictedServerEventAck = ParseDeltaU(r, 32, prev.predictedServerEventAck);
	r.Read(1); // bullet trace test data: always 0
	cur.extraFlag = static_cast<uint8_t>(r.Read(1));
	cur.frametime = ParseDeltaFloat(r, prev.frametime);
	return !r.m_bOverflow;
}

//-----------------------------------------------------------------------------
// S3 emit (S21Bridge_EmitS3Cmd, default levers)
//-----------------------------------------------------------------------------
static float ClampFinite(float v, float flMax)
{
	return (!(v == v) || v < -flMax || v > flMax) ? 0.0f : v;
}

static void EmitDeltaU(S30BitWriter_t& w, uint32_t cur, int nBits, uint32_t prev)
{
	if (cur == prev)
		w.Write(0, 1);
	else
	{
		w.Write(1, 1);
		w.Write(cur, nBits);
	}
}

static void EmitDeltaS(S30BitWriter_t& w, int32_t cur, int nBits, int32_t prev)
{
	if (cur == prev)
		w.Write(0, 1);
	else
	{
		w.Write(1, 1);
		w.Write(static_cast<uint32_t>(cur) & ((1u << nBits) - 1), nBits); // WriteSBitLong: N-bit two's complement
	}
}

static void EmitDeltaFloat(S30BitWriter_t& w, float cur, float prev)
{
	EmitDeltaU(w, AsBits(cur), 32, AsBits(prev));
}

static void EmitTernaryU32(S30BitWriter_t& w, uint32_t cur, uint32_t prev)
{
	if (cur == prev)
		w.Write(0, 1);
	else if (cur == prev + 1)
	{
		w.Write(1, 1);
		w.Write(0, 1);
	}
	else
	{
		w.Write(3, 2);
		w.Write(cur, 32);
	}
}

static uint8_t s_nPrevImpulseWire = 0;
static const uint8_t kImpulseStartEnergize = 0x80; // the S21 bridge's kS21ExtraFlag_StartEnergize
static const uint8_t kImpulseToggleAkimbo = 0x40;  // kS21ExtraFlag_ToggleAkimbo



static void UserCmd_EmitS3(S30BitWriter_t& w, const UserCmd_t& cur, const UserCmd_t& prev, const uint8_t* pSource, int nSourceBytes)
{
	const float kMax = 1.0e9f, kFocusMax = 100000.0f;
	EmitDeltaU(w, cur.commandNumber, 32, prev.commandNumber + 1); // 1+0/32, default prev+1
	// tick_count: the real tick, a jump vs the previous command clamped to 256 ticks.
	uint32_t nTick = cur.baseSnapshotTickCount;
	if (prev.baseSnapshotTickCount)
	{
		const int64_t d = static_cast<int64_t>(nTick) - prev.baseSnapshotTickCount;
		if (d > 256)
			nTick = prev.baseSnapshotTickCount + 256;
		else if (d < -256)
			nTick = prev.baseSnapshotTickCount - 256;
	}
	w.Write(1, 1);
	w.Write(nTick, 32);
	if (cur.commandTime > 0.0f)
		EmitDeltaFloat(w, ClampFinite(cur.commandTime, 86400.0f), ClampFinite(prev.commandTime, 86400.0f));
	else
		w.Write(0, 1);
	for (int k = 0; k < 3; ++k)
		EmitDeltaFloat(w, ClampFinite(cur.viewAngles[k], kMax), ClampFinite(prev.viewAngles[k], kMax));
	EmitDeltaFloat(w, cur.viewSpringCorr[0], prev.viewSpringCorr[0]);
	EmitDeltaFloat(w, cur.viewSpringCorr[1], prev.viewSpringCorr[1]);
	w.Write(0, 1); // pitchangles.z: S30 has no spring roll
	EmitDeltaFloat(w, ClampFinite(cur.forwardmove, kMax), ClampFinite(prev.forwardmove, kMax));
	EmitDeltaFloat(w, ClampFinite(cur.sidemove, kMax), ClampFinite(prev.sidemove, kMax));
	EmitDeltaFloat(w, ClampFinite(cur.upmove, kMax), ClampFinite(prev.upmove, kMax));
	EmitDeltaU(w, cur.buttons, 32, prev.buttons);
	// impulse: S30 has none; startEnergize and toggle-akimbo ride in its top bits (S21 bridge)
	uint8_t nImpulse = 0;
	if (cur.startEnergize)
		nImpulse |= kImpulseStartEnergize;
	if (cur.weaponToggleAkimbo)
		nImpulse |= kImpulseToggleAkimbo;
	nImpulse |= S30Noclip_CmdImpulse(cur.commandNumber);
	EmitDeltaU(w, nImpulse, 8, s_nPrevImpulseWire);
	s_nPrevImpulseWire = nImpulse;
	const bool bSelectEvent = cur.updateCycleWeapon && cur.weaponSelect >= 0 && cur.weaponSelectType >= 0;
	const bool bEmitSelect = cur.weaponSelect != prev.weaponSelect || bSelectEvent;
	if (bEmitSelect)
	{
		w.Write(1, 1);
		w.Write(static_cast<uint32_t>(cur.weaponSelect) & 0x1F, 5);
		w.Write(1, 1);
		w.Write(static_cast<uint32_t>(cur.weaponSelectType) & 0x7, 3);
	}
	else
	{
		w.Write(0, 1);
		EmitDeltaS(w, cur.weaponSelectType, 3, prev.weaponSelectType);
	}
	EmitDeltaU(w, cur.realtimeWeaponMod, 16, prev.realtimeWeaponMod);
	if (cur.weaponCustomActivity > 0 && cur.weaponCustomActivity != prev.weaponCustomActivity)
	{
		static volatile LONG s_nActLogged = 0;
		if (InterlockedIncrement(&s_nActLogged) <= 20)
			S30LogFile("[USERCMD] cmd %u weapon activity %d\n", cur.commandNumber, cur.weaponCustomActivity);
	}
	// S30's own numbering: the dedi (+bridge_client_set s30) checks and translates
	// it with the S30 activity list (game/shared/usercmd.cpp, weapon_customact_c2s_xlat).
	EmitDeltaS(w, cur.weaponCustomActivity, 11, prev.weaponCustomActivity); // S30 12 bits -> S3 11
	EmitDeltaU(w, cur.meleetarget, 32, prev.meleetarget);
	w.Write(cur.controllerMode ? 1 : 0, 1);
	w.Write(cur.vehicleCameraControls ? 1 : 0, 1);
	w.Write(cur.updateCycleWeapon ? 1 : 0, 1);
	w.Write(0, 36); // dedi-only gated block (+0x48..+0xD7): 2 x 18 gates, never set
	w.Write(cur.ziplinePresent ? 1 : 0, 1);
	if (cur.ziplinePresent)
	{
		w.Write(cur.ziplineHandle, 32);
		for (int k = 0; k < 13; ++k)
			w.Write(AsBits(ClampFinite(AsFloat(cur.ziplineFloats[k]), kMax)), 32);
	}
	for (int j = 0; j < 4; ++j)
	{
		const UserCmd_t::Ping_t& p = cur.pings[j];
		w.Write(p.bPresent ? 1 : 0, 1);
		if (!p.bPresent)
			continue;
		w.Write(p.nType > 4 ? 0 : p.nType, 32); // commandType: the dispatch key
		w.Write(p.longs[0], 32);                // pingType
		w.Write(p.longs[1], 32);                // entityHandle
		w.Write(0, 32);                         // userTicketId: server-assigned
		S30BitReader_t coord(pSource, nSourceBytes, p.nCoordBit);
		w.WriteFrom(coord, p.nCoordBits);
	}
	w.Write(cur.respawnInputDebounce ? 1 : 0, 1);
	w.Write(cur.queuePrimaryAttack ? 1 : 0, 1);
	w.Write(cur.useCameraOverride ? 1 : 0, 1);
	if (cur.useCameraOverride)
	{
		for (int k = 0; k < 6; ++k)
			EmitDeltaFloat(w, ClampFinite(cur.cameraFloats[k], kFocusMax), ClampFinite(prev.cameraFloats[k], kFocusMax));
	}
	w.Write(cur.hasThirdPersonAttackFocus ? 1 : 0, 1);
	if (cur.hasThirdPersonAttackFocus)
	{
		for (int k = 0; k < 3; ++k)
			EmitDeltaFloat(w, ClampFinite(cur.thirdPersonFocus[k], kFocusMax), ClampFinite(prev.thirdPersonFocus[k], kFocusMax));
	}
	w.Write(cur.hasKnockBack ? 1 : 0, 1);
	if (cur.hasKnockBack)
	{
		for (int k = 0; k < 3; ++k)
			EmitDeltaFloat(w, ClampFinite(cur.knockBackPos[k], kFocusMax), ClampFinite(prev.knockBackPos[k], kFocusMax));
	}
	w.Write(cur.skydiveUnfollow ? 1 : 0, 1);
	w.Write(s_bOplTrailerThisMove ? 1 : 0, 1); // dedi-only bool: a placement pose trailer follows the command
	EmitTernaryU32(w, cur.baseSnapshotTickCount, prev.baseSnapshotTickCount);
	w.Write(0, 1); // dedi-only ternary: no change
	EmitDeltaU(w, cur.predictedServerEventAck, 32, prev.predictedServerEventAck);
	w.Write(1, 1); // frametime follows
	EmitDeltaFloat(w, cur.frametime, prev.frametime);
}

//-----------------------------------------------------------------------------
// clc_Move capture
//-----------------------------------------------------------------------------
static float s_flFrametimeEstimate = 0.0f;
static uint32_t s_nEstimateCmd = 0;
static double s_flEstimateWall = 0.0;

static double Usercmd_Now(void)
{
	static LARGE_INTEGER s_freq = {};
	if (!s_freq.QuadPart)
		QueryPerformanceFrequency(&s_freq);
	LARGE_INTEGER now;
	QueryPerformanceCounter(&now);
	return static_cast<double>(now.QuadPart) / static_cast<double>(s_freq.QuadPart);
}

// CUserCmd +0x4: the clock the client placed interpolated entities at for this
// command. It is not on the wire, and tick + fraction only gives it back to
// within a float step, which moves a rewound target by that much.
struct InterpTime_t
{
	uint32_t m_nCmd;
	float    m_flTime;
};
static const int kInterpTimes = 256;
static const float kInterpTimeSlack = 0.0001f;
static const float kInterpTimeSlackRel = 4.8e-7f; // four float steps, wider than the fixed slack late in a map
static InterpTime_t s_interpTimes[kInterpTimes] = {};

typedef double (*WriteUsercmd_t)(void* pBuf, const uint8_t* pTo, const uint8_t* pFrom);
static WriteUsercmd_t v_WriteUsercmd = nullptr;

static double h_WriteUsercmd(void* pBuf, const uint8_t* pTo, const uint8_t* pFrom)
{
	if (pTo)
	{
		const uint32_t nCmd = *reinterpret_cast<const uint32_t*>(pTo);
		s_interpTimes[nCmd % kInterpTimes] = { nCmd, *reinterpret_cast<const float*>(pTo + 0x4) };
	}
	return v_WriteUsercmd(pBuf, pTo, pFrom);
}

static float Usercmd_ExactTime(const uint32_t nCmd, const float flRebuilt)
{
	static volatile LONG s_nExact = 0;
	static volatile LONG s_nMissed = 0;
	const InterpTime_t& t = s_interpTimes[nCmd % kInterpTimes];
	const float flSlack = fmaxf(kInterpTimeSlack, flRebuilt * kInterpTimeSlackRel);
	const bool bExact = t.m_nCmd == nCmd && fabsf(t.m_flTime - flRebuilt) <= flSlack;
	const LONG n = InterlockedIncrement(bExact ? &s_nExact : &s_nMissed);
	if (n <= 4 || (n % 4096) == 0)
		S30Log("[USERCMD] cmd %u interpolation time %.7f, rebuilt %.7f: %s (exact %ld, rebuilt %ld)\n",
			nCmd, t.m_nCmd == nCmd ? t.m_flTime : 0.0f, flRebuilt, bExact ? "exact sent" : "rebuilt sent", s_nExact, s_nMissed);
	return bExact ? t.m_flTime : flRebuilt;
}

// The S21 bridge's TransformOneUsercmd extras: frametime restamp, command time.
static void Usercmd_Finish(UserCmd_t& cur)
{
	if (cur.commandNumber > s_nEstimateCmd)
	{
		const double flNow = Usercmd_Now();
		const uint32_t nCmds = cur.commandNumber - s_nEstimateCmd;
		if (s_flEstimateWall > 0.0 && nCmds <= 64)
		{
			const double dt = flNow - s_flEstimateWall;
			if (dt > 0.0 && dt < 0.5)
			{
				const float flPerCmd = static_cast<float>(dt / nCmds);
				s_flFrametimeEstimate = s_flFrametimeEstimate > 0.0f ? 0.9f * s_flFrametimeEstimate + 0.1f * flPerCmd : flPerCmd;
			}
		}
		s_nEstimateCmd = cur.commandNumber;
		s_flEstimateWall = flNow;
	}
	if (cur.frametime <= 0.0f)
	{
		float ft = s_flFrametimeEstimate > 0.0f ? s_flFrametimeEstimate : 0.00714f;
		ft = ft < 0.001f ? 0.001f : ft > 0.05f ? 0.05f : ft;
		// The client predicted this command with its own frametime; the server will not.
		static volatile LONG s_nRestamps = 0;
		const LONG n = InterlockedIncrement(&s_nRestamps);
		if (n <= 16 || (n % 256) == 0)
			S30Log("[USERCMD] cmd %u frametime %.5f restamped to %.5f (#%ld)\n", cur.commandNumber, cur.frametime, ft, n);
		cur.frametime = ft;
	}
	const float flInterval = S30Netchan_TickInterval();
	if (cur.baseSnapshotTickCount && flInterval > 0.0f)
	{
		const float flAcc = cur.snapshotInterpAcc > -1.0f && cur.snapshotInterpAcc < 2.0f ? cur.snapshotInterpAcc : 0.0f;
		cur.commandTime = (static_cast<float>(cur.baseSnapshotTickCount) + flAcc) * flInterval;
		if (!(cur.commandTime > 0.0f) || cur.commandTime > 86400.0f)
			cur.commandTime = 0.0f;
		else
			cur.commandTime = Usercmd_ExactTime(cur.commandNumber, cur.commandTime);
	}
}

// The last commands sent, for the prediction error report (bridge_prederr).
static const int kRecentCmds = 16;
static uint32_t s_recentCmd[kRecentCmds];
static uint32_t s_recentButtons[kRecentCmds];
static float s_recentView[kRecentCmds][3];
static float s_recentMove[kRecentCmds][3];
static volatile LONG s_nRecent = 0;

static void Usercmd_NoteRecent(const UserCmd_t& cmd)
{
	const LONG n = s_nRecent;
	s_recentCmd[n % kRecentCmds] = cmd.commandNumber;
	s_recentButtons[n % kRecentCmds] = cmd.buttons;
	for (int k = 0; k < 3; ++k)
		s_recentView[n % kRecentCmds][k] = cmd.viewAngles[k];
	s_recentMove[n % kRecentCmds][0] = cmd.forwardmove;
	s_recentMove[n % kRecentCmds][1] = cmd.sidemove;
	s_recentMove[n % kRecentCmds][2] = cmd.upmove;
	InterlockedExchange(&s_nRecent, n + 1);
}

bool S30Usercmd_RecentMove(float* pOut)
{
	const LONG n = s_nRecent;
	if (!pOut || n <= 0)
		return false;
	const int i = (n - 1) % kRecentCmds;
	pOut[0] = s_recentMove[i][0];
	pOut[1] = s_recentMove[i][1];
	pOut[2] = s_recentMove[i][2];
	return true;
}

bool S30Usercmd_RecentViewAngles(float* pOut)
{
	const LONG n = s_nRecent;
	if (!pOut || n <= 0)
		return false;
	const int i = (n - 1) % kRecentCmds;
	pOut[0] = s_recentView[i][0];
	pOut[1] = s_recentView[i][1];
	pOut[2] = s_recentView[i][2];
	return true;
}

void S30Usercmd_Recent(uint32_t* pLastCmd, uint32_t* pLastButtons, uint32_t* pButtonsSeen)
{
	const LONG n = s_nRecent;
	uint32_t nSeen = 0;
	for (int i = 0; i < kRecentCmds && i < n; ++i)
		nSeen |= s_recentButtons[(n - 1 - i) % kRecentCmds];
	*pLastCmd = n ? s_recentCmd[(n - 1) % kRecentCmds] : 0;
	*pLastButtons = n ? s_recentButtons[(n - 1) % kRecentCmds] : 0;
	*pButtonsSeen = nSeen;
}

// The dedi salts bullet spread with this key (SPREAD_SEED_KEY). The engine derives its own from
// server_build_datenum, which the dedi does not know, and rebuilds it when that changes.
static void Usercmd_PinSpreadKey(void)
{
	static const uint64_t s_nDediKey = 0x3AC46420u;
	if (!s_pSpreadSeedKey || *s_pSpreadSeedKey == s_nDediKey)
		return;
	static volatile LONG s_nPinned = 0;
	if (InterlockedIncrement(&s_nPinned) <= 8)
		S30Log("[SPREAD-KEY] client key 0x%llX set to the dedi's 0x%llX\n", static_cast<unsigned long long>(*s_pSpreadSeedKey), static_cast<unsigned long long>(s_nDediKey));
	*s_pSpreadSeedKey = s_nDediKey;
}

static void Usercmd_OnMove(const uint8_t* pMsg)
{
	Usercmd_PinSpreadKey();
	const int nBackup = *reinterpret_cast<const int*>(pMsg + MOVE_BACKUP);
	const int nNew = *reinterpret_cast<const int*>(pMsg + MOVE_NEW);
	const uint8_t* const pData = *reinterpret_cast<const uint8_t* const*>(pMsg + MOVE_DATA);
	const int nBits = *reinterpret_cast<const int*>(pMsg + MOVE_CURBIT);
	const int nCmds = nBackup + nNew;
	if (!pData || nBackup < 0 || nBackup > 7 || nNew < 0 || nNew > 15 || nCmds <= 0 || nBits <= 0 || nBits > 64000)
	{
		static volatile LONG s_nBad = 0;
		if (InterlockedIncrement(&s_nBad) <= 5)
			S30Log("[USERCMD] clc_Move header out of range: backup %d new %d, %d bits\n", nBackup, nNew, nBits);
		return;
	}
	const int nSourceBytes = (nBits + 7) / 8;
	S30BitReader_t r(pData, nSourceBytes);
	static uint8_t s_body[2048];
	S30BitWriter_t body(s_body, sizeof(s_body));
	UserCmd_t prev, cur;
	UserCmd_Reset(prev);
	UserCmd_Reset(cur);
	s_nPrevImpulseWire = 0;
	s_bOplTrailerThisMove = s_bOplPoseWire;
	int nDone = 0;
	for (int i = 0; i < nCmds; ++i)
	{
		if (!UserCmd_ParseS30(r, cur, prev))
			break;
		Usercmd_Finish(cur);
		UserCmd_EmitS3(body, cur, prev, pData, nSourceBytes);
		if (s_bOplTrailerThisMove)
		{
			static bool s_bLogged = false;
			if (!s_bLogged)
			{
				s_bLogged = true;
				S30Log("[C2S-OPL] placement pose trailer active from cmd %u\n", cur.commandNumber);
			}
			Usercmd_EmitOplPoseTrailer(body, cur);
		}
		if (body.m_bOverflow)
			break;
		static volatile LONG s_nExtra = 0;
		if ((cur.hasExtraVector || cur.extraFlag) && InterlockedIncrement(&s_nExtra) <= 8)
			S30Log("[USERCMD] cmd %u: S30-only field set (third vector %d, flag %d) -- not sent\n",
				cur.commandNumber, cur.hasExtraVector, cur.extraFlag);
		Usercmd_NoteRecent(cur);
		static uint32_t s_nLastEventAck = 0;
		static uint32_t s_nLastEventAckCmd = 0;
		if (cur.predictedServerEventAck != s_nLastEventAck && cur.commandNumber > s_nLastEventAckCmd)
		{
			static volatile LONG s_nAckLog = 0;
			const LONG n = InterlockedIncrement(&s_nAckLog);
			if (n <= 400 || n % 100 == 0)
				S30LogFile("[PREDSV] cmd %u carries event ack %u (was %u)\n", cur.commandNumber, cur.predictedServerEventAck, s_nLastEventAck);
			s_nLastEventAck = cur.predictedServerEventAck;
			s_nLastEventAckCmd = cur.commandNumber;
		}
		prev = cur;
		++nDone;
	}
	if (nDone < nCmds)
	{
		static volatile LONG s_nFail = 0;
		if (InterlockedIncrement(&s_nFail) <= 10)
			S30Log("[USERCMD] clc_Move: %d of %d commands parsed (%d of %d bits) -- %s\n",
				nDone, nCmds, r.m_nPos, nBits, nDone ? "sending those" : "dropped");
		if (!nDone)
			return;
	}
	else if (r.m_nPos != nBits)
	{
		static volatile LONG s_nTail = 0;
		if (InterlockedIncrement(&s_nTail) <= 10)
			S30Log("[USERCMD] clc_Move: %d commands read %d of %d bits -- format drift\n", nCmds, r.m_nPos, nBits);
	}
	const int nBackupSent = nDone < nBackup ? nDone : nBackup;
	static uint8_t s_msg[2100];
	S30BitWriter_t w(s_msg, sizeof(s_msg));
	w.Write(kS3ClcMove, 7);
	w.Write(static_cast<uint32_t>(nDone - nBackupSent), 4);
	w.Write(static_cast<uint32_t>(nBackupSent), 3);
	w.Write(static_cast<uint32_t>(body.m_nPos), 16);
	S30BitReader_t bodyReader(s_body, body.Bytes());
	w.WriteFrom(bodyReader, body.m_nPos);
	if (w.m_bOverflow)
		return;
	S30Netchan_QueueMove(s_msg, w.m_nPos);
}

static bool h_SendNetMsg(void* pChan, void* pMsg, bool bReliable, bool bVoice)
{
	if (pMsg && s_pMoveVtable && *static_cast<void**>(pMsg) == s_pMoveVtable)
	{
		__try
		{
			Usercmd_OnMove(static_cast<const uint8_t*>(pMsg));
		}
		__except (EXCEPTION_EXECUTE_HANDLER)
		{
			static volatile LONG s_nFault = 0;
			if (InterlockedIncrement(&s_nFault) <= 5)
				S30Log("[USERCMD] clc_Move transcode faulted (0x%08lX)\n", GetExceptionCode());
		}
	}
	else if (pMsg)
		S30C2S_OnEngineMessage(pMsg); // the engine's own packets never reach the dedi
	return v_SendNetMsg(pChan, pMsg, bReliable, bVoice);
}

bool S30Usercmd_Install(void)
{
	int nMatchesKey = 0;
	if (const uint8_t* const pKeyRead = S30Pattern_FindUnique(s_pszPatternSpreadSeedKey, &nMatchesKey))
	{
		int32_t nRel;
		memcpy(&nRel, pKeyRead + 9, sizeof(nRel));
		s_pSpreadSeedKey = reinterpret_cast<uint64_t*>(const_cast<uint8_t*>(pKeyRead) + 13 + nRel);
	}
	else
		S30Log("[SPREAD-KEY] unresolved (%d matches) -- the key is not set, hipfire will not register\n", nMatchesKey);

	int nMatchesMove = 0, nMatchesSend = 0;
	uint8_t* const pWriteMove = S30Pattern_FindUnique(s_pszPatternWriteMoveCmds, &nMatchesMove);
	uint8_t* const pSend = S30Pattern_FindUnique(s_pszPatternSendNetMsg, &nMatchesSend);
	if (!pWriteMove || !pSend)
	{
		S30Log("[USERCMD] unresolved (ClWriteMoveCmds %d, SendNetMsg %d matches) -- no input reaches the dedi\n",
			nMatchesMove, nMatchesSend);
		return false;
	}
	const uint8_t* const pLea = pWriteMove + s_nMoveVtableLea;
	if (pLea[0] != 0x48 || pLea[1] != 0x8D || pLea[2] != 0x05)
	{
		S30Log("[USERCMD] clc_Move vtable lea not at ClWriteMoveCmds+0x%X -- no input reaches the dedi\n", s_nMoveVtableLea);
		return false;
	}
	int32_t nRel = 0;
	memcpy(&nRel, pLea + 3, sizeof(nRel));
	s_pMoveVtable = pLea + 7 + nRel;
	v_SendNetMsg = reinterpret_cast<SendNetMsg_t>(pSend);
	int nMatchesWrite = 0;
	v_WriteUsercmd = reinterpret_cast<WriteUsercmd_t>(S30Pattern_FindUnique(s_pszPatternWriteUsercmd, &nMatchesWrite));
	if (!v_WriteUsercmd)
		S30Log("[USERCMD] WriteUsercmd unresolved (%d matches) -- the server rewinds targets to a rebuilt time\n", nMatchesWrite);
	DetourTransactionBegin();
	DetourUpdateThread(GetCurrentThread());
	DetourAttach(&reinterpret_cast<PVOID&>(v_SendNetMsg), h_SendNetMsg);
	if (v_WriteUsercmd)
		DetourAttach(&reinterpret_cast<PVOID&>(v_WriteUsercmd), h_WriteUsercmd);
	const LONG nError = DetourTransactionCommit();
	S30Log("[USERCMD] SendNetMsg @ 0x%llX %s (commit %ld), clc_Move vtable @ 0x%llX\n",
		static_cast<unsigned long long>(S30Pattern_Rva(pSend)), nError == NO_ERROR ? "hooked" : "FAILED", nError,
		static_cast<unsigned long long>(S30Pattern_Rva(s_pMoveVtable)));
	return nError == NO_ERROR;
}
