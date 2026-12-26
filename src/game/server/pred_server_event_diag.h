#ifndef PRED_SERVER_EVENT_DIAG_H
#define PRED_SERVER_EVENT_DIAG_H
//=============================================================================//
//
// Purpose: [PREDSV-SV] logs each queued predicted server event (view punch,
// velocity push, timed status effect) the usercmd applies, with the command
// number, the client's ack and whether the ack or the deadline released it.
//
//=============================================================================//

class CPlayer;
class CUserCmd;

void PredServerEventDiag_PreRunCommand(const CPlayer* pPlayer, const CUserCmd* pCmd);
void PredServerEventDiag_PostRunCommand(const CPlayer* pPlayer, const CUserCmd* pCmd);

#endif // PRED_SERVER_EVENT_DIAG_H
