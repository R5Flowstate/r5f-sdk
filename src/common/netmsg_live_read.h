//=============================================================================//
//
// Purpose: bf_read adapter for netmsg_gates.h.
//
//=============================================================================//
#ifndef COMMON_NETMSG_LIVE_READ_H
#define COMMON_NETMSG_LIVE_READ_H

#include "public/tier1/bitbuf.h"
#include "common/netmsg_gates.h"

struct NetMsg_LiveRead
{
	bf_read* m_pBuf;
	bool Valid(void) const { return m_pBuf != nullptr; }
	int64_t BitsLeft(void) const { return static_cast<int64_t>(m_pBuf->GetNumBitsLeft()); }
	unsigned PeekUBitLong(int nBits) const { return m_pBuf->PeekUBitLong(nBits); }
	int ReadOneBit(void) { return m_pBuf->ReadOneBit(); }
	int ReadShort(void) { return m_pBuf->ReadShort(); }
	int ReadLong(void) { return m_pBuf->ReadLong(); }
	unsigned ReadUBitLong(int nBits) { return m_pBuf->ReadUBitLong(nBits); }
	float ReadFloat(void) { return m_pBuf->ReadFloat(); }
	int64 ReadLongLong(void) { return m_pBuf->ReadLongLong(); }
	bool ReadBytes(void* pOut, int nBytes) { return m_pBuf->ReadBytes(pOut, nBytes); }
	bool ReadString(char* pStr, int nMax) { return m_pBuf->ReadString(pStr, nMax); }
	bool IsOverflowed(void) const { return m_pBuf->IsOverflowed(); }
};

#endif // COMMON_NETMSG_LIVE_READ_H
