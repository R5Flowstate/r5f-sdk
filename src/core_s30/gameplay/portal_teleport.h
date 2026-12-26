#ifndef CORE_S30_PORTAL_TELEPORT_S30_H
#define CORE_S30_PORTAL_TELEPORT_S30_H
//=============================================================================//
//
// Purpose: predicted teleport through linked portal pairs. The teleport rule and
// the exit transform match the server's (the S21 shared portal math), applied to
// the local player's predicted move.
//
//=============================================================================//

// Registers the predicted-move callbacks with move_twins. Early init.
void S30PortalTeleport_Install(void);

#endif // CORE_S30_PORTAL_TELEPORT_S30_H
