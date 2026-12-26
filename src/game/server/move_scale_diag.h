//=============================================================================//
//
// Purpose: [MOVE-SCALE] ground-move inputs on the server, logged on the same
// command numbers the S30 client logs them, to pair the two sides.
//
//=============================================================================//
#ifndef MOVE_SCALE_DIAG_H
#define MOVE_SCALE_DIAG_H

class CPlayer;
class CUserCmd;

// After the player ran the command.
void MoveScaleDiag_OnRunCommand(CPlayer* pPlayer, const CUserCmd* pCmd);

#endif // MOVE_SCALE_DIAG_H
