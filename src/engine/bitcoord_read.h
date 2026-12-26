//=============================================================================//
//
// Purpose: World-range bitcoord reader. Integer width is COORD_INTEGER_BITS_WORLD.
//
//=============================================================================//
#ifndef ENGINE_BITCOORD_READ_H
#define ENGINE_BITCOORD_READ_H

#include "public/coordsize.h"

// R provides int ReadOneBit(void) and unsigned ReadUBitLong(int).
template<typename R>
inline float WorldExtent_ReadBitCoord(R& in)
{
	const int nIntFlag = in.ReadOneBit();
	const int nFracFlag = in.ReadOneBit();
	if (!nIntFlag && !nFracFlag)
		return 0.0f;

	const int nSign = in.ReadOneBit();
	int nInt = 0;
	int nFrac = 0;
	if (nIntFlag)
		nInt = static_cast<int>(in.ReadUBitLong(COORD_INTEGER_BITS_WORLD)) + 1;
	if (nFracFlag)
		nFrac = static_cast<int>(in.ReadUBitLong(COORD_FRACTIONAL_BITS));

	const float flValue = static_cast<float>(nInt) + static_cast<float>(nFrac) * COORD_RESOLUTION;
	return nSign ? -flValue : flValue;
}

#endif // ENGINE_BITCOORD_READ_H
