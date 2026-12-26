#ifndef CORE_S30_DEMO_RECORD_H
#define CORE_S30_DEMO_RECORD_H
//=============================================================================//
//
// Purpose: demo recorder for the S30 client and the Demo_* natives.
//
// A demo is one file under platform\demos: a 32-byte header, a record stream and
// a JSON footer written at stop. A record is { u8 type, u32 ms, u32 length,
// payload }, ms counting from the start of the recording, little-endian. Types:
// 1 datagram from the dedi as the engine decodes it (plaintext), 4 event (JSON),
// 5 DataBlock fragment as received (the 0x4F datagram), 6 usercmd sample, 7 info
// ({"server","map"}, the first record). The footer is one JSON object: counts,
// duration, the dedi address and map of the connection, and the meta the script
// set. The header's footer offset is patched on stop; a file left with offset 0
// (killed process) is cut at its last whole record and finalized at the next start.
//
//=============================================================================//
#include <cstddef>
#include <cstdint>

bool S30Demo_Install(void);
void S30Demo_RegisterNatives(void);

// Datagram from the dedi the engine accepted, plaintext.
void S30Demo_OnDatagram(const uint8_t* pData, int nLen);
// DataBlock fragment (0x4F datagram) from the dedi, as received.
void S30Demo_OnSignonFragment(const uint8_t* pData, int nLen);
// The connection the bridge opened ("a.b.c.d:port") and the map from CONNACCEPT.
void S30Demo_NoteServer(const char* pszHostPort);
void S30Demo_NoteMap(const char* pszMap);

// A demo name: 1 to 48 of A-Z a-z 0-9 _ -. The path is platform\demos\<name>.s30dem.
bool S30Demo_ValidName(const char* pszName);
bool S30Demo_PathFor(const char* pszName, char* pszOut, size_t nOut);

bool S30DemoRecord_Start(const char* pszName);
void S30DemoRecord_Stop(const char* pszReason);
bool S30DemoRecord_IsRecording(void);
// demo_auto_record / demo_auto_min_s / demo_keep_days / demo_max_mb.
void S30DemoRecord_RegisterConVars(void);
// Connection accepted on pszMap: start the match recording (not the lobby).
void S30DemoRecord_AutoStart(const char* pszMap);
// Connection over: stop the automatic recording, dropping one under demo_auto_min_s.
void S30DemoRecord_AutoStop(const char* pszReason);
void S30DemoRecord_SetMeta(const char* pszJson);
bool S30DemoRecord_AddEvent(const char* pszType, const char* pszAttacker, const char* pszVictim,
	const char* pszWeapon, float flDamage);

#endif // CORE_S30_DEMO_RECORD_H
