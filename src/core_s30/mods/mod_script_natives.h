#pragma once

// ModJson/ModFile/ModHttp natives on the S30 CLIENT and UI VMs.
//
// Every native takes the mod id first and resolves it to an enabled mod.
// Mods in one VM can call each other's ids, so this scopes JSON handles, files
// and HTTP hosts per mod; it is not isolation between mods.

void ModScriptNatives_Register(void);
// A CLIENT (1) or UI (2) VM is starting: drop the previous VM's handles and results.
void ModScriptNatives_OnVmStart(int nCtx);
// Main thread frame: registers new console commands with the engine and runs queued ones.
void ModScriptNatives_FrameTick(void);
