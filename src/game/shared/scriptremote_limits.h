#ifndef SCRIPTREMOTE_LIMITS_H
#define SCRIPTREMOTE_LIMITS_H
//=============================================================================//
//
// Purpose: Script remote-call limits shared by the server and both clients
//
//=============================================================================//

// Both directions carry a byte count followed by the name without its terminator.
// Reserve one more byte wherever the name becomes a C string.
constexpr int BRIDGE_S2C_SCRIPTREMOTE_MAX_NAME_LEN = 128;
static_assert(BRIDGE_S2C_SCRIPTREMOTE_MAX_NAME_LEN <= 255, "ScriptRemote name length must fit in a byte");

#endif // SCRIPTREMOTE_LIMITS_H
