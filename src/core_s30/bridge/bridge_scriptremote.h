#ifndef CORE_S30_BRIDGE_SCRIPTREMOTE_H
#define CORE_S30_BRIDGE_SCRIPTREMOTE_H
//=============================================================================//
//
// Purpose: the dedi's server-to-client script remote calls on the S30 VMs.
//
// The dedi SDK carries them by name in net_ScriptMessage (S3 68). Each call
// runs on the CLIENT or UI VM through CSquirrelVM::FindFunction /
// ExecuteFunction, only for names the client scripts registered with
// Remote_RegisterClientFunction / Remote_RegisterUIFunction, and only once the
// snapshot tick it was stamped with has arrived (the S21 bridge's
// S21Bridge_HandleS2CScriptRemote / InjectScriptRemote).
//
//=============================================================================//
#include <cstdint>
#include "game/shared/scriptremote_limits.h"

// Resolves the VM functions and hooks the remote-function registration natives.
bool S30ScriptRemote_Install(void);
// One net_ScriptMessage call frame (engine thread).
void S30ScriptRemote_OnFrame(const uint8_t* pFrame, uint32_t nBytes);
// A snapshot for nTick was processed: runs the calls that were waiting for it.
void S30ScriptRemote_OnSnapshot(uint32_t nTick);

// sdk_script_call <name>: runs a no-argument CLIENT VM function with the next snapshot.
void S30ScriptRemote_QueueClientCall(const char* pszName);
// The CLIENT or UI CSquirrelVM whose HSQUIRRELVM is hSquirrel, or null.
void* S30ScriptRemote_VMForHandle(void* hSquirrel, bool* pbUI);
// Runs a script function with no arguments: -10 when the VM has no such function,
// -12 when unresolved, -13 on a native fault, else ExecuteFunction's status (-1 error).
int S30ScriptRemote_CallVoid(void* pVM, const char* pszName);

struct S30ScriptArg_t
{
	enum Type_e { BOOL, INT, FLOAT, STRING, VECTOR, ENT } eType;
	bool bBool;
	int nInt;
	float flFloat;
	const char* pszString; // copied by the VM during the call
	float vec[3];
	uint32_t nEnt; // entity handle resolved through the client entity table
};
// The CLIENT CSquirrelVM, or null before it starts.
void* S30ScriptRemote_ClientVM(void);
// The client entity at an entity index, or null.
const uint8_t* S30ScriptRemote_EntityByIndex(int nIndex);
// The UI CSquirrelVM, or null before it starts.
void* S30ScriptRemote_UIVM(void);
// Runs a script function with up to 16 arguments on pVM.
// Engine (VM) thread only. Same results as S30ScriptRemote_CallVoid, plus -11 for bad arguments.
int S30ScriptRemote_Call(void* pVM, const char* pszName, const S30ScriptArg_t* pArgs, int nArgs);

struct S30BitReader_t;
// The client's Remote_ServerCallFunction (S30 net_ScriptMessage 4, r after its 7-bit
// type, nEndBit its end): decoded with the S30 registration and queued to the dedi
// by name (its "C2RS" frame in S3 68, sequence nSeq). False when dropped.
bool S30ScriptRemote_RelayC2S(S30BitReader_t& r, int nEndBit, uint32_t nSeq);

#endif // CORE_S30_BRIDGE_SCRIPTREMOTE_H
