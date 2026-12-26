//=============================================================================//
//
// Purpose: one constant buffer for both of the engine's model fade material sets.
//
//=============================================================================//
#include <windows.h>
#include <cstdint>
#include <cstring>
#include "model_fade_set.h"
#include "s30_pattern.h"
#include "s30_log.h"

static constexpr int FADE_SET_MATERIALS = 11;         // one per material shader type
static constexpr ptrdiff_t MATERIAL_OFF_CBUFFER = 0xCC; // int, constant buffer handle, -1 when unset

// Gives every material of a set without a buffer this one, and takes a reference for each.
typedef int64_t (__fastcall* MaterialSet_SetConstantBuffer_t)(uint8_t** ppMaterials, int hBuffer);

static uint8_t*** s_pppFadeSets = nullptr; // [0] plain, [1] extra bone weights
static MaterialSet_SetConstantBuffer_t s_pfnSetConstantBuffer = nullptr;
static bool s_bLinked = false;

static volatile LONG* ModelFadeSet_Handle(uint8_t* pMaterial)
{
	return reinterpret_cast<volatile LONG*>(pMaterial + MATERIAL_OFF_CBUFFER);
}

// The buffer handle all of a set's materials hold, or -1 while the engine is still loading it.
static int ModelFadeSet_SharedHandle(uint8_t** ppMaterials)
{
	int hShared = -1;
	for (int i = 0; i < FADE_SET_MATERIALS; ++i)
	{
		if (!ppMaterials[i])
			continue;
		const int hBuffer = *ModelFadeSet_Handle(ppMaterials[i]);
		if (hBuffer < 0 || (hShared >= 0 && hBuffer != hShared))
			return -1;
		hShared = hBuffer;
	}
	return hShared;
}

bool S30ModelFadeSet_Init(void)
{
	// StudioRender init: mov [fadeSets+0], rax; mov rcx, <extra bone weights set guid>.
	uint8_t* const pStore = S30Pattern_FindUnique(
		"48 89 05 ?? ?? ?? ?? 48 B9 B1 F7 88 C7 40 B2 D9 82 E8 ?? ?? ?? ?? 48 89 05");
	uint8_t* const pSet = S30Pattern_FindUnique(
		"48 8B 01 45 33 C0 4C 8B C9 45 8D 50 01 48 85 C0 74 ?? 83 B8 CC 00 00 00 FF");
	if (!pStore || !pSet)
	{
		S30Log("[FADE-SET] signatures unresolved -- mod models with mismatched bone weight flags can crash while fading\n");
		return false;
	}
	int32_t nDisp = 0;
	memcpy(&nDisp, pStore + 3, sizeof(nDisp));
	s_pfnSetConstantBuffer = reinterpret_cast<MaterialSet_SetConstantBuffer_t>(pSet);
	s_pppFadeSets = reinterpret_cast<uint8_t***>(pStore + 7 + nDisp);
	return true;
}

void S30ModelFadeSet_Pump(void)
{
	if (s_bLinked || !s_pppFadeSets)
		return;
	uint8_t** const ppPlain = s_pppFadeSets[0];
	uint8_t** const ppExtraWeights = s_pppFadeSets[1];
	if (!ppPlain || !ppExtraWeights)
		return;
	const int hPlain = ModelFadeSet_SharedHandle(ppPlain);
	const int hExtraWeights = ModelFadeSet_SharedHandle(ppExtraWeights);
	if (hPlain < 0 || hExtraWeights < 0)
		return;

	s_bLinked = true;
	for (int i = 0; i < FADE_SET_MATERIALS; ++i)
	{
		if (ppExtraWeights[i])
			InterlockedExchange(ModelFadeSet_Handle(ppExtraWeights[i]), -1);
	}
	s_pfnSetConstantBuffer(ppExtraWeights, hPlain);
	S30Log("[FADE-SET] both model fade sets use constant buffer 0x%X (was 0x%X)\n", hPlain, hExtraWeights);
}
