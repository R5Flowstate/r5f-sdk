#ifndef ENGINE_SHARED_CMDQ_SHED_H
#define ENGINE_SHARED_CMDQ_SHED_H

#include <cstdint>

// Connect userinfo key: "1" from a client that pays shed requests.
#define CMDQ_SHED_CONVAR "sdk_cmdq_shed"

// Unreliable ScriptMessage frame, server to client: drop `shed` seconds from the coming
// command frametimes, at most `frac` of each one. The client predicts the shorter
// commands, so draining a standing queue this way moves no predicted state.
static constexpr uint32_t CMDQ_SHED_MAGIC = 0x31535143u; // "CQS1"

#pragma pack(push, 1)
struct CmdqShedFrame_t
{
	uint32_t nMagic;
	uint32_t nSeq;
	float    flShed;
	float    flFrac;
};
#pragma pack(pop)
static_assert(sizeof(CmdqShedFrame_t) == 16, "shed frame is 16 bytes on the wire");

static constexpr float CMDQ_SHED_MAX_REQUEST = 0.25f; // seconds, one request
static constexpr float CMDQ_SHED_MAX_OWED    = 0.5f;  // seconds, client-side total

#endif // ENGINE_SHARED_CMDQ_SHED_H
