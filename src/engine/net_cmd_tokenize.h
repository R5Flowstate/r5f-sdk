//=============================================================================//
//
// Purpose: Bound the engine's token parser and fail CCommand::Tokenize closed.
//
//=============================================================================//
#ifndef ENGINE_NET_CMD_TOKENIZE_H
#define ENGINE_NET_CMD_TOKENIZE_H

#include "thirdparty/detours/include/idetour.h"

class VNetCmdTokenize : public IDetour
{
	virtual void GetAdr(void) const;
	virtual void GetFun(void) const;
	virtual void GetVar(void) const { }
	virtual void GetCon(void) const { }
	virtual void Detour(const bool bAttach) const;
};

#endif // ENGINE_NET_CMD_TOKENIZE_H
