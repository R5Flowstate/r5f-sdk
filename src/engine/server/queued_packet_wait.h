//=============================================================================//
//
// Purpose: the queued packet sender sleeps until its next packet is due.
//
//=============================================================================//
#ifndef QUEUED_PACKET_WAIT_H
#define QUEUED_PACKET_WAIT_H

#include "thirdparty/detours/include/idetour.h"

///////////////////////////////////////////////////////////////////////////////
class VQueuedPacketWait : public IDetour
{
	virtual void GetAdr(void) const;
	virtual void GetFun(void) const;
	virtual void GetVar(void) const;
	virtual void GetCon(void) const { }
	virtual void Detour(const bool bAttach) const;
};
///////////////////////////////////////////////////////////////////////////////

#endif // QUEUED_PACKET_WAIT_H
