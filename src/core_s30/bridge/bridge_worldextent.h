#ifndef CORE_S30_BRIDGE_WORLDEXTENT_H
#define CORE_S30_BRIDGE_WORLDEXTENT_H
//=============================================================================//
//
// Purpose: run the S30 client at the dedi's raised world range (+/-262144):
// origin clamps and checks, collision bounds, cell origins, bitcoord width.
//
//=============================================================================//

// Must run before any other hook attaches to a patched function.
bool S30WorldExtent_Install(void);
bool S30WorldExtent_IsRaised(void);
// Integer bits of a bitcoord on the wire (16 stock, 18 raised).
int S30WorldExtent_CoordIntegerBits(void);

#endif // CORE_S30_BRIDGE_WORLDEXTENT_H
