#ifndef CORE_S30_DISCORD_S30_H
#define CORE_S30_DISCORD_S30_H
//=============================================================================//
//
// Purpose: Discord Rich Presence (menu / connecting / map and mode), over the
// local Discord client's IPC pipe. discord_enable 0 or -nopresence = off.
//
//=============================================================================//

// Starts the presence thread. Call from SDK_Init.
void S30Discord_Start(void);
// Registers discord_enable. Needs the engine's ICvar.
void S30Discord_RegisterConVars(void);

#endif // CORE_S30_DISCORD_S30_H
