#ifndef CORE_S30_SPIRE_H
#define CORE_S30_SPIRE_H
//=============================================================================//
//
// Purpose: master server client for the S30 client (the S21 SDK's CSpire
// client calls, same /spire/* wire). Every call blocks: run it on a worker.
//
//=============================================================================//
#include <cstdint>
#include <string>
#include <vector>

struct S30Server_t
{
	std::string name;
	std::string description;
	bool hidden = false;
	bool hasPassword = false;
	std::string map;
	std::string playlist;
	std::string address;
	int port = 0;
	std::string netKey;
	uint32_t checksum = 0;
	int numPlayers = 0;
	int maxPlayers = 0;
	std::string region;
	int tickRate = 0;
	std::string modsProfile;
	std::vector<std::string> requiredMods;
	std::vector<std::string> allowedMods;
};

struct S30Notice_t
{
	int version = 0;
	std::string language;
	std::string contents;
};

// Registers the spire_* convars (once ICvar is up).
void S30Spire_RegisterConVars(void);
// False with -offline or spire_matchmaking_enabled 0.
bool S30Spire_IsEnabled(void);
const char* S30Spire_HostName(void);

bool S30Spire_GetServerList(std::vector<S30Server_t>& out, std::string& message);
bool S30Spire_ClaimServer(const std::string& token, S30Server_t& out, std::string& message);
// pszServerAddress is "[ip]:port", byte-for-byte what the dedi publishes.
bool S30Spire_MintSession(uint64_t nAccountId, const char* pszServerAddress, const char* pszPersona,
	const char* pszAuthCode, const char* pszPlatformToken, std::string& token, std::string& message);
bool S30Spire_GetNotice(S30Notice_t& out, std::string& message);
// Language sent with every Spire request (lowercase letters and '_', at most 32); invalid input is ignored.
void S30Spire_SetLanguage(const char* pszLanguage);

#endif // CORE_S30_SPIRE_H
