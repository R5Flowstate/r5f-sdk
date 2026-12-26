//=============================================================================//
//
// Purpose: S2C CodeCallback_ServerScriptText name and schema checks.
// Int wire type is 5, string wire type is 0x22. Printable is ASCII 32..126.
//
//=============================================================================//
#ifndef NET_BRIDGE_SCRIPTTEXT_H
#define NET_BRIDGE_SCRIPTTEXT_H

#include <cstdint>
#include <cstring>

#ifndef BRIDGE_S2C_SCRIPTTEXT_FN
#define BRIDGE_S2C_SCRIPTTEXT_FN "CodeCallback_ServerScriptText"
#endif

inline bool S21Bridge_ScriptTextIsName(const char* pName, uint32_t nNameLen)
{
	return nNameLen == sizeof(BRIDGE_S2C_SCRIPTTEXT_FN) - 1
		&& memcmp(pName, BRIDGE_S2C_SCRIPTTEXT_FN, nNameLen) == 0;
}

inline bool S21Bridge_ScriptTextFieldsOk(uint8_t nType0, int32_t nInt, uint8_t nType1)
{
	return nType0 == 5 && nType1 == 0x22 && nInt >= 0;
}

inline bool S21Bridge_ScriptTextPrintable(const char* pStr, uint32_t nLen)
{
	for (uint32_t c = 0; c < nLen; ++c)
	{
		const unsigned char ch = static_cast<unsigned char>(pStr[c]);
		if (ch < 32 || ch > 126)
			return false;
	}
	return true;
}

#endif // NET_BRIDGE_SCRIPTTEXT_H
