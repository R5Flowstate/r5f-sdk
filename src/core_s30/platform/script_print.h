#ifndef CORE_S30_SCRIPT_PRINT_H
#define CORE_S30_SCRIPT_PRINT_H
//=============================================================================//
//
// Purpose: capture Squirrel print()/printt() output on the S30 client.
//
//=============================================================================//

// Detours the two Squirrel print callbacks (SERVER/CLIENT and UI) so script
// output reaches the client_s30 log and the SDK console. Returns false if
// either target did not resolve uniquely (nothing is attached then).
bool S30ScriptPrint_Install(void);
// Calls into the printl native so far.
long S30ScriptPrint_PrintlCalls(void);
// -moddev: when a script error text names a script path, logs one [MODDEV]
// line with the path, line (when known) and owning mod id (deduplicated).
void S30ScriptPrint_NoteErrorText(const char* pszText);

#endif // CORE_S30_SCRIPT_PRINT_H
