#ifndef CORE_S30_OFFLINE_H
#define CORE_S30_OFFLINE_H
//=============================================================================//
//
// Purpose: platform launch policy for the S30 client: the EA app only, never Steam.
//
//=============================================================================//

// CreateProcess/ShellExecute watchdog: EA app launches are refused offline
// (-offline / -noorigin) and logged online. Game URL opens are refused always.
bool S30Offline_Install(void);
// Before the host's static initializers: Steam Datagram Relay off by default.
bool S30Offline_DisableSteamRelay(void);
// Steam can never be picked as the platform.
bool S30Offline_DisableSteamPlatform(void);
// The cached online rules file never exists offline; its failed open stays out of the log.
bool S30Offline_QuietRulesRead(void);

#endif // CORE_S30_OFFLINE_H
