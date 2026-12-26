#pragma once

// ModJson/ModFile/ModHttp natives on the dedi SERVER VM.
//
// Every native takes the mod id first and resolves it to an enabled mod.
// Mods in one VM can call each other's ids, so this scopes JSON handles, files
// and HTTP hosts per mod; it is not isolation between mods.

class CSquirrelVM;

void ModScriptNatives_RegisterServer(CSquirrelVM* const s);
// Main server thread: runs queued Flowstate console commands (game frame).
void ModScriptNatives_DrainServer(void);
