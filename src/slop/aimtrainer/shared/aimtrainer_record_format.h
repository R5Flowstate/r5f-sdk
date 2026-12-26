//=============================================================================//
//
// Purpose: aim trainer run record (AIMTREC1), little-endian. The master server
// parses it in r5fms src/aimt/record.rs; both sides change together.
//
// Layout: 64-byte header, then sections { u32 tag, u32 bytes, payload }, the
// last being SEAL (HMAC-SHA256 over every byte before the SEAL section).
// Times are seconds since AimT_RecBegin on the server clock.
//
//=============================================================================//
#ifndef AIMTRAINER_RECORD_FORMAT_H
#define AIMTRAINER_RECORD_FORMAT_H

#include <cstdint>

static constexpr char AIMTREC_MAGIC[8] = { 'A', 'I', 'M', 'T', 'R', 'E', 'C', '1' };
static constexpr uint32_t AIMTREC_VERSION = 1;
static constexpr size_t AIMTREC_MAX_BYTES = 4u * 1024u * 1024u;

constexpr uint32_t AimTRec_Tag(char a, char b, char c, char d)
{
	return static_cast<uint32_t>(a) | (static_cast<uint32_t>(b) << 8) | (static_cast<uint32_t>(c) << 16) | (static_cast<uint32_t>(d) << 24);
}

static constexpr uint32_t AIMTREC_TAG_CMDS = AimTRec_Tag('C', 'M', 'D', 'S');
static constexpr uint32_t AIMTREC_TAG_BOLT = AimTRec_Tag('B', 'O', 'L', 'T');
static constexpr uint32_t AIMTREC_TAG_HITS = AimTRec_Tag('H', 'I', 'T', 'S');
static constexpr uint32_t AIMTREC_TAG_TGTS = AimTRec_Tag('T', 'G', 'T', 'S');
static constexpr uint32_t AIMTREC_TAG_TPOS = AimTRec_Tag('T', 'P', 'O', 'S');
static constexpr uint32_t AIMTREC_TAG_CLOK = AimTRec_Tag('C', 'L', 'O', 'K');
static constexpr uint32_t AIMTREC_TAG_SIMC = AimTRec_Tag('S', 'I', 'M', 'C');
static constexpr uint32_t AIMTREC_TAG_TEXT = AimTRec_Tag('T', 'E', 'X', 'T');
static constexpr uint32_t AIMTREC_TAG_SEAL = AimTRec_Tag('S', 'E', 'A', 'L');

#pragma pack(push, 1)
struct AimTRecHeader_s
{
	char magic[8];
	uint32_t version;
	uint32_t flags;           // bit0 ticketed, bit1 sealed
	uint8_t ticket[16];
	uint64_t seed;
	uint32_t scenarioHash;    // FNV-1a 32 of the canonical text
	uint32_t buildStamp;      // server.dll PE TimeDateStamp
	float tickInterval;
	uint32_t sectionCount;
	uint32_t reserved[2];
};
static_assert(sizeof(AimTRecHeader_s) == 64, "AIMTREC header is 64 bytes");

// One executed usercmd, appended after the engine ran it.
struct AimTRecCmd_s
{
	float t;
	float cmdTime;
	int32_t commandNumber;
	int32_t tickCount;
	float pitch, yaw;
	float forwardMove, sideMove, upMove;
	uint32_t buttons;
	uint8_t flags;            // bit0 controller
	uint8_t impulse;
	int16_t weaponSelect;
	float frameTime;
	float eye[3];
};
static_assert(sizeof(AimTRecCmd_s) == 60, "AIMTREC cmd is 60 bytes");

struct AimTRecBolt_s
{
	float t;
	int32_t cmdIndex;         // the usercmd being run when the bolt was made, -1 outside one
	uint32_t bolt;            // entity handle, matched by HITS.inflictor
	uint32_t weapon;
	float origin[3];
	float dir[3];
	float speed;
	float hitSize;
	uint8_t gravity;
	uint8_t pad[3];
	float eyeAngles[2];       // pitch, yaw at creation
	float eye[3];
};
static_assert(sizeof(AimTRecBolt_s) == 72, "AIMTREC bolt is 72 bytes");

struct AimTRecHit_s
{
	float t;
	uint32_t victim;
	uint32_t inflictor;
	uint32_t attacker;
	uint32_t weapon;
	float damage;
	float pos[3];
	int32_t hitGroup;
	int32_t scriptDamageType;
	int32_t healthBefore;
	uint8_t kind;             // 0 target, 1 the player, 2 player death
	uint8_t pad[3];
};
static_assert(sizeof(AimTRecHit_s) == 52, "AIMTREC hit is 52 bytes");

struct AimTRecTarget_s
{
	float t;
	uint32_t handle;
	uint16_t slot;
	uint16_t spawnIndex;
	float mins[3];
	float maxs[3];
	float modelScale;
	int32_t health;
	int32_t maxHealth;
};
static_assert(sizeof(AimTRecTarget_s) == 48, "AIMTREC target is 48 bytes");

struct AimTRecPos_s
{
	uint16_t target;          // index into TGTS
	uint16_t pad;
	float pos[3];
};

// TPOS payload: repeated { float t, u16 count, u16 cmds, AimTRecPos_s[count] }; cmds = usercmds recorded before the sample.

struct AimTRecClock_s
{
	float t;
	float worldScale;
	double wall;              // Plat_FloatTime seconds since begin
};
static_assert(sizeof(AimTRecClock_s) == 16, "AIMTREC clock is 16 bytes");

enum AimTRecSimOp_t : uint8_t
{
	AIMTREC_SIM_SPAWN = 1,
	AIMTREC_SIM_BEGIN = 2,
	AIMTREC_SIM_ADVANCE = 3,
	AIMTREC_SIM_SPEEDSCALE = 4,
};

struct AimTRecSim_s
{
	double t;                 // exactly the time the sim was fed
	uint8_t op;
	uint8_t slot;
	uint8_t ok;
	uint8_t pad;
	float a[3];               // eye (spawn) or start (begin)
	float b[3];               // player origin
	float yaw;                // player eye yaw, or the speed scale
	float out[3];
	float lead;
};
static_assert(sizeof(AimTRecSim_s) == 56, "AIMTREC sim call is 56 bytes");
#pragma pack(pop)

#endif // AIMTRAINER_RECORD_FORMAT_H
