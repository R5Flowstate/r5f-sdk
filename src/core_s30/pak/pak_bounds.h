#ifndef CORE_S30_PAK_BOUNDS_H
#define CORE_S30_PAK_BOUNDS_H
#include <cstdint>
//=============================================================================//
//
// Purpose: bounds for unsigned paks. The loader trusts every index in a pak because
// stock paks are signed; custom and mod paks are not.
//
//=============================================================================//

bool S30PakBounds_Install(void);

// The pak asset type bindings (80 bytes each, slot = (fourcc * 0x10100C03) >> 24); null until installed.
uint8_t* S30PakBounds_TypeTable(void);

#endif // CORE_S30_PAK_BOUNDS_H
