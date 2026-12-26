//=============================================================================//
//
// Purpose: cross-build per-usercmd prediction-RNG seed parity (dedi side).
// S21 clients: MD5_PseudoRandom(command_number). S30 clients: the S30 native
// recipe over command number, pitch and yaw.
//
//=============================================================================//
#ifndef BRIDGE_CMD_SEED_H
#define BRIDGE_CMD_SEED_H
#ifdef _WIN32
#pragma once
#endif

#include "thirdparty/detours/include/idetour.h"

uint32_t BridgeSeed_FromCommandNumber(const uint32_t commandNumber);
uint32_t BridgeSeed_S30(const uint32_t commandNumber, const int nPitchMod, const int nYawMod);
// First digest byte of MD5( nKey, nCommandSeed ): what an S30 client adds to a bullet's spread seed.
uint8_t BridgeSeed_S30SpreadByte(const uint64_t nKey, const uint32_t nCommandSeed);

///////////////////////////////////////////////////////////////////////////////
class VBridgeCmdSeed : public IDetour
{
	virtual void GetAdr(void) const;
	virtual void GetFun(void) const;
	virtual void GetVar(void) const;
	virtual void GetCon(void) const;
	virtual void Detour(const bool bAttach) const;
};
///////////////////////////////////////////////////////////////////////////////

#endif // BRIDGE_CMD_SEED_H
