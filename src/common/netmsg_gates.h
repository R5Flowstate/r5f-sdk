//=============================================================================//
//
// Purpose: Accept/reject checks for the net messages we read ourselves.
// The 16-bit script length is 15 bits plus a sign bit (ReadShort).
//
//=============================================================================//
#ifndef COMMON_NETMSG_GATES_H
#define COMMON_NETMSG_GATES_H

#include <cstdint>

inline constexpr int NETMSG_SCRIPT_PAYLOAD_MAX = 2048;
inline constexpr unsigned NETMSG_CMDKV_MAX_BYTES = 65536u;
inline constexpr int NETMSG_SETCLASSVAR_MAX = 128;
inline constexpr int NETMSG_SAYTEXT_PREFIX_MAX = 32;
inline constexpr int NETMSG_SAYTEXT_MESSAGE_MAX = 128;

inline bool NetMsg_ScriptPayloadOk(int nPayloadBytes)
{
	return nPayloadBytes >= 0 && nPayloadBytes <= NETMSG_SCRIPT_PAYLOAD_MAX;
}

inline bool NetMsg_CmdKeyValuesTooBig(unsigned nBits, int64_t nBitsLeft)
{
	unsigned nBytes = 0xFFFFFFFFu;
	if (nBits <= (0xFFFFFFFFu - 7u))
		nBytes = (nBits + 7u) / 8u;
	return nBytes > NETMSG_CMDKV_MAX_BYTES
		|| static_cast<int64_t>(nBits) > (nBitsLeft - 32);
}

inline int64_t NetMsg_CmdKeyValuesPayloadBits(unsigned nBits, int64_t nBitsLeft)
{
	const int64_t nRoom = nBitsLeft - 32;
	if (static_cast<int64_t>(nBits) <= nRoom)
		return static_cast<int64_t>(nBits);
	return nRoom;
}

enum NetMsg_CmdKvAction_e
{
	NETMSG_CMDKV_CALL = 0,
	NETMSG_CMDKV_DROP
};

struct NetMsg_CmdKvDecision_t
{
	NetMsg_CmdKvAction_e m_eAction;
	int64_t m_nSkip;
};

// B: bool Valid(); int64_t BitsLeft(); unsigned PeekUBitLong(int);
template<typename B>
inline NetMsg_CmdKvDecision_t NetMsg_CmdKeyValuesDecide(B& in, bool bEnabled, bool bHaveOrig)
{
	NetMsg_CmdKvDecision_t d;
	d.m_eAction = NETMSG_CMDKV_DROP;
	d.m_nSkip = 0;
	if (!in.Valid())
		return d;

	const int64_t nLeft = in.BitsLeft();
	if (nLeft < 32)
	{
		if (nLeft > 0)
			d.m_nSkip = nLeft;
		return d;
	}

	const unsigned nBits = in.PeekUBitLong(32);
	if (!bEnabled || !bHaveOrig || NetMsg_CmdKeyValuesTooBig(nBits, nLeft))
	{
		d.m_nSkip = 32 + NetMsg_CmdKeyValuesPayloadBits(nBits, nLeft);
		return d;
	}

	d.m_eAction = NETMSG_CMDKV_CALL;
	return d;
}

enum NetMsg_ScriptRead_e
{
	NETMSG_SCRIPT_OK = 0,
	NETMSG_SCRIPT_BAD_SIZE,
	NETMSG_SCRIPT_SHORT
};

struct NetMsg_ScriptRead_t
{
	NetMsg_ScriptRead_e m_e;
	int m_nPayloadBytes;
	bool m_bTyped;
};

// R: int ReadOneBit(); int ReadShort(); bool ReadBytes(void*, int);
template<typename R>
inline NetMsg_ScriptRead_t NetMsg_ReadScriptPayload(R& in, void* pBuf, int nBufCap)
{
	NetMsg_ScriptRead_t out;
	out.m_e = NETMSG_SCRIPT_BAD_SIZE;
	out.m_nPayloadBytes = 0;
	out.m_bTyped = in.ReadOneBit() != 0;
	out.m_nPayloadBytes = in.ReadShort();
	if (!NetMsg_ScriptPayloadOk(out.m_nPayloadBytes) || out.m_nPayloadBytes > nBufCap)
		return out;
	if (!in.ReadBytes(pBuf, out.m_nPayloadBytes))
	{
		out.m_e = NETMSG_SCRIPT_SHORT;
		return out;
	}
	out.m_e = NETMSG_SCRIPT_OK;
	return out;
}

// R: bool ReadString(char*, int);
template<typename R>
inline bool NetMsg_ReadSetClassVar(R& in, char* pKey, int nKeyMax, char* pVal, int nValMax)
{
	const bool bKey = in.ReadString(pKey, nKeyMax);
	const bool bVal = in.ReadString(pVal, nValMax);
	return bKey && bVal;
}

// R: bool ReadString(char*, int); int ReadOneBit(); bool IsOverflowed();
template<typename R>
inline bool NetMsg_ReadSystemSayText(R& in, char* pPrefix, int nPrefixMax, char* pMsg, int nMsgMax, bool* pAdmin)
{
	in.ReadString(pPrefix, nPrefixMax);
	in.ReadString(pMsg, nMsgMax);
	*pAdmin = in.ReadOneBit() != 0;
	return !in.IsOverflowed();
}

// R: int ReadLong(); unsigned ReadUBitLong(int); int ReadOneBit();
//    float ReadFloat(); auto ReadLongLong(); bool IsOverflowed();
template<typename R>
inline bool NetMsg_ReadSounds(R& in, int* pTicks, uint64_t* pHash, int* pEnt)
{
	*pTicks = in.ReadLong();
	(void)in.ReadUBitLong(8);
	if (in.ReadOneBit() != 0)
	{
		if (in.ReadOneBit() != 0)
			(void)in.ReadFloat();
	}
	*pHash = static_cast<uint64_t>(in.ReadLongLong());
	*pEnt = (in.ReadOneBit() != 0) ? static_cast<int>(in.ReadUBitLong(14)) : -1;
	return !in.IsOverflowed();
}

#endif // COMMON_NETMSG_GATES_H
