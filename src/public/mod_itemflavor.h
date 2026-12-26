#ifndef PUBLIC_MOD_ITEMFLAVOR_H
#define PUBLIC_MOD_ITEMFLAVOR_H
//=============================================================================//
//
// Purpose: rules for item flavors a mod adds to the stock registry roots, shared
// by the client and the server so both accept and number them identically.
//
// mod.vdf: "ItemFlavors" { "settings/itemflav/<...>/<namespace>__<name>.rpak" "<root>" }
// <root> is a settings/base_itemflavors.rpak array the registry walks. The flavor's
// unique id is derived from its path, never chosen by the mod.
//
//=============================================================================//
#include <cstddef>
#include <cstdint>
#include <cstring>

#define MOD_MAX_ITEMFLAVORS 16
#define MOD_ITEMFLAVOR_MAX_PATH 160

struct ModItemFlavorRoot_t
{
	const char* pszArray; // settings/base_itemflavors.rpak array name
	const char* pszEnum;  // pdef enum that indexes this root's persistence
};

inline const ModItemFlavorRoot_t* ModItemFlavor_FindRoot(const char* const pszArray)
{
	static const ModItemFlavorRoot_t s_roots[] =
	{
		{ "characters", "eCharacterFlavor" },
		{ "weapons", "eWeaponFlavor" },
	};
	if (!pszArray)
		return nullptr;
	for (const ModItemFlavorRoot_t& root : s_roots)
	{
		if (!strcmp(root.pszArray, pszArray))
			return &root;
	}
	return nullptr;
}

// Lowercase "settings/itemflav/<dirs>/<namespace>__<name>.rpak", no empty or dot components.
inline bool ModItemFlavor_IsValidPath(const char* const pszPath, const char* const pszNameSpace)
{
	static const char s_szPrefix[] = "settings/itemflav/";
	static const char s_szSuffix[] = ".rpak";
	const size_t nPrefix = sizeof(s_szPrefix) - 1;
	const size_t nSuffix = sizeof(s_szSuffix) - 1;
	if (!pszPath || !pszNameSpace || !pszNameSpace[0])
		return false;

	const size_t nLen = strnlen(pszPath, MOD_ITEMFLAVOR_MAX_PATH + 1);
	if (nLen > MOD_ITEMFLAVOR_MAX_PATH || nLen <= nPrefix + nSuffix
		|| strncmp(pszPath, s_szPrefix, nPrefix) || strcmp(pszPath + nLen - nSuffix, s_szSuffix))
		return false;

	const char* const pBody = pszPath + nPrefix;
	const size_t nBody = nLen - nPrefix - nSuffix;
	if (pBody[0] == '/' || pBody[nBody - 1] == '/')
		return false;
	for (size_t i = 0; i < nBody; ++i)
	{
		const char c = pBody[i];
		const bool bOk = (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '/';
		if (!bOk || (c == '/' && pBody[i + 1] == '/'))
			return false;
	}

	const char* pFile = pBody;
	for (size_t i = 0; i < nBody; ++i)
	{
		if (pBody[i] == '/')
			pFile = pBody + i + 1;
	}
	const size_t nNs = strlen(pszNameSpace);
	const size_t nFile = static_cast<size_t>((pBody + nBody) - pFile);
	return nFile > nNs + 2 && !strncmp(pFile, pszNameSpace, nNs) && pFile[nNs] == '_' && pFile[nNs + 1] == '_';
}

// FNV-1a over the path, folded into the positive int range scripts use for settings ids.
inline uint32_t ModItemFlavor_IdForPath(const char* const pszPath)
{
	uint32_t nHash = 2166136261u;
	for (const char* p = pszPath; *p; ++p)
	{
		nHash ^= static_cast<uint8_t>(*p);
		nHash *= 16777619u;
	}
	nHash &= 0x7FFFFFFFu;
	return nHash ? nHash : 1u;
}

#endif // PUBLIC_MOD_ITEMFLAVOR_H
