//=============================================================================//
//
// Purpose: Engine SDK feature strings a mod may require through its
//          mod.vdf "RequiresFeatures" block. A required feature the build
//          does not list refuses the whole mod at load.
//
//=============================================================================//

#ifndef SDK_FEATURES_H
#define SDK_FEATURES_H

#include "tier1/strtools.h" // V_stricmp

static const char* const s_sdkFeatures[] =
{
	"titans",
	nullptr
};

// Unreleased features. The S30 client provides them only in dev mode, so the server must follow the same rule:
// a mod only one side loads ends the client on its first missing weapon.
static const char* const s_sdkDevFeatures[] =
{
#if defined(SDK_WIP)
	"portal",
	"vehicle_pack",
#endif // SDK_WIP
	nullptr
};

inline bool SDK_HasFeature(const char* pszFeature, const bool bDevMode)
{
	if (!pszFeature || !pszFeature[0])
		return false;

	for (size_t i = 0; s_sdkFeatures[i]; ++i)
	{
		if (V_stricmp(pszFeature, s_sdkFeatures[i]) == 0)
			return true;
	}

	for (size_t i = 0; bDevMode && s_sdkDevFeatures[i]; ++i)
	{
		if (V_stricmp(pszFeature, s_sdkDevFeatures[i]) == 0)
			return true;
	}

	return false;
}

#endif // SDK_FEATURES_H
