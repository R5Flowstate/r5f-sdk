#pragma once

#include <stdint.h>
#include "cafe_plugin/cafe_plugin.h"

enum
{
	CAFE_REF_SIG = 0,
	CAFE_REF_HASH,
	CAFE_REF_REVOKED,
	CAFE_REF_REALM,
	CAFE_REF_EXPIRED,
	CAFE_REF_QUARANTINE,
	CAFE_REF_OTHER,
	CAFE_REF_COUNT
};

enum
{
	CAFE_LIST_MISSING = 0,
	CAFE_LIST_OK = 1,
	CAFE_LIST_BAD = 2
};

struct CafePin
{
	char id[33];
	char version[24];
};

struct CafeSignedPlugin
{
	char id[33];
	char version[24];
	char tier[8];
	char realm[8];
	uint8_t firstParty;
	int32_t api;
	uint32_t caps;
	uint8_t sha[32];
	char shaHex[65];
	int64_t artifactSize;
};

struct CafeManifest
{
	char id[33];
	char version[24];
	char tier[8];
	char realm[8];
	int32_t api;
	uint32_t caps;
	char hosts[CAFE_HOSTS_MAX][64];
	int nHosts;
};

struct CafeCurated
{
	int64_t serial;
	int64_t issued;
	int64_t expires;
	int nPlugins;
	CafeSignedPlugin* plugins;
	int nRevoked;
	CafePin* revoked;
	int refuse[CAFE_REF_COUNT];
};

int PluginVerify_LoadList(const wchar_t* path, const wchar_t* serialPath, CafeCurated* out);
void PluginVerify_FreeList(CafeCurated* list);

bool PluginVerify_ParseManifest(const uint8_t* json, uint32_t len, CafeManifest* out);
bool PluginVerify_Sha256(const void* data, uint32_t len, uint8_t out[32]);
void PluginVerify_Hex(const uint8_t in[32], char out[65]);
bool PluginVerify_Unhex(const char* text, uint8_t out[32]);
int64_t PluginVerify_Now(void);
bool PluginVerify_IdOk(const char* s, uint32_t n);
bool PluginVerify_VersionOk(const char* s, uint32_t n);
bool PluginVerify_PinSplit(const char* s, uint32_t n, char* id, uint32_t idCap, char* ver, uint32_t verCap);
uint32_t PluginVerify_Caps(const char* const* names, int count);
const char* PluginVerify_CapName(int index);
int PluginVerify_CapCount(void);
bool PluginVerify_HostOk(const char* s, uint32_t n);
