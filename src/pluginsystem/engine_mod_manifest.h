#pragma once

#include <stdint.h>
#include <stddef.h>
#include <string>
#include <vector>

#define ENGINE_MOD_MANIFEST_MAX_BYTES 8192
#define ENGINE_MOD_POLICY_MAX_BYTES 65536
#define ENGINE_MOD_MAX_DLL_BYTES (64u * 1024u * 1024u)
#define ENGINE_MOD_MAX_PRODUCT_BUILDS 16
#define ENGINE_MOD_MAX_EXTRA_DLLS 16
#define ENGINE_MOD_MAX_APPROVALS 128
#define ENGINE_MOD_API 1

struct EngineModProduct_t
{
	bool present = false;
	std::string file;
	std::string sha256;
	uint64_t size = 0;
	std::vector<uint32_t> builds;
};

struct EngineModExtra_t
{
	std::string file;
	std::string sha256;
	uint64_t size = 0;
};

struct EngineModManifest_t
{
	std::string id;
	std::string version;
	int32_t api = 0;
	EngineModProduct_t client;
	EngineModProduct_t server;
	std::vector<EngineModExtra_t> extra;
};

struct EngineModApproval_t
{
	std::string id;
	std::string version;
	std::string product;
	std::string sha256;
	std::string date;
};

struct EngineModPolicy_t
{
	bool enabled = false;
	std::vector<EngineModApproval_t> approvals;
};

bool EngineMod_IdOk(const char* s, size_t n);
bool EngineMod_VersionOk(const char* s, size_t n);
bool EngineMod_ShaOk(const char* s, size_t n);
bool EngineMod_DateOk(const char* s, size_t n);
bool EngineMod_FileNameOk(const char* s, size_t n);

bool EngineMod_ParseManifest(const char* json, size_t len, EngineModManifest_t& out, std::string& err);
bool EngineMod_ParsePolicy(const char* json, size_t len, EngineModPolicy_t& out, std::string& err);
bool EngineMod_Approved(const EngineModPolicy_t& policy, const char* id, const char* version, const char* product, const char* sha256);

bool EngineMod_FormatAttestToken(const char* id, const char* sha8, char* out, size_t cap);
bool EngineMod_IsAttestToken(const char* tok, size_t n);
bool EngineMod_AttestTokenParts(const char* tok, size_t n, char* id, size_t idCap, char* sha8, size_t sha8Cap);
