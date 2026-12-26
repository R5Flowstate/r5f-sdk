#ifndef CORE_S30_IDENTITY_H
#define CORE_S30_IDENTITY_H
//=============================================================================//
//
// Purpose: platform identity for the S30 client.
//
// Online (default) the EA app signs the player in and the engine fills the
// Nucleus id, persona and the signed platform token (JWT) itself. Offline
// (-offline or -noorigin) nothing signs in and a fixed identity stands in.
//
//=============================================================================//
#include <cstdint>

// The fixed offline Nucleus id (the S21 SDK's FAKE_BASE_NUCLEUD_ID).
static const uint64_t S30_OFFLINE_NUCLEUS_ID = 9990000;

// -offline or -noorigin: no platform, fixed identity, no multiplayer past loopback.
bool S30Platform_IsOffline(void);

// Resolves the platform identity globals (early init).
bool S30Identity_Init(void);
// Offline: sets the fixed identity once the engine's Origin init has run, and
// again whenever the engine clears it. Call periodically (boot watch).
void S30Identity_Pump(void);
// Logs the current values, never the credentials (sdk_identity).
void S30Identity_Print(void);
// cl_setname (offline persona).
void S30Identity_RegisterCommands(void);

// 0 until the platform reports the account.
uint64_t S30Identity_NucleusId(void);
// "" until the platform reports the persona; "unnamed" offline.
const char* S30Identity_Persona(void);
// Platform authorization code; "" when none is resident.
const char* S30Identity_AuthCode(void);
// Signed platform token proving the account to the master server; "" until it
// arrives. A live credential: never log it.
const char* S30Identity_PlatformToken(void);
// True when a connect may publish this account (offline: always).
bool S30Identity_IsConnectReady(void);

enum S30IdentityState_t
{
	S30_IDENTITY_NOT_REQUIRED = 0, // offline
	S30_IDENTITY_PENDING = 1,
	S30_IDENTITY_READY = 2,
	S30_IDENTITY_SLOW = 3,         // overdue, still being retried by the platform
};
int S30Identity_State(void);

#endif // CORE_S30_IDENTITY_H
