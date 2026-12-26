//=============================================================================//
//
// Purpose: model overrides on the S30 client.
//
// The loader resolves a model by name and links the asset to the model entry;
// the dictionary key in the caller stays the stock name. The redirect swaps the
// name passed to the loader. Before it is used the stock and mod assets must
// share the rig list in order, the pose parameter count and names, the
// bodypart names and model counts, and have at least the stock skin families:
// the server networks indices into those. Mesh and material counts are free.
//
// Models the engine streams in on demand are not resident here, so they keep
// the stock asset.
//
//=============================================================================//
#include <windows.h>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_set>
#include "thirdparty/detours/include/detours.h"
#include "datatable_disk.h"
#include "mods.h"
#include "s30_log.h"
#include "s30_pattern.h"
#include "model_overrides.h"

namespace
{
const char* const kPatternLoadModelAsset =
	"40 53 56 57 41 54 41 56 48 81 EC ?? ?? ?? ?? 48 8B 05";

typedef void (__fastcall* LoadModelAsset_t)(int64_t a1, int64_t a2, const char* pszName);
LoadModelAsset_t v_LoadModelAsset = nullptr;

std::mutex s_logMutex;
std::unordered_set<std::string> s_loggedBind;
std::unordered_set<std::string> s_warnedRefused;

size_t Studio_FixOffset(const uint16_t nField)
{
	return static_cast<size_t>(nField & 0xFFFEu) << (4 * (nField & 1u));
}

bool Model_GetStudio(const void* pAsset, const uint8_t*& pStudio)
{
	pStudio = nullptr;
	if (!pAsset)
		return false;
	__try
	{
		const uint8_t* const pBytes = static_cast<const uint8_t*>(pAsset);
		void* const pData = *reinterpret_cast<void* const*>(pBytes + 0x00);
		if (!pData)
			return false;
		pStudio = static_cast<const uint8_t*>(pData);
		return true;
	}
	__except (EXCEPTION_EXECUTE_HANDLER)
	{
		return false;
	}
}

bool Gate_SafeStrEqual(const char* pA, const char* pB)
{
	__try
	{
		for (size_t i = 0; i < 256; ++i)
		{
			const unsigned char ca = static_cast<unsigned char>(pA[i]);
			const unsigned char cb = static_cast<unsigned char>(pB[i]);
			if (ca != cb)
				return false;
			if (!ca)
				return true;
		}
	}
	__except (EXCEPTION_EXECUTE_HANDLER)
	{
		return false;
	}
	return false;
}

bool Gate_CompareRigs(const void* pStock, const void* pTarget)
{
	__try
	{
		const uint8_t* const pS = static_cast<const uint8_t*>(pStock);
		const uint8_t* const pT = static_cast<const uint8_t*>(pTarget);
		const uint32_t nS = *reinterpret_cast<const uint32_t*>(pS + 0x28);
		const uint32_t nT = *reinterpret_cast<const uint32_t*>(pT + 0x28);
		if (nS != nT || nS > 4096)
			return false;
		if (nS == 0)
			return true;
		const uint64_t* const pRigS = *reinterpret_cast<const uint64_t* const*>(pS + 0x20);
		const uint64_t* const pRigT = *reinterpret_cast<const uint64_t* const*>(pT + 0x20);
		if (!pRigS || !pRigT)
			return false;
		for (uint32_t i = 0; i < nS; ++i)
		{
			if (pRigS[i] != pRigT[i])
				return false;
		}
		return true;
	}
	__except (EXCEPTION_EXECUTE_HANDLER)
	{
		return false;
	}
}

bool Gate_ComparePoseParams(const uint8_t* pStock, const uint8_t* pTarget)
{
	__try
	{
		const uint16_t nS = *reinterpret_cast<const uint16_t*>(pStock + 0xA2);
		const uint16_t nT = *reinterpret_cast<const uint16_t*>(pTarget + 0xA2);
		if (nS != nT || nS > 4096)
			return false;
		if (nS == 0)
			return true;
		const uint16_t oS = *reinterpret_cast<const uint16_t*>(pStock + 0xA4);
		const uint16_t oT = *reinterpret_cast<const uint16_t*>(pTarget + 0xA4);
		const size_t nOffS = Studio_FixOffset(oS);
		const size_t nOffT = Studio_FixOffset(oT);
		if (nOffS > (1u << 26) || nOffT > (1u << 26))
			return false;
		const uint8_t* const pBaseS = pStock + nOffS;
		const uint8_t* const pBaseT = pTarget + nOffT;
		for (uint16_t i = 0; i < nS; ++i)
		{
			const uint8_t* const pS = pBaseS + static_cast<size_t>(i) * 16;
			const uint8_t* const pT = pBaseT + static_cast<size_t>(i) * 16;
			const uint16_t nameS = *reinterpret_cast<const uint16_t*>(pS);
			const uint16_t nameT = *reinterpret_cast<const uint16_t*>(pT);
			if ((nameS == 0) != (nameT == 0))
				return false;
			if (nameS == 0)
				continue;
			if (!Gate_SafeStrEqual(reinterpret_cast<const char*>(pS + Studio_FixOffset(nameS)),
				reinterpret_cast<const char*>(pT + Studio_FixOffset(nameT))))
				return false;
		}
		return true;
	}
	__except (EXCEPTION_EXECUTE_HANDLER)
	{
		return false;
	}
}

bool Gate_CompareBodyParts(const uint8_t* pStock, const uint8_t* pTarget)
{
	__try
	{
		const uint16_t nS = *reinterpret_cast<const uint16_t*>(pStock + 0x9A);
		const uint16_t nT = *reinterpret_cast<const uint16_t*>(pTarget + 0x9A);
		if (nS != nT || nS > 1024)
			return false;
		if (nS == 0)
			return true;
		const uint16_t oS = *reinterpret_cast<const uint16_t*>(pStock + 0x9C);
		const uint16_t oT = *reinterpret_cast<const uint16_t*>(pTarget + 0x9C);
		const size_t nOffS = Studio_FixOffset(oS);
		const size_t nOffT = Studio_FixOffset(oT);
		if (nOffS > (1u << 26) || nOffT > (1u << 26))
			return false;
		const uint8_t* const pBaseS = pStock + nOffS;
		const uint8_t* const pBaseT = pTarget + nOffT;
		for (uint16_t i = 0; i < nS; ++i)
		{
			const uint8_t* const pS = pBaseS + static_cast<size_t>(i) * 16;
			const uint8_t* const pT = pBaseT + static_cast<size_t>(i) * 16;
			const uint16_t nameS = *reinterpret_cast<const uint16_t*>(pS + 0);
			const uint16_t nameT = *reinterpret_cast<const uint16_t*>(pT + 0);
			if ((nameS == 0) != (nameT == 0))
				return false;
			if (nameS != 0 && !Gate_SafeStrEqual(reinterpret_cast<const char*>(pS + Studio_FixOffset(nameS)),
				reinterpret_cast<const char*>(pT + Studio_FixOffset(nameT))))
				return false;
			const int32_t baseS = *reinterpret_cast<const int32_t*>(pS + 4);
			const int32_t baseT = *reinterpret_cast<const int32_t*>(pT + 4);
			const int32_t modelsS = *reinterpret_cast<const int32_t*>(pS + 8);
			const int32_t modelsT = *reinterpret_cast<const int32_t*>(pT + 8);
			if (baseS != baseT || modelsS != modelsT || modelsS < 0 || modelsS > 4096)
				return false;
		}
		return true;
	}
	__except (EXCEPTION_EXECUTE_HANDLER)
	{
		return false;
	}
}

bool Gate_CompareSkins(const uint8_t* pStock, const uint8_t* pTarget)
{
	__try
	{
		const uint16_t nFamS = *reinterpret_cast<const uint16_t*>(pStock + 0x96);
		const uint16_t nFamT = *reinterpret_cast<const uint16_t*>(pTarget + 0x96);
		return nFamT >= nFamS;
	}
	__except (EXCEPTION_EXECUTE_HANDLER)
	{
		return false;
	}
}

const char* Gate_CompareModels(const void* pStock, const void* pTarget)
{
	const uint8_t* pStockStudio = nullptr;
	const uint8_t* pTargetStudio = nullptr;
	if (!Model_GetStudio(pStock, pStockStudio) || !Model_GetStudio(pTarget, pTargetStudio))
		return "model header unreadable";
	if (!Gate_CompareRigs(pStock, pTarget))
		return "rig list differs from stock";
	if (!Gate_ComparePoseParams(pStockStudio, pTargetStudio))
		return "pose parameters differ from stock";
	if (!Gate_CompareBodyParts(pStockStudio, pTargetStudio))
		return "bodypart layout differs from stock";
	if (!Gate_CompareSkins(pStockStudio, pTargetStudio))
		return "fewer skins than stock";
	return nullptr;
}

void Model_LogRefused(const char* pszStock, const char* pszTarget, const char* pszModId, const char* pszWhy)
{
	const std::string key = std::string(pszStock) + "|" + pszWhy;
	{
		std::lock_guard<std::mutex> lk(s_logMutex);
		if (s_warnedRefused.find(key) != s_warnedRefused.end() || s_warnedRefused.size() >= 4096)
			return;
		s_warnedRefused.insert(key);
	}
	S30Log("[MDL-OVERRIDE] '%s' -> '%s' (mod %s) refused: %s; stock stays\n",
		pszStock, pszTarget, pszModId, pszWhy);
	S30Mods_MarkOverrideRefused("models", pszStock, pszWhy);
}

// Not a refusal: the next load of the model tries again.
void Model_LogStockInUse(const char* pszStock, const char* pszTarget, const char* pszModId, const char* pszWhy)
{
	const std::string key = std::string(pszStock) + "|" + pszWhy;
	{
		std::lock_guard<std::mutex> lk(s_logMutex);
		if (s_warnedRefused.find(key) != s_warnedRefused.end() || s_warnedRefused.size() >= 4096)
			return;
		s_warnedRefused.insert(key);
	}
	S30Log("[MDL-OVERRIDE] '%s' -> '%s' (mod %s): %s; stock stays for now\n",
		pszStock, pszTarget, pszModId, pszWhy);
	S30Mods_NoteOverride("models", pszStock, pszWhy);
}

void Model_LogBindOnce(const char* pszStock, const char* pszTarget, const char* pszModId)
{
	const std::string key = pszStock;
	{
		std::lock_guard<std::mutex> lk(s_logMutex);
		if (s_loggedBind.find(key) != s_loggedBind.end() || s_loggedBind.size() >= 4096)
			return;
		s_loggedBind.insert(key);
	}
	S30Log("[MDL-OVERRIDE] '%s' -> '%s' (mod %s)\n", pszStock, pszTarget, pszModId);
	S30Mods_NoteOverride("models", pszStock, "");
}

void __fastcall h_LoadModelAsset(int64_t a1, int64_t a2, const char* pszName)
{
	if (!v_LoadModelAsset)
		return;
	if (!pszName || !pszName[0] || pszName[0] == '*' || !_stricmp(pszName, "mdl/error.rmdl"))
	{
		v_LoadModelAsset(a1, a2, pszName);
		return;
	}

	ModOverrideValue_t ov;
	if (!S30Mods_ResolveOverrideEx("models", pszName, ov))
	{
		v_LoadModelAsset(a1, a2, pszName);
		return;
	}

	const uint64_t nStockGuid = S30DatatableDisk_HashName(pszName);
	const uint64_t nTargetGuid = S30DatatableDisk_HashName(ov.value.c_str());
	if (!nStockGuid || !nTargetGuid)
	{
		Model_LogRefused(pszName, ov.value.c_str(), ov.modId.c_str(), "asset name hash unavailable");
		v_LoadModelAsset(a1, a2, pszName);
		return;
	}

	void* const pStockAsset = S30DatatableDisk_FindPacked(nStockGuid);
	void* const pTargetAsset = S30DatatableDisk_FindPacked(nTargetGuid);
	if (!pTargetAsset)
	{
		Model_LogStockInUse(pszName, ov.value.c_str(), ov.modId.c_str(), "mod model not loaded");
		v_LoadModelAsset(a1, a2, pszName);
		return;
	}
	if (!pStockAsset)
	{
		Model_LogStockInUse(pszName, ov.value.c_str(), ov.modId.c_str(), "stock model not resident (streamed on demand)");
		v_LoadModelAsset(a1, a2, pszName);
		return;
	}

	const char* const pszWhy = Gate_CompareModels(pStockAsset, pTargetAsset);
	if (pszWhy)
	{
		Model_LogRefused(pszName, ov.value.c_str(), ov.modId.c_str(), pszWhy);
		v_LoadModelAsset(a1, a2, pszName);
		return;
	}

	Model_LogBindOnce(pszName, ov.value.c_str(), ov.modId.c_str());
	v_LoadModelAsset(a1, a2, ov.value.c_str());
}
} // namespace

bool S30ModelOverrides_Install(void)
{
	int nMatches = 0;
	uint8_t* const pFunc = S30Pattern_FindUnique(kPatternLoadModelAsset, &nMatches);
	if (!pFunc)
	{
		S30Log("[MDL-OVERRIDE] model loader unresolved (%d matches) -- model overrides refused\n", nMatches);
		return false;
	}
	v_LoadModelAsset = reinterpret_cast<LoadModelAsset_t>(pFunc);
	DetourTransactionBegin();
	DetourUpdateThread(GetCurrentThread());
	DetourAttach(&reinterpret_cast<PVOID&>(v_LoadModelAsset), reinterpret_cast<PVOID>(h_LoadModelAsset));
	const LONG nError = DetourTransactionCommit();
	if (nError != NO_ERROR)
	{
		S30Log("[MDL-OVERRIDE] hook attach FAILED (%ld) -- model overrides refused\n", nError);
		return false;
	}
	S30Log("[MDL-OVERRIDE] model loader %p hooked\n", reinterpret_cast<void*>(pFunc));
	return true;
}
