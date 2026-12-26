//=============================================================================//
//
// Purpose: noclip requests carried on S30 usercmds.
//
//=============================================================================//
#ifndef NOCLIP_CMD_H
#define NOCLIP_CMD_H

class CPlayer;
class CUserCmd;

// Bits the S30 client sets in the usercmd impulse: a request, and the state it asks for.
static constexpr int kNoclipCmdRequest = 0x20;
static constexpr int kNoclipCmdEnable = 0x10;

// Advertises the request wire to clients (replicated convar).
void NoclipCmd_Init(void);

// Applies and strips a request before the command runs, so the movetype
// changes on the same command the client predicts it on.
void NoclipCmd_PreRunCommand(CPlayer* pPlayer, CUserCmd* pUserCmd);

#endif // NOCLIP_CMD_H
