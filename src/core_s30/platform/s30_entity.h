#ifndef CORE_S30_S30_ENTITY_H
#define CORE_S30_S30_ENTITY_H
//=============================================================================//
//
// Purpose: S30 client entity lookup by networked handle.
//
//=============================================================================//
#include <cstdint>
#include "s30_image.h"

// Handle table: 32-byte slots indexed by the low 16 bits, entity at +0, serial at +8.
static constexpr uintptr_t kS30EntityHandleTable = 0x58D4A18;

inline uint8_t* S30Entity_FromHandle(const uint32_t nHandle)
{
	if (nHandle == 0xFFFFFFFFu)
		return nullptr;
	const uint8_t* const pSlot = reinterpret_cast<const uint8_t*>(S30Image_Base() + kS30EntityHandleTable) + 0x20 * static_cast<uint16_t>(nHandle);
	if (*reinterpret_cast<const uint32_t*>(pSlot + 8) != (nHandle >> 16))
		return nullptr;
	return *reinterpret_cast<uint8_t* const*>(pSlot);
}

#endif // CORE_S30_S30_ENTITY_H
