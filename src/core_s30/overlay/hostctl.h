#ifndef CORE_S30_HOSTCTL_H
#define CORE_S30_HOSTCTL_H
//=============================================================================//
//
// Purpose: host console for a local dedicated server (the S21 client's
// launcher RCON session): change level, reload and reparse from the overlay.
//
// Loopback only. The launcher hands the session password and port through
// R5F_LOCAL_RCON / R5F_LOCAL_RCON_PORT (wiped once read); a player can also
// attach by hand with the dedi's rcon password.
//
//=============================================================================//

// Early init: latch the launcher session from the environment.
void S30HostCtl_Init(void);
// Attach to a loopback dedi's RCON (replaces the launcher session).
void S30HostCtl_Attach(int nPort, const char* pszPassword);
void S30HostCtl_Detach(void);
// Queues one console line for the host; false when not authorized or full.
bool S30HostCtl_Exec(const char* pszLine);
// True when a console line starting with pszArg0 belongs to the host (sv_*,
// map/changelevel, script/reload, server-owned convars), not this client.
bool S30HostCtl_ShouldForward(const char* pszArg0);
// Sends the whole line to the host when a session is up and its first token
// belongs to the host. True when the line was consumed (sent or refused).
bool S30HostCtl_ForwardLine(const char* pszLine);

enum S30HostCtlState_t
{
	S30_HOSTCTL_OFF = 0,
	S30_HOSTCTL_CONNECTING,
	S30_HOSTCTL_READY,
	S30_HOSTCTL_REFUSED, // bad password or the host closed the session
};
int S30HostCtl_State(void);
int S30HostCtl_Port(void);
bool S30HostCtl_IsLauncherSession(void);
// Prints one server console line here with the server's channel and severity.
void S30HostCtl_LogServerLine(int nContext, int nLogType, const char* pszText);

// Overlay render thread: the Manage Local tab, drawn inside the overlay window.
void S30HostCtl_DrawPanel(void);

#endif // CORE_S30_HOSTCTL_H
