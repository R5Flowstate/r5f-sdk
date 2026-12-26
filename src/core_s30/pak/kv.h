#ifndef CORE_S30_KV_H
#define CORE_S30_KV_H
//=============================================================================//
//
// Purpose: minimal KeyValues text reader/writer for client_s30's own files
// (keymap, ImGui fonts, the playlist catalog).
//
//=============================================================================//
#include <string>
#include <vector>

struct KvNode_t
{
	std::string key;
	std::string value;
	std::vector<KvNode_t> children;
};

// Parses KeyValues text into root's children. False on malformed input or
// nesting past 32 levels.
bool Kv_Parse(const char* pText, size_t nLen, KvNode_t& root);
// Reads and parses a file of at most nMaxBytes. False if unreadable or malformed.
bool Kv_ParseFile(const char* pszPath, KvNode_t& root, size_t nMaxBytes);
// First child named pszKey (case-insensitive), or null.
const KvNode_t* Kv_Find(const KvNode_t& node, const char* pszKey);
// pszKey's value as an int, nFallback when absent or not a number.
int Kv_GetInt(const KvNode_t& node, const char* pszKey, int nFallback);
// Writes node's children as KeyValues text (tabs, quoted keys and values).
void Kv_Write(const KvNode_t& node, std::string& out, int nDepth = 0);

#endif // CORE_S30_KV_H
